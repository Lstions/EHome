/**
 * @file log_stream.c
 * @brief ESP32 native log capture and remote stream implementation.
 *
 * Architecture: IDF v6 esp_log link wrapper -> one bounded log_capture ring ->
 * log_tx_task -> MQTT MsgLogStream (0x1D). Explicit log_stream_emit() calls use
 * the same capture ring as native ESP_LOG calls.
 */

#include "log_stream.h"
#include "log_stream_codec.h"
#include "log_capture.h"
#include "log_capture_esp.h"
#include "frame_codec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include <stdarg.h>
#include <stdatomic.h>

#define TAG "LOG_STREAM"

#define LOG_BATCH_MAX       4
/* log_tx 任务栈（字节）。
 *
 * 2026-10-04 现场事故：S3 节点 30EDA0A9A808 以约 50 次/小时 复位，
 * 串口捕获到决定性证据：
 *
 *     ***ERROR*** A stack overflow in task log_tx has been detected.
 *     Backtrace: 0x40381871(panic_abort) 0x40381839(_esp_error_check_failed)
 *                0x420cd6f2(prvGetCurMaxSizeAllowSplit) 0x40382a8b(vTaskSwitchContext)
 *
 * 即：log_tx 的栈被击穿，触发 FreeRTOS 栈哨兵，直接 abort 重启。
 * 这与"堆不足"是两个不同的问题 —— 堆还有 24KB，但栈只有 1536 字节。
 *
 * 为什么 1536 不够（按 xtensa ABI 实测结构体尺寸计算）：
 *   log_tx_task 帧：entries[LOG_BATCH_MAX] = 4 x 24 = 96 字节
 *   log_stream_encode 帧：sub_buf[224] + 2 x frame_encoder_t + 局部变量 ≈ 260 字节
 *   再往下 publish() 是**最深的一层**：msg_handler_publish -> transport ->
 *   esp_mqtt_client_publish -> lwIP，这条链自身就要 1KB 以上。
 *   1536 连"本函数 + 一次 publish"都不够，必然溢出。
 *
 * 取值依据：本仓其他"会调用 publish"的任务用 4096（bus_worker 的 report_tx、
 * rx_task 都是 4096），mqtt_super 用 8192。这里取 4096，与同类任务对齐，
 * 而不是拍一个"看起来够大"的数。 */
#define LOG_TX_STACK        4096
#define LOG_TX_PRIO         2
#define LOG_TX_BUF_SIZE     768
/* Config transactions emit a burst of step diagnostics (heap in/out, bus
 * init, scheduler, commit). With a 4-entry ring those lines were overwritten
 * before log_tx drained them, which is exactly why ConfigResult=false had no
 * actionable cause in node_logs. 24 entries retain one transaction's burst
 * while keeping the static RAM increase bounded. */
#define RING_CAPACITY       24
#define LOG_TASK_IDLE_BIT BIT0
#define LOG_TASK_STOP_TIMEOUT_MS 1000
#define LOG_CAPTURE_USER_TIMEOUT_MS 100

typedef enum {
    LOG_STREAM_STOPPED = 0,
    LOG_STREAM_STARTING,
    LOG_STREAM_RUNNING,
    LOG_STREAM_STOPPING,
} log_stream_state_t;

#define LOG_STREAM_TX_CYCLE_MS 250

/* Working buffers are allocated from internal 8-bit RAM on the first
 * log_stream_start() and released by log_stream_stop() only after native
 * capture has been detached (all wrapper readers left) and every explicit
 * capture user has left. Pointers are NULL after a normal release; a stop
 * whose native detach timed out retains them until the next start retries
 * detach, so in-flight wrapper readers never see freed memory. */
static log_capture_t *s_capture;
static log_capture_entry_t *s_ring;
static log_capture_entry_t *s_tx_batch;
static uint8_t *s_tx_buf;

#define LOG_STREAM_WORK_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

static _Atomic(TaskHandle_t) s_task;
static atomic_uint s_state;
static atomic_uint s_capture_users;
/* Non-zero while log_stream_stop() owns the RUNNING->STOPPING->STOPPED
 * transition. Worker/user callbacks must not publish STOPPED (and let a new
 * start race buffer release) until stop has finished its cleanup. */
static atomic_uint s_stop_holders;
static atomic_uint s_level;
/* s_seq is NOT atomic: it is only accessed by the single log_tx_task FreeRTOS
 * task during RUNNING. The STOPPED→STARTING→RUNNING state machine barrier ensures
 * s_seq is quiescent (no concurrent reader/writer) when it is reset to 0 in
 * log_stream_start(), because STOPPED requires the resident task to be IDLE and
 * all capture users to have left before start can proceed. This is a lifecycle
 * barrier, not atomic access. */
static uint16_t s_seq;
static _Atomic(log_stream_publish_fn_t) s_publish;
static StaticEventGroup_t s_task_events_storage;
static EventGroupHandle_t s_task_events;

/* log_tx_task 的静态存储。
 *
 * 2026-10-04 实机根因（S3，满负载）：日志开关的配置**确实下发到了设备**
 * （串口可见 "LogStream config: enabled=1 level=3"），但紧接着就是
 *
 *	E LOG_STREAM: Failed to create log_tx_task
 *
 * 连打 6 次后放弃。原因是 xTaskCreate 需要从堆里分配 4096 字节栈 + TCB，
 * 而此时 5 条总线（3×UART + SPI2 + I2C0，都开了 DMA）、6 路 PWM、全部模板
 * 都已就绪，空闲堆只剩约 13.7KB —— 分配失败。
 *
 * 所以"打开日志开关就重启/无效"的真正机制不是配置没生效，而是**任务创建
 * 在满资源占用下必然失败**，且失败被静默降级成"日志不推"，开关看起来像没反应。
 *
 * 任务栈/TCB 改为静态分配后，创建路径不再依赖运行时堆（capture/ring/TX
 * 工作缓冲另行在 start 时从内部堆懒分配，见文件上方）：
 *   - 创建不会因堆碎片/耗尽而失败；
 *   - 代价是 RAM 常驻（原本 xTaskCreate 也是按最大栈预留，量级相同）；
 *   - 与文件已有的 LOG_STREAM_OWNED_RAM_BYTES 门禁一致 —— 那个门禁
 *     本来就把 LOG_TX_STACK 计入"固件自有 RAM"，即代码早已假设它是静态的，
 *     只是实现用了动态创建，两者不一致。
 *
 * 注意：静态任务的栈/TCB 由调用方提供；首次 start 创建后任务常驻（停止时
 * 阻塞在通知上等待，不调用 vTaskDelete），因此不能重复创建。
 */
static StaticTask_t s_log_tx_tcb;
static StackType_t s_log_tx_stack[LOG_TX_STACK / sizeof(StackType_t)];

/* Compile-time gate for persistent firmware-owned static RAM: the static
 * log_tx stack/TCB, event-group storage, pointers and control state. The
 * capture/ring/TX buffers moved to lazy heap (LOG_STREAM_WORK_HEAP_BYTES);
 * their admission peak is LOG_STREAM_START_HEAP_BYTES in log_stream.h.
 * 10240 -> 5120 after moving the ~4.6 KB working set off .bss; any further
 * static buffer/stack increase must be re-reviewed against this gate. */
#define LOG_STREAM_OWNED_RAM_BUDGET_BYTES 5120U
#define LOG_STREAM_OWNED_RAM_BYTES ( \
    LOG_TX_STACK + sizeof(s_log_tx_tcb) + sizeof(s_task) + sizeof(s_state) + \
    sizeof(s_capture_users) + sizeof(s_stop_holders) + sizeof(s_level) + \
    sizeof(s_seq) + sizeof(s_publish) + sizeof(s_task_events_storage) + \
    sizeof(s_task_events) + sizeof(s_capture) + sizeof(s_ring) + \
    sizeof(s_tx_batch) + sizeof(s_tx_buf))
_Static_assert(LOG_STREAM_OWNED_RAM_BYTES <= LOG_STREAM_OWNED_RAM_BUDGET_BYTES,
               "log_stream firmware-owned static/stack/control RAM exceeds budget");

/* Heap working set: four internal-RAM allocations, all or nothing. */
#define LOG_STREAM_WORK_HEAP_BYTES ( \
    sizeof(log_capture_t) + sizeof(log_capture_entry_t) * RING_CAPACITY + \
    sizeof(log_capture_entry_t) * LOG_BATCH_MAX + LOG_TX_BUF_SIZE)
_Static_assert(LOG_STREAM_WORK_HEAP_BYTES <= LOG_STREAM_START_HEAP_BYTES,
               "log_stream heap working set exceeds LOG_STREAM_START_HEAP_BYTES");

static uint8_t bounded_level(uint8_t level)
{
    return level > LOG_LEVEL_VERBOSE ? LOG_LEVEL_VERBOSE : level;
}

static void release_work_buffers(void)
{
    if (s_capture != NULL) {
        heap_caps_free(s_capture);
        s_capture = NULL;
    }
    if (s_ring != NULL) {
        heap_caps_free(s_ring);
        s_ring = NULL;
    }
    if (s_tx_batch != NULL) {
        heap_caps_free(s_tx_batch);
        s_tx_batch = NULL;
    }
    if (s_tx_buf != NULL) {
        heap_caps_free(s_tx_buf);
        s_tx_buf = NULL;
    }
}

static esp_err_t alloc_work_buffers(void)
{
    /* Any stale buffers left by a stop whose detach timed out are replaced
     * only after the caller has completed detach with no active readers. */
    release_work_buffers();
    s_capture = (log_capture_t *)heap_caps_malloc(sizeof *s_capture, LOG_STREAM_WORK_CAPS);
    if (s_capture == NULL) goto fail;
    s_ring = (log_capture_entry_t *)heap_caps_malloc(
        sizeof *s_ring * RING_CAPACITY, LOG_STREAM_WORK_CAPS);
    if (s_ring == NULL) goto fail;
    s_tx_batch = (log_capture_entry_t *)heap_caps_malloc(
        sizeof *s_tx_batch * LOG_BATCH_MAX, LOG_STREAM_WORK_CAPS);
    if (s_tx_batch == NULL) goto fail;
    s_tx_buf = (uint8_t *)heap_caps_malloc(LOG_TX_BUF_SIZE, LOG_STREAM_WORK_CAPS);
    if (s_tx_buf == NULL) goto fail;
    return ESP_OK;
fail:
    release_work_buffers();
    return ESP_ERR_NO_MEM;
}

static bool work_buffers_present(void)
{
    return s_capture != NULL || s_ring != NULL ||
           s_tx_batch != NULL || s_tx_buf != NULL;
}

static void maybe_finish_stop(void)
{
    if (atomic_load_explicit(&s_state, memory_order_seq_cst) != LOG_STREAM_STOPPING ||
        s_task_events == NULL ||
        atomic_load_explicit(&s_stop_holders, memory_order_seq_cst) != 0) {
        return;
    }
    EventBits_t bits = xEventGroupWaitBits(s_task_events, LOG_TASK_IDLE_BIT,
                                           pdFALSE, pdTRUE, 0);
    if ((bits & LOG_TASK_IDLE_BIT) != 0 &&
        atomic_load_explicit(&s_capture_users, memory_order_seq_cst) == 0) {
        unsigned expected = LOG_STREAM_STOPPING;
        (void)atomic_compare_exchange_strong_explicit(
            &s_state, &expected, LOG_STREAM_STOPPED,
            memory_order_seq_cst, memory_order_seq_cst);
    }
}

static bool capture_user_enter(void)
{
    atomic_fetch_add_explicit(&s_capture_users, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&s_state, memory_order_seq_cst) != LOG_STREAM_RUNNING) {
        atomic_fetch_sub_explicit(&s_capture_users, 1, memory_order_seq_cst);
        maybe_finish_stop();
        return false;
    }
    return true;
}

static void capture_user_leave(void)
{
    atomic_fetch_sub_explicit(&s_capture_users, 1, memory_order_seq_cst);
    maybe_finish_stop();
}

static void log_tx_task(void *pv)
{
    (void)pv;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        unsigned state = atomic_load_explicit(&s_state, memory_order_acquire);
        if (state == LOG_STREAM_STOPPING || state == LOG_STREAM_STOPPED) {
            /* Non-RUNNING wake (including stop before the task ever ran):
             * confirm idle and converge. */
            xEventGroupSetBits(s_task_events, LOG_TASK_IDLE_BIT);
            maybe_finish_stop();
            continue;
        }
        if (state != LOG_STREAM_RUNNING) {
            /* STARTING: must not touch ring or IDLE while start is in flight. */
            continue;
        }
        while (atomic_load_explicit(&s_state, memory_order_acquire) == LOG_STREAM_RUNNING) {
            const TickType_t cycle_start = xTaskGetTickCount();
            size_t count = log_capture_drain(s_capture, s_tx_batch, LOG_BATCH_MAX);
            if (count > 0) {
                log_stream_entry_t entries[LOG_BATCH_MAX];
                for (size_t i = 0; i < count; ++i) {
                    entries[i] = (log_stream_entry_t){
                        .level = s_tx_batch[i].level,
                        .timestamp_us = s_tx_batch[i].timestamp_us,
                        .tag = s_tx_batch[i].tag,
                        .message = s_tx_batch[i].message,
                    };
                }

                size_t encoded_len = 0;
                log_stream_publish_fn_t publish =
                    atomic_load_explicit(&s_publish, memory_order_acquire);
                if (log_stream_encode(s_tx_buf, LOG_TX_BUF_SIZE, &encoded_len,
                                      s_seq++, entries, count) == FRAME_OK &&
                    publish != NULL) {
                    /* MQTT publish paths log internally. Keep those diagnostics out
                     * of this same ring to prevent a publish -> log -> publish loop. */
                    log_capture_suppress(s_capture);
                    publish(s_tx_buf, encoded_len);
                    log_capture_resume(s_capture);
                }
            }

            /* Enforce a minimum cycle from the start of the previous drain/publish.
             * This bounds log traffic even when publish itself returns quickly and
             * preserves MQTT task time for inbound control frames. */
            TickType_t wait_ticks = pdMS_TO_TICKS(LOG_STREAM_TX_CYCLE_MS);
            TickType_t elapsed = xTaskGetTickCount() - cycle_start;
            if (elapsed < wait_ticks) {
                wait_ticks -= elapsed;
            } else {
                wait_ticks = 1;
            }
            (void)ulTaskNotifyTake(pdTRUE, wait_ticks);
        }

        /* Left the work loop: no longer touching ring/capture. */
        xEventGroupSetBits(s_task_events, LOG_TASK_IDLE_BIT);
        maybe_finish_stop();
    }
}

void log_stream_set_publish_callback(log_stream_publish_fn_t publish)
{
    atomic_store_explicit(&s_publish, publish, memory_order_release);
}

esp_err_t log_stream_start(uint8_t level)
{
    level = bounded_level(level);
    unsigned expected = LOG_STREAM_STOPPED;
    if (!atomic_compare_exchange_strong_explicit(
            &s_state, &expected, LOG_STREAM_STARTING,
            memory_order_acq_rel, memory_order_acquire)) {
        if (expected == LOG_STREAM_RUNNING) {
            return log_stream_set_level(level);
        }
        /* STARTING/STOPPING are short, owned lifecycle transitions. A second
         * caller must not race initialization or resurrect a stopping task. */
        return ESP_ERR_INVALID_STATE;
    }

    if (s_task_events == NULL) {
        s_task_events = xEventGroupCreateStatic(&s_task_events_storage);
        if (s_task_events == NULL) {
            atomic_store_explicit(&s_state, LOG_STREAM_STOPPED, memory_order_release);
            return ESP_FAIL;
        }
    }

    /* Complete a previous bounded detach before replacing working buffers. */
    if (!log_capture_esp_detach()) {
        atomic_store_explicit(&s_state, LOG_STREAM_STOPPED, memory_order_release);
        return ESP_FAIL;
    }

    esp_err_t alloc_err = alloc_work_buffers();
    if (alloc_err != ESP_OK) {
        /* Nothing was attached yet; alloc_work_buffers() already freed any
         * partial allocation and left all pointers NULL. */
        atomic_store_explicit(&s_state, LOG_STREAM_STOPPED, memory_order_release);
        ESP_LOGE(TAG, "Failed to allocate log stream working buffers");
        return alloc_err;
    }

    log_capture_init(s_capture, s_ring, RING_CAPACITY, level);
    atomic_store_explicit(&s_level, level, memory_order_release);
    s_seq = 0;
    log_capture_esp_attach(s_capture);

    /* 静态创建：满负载下堆只有约 13.7KB 时 xTaskCreate 会失败，
     * 详见 s_log_tx_tcb 处的说明。xTaskCreateStatic 不分配堆。
     * 任务只在首次 start 创建一次，之后常驻（s_task 永久非空）。 */
    TaskHandle_t task = atomic_load_explicit(&s_task, memory_order_acquire);
    if (task == NULL) {
        task = xTaskCreateStatic(log_tx_task, "log_tx",
                                 LOG_TX_STACK / sizeof(StackType_t),
                                 NULL, LOG_TX_PRIO,
                                 s_log_tx_stack, &s_log_tx_tcb);
        if (task == NULL) {
            /* Roll back only after native readers are confirmed gone. If
             * detach timed out, a wrapper may still hold the old capture
             * pointer: keep the working buffers alive and let a later stop or
             * start retry detach before replacing/freeing them. */
            if (log_capture_esp_detach()) {
                release_work_buffers();
            } else {
                ESP_LOGW(TAG, "native log readers did not quiesce during start rollback");
            }
            atomic_store_explicit(&s_state, LOG_STREAM_STOPPED, memory_order_release);
            ESP_LOGE(TAG, "Failed to create log_tx_task");
            return ESP_FAIL;
        }
        atomic_store_explicit(&s_task, task, memory_order_release);
    }
    /* 所有易失败的初始化已成功：先清 IDLE，再发布 RUNNING，最后通知任务。 */
    xEventGroupClearBits(s_task_events, LOG_TASK_IDLE_BIT);
    atomic_store_explicit(&s_state, LOG_STREAM_RUNNING, memory_order_release);
    xTaskNotifyGive(task);

    ESP_LOGI(TAG, "Started (level=%u, ring=%u entries)", level, RING_CAPACITY);
    return ESP_OK;
}

esp_err_t log_stream_stop(void)
{
    /* Hold off worker/user attempts to publish STOPPED while this call owns
     * buffer release; a late worker exit after a timeout can still settle the
     * state once this caller returns. */
    atomic_fetch_add_explicit(&s_stop_holders, 1, memory_order_seq_cst);
    unsigned expected = LOG_STREAM_RUNNING;
    if (!atomic_compare_exchange_strong_explicit(
            &s_state, &expected, LOG_STREAM_STOPPING,
            memory_order_acq_rel, memory_order_acquire)) {
        if (expected == LOG_STREAM_STOPPED) {
            /* Already stopped, but an earlier detach timeout may have left
             * working buffers allocated. Claim STOPPED->STOPPING so no start
             * can race the retry, then detach and release if it succeeds. */
            unsigned reclaim_expected = LOG_STREAM_STOPPED;
            if (atomic_compare_exchange_strong_explicit(
                    &s_state, &reclaim_expected, LOG_STREAM_STOPPING,
                    memory_order_acq_rel, memory_order_acquire)) {
                if (work_buffers_present()) {
                    if (log_capture_esp_detach()) {
                        release_work_buffers();
                    } else {
                        ESP_LOGW(TAG, "native log readers did not quiesce before timeout");
                    }
                }
                unsigned stop_expected = LOG_STREAM_STOPPING;
                (void)atomic_compare_exchange_strong_explicit(
                    &s_state, &stop_expected, LOG_STREAM_STOPPED,
                    memory_order_seq_cst, memory_order_seq_cst);
                atomic_fetch_sub_explicit(&s_stop_holders, 1, memory_order_seq_cst);
                maybe_finish_stop();
                return atomic_load_explicit(&s_state, memory_order_acquire) ==
                               LOG_STREAM_STOPPED
                           ? ESP_OK
                           : ESP_ERR_INVALID_STATE;
            }
            atomic_fetch_sub_explicit(&s_stop_holders, 1, memory_order_seq_cst);
            maybe_finish_stop();
            return reclaim_expected == LOG_STREAM_STOPPED ? ESP_OK : ESP_ERR_INVALID_STATE;
        }
        atomic_fetch_sub_explicit(&s_stop_holders, 1, memory_order_seq_cst);
        maybe_finish_stop();
        return ESP_ERR_INVALID_STATE;
    }

    const bool detached = log_capture_esp_detach();
    if (!detached) {
        /* Native readers may still hold the old capture pointer. Keep the
         * buffers alive; a later start retries detach before replacing them. */
        ESP_LOGW(TAG, "native log readers did not quiesce before timeout");
    }

    const TickType_t capture_start = xTaskGetTickCount();
    TickType_t capture_timeout = pdMS_TO_TICKS(LOG_CAPTURE_USER_TIMEOUT_MS);
    if (capture_timeout == 0) {
        capture_timeout = 1;
    }
    while (atomic_load_explicit(&s_capture_users, memory_order_seq_cst) != 0) {
        if ((TickType_t)(xTaskGetTickCount() - capture_start) >= capture_timeout) {
            ESP_LOGW(TAG, "explicit log producers did not quiesce before timeout");
            break;
        }
        taskYIELD();
        vTaskDelay(1);
    }

    TaskHandle_t task = atomic_load_explicit(&s_task, memory_order_acquire);
    xEventGroupClearBits(s_task_events, LOG_TASK_IDLE_BIT);
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
    EventBits_t bits = xEventGroupWaitBits(
        s_task_events, LOG_TASK_IDLE_BIT, pdFALSE, pdTRUE,
        pdMS_TO_TICKS(LOG_TASK_STOP_TIMEOUT_MS));
    if ((bits & LOG_TASK_IDLE_BIT) == 0) {
        /* Never force-delete: the worker may be inside publish. It owns its
         * exit and will move STOPPING -> STOPPED after publish returns. */
        ESP_LOGW(TAG, "log_tx_task stop timed out; awaiting cooperative exit");
        atomic_fetch_sub_explicit(&s_stop_holders, 1, memory_order_seq_cst);
        maybe_finish_stop();
        return ESP_FAIL;
    }

    /* IDLE is set; explicit producers must also have left before STOPPED. */
    const TickType_t leave_start = xTaskGetTickCount();
    while (atomic_load_explicit(&s_capture_users, memory_order_seq_cst) != 0) {
        if ((TickType_t)(xTaskGetTickCount() - leave_start) >=
            pdMS_TO_TICKS(LOG_TASK_STOP_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "explicit log producers did not quiesce before timeout");
            atomic_fetch_sub_explicit(&s_stop_holders, 1, memory_order_seq_cst);
            maybe_finish_stop();
            return ESP_FAIL;
        }
        taskYIELD();
        vTaskDelay(1);
    }
    /* Task is IDLE and explicit users are gone. Native readers are gone only
     * when detach returned true; free while state is still STOPPING so no
     * racing start can allocate/attach until cleanup is complete. */
    if (detached) {
        release_work_buffers();
    }
    unsigned expected_stop = LOG_STREAM_STOPPING;
    (void)atomic_compare_exchange_strong_explicit(
        &s_state, &expected_stop, LOG_STREAM_STOPPED,
        memory_order_seq_cst, memory_order_seq_cst);
    atomic_fetch_sub_explicit(&s_stop_holders, 1, memory_order_seq_cst);
    maybe_finish_stop();
    if (atomic_load_explicit(&s_state, memory_order_acquire) == LOG_STREAM_STOPPED) {
        ESP_LOGI(TAG, "Stopped");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "log_tx_task stop timed out; awaiting cooperative exit");
    return ESP_FAIL;
}

esp_err_t log_stream_set_level(uint8_t level)
{
    if (!capture_user_enter()) {
        return ESP_ERR_INVALID_STATE;
    }
    level = bounded_level(level);
    log_capture_set_level(s_capture, level);
    atomic_store_explicit(&s_level, level, memory_order_release);
    capture_user_leave();
    log_stream_emit(LOG_LEVEL_INFO, TAG, "remote level set=%u", level);
    return ESP_OK;
}

bool log_stream_is_active(void)
{
    return atomic_load_explicit(&s_state, memory_order_acquire) == LOG_STREAM_RUNNING;
}

uint8_t log_stream_get_level(void)
{
    return (uint8_t)atomic_load_explicit(&s_level, memory_order_acquire);
}

void log_stream_emit(uint8_t level, const char *tag, const char *fmt, ...)
{
    if (tag == NULL || fmt == NULL || !capture_user_enter()) {
        return;
    }

    va_list args;
    va_start(args, fmt);
    (void)log_capture_pushv(s_capture, level, (uint64_t)esp_timer_get_time(),
                            tag, fmt, args);
    va_end(args);
    capture_user_leave();
}
