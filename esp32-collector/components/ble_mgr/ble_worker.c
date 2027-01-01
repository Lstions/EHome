/**
 * @file ble_worker.c
 * @brief BLE 管理命令 worker（单队列 FIFO + 独立任务 + generation 隔离）
 */

#include "ble_worker.h"

#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#ifndef CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE
#define CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE 4096
#endif
#ifndef CONFIG_EHOME_BLE_MGR_WORKER_QUEUE_DEPTH
#define CONFIG_EHOME_BLE_MGR_WORKER_QUEUE_DEPTH 4
#endif
#ifndef CONFIG_EHOME_BLE_MGR_WORKER_PRIORITY
#define CONFIG_EHOME_BLE_MGR_WORKER_PRIORITY 5
#endif

#define BLE_WORKER_TAG "ble_worker"

static ble_proto_t *s_proto;
static bool s_inited;
static volatile bool s_stop;

/* 队列（动态分配，避免占用静态 DIRAM 门禁；容量由 Kconfig 决定）。 */
static ble_worker_evt_t *s_events;
static size_t s_cap;
static size_t s_head;
static size_t s_count;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_signal;
static SemaphoreHandle_t s_exited;
static TaskHandle_t s_task;

/* host 任务写入、post_* 读取的“入队连接上下文”。 */
static uint32_t s_post_gen;
static uint16_t s_post_handle = BLE_WORKER_CONN_HANDLE_NONE;

/* worker 任务当前处理事件的连接上下文（响应 emit 时由 ble_mgr 读取）。 */
static uint32_t s_active_gen;
static uint16_t s_active_handle = BLE_WORKER_CONN_HANDLE_NONE;

/* ==================================================================== */
/* 队列                                                                  */
/* ==================================================================== */

/* 用 volatile 逐字节清零，避免栈上敏感副本被编译器优化掉。 */
static void secure_zero_stack(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len-- > 0) {
        *p++ = 0;
    }
}

static bool queue_push(const ble_worker_evt_t *evt, bool is_control)
{
    bool ok = false;
    bool dropped_frag = false;
    bool dropped_oldest = false;
    uint8_t dropped_op = 0;
    uint16_t dropped_len = 0;
    ble_worker_evt_type_t dropped_type = BLE_WORKER_EVT_FRAGMENT;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_count < s_cap) {
        size_t tail = (s_head + s_count) % s_cap;
        s_events[tail] = *evt;
        s_count++;
        ok = true;
    } else if (is_control) {
        /* 控制事件不允许丢失：优先丢弃队列中最新的 FRAGMENT（保留其余事件
         * 相对顺序），把新控制事件追加到队尾。若全是控制事件，则丢最旧的。 */
        size_t k = s_count;
        for (size_t i = s_count; i > 0; i--) {
            size_t idx = (s_head + i - 1) % s_cap;
            if (s_events[idx].type == BLE_WORKER_EVT_FRAGMENT) {
                k = i - 1;
                break;
            }
        }
        if (k < s_count) {
            size_t idx = (s_head + k) % s_cap;
            dropped_frag = true;
            dropped_op = (s_events[idx].len >= 2) ? s_events[idx].data[1] : 0;
            dropped_len = s_events[idx].len;
            for (size_t i = k; i + 1 < s_count; i++) {
                size_t a = (s_head + i) % s_cap;
                size_t b = (s_head + i + 1) % s_cap;
                s_events[a] = s_events[b];
            }
            s_count--;
        } else {
            size_t idx = s_head;
            dropped_oldest = true;
            dropped_type = s_events[idx].type;
            s_head = (s_head + 1) % s_cap;
            s_count--;
        }
        size_t tail = (s_head + s_count) % s_cap;
        s_events[tail] = *evt;
        s_count++;
        ok = true;
    }
    xSemaphoreGive(s_lock);

    if (ok) {
        xSemaphoreGive(s_signal);
    }
    if (dropped_frag) {
        ESP_LOGW(BLE_WORKER_TAG,
                 "queue full: drop newest fragment op=0x%02x len=%u to queue control event %d",
                 dropped_op, (unsigned)dropped_len, (int)evt->type);
    } else if (dropped_oldest) {
        ESP_LOGW(BLE_WORKER_TAG,
                 "queue full of control events: drop oldest type=%d to queue %d",
                 (int)dropped_type, (int)evt->type);
    }
    return ok;
}

static bool queue_pop(ble_worker_evt_t *out)
{
    bool got = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_count > 0) {
        *out = s_events[s_head];
        /* 出队即清零槽位：分片可能含 PROVISION 密文 / WIFI_SET 明文密码，
         * 不能留在队列缓冲里。 */
        memset(&s_events[s_head], 0, sizeof s_events[s_head]);
        s_head = (s_head + 1) % s_cap;
        s_count--;
        got = true;
    }
    xSemaphoreGive(s_lock);
    return got;
}

/* ==================================================================== */
/* 事件处理                                                              */
/* ==================================================================== */

static void worker_process(const ble_worker_evt_t *evt)
{
    switch (evt->type) {
    case BLE_WORKER_EVT_FRAGMENT: {
        const uint8_t op = (evt->len >= 2) ? evt->data[1] : 0;
        if (evt->generation == 0 || evt->generation != s_active_gen) {
            ESP_LOGD(BLE_WORKER_TAG,
                     "drop stale fragment op=0x%02x len=%u gen=%u active=%u",
                     op, (unsigned)evt->len, (unsigned)evt->generation,
                     (unsigned)s_active_gen);
            return;
        }
        if (evt->conn_handle != s_active_handle) {
            ESP_LOGW(BLE_WORKER_TAG,
                     "drop fragment op=0x%02x: handle=%u != active=%u (gen=%u)",
                     op, (unsigned)evt->conn_handle, (unsigned)s_active_handle,
                     (unsigned)evt->generation);
            return;
        }
        const bool last =
            evt->len >= BLE_PROTO_FRAG_HDR_LEN &&
            (evt->data[2] & BLE_PROTO_FRAG_FLAG_LAST) != 0;
        const uint32_t t0_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (last) {
            ESP_LOGI(BLE_WORKER_TAG, "cmd start op=0x%02x len=%u gen=%u handle=%u",
                     op, (unsigned)evt->len, (unsigned)evt->generation,
                     (unsigned)evt->conn_handle);
        }
        if (s_proto != NULL) {
            ble_proto_tick(s_proto, t0_ms);
            (void)ble_proto_on_write(s_proto, evt->data, evt->len);
        }
        if (last) {
            const uint32_t elapsed =
                (uint32_t)(esp_timer_get_time() / 1000) - t0_ms;
            ESP_LOGI(BLE_WORKER_TAG, "cmd done op=0x%02x elapsed=%u ms gen=%u",
                     op, (unsigned)elapsed, (unsigned)evt->generation);
        }
        return;
    }
    case BLE_WORKER_EVT_CONNECT:
        s_active_gen = evt->generation;
        s_active_handle = evt->conn_handle;
        if (s_proto != NULL) {
            ble_proto_on_disconnect(s_proto);  /* 新连接必须重新握手 */
        }
        ESP_LOGI(BLE_WORKER_TAG, "connect event gen=%u handle=%u (proto reset)",
                 (unsigned)evt->generation, (unsigned)evt->conn_handle);
        return;
    case BLE_WORKER_EVT_DISCONNECT:
        if (evt->generation == s_active_gen) {
            if (s_proto != NULL) {
                ble_proto_on_disconnect(s_proto);
            }
            s_active_gen = 0;
            s_active_handle = BLE_WORKER_CONN_HANDLE_NONE;
            ESP_LOGI(BLE_WORKER_TAG,
                     "disconnect event gen=%u handle=%u (proto reset)",
                     (unsigned)evt->generation, (unsigned)evt->conn_handle);
        } else {
            ESP_LOGD(BLE_WORKER_TAG,
                     "ignore stale disconnect gen=%u active=%u",
                     (unsigned)evt->generation, (unsigned)s_active_gen);
        }
        return;
    case BLE_WORKER_EVT_RESET:
        if (s_proto != NULL) {
            ble_proto_on_disconnect(s_proto);
        }
        s_active_gen = 0;
        s_active_handle = BLE_WORKER_CONN_HANDLE_NONE;
        ESP_LOGW(BLE_WORKER_TAG, "reset event gen=%u handle=%u (proto reset)",
                 (unsigned)evt->generation, (unsigned)evt->conn_handle);
        return;
    default:
        ESP_LOGW(BLE_WORKER_TAG, "unknown worker event type=%d", (int)evt->type);
        return;
    }
}

static void ble_worker_task(void *arg)
{
    (void)arg;
    ESP_LOGI(BLE_WORKER_TAG, "worker task started (stack=%u, queue_depth=%u)",
             (unsigned)CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE, (unsigned)s_cap);
    for (;;) {
        if (xSemaphoreTake(s_signal, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (s_stop) {
            break;
        }
        for (;;) {
            ble_worker_evt_t evt;
            if (!queue_pop(&evt)) {
                break;
            }
            worker_process(&evt);
            /* 处理完立即清零本地副本（含命令载荷）。 */
            memset(&evt, 0, sizeof evt);
            if (s_stop) {
                break;
            }
        }
    }
    ESP_LOGI(BLE_WORKER_TAG, "worker task exiting");
    if (s_exited != NULL) {
        xSemaphoreGive(s_exited);
    }
    vTaskDelete(NULL);
}

/* ==================================================================== */
/* 接口                                                                  */
/* ==================================================================== */

void ble_worker_set_connection(uint32_t generation, uint16_t conn_handle)
{
    __atomic_store_n(&s_post_gen, generation, __ATOMIC_RELEASE);
    __atomic_store_n(&s_post_handle, conn_handle, __ATOMIC_RELEASE);
}

uint32_t ble_worker_active_generation(void)
{
    return s_active_gen;
}

uint16_t ble_worker_active_conn_handle(void)
{
    return s_active_handle;
}

bool ble_worker_post_fragment(const uint8_t *data, uint16_t len)
{
    if (!s_inited || data == NULL || len == 0 || len > BLE_MGR_MAX_WRITE) {
        return false;
    }
    ble_worker_evt_t evt;
    memset(&evt, 0, sizeof evt);
    evt.type = BLE_WORKER_EVT_FRAGMENT;
    evt.generation = __atomic_load_n(&s_post_gen, __ATOMIC_ACQUIRE);
    evt.conn_handle = __atomic_load_n(&s_post_handle, __ATOMIC_ACQUIRE);
    evt.len = len;
    memcpy(evt.data, data, len);
    bool ok = queue_push(&evt, false);
    if (!ok) {
        ESP_LOGW(BLE_WORKER_TAG,
                 "queue full: drop fragment op=0x%02x len=%u gen=%u",
                 (len >= 2) ? data[1] : 0, (unsigned)len,
                 (unsigned)evt.generation);
    }
    /* 成功/失败路径都在返回前清零栈上副本（可能含 PROVISION 密文/WIFI_SET 明文密码）。 */
    secure_zero_stack(&evt, sizeof evt);
    return ok;
}

void ble_worker_post_event(ble_worker_evt_type_t type, uint16_t conn_handle)
{
    if (!s_inited) {
        return;
    }
    ble_worker_evt_t evt;
    memset(&evt, 0, sizeof evt);
    evt.type = type;
    evt.generation = __atomic_load_n(&s_post_gen, __ATOMIC_ACQUIRE);
    evt.conn_handle = conn_handle;
    evt.len = 0;
    if (!queue_push(&evt, true)) {
        ESP_LOGE(BLE_WORKER_TAG, "failed to queue control event type=%d", (int)type);
    }
}

esp_err_t ble_worker_init(ble_proto_t *proto)
{
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (proto == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_cap = (size_t)CONFIG_EHOME_BLE_MGR_WORKER_QUEUE_DEPTH;
    if (s_cap < 2) {
        s_cap = 2;
    }
    s_events = (ble_worker_evt_t *)calloc(s_cap, sizeof(*s_events));
    if (s_events == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_lock = xSemaphoreCreateMutex();
    s_signal = xSemaphoreCreateBinary();
    s_exited = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_signal == NULL || s_exited == NULL) {
        if (s_lock != NULL) vSemaphoreDelete(s_lock);
        if (s_signal != NULL) vSemaphoreDelete(s_signal);
        if (s_exited != NULL) vSemaphoreDelete(s_exited);
        s_lock = NULL; s_signal = NULL; s_exited = NULL;
        free(s_events);
        s_events = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_head = 0;
    s_count = 0;
    s_stop = false;
    s_post_gen = 0;
    s_post_handle = BLE_WORKER_CONN_HANDLE_NONE;
    s_active_gen = 0;
    s_active_handle = BLE_WORKER_CONN_HANDLE_NONE;
    s_proto = proto;

    BaseType_t ok = xTaskCreate(ble_worker_task, "ble_worker",
                                (uint32_t)CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE,
                                NULL, (UBaseType_t)CONFIG_EHOME_BLE_MGR_WORKER_PRIORITY,
                                &s_task);
    if (ok != pdPASS) {
        ESP_LOGE(BLE_WORKER_TAG, "failed to create worker task (stack=%u)",
                 (unsigned)CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE);
        vSemaphoreDelete(s_lock);
        vSemaphoreDelete(s_signal);
        vSemaphoreDelete(s_exited);
        s_lock = NULL; s_signal = NULL; s_exited = NULL;
        free(s_events);
        s_events = NULL;
        s_proto = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_inited = true;
    ESP_LOGI(BLE_WORKER_TAG, "worker initialized: stack=%u queue_depth=%u priority=%u",
             (unsigned)CONFIG_EHOME_BLE_MGR_WORKER_STACK_SIZE, (unsigned)s_cap,
             (unsigned)CONFIG_EHOME_BLE_MGR_WORKER_PRIORITY);
    return ESP_OK;
}

void ble_worker_deinit(void)
{
    if (!s_inited) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stop = true;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_signal);
    if (s_exited != NULL &&
        xSemaphoreTake(s_exited, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(BLE_WORKER_TAG,
                 "worker did not stop within 5s; resources kept to avoid UAF");
        return;
    }
    s_inited = false;
    s_proto = NULL;
    s_task = NULL;
    if (s_lock != NULL) { vSemaphoreDelete(s_lock); s_lock = NULL; }
    if (s_signal != NULL) { vSemaphoreDelete(s_signal); s_signal = NULL; }
    if (s_exited != NULL) { vSemaphoreDelete(s_exited); s_exited = NULL; }
    free(s_events);
    s_events = NULL;
    s_cap = 0;
    s_head = 0;
    s_count = 0;
}
