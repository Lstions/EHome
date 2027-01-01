/**
 * @file handler_periph.c
 * @brief Peripheral Command (PeriphCmd 0x1B) handler — GPIO + PWM
 *
 * Threading model (2027-01-01, 方案 §15.4 外设任务收敛):
 *   msg_handler 线程: 解析/去重；GPIO 直接执行（μs 级）；PWM 经
 *                     s_periph_cmd_queue 交给 periph_worker 异步执行。
 *   periph_worker（唯一常驻任务，4,096 B）: 处理完 PWM 命令后直接调用
 *                     send_periph_rsp() 编码并发布 PeriphRsp。
 *   GPIO/ADC/DMA 钩子、错误与去重缓存重放路径同样调用 send_periph_rsp()
 *   直接发布。
 *   管家 tick（LED 动画/按键恢复出厂）由 main 通过
 *   handler_periph_set_housekeeping_tick() 注入，在 worker 上下文按 20 ms
 *   绝对时间节拍执行；PWM 命令可随时唤醒 worker，不改变管家节拍相位。
 *
 * 合并前是 periph_worker + periph_rsp 两个任务、s_periph_cmd_queue +
 * s_periph_rsp_queue 两个队列；现在响应任务与响应队列均已移除，只保留
 * s_periph_cmd_queue 的异步命令解耦。旧注释要求“不在 MQTT 回调里发布”
 * 是为了避开 esp-mqtt 回调内 publish 的死锁；MQTT 已于 2026-10-08 下线，
 * 当前本 handler 运行在 dev_link / debug-TCP 任务上，同层其它 handler 也
 * 直接调用 msg_handler_publish_checked()（其路由指针由 s_publish_mutex 保护，
 * 传输实现自带并发保护）。
 *
 * ⚠ 发布可能因传输背压/发送超时阻塞：worker 在发布完当前响应前不会取下一条
 * PWM 命令（队列深度 8 可吸收突发）；接口线程的 GPIO/错误响应也会同步等待。
 * 外设命令为低频请求-响应语义，合并后需在真机确认响应时延与 worker 栈水位。
 */

#include "msg_handler.h"
#include "msg_handler_internal.h"
#include "msg_handler_hooks.h"
#include "frame_codec.h"
#include "gpio_ctrl.h"
#include "pwm_ctrl.h"
#include "periph_owner.h"
#include "periph_config_apply.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <string.h>

#define TAG "PERIPH_H"

/* === Queue depths === */
#define PERIPH_CMD_QUEUE_DEPTH   8
/* 管家 tick 基础节拍：覆盖 rgb_led 呼吸 20 ms 步进；按键采样由
 * factory_reset_tick 内部按 100/500 ms 分频。 */
#define PERIPH_HOUSEKEEPING_TICK_MS 20

/* === PeriphRsp item: 编码并发布的响应（原响应队列元素，现已不再入队） === */
typedef struct {
    uint32_t request_id;
    bool     success;
    uint32_t value;
    uint8_t  error_code;
    uint8_t  periph_type;
    uint8_t  resource_id;
    uint8_t  action;
    bool     running;
} periph_rsp_item_t;

/* === PeriphCmd item (sent to periph_cmd_queue for PWM async execution) === */
typedef enum {
    PERIPH_WORK_CMD = 0,   /* PWM 命令 */
    PERIPH_WORK_WAKE = 1,  /* 仅唤醒 worker 重新读取管家回调注册 */
} periph_work_kind_t;

typedef struct {
    periph_work_kind_t kind;
    uint32_t request_id;
    uint8_t  periph_type;
    uint8_t  resource_id;
    uint8_t  action;
    uint32_t value;
    uint8_t  config[16];
    size_t   config_len;
} periph_cmd_item_t;

/* === PWM command result: process_pwm_cmd_impl() 只计算结果，由 worker 发响应 === */
typedef struct {
    bool     success;
    uint32_t value;
    uint8_t  error_code;
} periph_cmd_result_t;

/* === Queues === */
static QueueHandle_t s_periph_cmd_queue = NULL;  /* PWM commands → periph_worker */
static SemaphoreHandle_t s_dedup_mutex = NULL;
static TaskHandle_t  s_periph_worker_task = NULL;
static bool s_initialized = false;
static handler_periph_housekeeping_fn s_housekeeping_tick = NULL;
static void *s_housekeeping_ctx = NULL;
typedef struct {
    uint32_t request_id;
    uint8_t periph_type, resource_id, action;
    uint32_t command_value;
    uint8_t config[16];
    uint8_t config_len;
    bool completed;
    bool success, running;
    uint32_t value;
    uint8_t error_code;
} dedup_entry_t;
/* WS-C: 64 -> 16 entries.  The dedup window only has to cover retried MQTT
 * deliveries of recent PeriphCmd request_ids; the queue in front of it is
 * depth 8 and the backend's retry window is seconds.  16 = 2x the queue depth,
 * keeps collision detection for the whole plausible retry set, and this table
 * is an ISR-safe MQTT-callback path so it stays in internal RAM.  Request-id
 * collision with an older, already-evicted entry is still rejected by the
 * backend as V2/correlation failure, never silently applied twice: eviction
 * only drops the RAM replay cache, not the command identity checks above it. */
#define PERIPH_DEDUP_ENTRIES 16
static dedup_entry_t s_dedup[PERIPH_DEDUP_ENTRIES];
static uint8_t s_dedup_next;


/* === Forward declarations === */
static void periph_worker_task(void *pv);
static void send_periph_rsp(uint32_t request_id, bool success, uint32_t value,
                             uint8_t error_code, uint8_t periph_type,
                             uint8_t resource_id, uint8_t action);
static void publish_periph_rsp(const periph_rsp_item_t *rsp);
static void process_gpio_cmd(uint32_t request_id, uint8_t pin, uint8_t action,
                              uint32_t value, const uint8_t *config, size_t config_len);
static void process_pwm_cmd_impl(periph_cmd_item_t *item, periph_cmd_result_t *result);

/* ========================================================================
 *  Public API — called by msg_handler.c dispatch
 * ======================================================================== */

/**
 * @brief Initialize periph handler queues and tasks.
 * Called from main.c during init.
 */
esp_err_t handler_periph_init(void)
{
    if (s_initialized) return ESP_OK;

    /* Create the shared transaction gate before MQTT/config and worker tasks can
     * race on first use. */
    if (periph_owner_transaction_begin() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize peripheral transaction gate");
        return ESP_FAIL;
    }
    periph_owner_transaction_end();

    s_periph_cmd_queue = xQueueCreate(PERIPH_CMD_QUEUE_DEPTH, sizeof(periph_cmd_item_t));
    s_dedup_mutex = xSemaphoreCreateMutex();

    if (!s_periph_cmd_queue || !s_dedup_mutex) {
        ESP_LOGE(TAG, "Failed to create periph queue/mutex");
        if (s_periph_cmd_queue) { vQueueDelete(s_periph_cmd_queue); s_periph_cmd_queue = NULL; }
        if (s_dedup_mutex) { vSemaphoreDelete(s_dedup_mutex); s_dedup_mutex = NULL; }
        return ESP_ERR_NO_MEM;
    }

    /* 3,072 -> 4,096 B（R4.1 管家合并）：worker 除 PWM/响应外还周期执行
     * LED/按键管家 tick 与 RMT 输出。响应发布仍在命令栈帧回收之后直接调用，
     * 两段栈帧不叠加；真机需用 uxTaskGetStackHighWaterMark 复核。 */
    if (xTaskCreate(periph_worker_task, "periph_worker", 4096, NULL, 4,
                    &s_periph_worker_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create periph worker task");
        vQueueDelete(s_periph_cmd_queue); s_periph_cmd_queue = NULL;
        vSemaphoreDelete(s_dedup_mutex); s_dedup_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Periph handler initialized (cmd_queue=%p)", s_periph_cmd_queue);
    return ESP_OK;
}

static uint32_t periph_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void periph_housekeeping_snapshot(handler_periph_housekeeping_fn *fn, void **ctx)
{
    if (s_dedup_mutex != NULL) {
        xSemaphoreTake(s_dedup_mutex, portMAX_DELAY);
    }
    *fn = s_housekeeping_tick;
    *ctx = s_housekeeping_ctx;
    if (s_dedup_mutex != NULL) {
        xSemaphoreGive(s_dedup_mutex);
    }
}

void handler_periph_set_housekeeping_tick(handler_periph_housekeeping_fn fn, void *ctx)
{
    if (s_dedup_mutex != NULL) {
        xSemaphoreTake(s_dedup_mutex, portMAX_DELAY);
    }
    s_housekeeping_tick = fn;
    s_housekeeping_ctx = ctx;
    if (s_dedup_mutex != NULL) {
        xSemaphoreGive(s_dedup_mutex);
    }
    /* 唤醒阻塞在命令队列上的 worker，使其立即采用新的节拍配置；若队列满，
     * worker 本就在处理命令，下一轮会重新读取注册信息。 */
    if (s_periph_cmd_queue != NULL) {
        periph_cmd_item_t wake = { .kind = PERIPH_WORK_WAKE };
        (void)xQueueSend(s_periph_cmd_queue, &wake, 0);
    }
}

/**
 * @brief Process incoming PeriphCmd (0x1B).
 * Called from msg_handler_process() in dev_link / debug-TCP task context.
 *
 * GPIO: executed directly (μs-level, no blocking).
 * PWM:  forwarded to periph_worker via s_periph_cmd_queue.
 */
void handler_periph_process(frame_decoder_t *dec)
{
    uint32_t request_id = 0;
    uint8_t  periph_type = 0;
    uint8_t  resource_id = 0;
    uint8_t  action = 0;
    uint32_t value = 0;
    const uint8_t *config_data = NULL;
    size_t   config_len = 0;
    bool have_request_id = false, have_type = false, have_resource = false, have_action = false;
	uint32_t seen_fields = 0;

    frame_field_t field;
    frame_err_t err;
    while ((err = frame_decoder_next(dec, &field)) == FRAME_OK) {
		if (field.field_num < 1 || field.field_num > 6 || (seen_fields & (1U << field.field_num))) {
			ESP_LOGW(TAG, "Rejecting duplicate/unknown PeriphCmd field %u", field.field_num);
			return;
		}
		seen_fields |= 1U << field.field_num;
        switch (field.field_num) {
        case PERIPH_CMD_F_REQUEST_ID:
            if (field.wire_type != WIRE_VARINT) return;
			if (field.value.varint == 0 || field.value.varint > UINT32_MAX) return;
            request_id = (uint32_t)field.value.varint;
            have_request_id = true;
            break;
        case PERIPH_CMD_F_PERIPH_TYPE:
            if (field.wire_type != WIRE_VARINT) return;
			if (field.value.varint > UINT8_MAX) return;
            periph_type = (uint8_t)field.value.varint;
            have_type = true;
            break;
        case PERIPH_CMD_F_RESOURCE_ID:
            if (field.wire_type != WIRE_VARINT) return;
			if (field.value.varint > UINT8_MAX) return;
            resource_id = (uint8_t)field.value.varint;
            have_resource = true;
            break;
        case PERIPH_CMD_F_ACTION:
            if (field.wire_type != WIRE_VARINT) return;
			if (field.value.varint > UINT8_MAX) return;
            action = (uint8_t)field.value.varint;
            have_action = true;
            break;
        case PERIPH_CMD_F_VALUE:
            if (field.wire_type != WIRE_VARINT) return;
			if (field.value.varint > UINT32_MAX) return;
            value = (uint32_t)field.value.varint;
            break;
        case PERIPH_CMD_F_CONFIG:
			if (field.wire_type != WIRE_LENGTH_DELIMITED) return;
			if (field.value.bytes.len > 16) return;
			config_data = field.value.bytes.ptr;
			config_len = field.value.bytes.len;
            break;
        }
    }

    if (err != FRAME_DONE) {
        ESP_LOGW(TAG, "Rejecting malformed PeriphCmd: decode error %d", err);
        return;
    }
    if (!have_request_id || !have_type || !have_resource || !have_action) {
        ESP_LOGW(TAG, "Rejecting PeriphCmd missing required fields");
        return;
    }
    xSemaphoreTake(s_dedup_mutex, portMAX_DELAY);

    for (size_t i = 0; i < sizeof(s_dedup) / sizeof(s_dedup[0]); i++) {
        if (s_dedup[i].request_id != request_id) continue;
        if (s_dedup[i].periph_type != periph_type || s_dedup[i].resource_id != resource_id ||
            s_dedup[i].action != action || s_dedup[i].command_value != value ||
            s_dedup[i].config_len != config_len ||
            (config_len > 0 && memcmp(s_dedup[i].config, config_data, config_len) != 0)) {
            xSemaphoreGive(s_dedup_mutex);
            ESP_LOGW(TAG, "Rejecting PeriphCmd request_id collision=%lu", (unsigned long)request_id);
            return;
        }
        if (s_dedup[i].completed) {
            periph_rsp_item_t cached = {
                .request_id = request_id, .success = s_dedup[i].success,
                .value = s_dedup[i].value, .error_code = s_dedup[i].error_code,
                .periph_type = periph_type, .resource_id = resource_id,
                .action = action, .running = s_dedup[i].running,
            };
            xSemaphoreGive(s_dedup_mutex);
            ESP_LOGW(TAG, "Ignoring duplicate PeriphCmd request_id=%lu", (unsigned long)request_id);
            /* 缓存重放不走响应队列：直接重发原终态响应。发布失败时缓存仍保留，
             * 后续重复请求可再次重放（与旧实现一致）。 */
            publish_periph_rsp(&cached);
            return;
        }
        xSemaphoreGive(s_dedup_mutex);
        ESP_LOGW(TAG, "Ignoring duplicate PeriphCmd request_id=%lu", (unsigned long)request_id);
        return;
    }
    size_t slot = s_dedup_next++ % (sizeof(s_dedup) / sizeof(s_dedup[0]));
    if (s_dedup[slot].request_id != 0 && !s_dedup[slot].completed) {
        xSemaphoreGive(s_dedup_mutex);
        ESP_LOGW(TAG, "PeriphCmd dedup cache full with in-flight request");
        return;
    }
    s_dedup[slot] =
        (dedup_entry_t){.request_id = request_id, .periph_type = periph_type,
                        .resource_id = resource_id, .action = action,
                        .command_value = value, .config_len = config_len};
    if (config_len > 0) memcpy(s_dedup[slot].config, config_data, config_len);
    xSemaphoreGive(s_dedup_mutex);

    ESP_LOGI(TAG, "PeriphCmd: req=%lu, type=%d, resource_id=%d, action=%d, value=%lu, cfg_len=%zu",
             (unsigned long)request_id, periph_type, resource_id, action,
             (unsigned long)value, config_len);

    switch (periph_type) {
    case PERIPH_TYPE_GPIO:
        /* GPIO ops are μs-level — execute directly in msg_handler context */
        process_gpio_cmd(request_id, resource_id, action, value, config_data, config_len);
        break;

    case PERIPH_TYPE_ADC:
        /* ADC read is short (one adc_oneshot_read) but needs the app-owned
         * bus lease; the hook resolves it and sends PeriphRsp. */
        if (action != 0) {
            send_periph_rsp(request_id, false, 0, PERIPH_ERR_INVALID_ACTION,
                            PERIPH_TYPE_ADC, resource_id, action);
            break;
        }
        on_adc_read_received(request_id, resource_id);
        break;

    case PERIPH_TYPE_DMA_SELFTEST:
        if (action != 0) {
            send_periph_rsp(request_id, false, 0, PERIPH_ERR_INVALID_ACTION,
                            PERIPH_TYPE_DMA_SELFTEST, resource_id, action);
            break;
        }
        on_dma_selftest_received(request_id);
        break;

    case PERIPH_TYPE_PWM:
        /* PWM START/STOP may block — forward to worker task */
        {
            periph_cmd_item_t item = {0};
            item.request_id = request_id;
            item.periph_type = periph_type;
            item.resource_id = resource_id;
            item.action = action;
            item.value = value;
            if (config_data && config_len > 0) {
                memcpy(item.config, config_data, config_len);
                item.config_len = config_len;
            }
            if (xQueueSend(s_periph_cmd_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGW(TAG, "periph_cmd_queue full, rejecting PWM cmd");
                send_periph_rsp(request_id, false, 0, PERIPH_ERR_HW_ERROR,
                                PERIPH_TYPE_PWM, resource_id, action);
            }
        }
        break;

    default:
        ESP_LOGW(TAG, "Unknown periph_type=%d", periph_type);
        send_periph_rsp(request_id, false, 0, PERIPH_ERR_INVALID_ACTION,
                        periph_type, resource_id, action);
        break;
    }
}

/* ========================================================================
 *  GPIO command processing (direct in msg_handler context)
 * ======================================================================== */

static void process_gpio_cmd(uint32_t request_id, uint8_t pin, uint8_t action,
                              uint32_t value, const uint8_t *config, size_t config_len)
{
    esp_err_t ret = ESP_OK;
    uint32_t rsp_value = 0;
    uint8_t error_code = PERIPH_ERR_OK;

    ret = periph_owner_transaction_begin();
    if (ret != ESP_OK) {
        send_periph_rsp(request_id, false, 0, PERIPH_ERR_HW_ERROR,
                        PERIPH_TYPE_GPIO, pin, action);
        return;
    }

    switch (action) {
    case GPIO_ACTION_SET_LOW:
        ret = gpio_ctrl_set(pin, 0);
		if (ret == ESP_OK) rsp_value = 0;
        break;
    case GPIO_ACTION_SET_HIGH:
        ret = gpio_ctrl_set(pin, 1);
		if (ret == ESP_OK) rsp_value = 1;
        break;
    case GPIO_ACTION_READ: {
        int level = gpio_ctrl_read(pin);
        if (level < 0) {
            error_code = PERIPH_ERR_NOT_CONFIGURED;
            periph_owner_transaction_end();
            send_periph_rsp(request_id, false, 0, error_code,
                            PERIPH_TYPE_GPIO, pin, action);
            return;
        }
        rsp_value = (uint32_t)level;
        periph_owner_transaction_end();
        send_periph_rsp(request_id, true, rsp_value, PERIPH_ERR_OK,
                        PERIPH_TYPE_GPIO, pin, action);
        return;
    }
    case GPIO_ACTION_CONFIG: {
        /* config = [direction:1B, initial_level:1B] */
        uint8_t direction = GPIO_DIR_INPUT;
        uint8_t initial_level = 0;
        if (config && config_len >= 1) direction = config[0];
        if (config && config_len >= 2) initial_level = config[1];
        ret = gpio_ctrl_config(pin, direction, initial_level);
        break;
    }
    case GPIO_ACTION_DECONFIG:
        ret = gpio_ctrl_deconfig(pin);
        break;
    case GPIO_ACTION_TOGGLE: {
        ret = gpio_ctrl_toggle(pin);
        if (ret == ESP_OK) {
            /* Read new level for response */
            int level = gpio_ctrl_read(pin);
            if (level >= 0) rsp_value = (uint32_t)level;
        }
        break;
    }
    default:
        error_code = PERIPH_ERR_INVALID_ACTION;
        periph_owner_transaction_end();
        send_periph_rsp(request_id, false, 0, error_code,
                        PERIPH_TYPE_GPIO, pin, action);
        return;
    }

    /* PeriphRsp 发布不属于外设状态：先释放事务锁再发布，避免传输背压拖住
     * manifest 事务（旧实现在入响应队列前释放，现改为直接发布前释放）。 */
    periph_owner_transaction_end();

    /* Map esp_err_t to periph error code */
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_INVALID_ARG) error_code = PERIPH_ERR_INVALID_PIN;
        else if (ret == ESP_ERR_PIN_CONFLICT) error_code = PERIPH_ERR_PIN_CONFLICT;
        else if (ret == ESP_ERR_INVALID_STATE) error_code = PERIPH_ERR_NOT_CONFIGURED;
        else error_code = PERIPH_ERR_HW_ERROR;
        send_periph_rsp(request_id, false, 0, error_code,
                        PERIPH_TYPE_GPIO, pin, action);
    } else {
        send_periph_rsp(request_id, true, rsp_value, PERIPH_ERR_OK,
                        PERIPH_TYPE_GPIO, pin, action);
    }
}

/* ========================================================================
 *  PWM command processing (executed in periph_worker task)
 * ======================================================================== */

static void process_pwm_cmd_impl(periph_cmd_item_t *item, periph_cmd_result_t *result)
{
    uint8_t  channel = item->resource_id;
    uint8_t  action = item->action;
    uint32_t value = item->value;
    const uint8_t *config = item->config;
    size_t   config_len = item->config_len;

    esp_err_t ret = ESP_OK;
    uint32_t rsp_value = 0;
    uint8_t error_code = PERIPH_ERR_OK;

    ret = periph_owner_transaction_begin();
    if (ret != ESP_OK) {
        *result = (periph_cmd_result_t){ .success = false, .value = 0,
                                         .error_code = PERIPH_ERR_HW_ERROR };
        return;
    }

    switch (action) {
    case PWM_ACTION_SET_DUTY:
        if (value > PWM_DUTY_MAX) {
            periph_owner_transaction_end();
            *result = (periph_cmd_result_t){ .success = false, .value = 0,
                                             .error_code = PERIPH_ERR_INVALID_PARAM };
            return;
        }
        ret = pwm_ctrl_set_duty(channel, (uint16_t)value);
		if (ret == ESP_OK) rsp_value = value;
        break;

    case PWM_ACTION_SET_FREQ: {
        /* config = [resolution:1B] */
        uint8_t resolution = 0;
        if (config && config_len >= 1) resolution = config[0];
        ret = pwm_ctrl_set_freq(channel, value, resolution);
        break;
    }

    case PWM_ACTION_START: {
        /* config = [pin:1B, freq:4B LE, duty:2B LE, resolution:1B] */
        if (!config || config_len < 8) {
            periph_owner_transaction_end();
            *result = (periph_cmd_result_t){ .success = false, .value = 0,
                                             .error_code = PERIPH_ERR_INVALID_PARAM };
            return;
        }
        uint8_t pin = config[0];
        uint32_t freq = (uint32_t)config[1] | ((uint32_t)config[2] << 8) |
                        ((uint32_t)config[3] << 16) | ((uint32_t)config[4] << 24);
        uint16_t duty = (uint16_t)config[5] | ((uint16_t)config[6] << 8);
        uint8_t resolution = config[7];
        if (freq == 0 && value > 0) freq = value;
        ret = pwm_ctrl_start(channel, pin, freq, duty, resolution);
        break;
    }

    case PWM_ACTION_STOP:
        ret = pwm_ctrl_stop(channel);
        break;

    case PWM_ACTION_READ:
        {
            uint16_t duty;
            ret = pwm_ctrl_get_duty(channel, &duty);
            if (ret == ESP_OK) rsp_value = duty;
            break;
        }

    case PWM_ACTION_SET_RESOLUTION:
        ret = pwm_ctrl_set_resolution(channel, (uint8_t)value);
        break;

    default:
        periph_owner_transaction_end();
        *result = (periph_cmd_result_t){ .success = false, .value = 0,
                                         .error_code = PERIPH_ERR_INVALID_ACTION };
        return;
    }

    /* 先释放外设事务锁，再交给 worker 记录去重缓存并发布响应（旧实现同样在
     * send_periph_rsp 之前释放，避免响应背压拖住 manifest 事务）。 */
    periph_owner_transaction_end();
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_INVALID_ARG) error_code = PERIPH_ERR_INVALID_PARAM;
        else if (ret == ESP_ERR_NOT_FOUND) error_code = PERIPH_ERR_RESOURCE_EXHAUSTED;
        else if (ret == ESP_ERR_PIN_CONFLICT) error_code = PERIPH_ERR_PIN_CONFLICT;
        else if (ret == ESP_ERR_INVALID_STATE) error_code = PERIPH_ERR_NOT_CONFIGURED;
        else error_code = PERIPH_ERR_HW_ERROR;
        *result = (periph_cmd_result_t){ .success = false, .value = 0,
                                         .error_code = error_code };
    } else {
        *result = (periph_cmd_result_t){ .success = true, .value = rsp_value,
                                         .error_code = PERIPH_ERR_OK };
    }
}

/* ========================================================================
 *  PeriphRsp encode + publish
 * ======================================================================== */

/**
 * @brief 编码 PeriphRsp 并通过当前传输发布（原 periph_rsp_task 的主体）。
 *
 * 现在由调用者直接调用：PWM 响应在 periph_worker 任务中发布；GPIO/ADC/DMA
 * 与参数错误响应在 msg_handler 线程发布；去重命中由 handler_periph_process()
 * 重放缓存终态。发布失败时缓存终态仍保留，重复请求可再次重放。
 */
static void publish_periph_rsp(const periph_rsp_item_t *rsp)
{
    /* Encode PeriphRsp frame */
    uint8_t buf[128];
    frame_encoder_t enc;
    frame_encoder_init(&enc, buf, sizeof(buf), MSG_PERIPH_RSP);
    frame_encode_varint(&enc, PERIPH_RSP_F_REQUEST_ID, rsp->request_id);
    frame_encode_varint(&enc, PERIPH_RSP_F_SUCCESS, rsp->success ? 1 : 0);
    frame_encode_varint(&enc, PERIPH_RSP_F_VALUE, rsp->value);
    if (rsp->error_code != PERIPH_ERR_OK) {
        frame_encode_varint(&enc, PERIPH_RSP_F_ERROR_CODE, rsp->error_code);
    }
    /* Optional periph_type and resource identity for async events. */
    frame_encode_varint(&enc, PERIPH_RSP_F_PERIPH_TYPE, rsp->periph_type);
    frame_encode_varint(&enc, PERIPH_RSP_F_RESOURCE_ID, rsp->resource_id);
    frame_encode_varint(&enc, PERIPH_RSP_F_ACTION, rsp->action);
    if (rsp->periph_type == PERIPH_TYPE_PWM) {
        frame_encode_varint(&enc, PERIPH_RSP_F_RUNNING, rsp->running ? 1 : 0);
    }

    ESP_LOGI(TAG, "PeriphRsp: req=%lu, success=%d, value=%lu, err=%d, type=%d, resource_id=%d",
             (unsigned long)rsp->request_id, rsp->success,
             (unsigned long)rsp->value, rsp->error_code,
             rsp->periph_type, rsp->resource_id);

    /* Publish failure retains the cached terminal response. A QoS1
     * redelivery of the command replays this exact response. */
    if (msg_handler_publish_checked(frame_encoder_data(&enc), frame_encoder_size(&enc)) != ESP_OK) {
        ESP_LOGW(TAG, "PeriphRsp publish failed; awaiting duplicate request for replay");
    }
}

/**
 * @brief 记录去重缓存终态并直接发布 PeriphRsp（不再经响应队列）。
 *
 * 所有命令响应（GPIO/PWM/ADC/DMA/错误）都经此函数；旧实现先写入
 * s_periph_rsp_queue 再由 periph_rsp_task 发布，现已合并为同步发布。
 */
static void send_periph_rsp(uint32_t request_id, bool success, uint32_t value,
                             uint8_t error_code, uint8_t periph_type,
                             uint8_t resource_id, uint8_t action)
{
    bool running = periph_type == PERIPH_TYPE_PWM && pwm_ctrl_is_running(resource_id);
    xSemaphoreTake(s_dedup_mutex, portMAX_DELAY);
    for (size_t i = 0; i < sizeof(s_dedup) / sizeof(s_dedup[0]); i++) {
        if (s_dedup[i].request_id == request_id && s_dedup[i].periph_type == periph_type &&
            s_dedup[i].resource_id == resource_id && s_dedup[i].action == action) {
            s_dedup[i].completed = true;
            s_dedup[i].success = success;
            s_dedup[i].value = value;
            s_dedup[i].error_code = error_code;
            s_dedup[i].running = running;
            break;
        }
    }
    xSemaphoreGive(s_dedup_mutex);

    periph_rsp_item_t rsp = {
        .request_id  = request_id,
        .success     = success,
        .value       = value,
        .error_code  = error_code,
        .periph_type = periph_type,
        .resource_id = resource_id,
        .action      = action,
        .running     = running,
    };
    publish_periph_rsp(&rsp);
}

/* Public wrapper for app-layer hooks (ADC read / DMA selftest). */
void msg_handler_send_periph_rsp(uint32_t request_id, bool success,
                                 uint32_t value, uint8_t error_code,
                                 uint8_t periph_type, uint8_t resource_id,
                                 uint8_t action)
{
    send_periph_rsp(request_id, success, value, error_code, periph_type,
                    resource_id, action);
}

/* ========================================================================
 *  Periph worker task — PWM commands + optional housekeeping tick
 * ======================================================================== */

static void periph_worker_task(void *pv)
{
    (void)pv;
    periph_cmd_item_t item;
    bool housekeeping_armed = false;
    uint32_t next_housekeeping_ms = 0;
    ESP_LOGI(TAG, "periph_worker_task started");

    for (;;) {
        handler_periph_housekeeping_fn hk_fn = NULL;
        void *hk_ctx = NULL;
        periph_housekeeping_snapshot(&hk_fn, &hk_ctx);

        if (hk_fn != NULL) {
            uint32_t now_ms = periph_now_ms();
            if (!housekeeping_armed) {
                next_housekeeping_ms = now_ms;
                housekeeping_armed = true;
            }
            if ((int32_t)(now_ms - next_housekeeping_ms) >= 0) {
                /* 回调在 worker 上下文运行（main 注册的复合 tick：rgb_led_tick +
                 * factory_reset_tick）；必须非阻塞，now_ms 为单调毫秒时钟。 */
                hk_fn(now_ms, hk_ctx);
                now_ms = periph_now_ms();
                /* 保持 20 ms 绝对时间网格：PWM 命令唤醒不会加速管家节拍，回调耗时
                 * 或跳过的拍子也不补调多次（回调按 now_ms 自行补帧）。 */
                if ((int32_t)(now_ms - next_housekeeping_ms) >= 0) {
                    const uint32_t late_ms = now_ms - next_housekeeping_ms;
                    next_housekeeping_ms +=
                        (late_ms / PERIPH_HOUSEKEEPING_TICK_MS + 1u) *
                        PERIPH_HOUSEKEEPING_TICK_MS;
                }
            }
        } else {
            housekeeping_armed = false;
        }

        TickType_t wait_ticks = portMAX_DELAY;
        if (hk_fn != NULL) {
            const uint32_t now_ms = periph_now_ms();
            const int32_t remain_ms =
                (int32_t)(next_housekeeping_ms - now_ms);
            uint32_t wait_ms = (remain_ms > 0) ? (uint32_t)remain_ms : 0u;
            if (wait_ms > PERIPH_HOUSEKEEPING_TICK_MS) {
                wait_ms = PERIPH_HOUSEKEEPING_TICK_MS;
            }
            wait_ticks = pdMS_TO_TICKS(wait_ms);
            if (wait_ticks == 0) wait_ticks = 1;
        }

        if (xQueueReceive(s_periph_cmd_queue, &item, wait_ticks) == pdTRUE) {
            if (item.kind == PERIPH_WORK_CMD) {
                periph_cmd_result_t result;
                /* 先在 process_pwm_cmd_impl() 内完成命令并回收其栈帧，再由 worker
                 * 直接调用响应发送函数，避免命令处理与编码/发布两段栈叠加。 */
                process_pwm_cmd_impl(&item, &result);
                send_periph_rsp(item.request_id, result.success, result.value,
                                result.error_code, PERIPH_TYPE_PWM,
                                item.resource_id, item.action);
            }
            /* PERIPH_WORK_WAKE：仅用于唤醒重读管家回调注册，无业务动作。 */
        }
    }
}


/* ========================================================================
 *  Apply GPIO/PWM configs from ConfigManifest
 *  Called from app_callbacks after manifest parse
 * ======================================================================== */

esp_err_t handler_periph_apply_configs(const config_manifest_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    esp_err_t err = periph_config_apply(cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Peripheral manifest apply failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t handler_periph_apply_configs_locked(const config_manifest_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    esp_err_t err = periph_config_apply_locked(cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Peripheral manifest apply failed: %s", esp_err_to_name(err));
    }
    return err;
}
