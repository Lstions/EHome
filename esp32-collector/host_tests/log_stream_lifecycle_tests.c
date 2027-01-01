#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <pthread.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "log_capture.h"
#include "log_capture_esp.h"
#include "log_stream.h"
#include "log_stream_codec.h"

#define TEST_IDLE_BIT BIT0

enum {
    EV_ATTACH = 1,
    EV_IDLE_CLEAR = 2,
    EV_IDLE_SET = 3,
    EV_NOTIFY = 4,
};

static int s_failures;
static bool s_create_succeeds;
static bool s_detach_succeeds;
static unsigned s_detach_fail_call; /* 1-based detach call that fails; 0 = none */
static bool s_run_task_on_notify;
static bool s_run_task_on_next_notify;
static bool s_wait_times_out;
static unsigned s_create_calls;
static unsigned s_create_success_calls;
static unsigned s_notify_calls;
static unsigned s_delete_calls;
static unsigned s_attach_calls;
static unsigned s_detach_calls;
static unsigned s_esp_log_count;
static TickType_t s_ticks;
static EventBits_t s_event_bits;
static TaskFunction_t s_created_task_fn;
static void *s_created_task_arg;
static log_capture_t *s_attached_capture;
static int s_task_token;
static atomic_bool s_block_level_update;
static pthread_barrier_t s_level_entered;
static pthread_barrier_t s_allow_level_update;
static pthread_barrier_t s_stop_waiting_for_user;
static pthread_barrier_t s_allow_stop_delay;

/* Lazy log_stream working-buffer allocator stub (internal RAM, 8-bit only).
 * Tracks live blocks so tests can assert allocate/free/rollback and detect
 * double/unknown frees; freed memory is poisoned to expose stale reads. */
static unsigned s_alloc_calls;
static unsigned s_free_calls;
static unsigned s_null_free_calls;
static unsigned s_bad_free_calls;
static unsigned s_bad_alloc_caps;
static unsigned s_alloc_fail_at; /* 1-based allocation call to fail; 0 = never */
static size_t s_live_bytes;
static struct {
    void *ptr;
    size_t size;
} s_live_blocks[8];
static unsigned s_live_blocks_count;

void *heap_caps_malloc(size_t size, unsigned caps)
{
    s_alloc_calls++;
    if (caps != (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        s_bad_alloc_caps++;
    }
    if (s_alloc_fail_at != 0 && s_alloc_calls == s_alloc_fail_at) {
        return NULL;
    }
    if (size == 0) {
        return NULL;
    }
    void *ptr = malloc(size);
    if (ptr == NULL) {
        return NULL;
    }
    if (s_live_blocks_count >= sizeof(s_live_blocks) / sizeof(s_live_blocks[0])) {
        s_bad_free_calls++;
        free(ptr);
        return NULL;
    }
    s_live_blocks[s_live_blocks_count].ptr = ptr;
    s_live_blocks[s_live_blocks_count].size = size;
    s_live_blocks_count++;
    s_live_bytes += size;
    return ptr;
}

void heap_caps_free(void *ptr)
{
    if (ptr == NULL) {
        s_null_free_calls++;
        return;
    }
    s_free_calls++;
    for (unsigned i = 0; i < s_live_blocks_count; ++i) {
        if (s_live_blocks[i].ptr == ptr) {
            size_t size = s_live_blocks[i].size;
            s_live_bytes -= size;
            memset(ptr, 0xA5, size);
            s_live_blocks[i] = s_live_blocks[s_live_blocks_count - 1];
            s_live_blocks_count--;
            free(ptr);
            return;
        }
    }
    s_bad_free_calls++;
}

/* 常驻任务模拟：任务阻塞在等待通知处时用 longjmp 返回调用方；
 * 每次 notify 重新从任务入口执行并消费挂起的通知。 */
static bool s_task_invoking;
static jmp_buf s_task_jmp;
static unsigned s_pending_notifies;

/* 顺序/位观测。 */
static unsigned s_event_log[64];
static unsigned s_event_log_len;
static bool s_idle_clear_while_active;
static bool s_last_notify_active;
static bool s_last_notify_idle_bit;
static bool s_notify_in_attach;
static bool s_starting_wake_idle_preserved;

static void log_test_event(unsigned ev)
{
    if (s_event_log_len < sizeof(s_event_log) / sizeof(s_event_log[0]))
        s_event_log[s_event_log_len++] = ev;
}

void __real_log_capture_set_level(log_capture_t *capture, uint8_t level);

void __wrap_log_capture_set_level(log_capture_t *capture, uint8_t level)
{
    if (atomic_exchange_explicit(&s_block_level_update, false, memory_order_seq_cst)) {
        (void)pthread_barrier_wait(&s_level_entered);
        (void)pthread_barrier_wait(&s_allow_level_update);
    }
    __real_log_capture_set_level(capture, level);
}

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (message)); \
        s_failures++; \
        return; \
    } \
} while (0)

static void task_invoke(void);

static void reset_stubs(void)
{
    /* 先用同步任务把上一次用例的流收敛到 STOPPED。 */
    s_run_task_on_notify = true;
    s_wait_times_out = false;
    if (log_stream_is_active()) {
        (void)log_stream_stop();
    }
    if (s_created_task_fn != NULL && s_pending_notifies > 0) {
        task_invoke();
    }
    s_pending_notifies = 0;

    /* A leaked live block means the previous case skipped stop/free rollback. */
    if (s_live_blocks_count != 0) {
        fprintf(stderr, "FAIL reset_stubs: %u live heap block(s), %zu bytes leaked\n",
                s_live_blocks_count, s_live_bytes);
        s_failures++;
        while (s_live_blocks_count > 0) {
            heap_caps_free(s_live_blocks[0].ptr);
        }
    }

    s_create_succeeds = true;
    s_detach_succeeds = true;
    s_detach_fail_call = 0;
    s_run_task_on_notify = false;
    s_run_task_on_next_notify = false;
    s_wait_times_out = false;
    s_notify_in_attach = false;
    s_create_calls = 0;
    s_notify_calls = 0;
    s_delete_calls = 0;
    s_attach_calls = 0;
    s_detach_calls = 0;
    s_esp_log_count = 0;
    s_ticks = 0;
    s_attached_capture = NULL;
    s_event_log_len = 0;
    s_idle_clear_while_active = false;
    s_last_notify_active = false;
    s_last_notify_idle_bit = false;
    s_starting_wake_idle_preserved = false;
    s_alloc_calls = 0;
    s_free_calls = 0;
    s_null_free_calls = 0;
    s_bad_free_calls = 0;
    s_bad_alloc_caps = 0;
    s_alloc_fail_at = 0;
    s_live_bytes = 0;
}

void host_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    s_esp_log_count++;
    va_list args;
    va_start(args, format);
    va_end(args);
}

int64_t esp_timer_get_time(void)
{
    return 42;
}

/* 返回类型对齐真实 IDF（esp_err_t），与 stubs/esp_task_wdt.h 保持一致。
 * 本目标当前未调用这些符号，但对齐可避免后续接线时踩到
 * 与 uart_flush_input 同一类漂移（void vs esp_err_t）。 */
esp_err_t esp_task_wdt_add(void *task) { (void)task; return ESP_OK; }
esp_err_t esp_task_wdt_reset(void) { return ESP_OK; }
esp_err_t esp_task_wdt_delete(void *task) { (void)task; return ESP_OK; }

EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *storage)
{
    return storage;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits)
{
    (void)group;
    if (bits & TEST_IDLE_BIT) {
        log_test_event(EV_IDLE_CLEAR);
        if (log_stream_is_active()) s_idle_clear_while_active = true;
    }
    EventBits_t before = s_event_bits;
    s_event_bits &= ~bits;
    return before;
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits)
{
    (void)group;
    if (bits & TEST_IDLE_BIT) log_test_event(EV_IDLE_SET);
    s_event_bits |= bits;
    return s_event_bits;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits,
                                BaseType_t clear_on_exit, BaseType_t wait_for_all,
                                TickType_t wait_ticks)
{
    (void)group;
    (void)wait_for_all;
    EventBits_t result;
    if (wait_ticks == 0) {
        result = s_event_bits & bits;
    } else {
        result = s_wait_times_out ? 0 : (s_event_bits & bits);
    }
    if (clear_on_exit) {
        s_event_bits &= ~bits;
    }
    return result;
}

/* 记录 log_tx 请求的栈深度，供下面的回归断言使用。
 *
 * 2026-10-04 现场事故：S3 节点 30EDA0A9A808 以约 50 次/小时 复位，串口证据为
 *     ***ERROR*** A stack overflow in task log_tx has been detected.
 * 根因是 LOG_TX_STACK 只有 1536 字节，而 log_tx -> publish -> MQTT -> lwIP
 * 这条链本身就要 1KB 以上。
 *
 * 这个 stub 原先写着 (void)stack_depth; —— 把栈深度**丢弃**了。于是"栈太小"
 * 这个缺陷在整个测试体系里是不可见的：用例能验证生命周期状态机，却看不见
 * 唯一的那个数字。记录它，才能让下面的断言真的守住它。 */
static uint32_t s_last_stack_depth;

BaseType_t xTaskCreate(TaskFunction_t task, const char *name, uint32_t stack_depth,
                       void *arg, unsigned priority, TaskHandle_t *out_task)
{
    (void)name;
    s_last_stack_depth = stack_depth;
    if (priority != 2) {
        fprintf(stderr, "FAIL xTaskCreate: log_tx must remain below MQTT/control task priority\n");
        s_failures++;
        *out_task = NULL;
        return 0;
    }
    s_create_calls++;
    s_created_task_fn = task;
    s_created_task_arg = arg;
    if (!s_create_succeeds) {
        *out_task = NULL;
        return 0;
    }
    *out_task = &s_task_token;
    return pdPASS;
}

/* 静态创建版本。
 *
 * 2026-10-04（第二个实机缺陷）：满负载下 xTaskCreate 会失败 —— S3 上 5 条总线
 * （全开 DMA）+ 6 路 PWM + 全部模板就绪时，空闲堆只剩约 13.7KB，而 xTaskCreate
 * 需要 4096 字节栈 + TCB，于是串口出现
 *
 *\tI CONFIG: LogStream config: enabled=1 level=3
 *\tE LOG_STREAM: Failed to create log_tx_task
 *
 * 表现为"日志开关返回 200、配置 applied，但设备一帧日志都不推"。
 * 改用 xTaskCreateStatic 后不再依赖运行时堆。
 *
 * 这里刻意**复用与 xTaskCreate 相同的断言与记账**（优先级、栈深度、失败注入），
 * 两个入口不能有分叉：否则将来只改一个分支，测试就守不住另一个。
 * 返回语义按 ESP-IDF：成功返回句柄，失败返回 NULL。 */
TaskHandle_t xTaskCreateStatic(TaskFunction_t task, const char *name,
                               uint32_t stack_depth, void *arg, unsigned priority,
                               StackType_t *stack, StaticTask_t *tcb)
{
    (void)name;
    /* 静态创建必须真的用到调用方提供的存储：传 NULL 在真实 FreeRTOS 上是
     * 未定义行为，这里显式拒绝，避免测试用假实现掩盖调用方的错误。 */
    if (stack == NULL || tcb == NULL) {
        fprintf(stderr, "FAIL xTaskCreateStatic: static storage must not be NULL\n");
        s_failures++;
        return NULL;
    }
    /* 单位换算：xTaskCreate 的 stack_depth 是**字节**，而 xTaskCreateStatic 的
     * ulStackDepth 是**字（StackType_t 个数）** —— 这是 FreeRTOS 的真实差异。
     * 本文件下面那条回归断言断言的是"字节 >= 4096"，所以这里必须换算回字节，
     * 否则 4096 字的栈会被记成 4096、巧合地仍然通过，将来有人把常量改小一半时
     * 断言却依旧绿 —— 守门就失效了。 */
    s_last_stack_depth = stack_depth * (uint32_t)sizeof(StackType_t);
    if (priority != 2) {
        fprintf(stderr, "FAIL xTaskCreateStatic: log_tx must remain below MQTT/control task priority\n");
        s_failures++;
        return NULL;
    }
    s_create_calls++;
    if (!s_create_succeeds) {
        return NULL;
    }
    s_created_task_fn = task;
    s_created_task_arg = arg;
    s_create_success_calls++;
    return &s_task_token;
}

static void task_invoke(void)
{
    if (s_created_task_fn == NULL || s_task_invoking) return;
    s_task_invoking = true;
    if (setjmp(s_task_jmp) == 0) {
        s_created_task_fn(s_created_task_arg);
    }
    s_task_invoking = false;
}

uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t wait_ticks)
{
    (void)clear_on_exit;
    (void)wait_ticks;
    if (s_task_invoking) {
        if (s_pending_notifies > 0) {
            s_pending_notifies--;
            return 1;
        }
        longjmp(s_task_jmp, 1);
    }
    return 1;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    (void)task;
    s_notify_calls++;
    s_pending_notifies++;
    log_test_event(EV_NOTIFY);
    s_last_notify_active = log_stream_is_active();
    s_last_notify_idle_bit = (s_event_bits & TEST_IDLE_BIT) != 0;
    if (s_run_task_on_next_notify) {
        s_run_task_on_notify = true;
        s_run_task_on_next_notify = false;
    }
    if (s_run_task_on_notify) {
        task_invoke();
    }
}

TickType_t xTaskGetTickCount(void) { return s_ticks; }
void host_task_yield(void) {}
void vTaskDelay(TickType_t ticks)
{
    if (!log_stream_is_active()) {
        (void)pthread_barrier_wait(&s_stop_waiting_for_user);
        (void)pthread_barrier_wait(&s_allow_stop_delay);
    }
    s_ticks += ticks;
}
void vTaskDelete(TaskHandle_t task) { (void)task; s_delete_calls++; }

void log_capture_esp_attach(log_capture_t *capture)
{
    s_attach_calls++;
    s_attached_capture = capture;
    log_test_event(EV_ATTACH);
    if (s_notify_in_attach) {
        s_notify_in_attach = false;
        xTaskNotifyGive(&s_task_token);
        s_starting_wake_idle_preserved = (s_event_bits & TEST_IDLE_BIT) != 0;
    }
}

bool log_capture_esp_detach(void)
{
    s_detach_calls++;
    s_attached_capture = NULL;
    if (s_detach_fail_call != 0 && s_detach_calls == s_detach_fail_call) {
        return false;
    }
    return s_detach_succeeds;
}

int log_stream_encode(uint8_t *buf, size_t capacity, size_t *out_len,
                      uint16_t sequence, const log_stream_entry_t *entries,
                      size_t entry_count)
{
    (void)sequence;
    (void)entries;
    (void)entry_count;
    if (capacity > 0) {
        buf[0] = 0;
        *out_len = 1;
    }
    return 0;
}

static void publish_probe(const uint8_t *data, size_t len)
{
    (void)data;
    (void)len;
}

static void test_start_failure_detaches_and_returns_stopped(void)
{
    reset_stubs();
    CHECK(s_alloc_calls == 0 && s_live_blocks_count == 0,
          "fixture: no heap buffers before first start");
    s_create_succeeds = false;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_FAIL,
          "task creation failure must be reported to the caller");

    CHECK(!log_stream_is_active(), "task creation failure must restore STOPPED");
    CHECK(s_create_calls == 1, "task creation failure path was not exercised");
    CHECK(s_attach_calls == 1 && s_detach_calls == 2,
          "failed start must detach the initialized capture");
    CHECK(s_notify_calls == 0, "failed task must not be notified");
    CHECK(s_alloc_calls == 4, "working buffers allocated before attach");
    CHECK(s_free_calls == 4 && s_live_blocks_count == 0 && s_live_bytes == 0,
          "task creation failure frees lazy working buffers");
    CHECK(s_bad_alloc_caps == 0 && s_bad_free_calls == 0 && s_null_free_calls == 0,
          "buffer allocation uses internal 8-bit caps and valid frees");
}

static void test_task_create_failure_with_detach_timeout_retains_buffers(void)
{
    reset_stubs();
    /* First detach (start pre-check) succeeds; rollback detach after task
     * creation failure times out, simulating a wrapper reader still holding
     * the old capture pointer. */
    s_create_succeeds = false;
    s_detach_fail_call = 2;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_FAIL,
          "task creation failure with detach timeout still reports ESP_FAIL");
    CHECK(!log_stream_is_active(), "failed start restores STOPPED");
    CHECK(s_create_calls == 1 && s_attach_calls == 1 && s_detach_calls == 2,
          "task creation failed after attach and rollback detach timeout");
    CHECK(s_alloc_calls == 4 && s_free_calls == 0 &&
          s_live_blocks_count == 4 && s_live_bytes > 0,
          "detach timeout must retain working buffers (no UAF)");
    CHECK(s_bad_alloc_caps == 0 && s_bad_free_calls == 0 &&
          s_null_free_calls == 0,
          "retained buffers stay tracked without invalid frees");

    /* Stopped paths must not touch retained buffers. */
    log_stream_emit(LOG_LEVEL_ERROR, "TEST", "retained after failed start");
    CHECK(log_stream_set_level(LOG_LEVEL_DEBUG) == ESP_ERR_INVALID_STATE,
          "set_level rejected while stopped with retained buffers");
    CHECK(s_live_blocks_count == 4 && s_free_calls == 0,
          "stopped paths leave retained buffers untouched");

    /* A later stop retries detach and releases only once it succeeds. */
    s_detach_fail_call = 0;
    s_detach_succeeds = true;
    unsigned free_before = s_free_calls;
    CHECK(log_stream_stop() == ESP_OK,
          "stop retries detach for buffers retained by failed start");
    CHECK(s_detach_calls == 3, "stop attempted detach once for reclaim");
    CHECK(s_free_calls == free_before + 4 && s_live_blocks_count == 0 &&
          s_live_bytes == 0,
          "stop frees retained buffers after successful detach");
    CHECK(s_alloc_calls == 4, "reclaim stop must not allocate");

    /* Repeated stop with nothing retained is idempotent and does not detach. */
    unsigned free_after = s_free_calls;
    CHECK(log_stream_stop() == ESP_OK, "repeated stop after reclaim is OK");
    CHECK(s_detach_calls == 3 && s_free_calls == free_after &&
          s_live_blocks_count == 0,
          "repeated stop does not re-detach or double-free empty buffers");
}

static void test_start_alloc_failure_rolls_back_without_attach(void)
{
    /* Fail each of the four lazy allocations in turn: return ESP_ERR_NO_MEM,
     * keep STOPPED, never attach, and free all earlier partial allocations. */
    for (unsigned fail_at = 1; fail_at <= 4; ++fail_at) {
        reset_stubs();
        s_alloc_fail_at = fail_at;
        CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_ERR_NO_MEM,
              "allocation failure must return ESP_ERR_NO_MEM");
        CHECK(!log_stream_is_active(), "allocation failure restores STOPPED");
        CHECK(s_attach_calls == 0, "allocation failure must not attach capture");
        CHECK(s_create_calls == 0, "allocation failure must not create task");
        CHECK(s_notify_calls == 0, "allocation failure must not notify task");
        CHECK(s_detach_calls == 1, "start still completed its pre-attach detach");
        CHECK(s_alloc_calls == fail_at, "allocation stops at the injected failure");
        CHECK(s_free_calls == fail_at - 1 && s_live_blocks_count == 0 &&
              s_live_bytes == 0,
              "partial allocations are freed on allocation failure");
        CHECK(s_bad_alloc_caps == 0 && s_bad_free_calls == 0 &&
              s_null_free_calls == 0,
              "allocation failure rollback uses internal 8-bit caps only");
        /* A failed start must leave nothing for the next start to trip over. */
        s_alloc_fail_at = 0;
        CHECK(!log_stream_is_active(), "stream remains STOPPED after rollback");
    }
}

static void test_start_success_and_running_start_updates_without_second_task(void)
{
    reset_stubs();
    log_stream_set_publish_callback(publish_probe);
    log_stream_start(LOG_LEVEL_INFO);

    CHECK(log_stream_is_active(), "successful start must publish RUNNING state");
    CHECK(s_create_calls == 1 && s_attach_calls == 1,
          "successful start must create one worker and attach one capture");
    CHECK(s_create_success_calls == 1, "worker must be created exactly once");
    CHECK(s_notify_calls == 1, "worker start gate must be released once");
    CHECK(s_alloc_calls == 4 && s_live_blocks_count == 4 && s_live_bytes > 0,
          "start allocates four working buffers");
    CHECK(s_bad_alloc_caps == 0, "working buffers use internal 8-bit RAM");
    CHECK(s_live_bytes <= LOG_STREAM_START_HEAP_BYTES,
          "live working heap stays within admission budget");

    log_stream_start(LOG_LEVEL_VERBOSE);
    CHECK(s_create_calls == 1, "start while RUNNING must not create another task");

    log_stream_emit(LOG_LEVEL_VERBOSE, "TEST", "probe");
    log_capture_entry_t entry;
    CHECK(s_attached_capture != NULL &&
          log_capture_drain(s_attached_capture, &entry, 1) >= 1,
          "RUNNING start must update the existing capture level");

    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cooperative worker completion reaches STOPPED");
    CHECK(!log_stream_is_active(), "cooperative worker completion must reach STOPPED");
    CHECK(s_delete_calls == 0, "worker must never self-delete");
    CHECK(s_free_calls == 4 && s_live_blocks_count == 0 && s_live_bytes == 0,
          "stop frees all working buffers");
    CHECK(s_attached_capture == NULL, "stop detaches capture before releasing buffers");
}

static void test_worker_created_once_and_never_deleted(void)
{
    reset_stubs();
    CHECK(s_create_success_calls == 1,
          "fixture: exactly one worker created before this case");

    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start reuses resident worker");
    CHECK(s_create_calls == 0, "start must not recreate the resident worker");
    CHECK(s_alloc_calls == 4 && s_live_blocks_count == 4,
          "restart allocates working buffers again");
    s_run_task_on_notify = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "stop succeeds");
    CHECK(s_free_calls == 4 && s_live_blocks_count == 0,
          "first stop frees working buffers");
    CHECK(s_delete_calls == 0, "worker must not self-delete on stop");
    CHECK(s_create_calls == 0, "stop must not create a worker");

    CHECK(log_stream_start(LOG_LEVEL_WARN) == ESP_OK, "restart succeeds");
    CHECK(s_create_calls == 0, "restart must reuse the resident worker");
    CHECK(s_create_success_calls == 1, "only one worker may ever be created");
    CHECK(s_alloc_calls == 8 && s_live_blocks_count == 4,
          "second restart reallocates working buffers");
    s_run_task_on_notify = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "second stop succeeds");
    CHECK(s_free_calls == 8 && s_live_blocks_count == 0,
          "second stop frees working buffers");
    CHECK(s_delete_calls == 0, "worker still never self-deletes");
}

static void test_lazy_buffers_allocated_released_and_reused(void)
{
    reset_stubs();
    CHECK(s_alloc_calls == 0 && s_live_blocks_count == 0,
          "idle stream holds no working heap buffers");
    unsigned creates_before = s_create_calls;
    unsigned create_success_before = s_create_success_calls;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start allocates buffers");
    CHECK(s_alloc_calls == 4 && s_live_blocks_count == 4,
          "start allocates capture/ring/batch/tx buffers");
    CHECK(s_bad_alloc_caps == 0, "working buffers use internal 8-bit RAM");
    CHECK(s_live_bytes > 0 && s_live_bytes <= LOG_STREAM_START_HEAP_BYTES,
          "live heap peak is bounded by LOG_STREAM_START_HEAP_BYTES");
    CHECK(s_create_calls == creates_before, "resident worker must be reused");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "stop releases buffers");
    CHECK(s_free_calls == 4 && s_live_blocks_count == 0 && s_live_bytes == 0,
          "stop frees all four working buffers and clears pointers");
    CHECK(s_attached_capture == NULL, "stop detached capture before free");
    CHECK(s_alloc_calls == 4, "stop must not allocate");

    /* Stopped paths must not dereference freed storage or double-free. */
    unsigned frees_after_stop = s_free_calls;
    log_stream_emit(LOG_LEVEL_ERROR, "TEST", "after stop");
    CHECK(log_stream_set_level(LOG_LEVEL_DEBUG) == ESP_ERR_INVALID_STATE,
          "set_level is rejected after stop");
    CHECK(log_stream_stop() == ESP_OK, "stop on STOPPED is idempotent");
    CHECK(s_free_calls == frees_after_stop && s_live_blocks_count == 0 &&
          s_bad_free_calls == 0 && s_null_free_calls == 0,
          "stopped paths never touch or double-free buffers");
    CHECK(s_alloc_calls == 4, "stopped paths never allocate");

    CHECK(log_stream_start(LOG_LEVEL_WARN) == ESP_OK, "restart allocates buffers");
    CHECK(s_alloc_calls == 8 && s_live_blocks_count == 4,
          "restart allocates a fresh working set");
    CHECK(s_create_calls == creates_before &&
          s_create_success_calls == create_success_before,
          "restart still reuses the single resident log_tx task");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "second stop releases buffers");
    CHECK(s_free_calls == frees_after_stop + 4 && s_live_blocks_count == 0,
          "second stop frees the restarted working set");
}

static void test_restart_alloc_failure_rolls_back(void)
{
    reset_stubs();
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "stop");

    unsigned alloc_before = s_alloc_calls;
    unsigned free_before = s_free_calls;
    unsigned attach_before = s_attach_calls;
    s_alloc_fail_at = alloc_before + 3; /* fail the third (tx_batch) allocation */
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_ERR_NO_MEM,
          "restart allocation failure returns ESP_ERR_NO_MEM");
    CHECK(!log_stream_is_active(), "failed restart restores STOPPED");
    CHECK(s_attach_calls == attach_before, "failed restart must not attach capture");
    CHECK(s_alloc_calls == alloc_before + 3,
          "restart allocation stops at injected failure");
    CHECK(s_free_calls == free_before + 2 && s_live_blocks_count == 0 &&
          s_live_bytes == 0,
          "partial restart allocations freed");
    CHECK(s_bad_alloc_caps == 0 && s_bad_free_calls == 0,
          "restart rollback uses valid internal 8-bit allocations/frees");

    s_alloc_fail_at = 0;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK,
          "start succeeds after allocation failure rollback");
    CHECK(s_live_blocks_count == 4, "successful start owns four buffers");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
    CHECK(s_live_blocks_count == 0, "cleanup leaves no live buffers");
}

static void test_stop_timeout_stays_stopping_and_blocks_restart(void)
{
    reset_stubs();
    log_stream_start(LOG_LEVEL_INFO);
    CHECK(log_stream_is_active(), "precondition start failed");

    s_wait_times_out = true;
    s_run_task_on_notify = false;
    CHECK(log_stream_stop() == ESP_FAIL,
          "unconverged stop must report failure");
    CHECK(!log_stream_is_active(), "STOPPING must not report active");
    CHECK(s_delete_calls == 0, "timeout must never force-delete the worker");
    CHECK(s_free_calls == 0 && s_live_blocks_count == 4,
          "timed-out stop keeps working buffers alive");

    unsigned creates_before = s_create_calls;
    CHECK(log_stream_start(LOG_LEVEL_DEBUG) == ESP_ERR_INVALID_STATE,
          "start must reject while STOPPING");
    CHECK(s_create_calls == creates_before, "start must not resurrect a STOPPING worker");

    s_run_task_on_notify = false;
    s_run_task_on_next_notify = true;
    xTaskNotifyGive(&s_task_token);
    CHECK(!log_stream_is_active(), "late worker completion must settle at STOPPED");
    CHECK(s_free_calls == 0 && s_live_blocks_count == 4,
          "late cooperative exit does not free buffers behind stop's back");

    s_run_task_on_notify = false;
    s_wait_times_out = false;
    log_stream_start(LOG_LEVEL_WARN);
    CHECK(log_stream_is_active(), "restart should work only after cooperative completion");
    CHECK(s_free_calls == 4 && s_alloc_calls == 8 && s_live_blocks_count == 4,
          "restart releases buffers retained by timed-out stop, then reallocates");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
    CHECK(s_free_calls == 8 && s_live_blocks_count == 0,
          "cleanup stop frees restarted buffers");
}

static void test_start_emits_only_real_esp_log(void)
{
    reset_stubs();
    log_stream_start(LOG_LEVEL_INFO);

    CHECK(s_esp_log_count == 1, "start should emit exactly one real ESP log");
    log_capture_entry_t entry;
    CHECK(s_attached_capture != NULL &&
          log_capture_drain(s_attached_capture, &entry, 1) == 0,
          "start must not enqueue the obsolete explicit remote-start duplicate");

    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
}

static void *set_level_thread(void *arg)
{
    (void)arg;
    log_stream_set_level(LOG_LEVEL_VERBOSE);
    return NULL;
}

static void *stop_thread(void *arg)
{
    (void)arg;
    log_stream_stop();
    return NULL;
}

static void test_stop_waits_for_inflight_set_level_and_blocks_restart(void)
{
    reset_stubs();
    log_stream_start(LOG_LEVEL_INFO);
    CHECK(log_stream_is_active(), "precondition start failed");
    CHECK(pthread_barrier_init(&s_level_entered, NULL, 2) == 0,
          "level-entered barrier init failed");
    CHECK(pthread_barrier_init(&s_allow_level_update, NULL, 2) == 0,
          "level-release barrier init failed");
    CHECK(pthread_barrier_init(&s_stop_waiting_for_user, NULL, 2) == 0,
          "stop-wait barrier init failed");
    CHECK(pthread_barrier_init(&s_allow_stop_delay, NULL, 2) == 0,
          "stop-release barrier init failed");
    atomic_store_explicit(&s_block_level_update, true, memory_order_seq_cst);

    pthread_t setter;
    pthread_t stopper;
    CHECK(pthread_create(&setter, NULL, set_level_thread, NULL) == 0,
          "set-level thread create failed");
    (void)pthread_barrier_wait(&s_level_entered);

    s_run_task_on_notify = true;
    CHECK(pthread_create(&stopper, NULL, stop_thread, NULL) == 0,
          "stop thread create failed");
    (void)pthread_barrier_wait(&s_stop_waiting_for_user);
    CHECK(!log_stream_is_active(), "stop must publish STOPPING before waiting for set-level");
    CHECK(s_free_calls == 0 && s_live_blocks_count == 4,
          "stop must not free buffers while a capture user is in flight");
    unsigned creates_before = s_create_calls;
    CHECK(log_stream_start(LOG_LEVEL_WARN) == ESP_ERR_INVALID_STATE,
          "start must reject while STOPPING");
    CHECK(s_create_calls == creates_before,
          "start must not reinitialize storage while set-level still owns capture");

    (void)pthread_barrier_wait(&s_allow_level_update);
    CHECK(pthread_join(setter, NULL) == 0, "set-level thread join failed");
    (void)pthread_barrier_wait(&s_allow_stop_delay);
    CHECK(pthread_join(stopper, NULL) == 0, "stop thread join failed");
    CHECK(!log_stream_is_active(), "stop must settle after in-flight set-level leaves");
    CHECK(s_free_calls == 4 && s_live_blocks_count == 0,
          "stop frees buffers only after capture readers drop to zero");
    CHECK(s_delete_calls == 0, "worker must not self-delete after set-level quiescence");

    (void)pthread_barrier_destroy(&s_level_entered);
    (void)pthread_barrier_destroy(&s_allow_level_update);
    (void)pthread_barrier_destroy(&s_stop_waiting_for_user);
    (void)pthread_barrier_destroy(&s_allow_stop_delay);
}

static void test_start_failure_when_detach_fails(void)
{
    reset_stubs();
    s_detach_succeeds = false;
    unsigned creates_before = s_create_calls;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_FAIL,
          "start must reject when capture detach fails");
    CHECK(!log_stream_is_active(), "failed detach must restore STOPPED");
    CHECK(s_attach_calls == 0, "failed detach must not touch capture/ring");
    CHECK(s_create_calls == creates_before, "failed detach must not create a task");
    CHECK(s_notify_calls == 0, "failed detach must not notify the task");
    CHECK(s_alloc_calls == 0 && s_live_blocks_count == 0,
          "failed detach must not allocate working buffers");
}

static void test_immediate_stop_before_worker_runs_converges(void)
{
    reset_stubs();
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start succeeds");
    CHECK(log_stream_is_active(), "precondition running");
    CHECK(s_live_blocks_count == 4, "start owns working buffers");
    /* Worker has not run yet: start's notify was not dispatched to it. */
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK,
          "stop before the worker ever ran must still converge to STOPPED");
    CHECK(!log_stream_is_active(), "stream must be STOPPED");
    CHECK(s_delete_calls == 0, "worker must not self-delete");
    CHECK(s_create_success_calls == 1, "worker stays resident");
    CHECK(s_free_calls == 4 && s_live_blocks_count == 0,
          "immediate stop frees working buffers");
}

static void test_start_clears_idle_after_init_before_running(void)
{
    reset_stubs();
    s_event_log_len = 0;
    s_idle_clear_while_active = false;
    s_last_notify_active = false;
    s_last_notify_idle_bit = true;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start succeeds");

    int attach = -1, clear = -1, notify = -1;
    for (unsigned i = 0; i < s_event_log_len; i++) {
        if (s_event_log[i] == EV_ATTACH && attach < 0) attach = (int)i;
        if (s_event_log[i] == EV_IDLE_CLEAR && clear < 0) clear = (int)i;
        if (s_event_log[i] == EV_NOTIFY && notify < 0) notify = (int)i;
    }
    CHECK(attach >= 0 && clear > attach && notify > clear,
          "start must attach, clear IDLE, then notify the worker");
    CHECK(!s_idle_clear_while_active,
          "IDLE bit must be cleared before RUNNING is published");
    CHECK(s_last_notify_active, "task must be notified only after RUNNING publish");
    CHECK(!s_last_notify_idle_bit, "IDLE bit must be cleared before notifying");
    CHECK((s_event_bits & TEST_IDLE_BIT) == 0, "IDLE bit stays clear while RUNNING");

    s_run_task_on_notify = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
    CHECK(s_live_blocks_count == 0, "cleanup stop leaves no live buffers");
}

static void test_starting_wake_does_not_touch_idle_bit(void)
{
    reset_stubs();
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "precondition start");
    s_run_task_on_notify = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "precondition stop");
    CHECK((s_event_bits & TEST_IDLE_BIT) != 0,
          "stopped worker leaves IDLE bit set");

    s_event_log_len = 0;
    s_starting_wake_idle_preserved = false;
    s_idle_clear_while_active = false;
    s_last_notify_active = false;
    s_last_notify_idle_bit = true;
    s_notify_in_attach = true;
    s_run_task_on_notify = true;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK,
          "start with a wake during STARTING succeeds");
    CHECK(s_starting_wake_idle_preserved,
          "a wake while STARTING must leave IDLE bit untouched");
    unsigned idle_sets = 0;
    for (unsigned i = 0; i < s_event_log_len; i++) {
        if (s_event_log[i] == EV_IDLE_SET) idle_sets++;
    }
    CHECK(idle_sets == 0, "STARTING wake must not set IDLE bit");
    CHECK(!s_idle_clear_while_active,
          "IDLE is still cleared only before RUNNING publish");
    CHECK(s_last_notify_active && !s_last_notify_idle_bit,
          "final notify publishes RUNNING after clearing IDLE");

    s_run_task_on_notify = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
    CHECK(s_free_calls == 8 && s_live_blocks_count == 0,
          "restart/stop cycle frees both working sets");
}

static void test_stop_detach_failure_still_converges(void)
{
    reset_stubs();
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start");
    CHECK(s_live_blocks_count == 4, "start owns working buffers");
    s_detach_succeeds = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK,
          "detach failure warns but must still converge to STOPPED");
    CHECK(!log_stream_is_active(), "stream must be STOPPED");
    CHECK(s_free_calls == 0 && s_live_blocks_count == 4,
          "detach failure keeps buffers alive for possibly in-flight readers");

    /* Stopped paths must not touch the retained buffers. */
    log_stream_emit(LOG_LEVEL_ERROR, "TEST", "after detach failure stop");
    CHECK(log_stream_set_level(LOG_LEVEL_DEBUG) == ESP_ERR_INVALID_STATE,
          "set_level rejected while stopped after detach failure");
    CHECK(s_free_calls == 0 && s_live_blocks_count == 4,
          "stopped paths leave retained buffers untouched");

    /* Repeated stop retries detach and reclaims the retained buffers. */
    s_detach_succeeds = true;
    unsigned free_before = s_free_calls;
    CHECK(log_stream_stop() == ESP_OK,
          "repeated stop reclaims buffers retained by detach timeout");
    CHECK(s_detach_calls == 3 && s_free_calls == free_before + 4 &&
          s_live_blocks_count == 0 && s_live_bytes == 0,
          "repeated stop detaches then frees retained buffers");
    CHECK(s_alloc_calls == 4, "reclaim stop must not allocate");

    /* Now a normal start/stop cycle allocates and frees a fresh working set. */
    s_run_task_on_next_notify = true;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK,
          "restart after successful detach succeeds");
    CHECK(s_alloc_calls == 8 && s_live_blocks_count == 4,
          "restart allocates a fresh working set after reclaim");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
    CHECK(s_free_calls == 8 && s_live_blocks_count == 0,
          "cleanup stop frees reallocated buffers");
}

static void test_start_after_detach_timeout_releases_stale_buffers(void)
{
    reset_stubs();
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK, "start");
    s_detach_succeeds = false;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "stop with detach timeout");
    CHECK(s_free_calls == 0 && s_live_blocks_count == 4 && s_detach_calls == 2,
          "detach timeout stop retains buffers");

    /* Next start retries detach, frees stale buffers only after success, then
     * allocates a fresh set. */
    s_detach_succeeds = true;
    s_run_task_on_next_notify = true;
    CHECK(log_stream_start(LOG_LEVEL_INFO) == ESP_OK,
          "start after detach timeout succeeds once detach quiesces");
    CHECK(s_detach_calls == 3 && s_free_calls == 4 && s_alloc_calls == 8 &&
          s_live_blocks_count == 4,
          "start frees stale buffers after successful detach, then reallocates");
    s_run_task_on_next_notify = true;
    CHECK(log_stream_stop() == ESP_OK, "cleanup stop");
    CHECK(s_free_calls == 8 && s_live_blocks_count == 0,
          "cleanup stop frees restarted buffers");
}

/* 回归：log_tx 的栈必须足够容纳 log_tx -> publish -> MQTT -> lwIP 这条链。
 *
 * 2026-10-04 现场：S3 以约 50 次/小时 复位，串口报
 *   "A stack overflow in task log_tx has been detected."
 * 根因是 LOG_TX_STACK=1536。本仓其他会调用 publish 的任务（bus_worker 的
 * report_tx / rx_task）都是 4096，mqtt_super 是 8192。
 *
 * 判据取 4096：不是"拍一个看起来够大的数"，而是与同类任务对齐的下限。
 * 若有人为了省 RAM 把它降回去，这条断言会红，并指出事故出处。 */
static void test_log_tx_stack_is_large_enough_for_publish_path(void)
{
    reset_stubs();

    if (s_last_stack_depth == 0) {
        fprintf(stderr, "FAIL stack regression: xTaskCreate stub did not record a stack depth\n");
        s_failures++;
        return;
    }
    if (s_last_stack_depth < 4096) {
        fprintf(stderr,
                "FAIL stack regression: log_tx stack is %u bytes, need >= 4096.\n"
                "     1536 was the value that overflowed on 2026-10-04 (S3 30EDA0A9A808,\n"
                "     ~50 reboots/hour, console: 'A stack overflow in task log_tx').\n"
                "     The overflow happens inside publish -> MQTT -> lwIP, not in this file.\n",
                (unsigned)s_last_stack_depth);
        s_failures++;
        return;
    }

    /* 收尾必须和其它用例一致：让桩任务在下次 notify 时自行退出，
     * 否则 log_stream_stop() 会等到 1000ms 超时，把用例拖成假死。 */
    s_run_task_on_next_notify = true;
    log_stream_stop();
    CHECK(!log_stream_is_active(), "stack regression case must return to STOPPED");
    CHECK(s_live_blocks_count == 0, "stack regression case leaves no live buffers");
}

int main(void)
{
    /* Must run before the resident worker is created for the first time. */
    test_start_failure_detaches_and_returns_stopped();
    test_task_create_failure_with_detach_timeout_retains_buffers();
    test_start_alloc_failure_rolls_back_without_attach();
    test_start_success_and_running_start_updates_without_second_task();
    test_worker_created_once_and_never_deleted();
    test_lazy_buffers_allocated_released_and_reused();
    test_restart_alloc_failure_rolls_back();
    test_stop_timeout_stays_stopping_and_blocks_restart();
    test_start_emits_only_real_esp_log();
    test_stop_waits_for_inflight_set_level_and_blocks_restart();
    test_start_failure_when_detach_fails();
    test_immediate_stop_before_worker_runs_converges();
    test_start_clears_idle_after_init_before_running();
    test_starting_wake_does_not_touch_idle_bit();
    test_stop_detach_failure_still_converges();
    test_start_after_detach_timeout_releases_stale_buffers();
    test_log_tx_stack_is_large_enough_for_publish_path();

    if (s_failures != 0) {
        fprintf(stderr, "%d lifecycle test(s) failed\n", s_failures);
        return 1;
    }
    printf("log_stream_lifecycle_tests: all tests passed\n");
    return 0;
}
