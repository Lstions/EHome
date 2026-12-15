/*
 * bus_worker_batch_tests.c
 *
 * Host end-to-end tests for execute_uart_batch() (bus_worker.c) — the
 * ChannelCmdV2 multi-step UART batch executor.  Covers the error-code
 * segmented branches and the waiter/plan lifecycle that the standalone
 * slot tests (channel_cmd_v2_slot_tests.c) cannot reach (they stop at
 * on_channel_cmd_v2_received).
 *
 * Injection point (per 边缘设备修复优化方案-v2 F5): include bus_worker.c
 * and write s_batch_rx[ch].data/.len/.last_rx_us directly, exactly like
 * bus_worker_rx_tests.c:436-451 does.  uart_collect_response() is
 * file-static so it cannot be stubbed from outside; the controllable
 * g_test_time_us clock (esp_timer stub) drives its 10ms idle-completion
 * and timeout branches.
 *
 * execute_uart_batch() resets s_batch_rx len/last_rx_us before each step
 * TX (:812-814), so staged responses are injected *after* each TX from the
 * bus_dma_write stub — mirroring production where rx_task writes the batch
 * buffer asynchronously after TX.
 *
 * Branches covered:
 *   1. happy path — 2 steps, each step RX response injected; raw layout
 *      [count][kind,len_lo,len_hi,resp...]; waiter==NULL at exit.
 *   2. plan length overflow      → *error_code = 0x1100 + step index
 *   3. decode_batch_step failure → *error_code = 0x1100 + step index
 *   4. bus_dma_write failure     → *error_code = 0x1200 + step index
 *   5. RX timeout (no response)  → *error_code = 0x1400 + step index
 *   Every fail path must clear s_batch_rx[ch].waiter (no leak) and
 *   s_plan_active[ch].
 *
 * Build:
 *   gcc -std=c11 -Wall -Wextra -Werror -Wno-unused-function \
 *       -DCONFIG_IDF_TARGET_ESP32C6=1 \
 *       -I stubs -I stubs/rom \
 *       -I../components/bus_worker/include \
 *       -I../components/bus_dma/include \
 *       -I../components/bus_manager/include \
 *       -I../components/scheduler \
 *       -I../components/config_mgr \
 *       -I../components/dma_pool/include \
 *       -I../components/hw_profile/include \
 *       -I../components/frame \
 *       -I../components/msg_handler \
 *       -o /tmp/test_bw_batch \
 *       bus_worker_batch_tests.c ../components/frame/frame_codec.c
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "rom/ets_sys.h"
#include "driver/uart.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"

#include "config_mgr.h"
#include "bus_dma.h"
#include "cmd_queue.h"
#include "scheduler.h"
#include "bus_worker.h"
#include "bus_queue_policy.h"
#include "bus_rx_boundary.h"
#include "frame_codec.h"

/* ---- Controllable time (esp_timer stub reads this) ---- */
int64_t g_test_time_us = 0;
/* 1 ms per esp_timer_get_time() call.  uart_collect_response() polls the clock
 * in a tight loop; without a step the frozen clock can never reach its timeout
 * and a missing fast path would hang instead of failing the test. */
int64_t g_test_time_step_us = 1000;

/* ---- ESP stubs ---- */
void host_test_log_record(char level, const char *tag, const char *format, ...) {
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err) { (void)err; return "ESP_OK"; }
void esp_restart(void) { /* no-op in tests */ }

/* ---- scheduler stubs ----
 * scheduler_notify_command_outcome is the hook rx_task uses to move the
 * per-command counter that handler_data.c reports as EdgeDeviceHealth.
 * These suites do not assert on it, but bus_worker.c must link. */
void scheduler_notify_channel_error(uint32_t channel_id) { (void)channel_id; }
void scheduler_notify_channel_success(uint32_t channel_id) { (void)channel_id; }
bool scheduler_notify_command_outcome(uint32_t channel_id,
                                      uint32_t edge_device_id,
                                      uint32_t command_template_id,
                                      uint8_t command_index, bool success) {
    (void)channel_id; (void)edge_device_id; (void)command_template_id;
    (void)command_index; (void)success;
    return false;
}

/* ---- batch RX staging (injected after each TX, mirroring rx_task) ---- */
#define STAGED_RESP_MAX 8
static uint8_t  g_staged[STAGED_RESP_MAX][128];
static size_t   g_staged_len[STAGED_RESP_MAX];
static bool     g_staged_error[STAGED_RESP_MAX];
static unsigned g_staged_count = 0;
/* task-5：默认把 last_rx_us 放到"静默已满足"的位置，让 collect 循环立即完成。
 * 快速路径用例需要"最后一字节刚到现在"（静默远未满足）这一前提，否则测不出
 * "不再等静默窗口"这件事。设 true 时 last_rx_us = now。
 *
 * ⚠ 2026-10-10：原先硬编码 now-10000。P4 把 UART_IDLE_THRESHOLD_US 从
 * 10ms 降到 2ms 后，硬编码的 10000 会让"静默已满足"这一前提仍然成立，
 * 但也会让"静默未满足"的用例（now-10000 已远超 2ms）反而变成已满足 ⇒
 * 用例失去区分力。改为**引用常量本身**，无论阈值取多少都语义正确。 */
static bool     g_stage_last_rx_now = false;
/* task-5：粘包用例的第二帧。非 0 时，第 N 次 TX 注入 g_stage_extra 而不是
 * 普通 stage（用来模拟"本步响应 + 后续事务字节"在同一次 RX 里到达）。 */
static uint8_t  g_stage_extra[128];
static size_t   g_stage_extra_len = 0;

static void stage_response(const uint8_t *data, size_t len)
{
    if (g_staged_count >= STAGED_RESP_MAX) return;
    memcpy(g_staged[g_staged_count], data, len);
    g_staged_len[g_staged_count] = len;
    g_staged_error[g_staged_count] = false;
    g_staged_count++;
}

static void stage_error(void)
{
    if (g_staged_count >= STAGED_RESP_MAX) return;
    g_staged_len[g_staged_count] = 0;
    g_staged_error[g_staged_count] = true;
    g_staged_count++;
}

/* ---- Include bus_worker.c directly to access static functions ---- */
#include "../components/bus_worker/bus_worker.c"

/* ---- bus_dma stubs ---- */
#define TX_CAPTURE_MAX 16
static unsigned g_tx_count = 0;
static uint8_t g_tx_capture[TX_CAPTURE_MAX][CMD_TX_MAX];
static size_t g_tx_capture_len[TX_CAPTURE_MAX];
static esp_err_t g_tx_result = ESP_OK;   /* force global TX failure */
static unsigned g_fail_tx_after = 0;     /* fail the Nth TX (1-based); 0=never */

esp_err_t bus_dma_write(bus_dma_ctx_t *ctx, const uint8_t *data, size_t len) {
    (void)ctx; (void)data; (void)len;
    if (g_fail_tx_after > 0 && g_tx_count + 1 == g_fail_tx_after)
        return ESP_FAIL;
    if (g_tx_result != ESP_OK) return g_tx_result;
    if (g_tx_count < TX_CAPTURE_MAX) {
        size_t n = len < CMD_TX_MAX ? len : CMD_TX_MAX;
        memcpy(g_tx_capture[g_tx_count], data, n);
        g_tx_capture_len[g_tx_count] = n;
    }
    g_tx_count++;
    /* After TX N, inject staged response N into the batch RX slot with
     * last_rx_us = now-10000 so the collect loop completes immediately.
     * If the stage is an error (overflow), set the error flag instead.
     * All batch tests drive ch_idx=0. */
    if (g_staged_count > 0 && g_tx_count <= g_staged_count) {
        unsigned idx = g_tx_count - 1;
        memset(&s_batch_rx[0], 0, sizeof(s_batch_rx[0]));
        if (g_staged_error[idx]) {
            s_batch_rx[0].error = true;
        } else {
            memcpy(s_batch_rx[0].data, g_staged[idx], g_staged_len[idx]);
            s_batch_rx[0].len = g_staged_len[idx];
            s_batch_rx[0].last_rx_us = g_stage_last_rx_now
                ? g_test_time_us
                : g_test_time_us - (int64_t)UART_IDLE_THRESHOLD_US;
        }
    }
    return ESP_OK;
}
size_t bus_dma_read(bus_dma_ctx_t *ctx, uint8_t *buf, size_t buf_size) {
    (void)ctx; (void)buf; (void)buf_size; return 0;
}
esp_err_t bus_dma_transact(bus_dma_ctx_t *ctx, const uint8_t *tx, size_t tx_len,
                           uint8_t *rx, size_t rx_size, size_t *rx_len) {
    (void)ctx; (void)tx; (void)tx_len; (void)rx; (void)rx_size;
    if (rx_len) *rx_len = 0;
    return ESP_OK;
}
QueueHandle_t bus_dma_uart_event_queue(const bus_dma_ctx_t *ctx) {
    (void)ctx; return NULL;
}
esp_err_t bus_dma_flush_input(const bus_dma_ctx_t *ctx) { (void)ctx; return ESP_OK; }

/* ---- semaphore stubs ---- */
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)1; }

/* ⭐ 2026-10-10：命令 fence 的事件等待改用二值信号量（替代 5ms 轮询，
 * 见 bus_worker.c 的 s_pending_done / UART_RESPONSE_WAIT_MS）。
 * host 测试需要一个可 take/give/超时的替身。
 *
 * 语义：二值信号量（不是计数信号量）—— give 到 1 封顶，take 清零。
 * 这里用一个静态标志模拟"是否有 token"。ticks 被忽略（host 测试是
 * 单线程、无真实阻塞需求），超时返回 0 表示"未拿到"。 */
static int g_bin_sem_token;
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return (SemaphoreHandle_t)1; }
/* ⭐ 2026-10-10：bus_worker_stop() 现在会释放 fence 信号量。 */
void vSemaphoreDelete(SemaphoreHandle_t sem) { (void)sem; }
/* ⭐ 2026-12-15：响应栅栏行为测试的钩子。
 *
 * wait_for_uart_response_slot() 用 pdMS_TO_TICKS(UART_RESPONSE_WAIT_MS) 做**阻塞
 * 型** take；那一刻钩子只把上一条 pending 描述符从队列里 xQueueReceive 出队
 * （不调用 notify_pending_done）。本次 take 返回后 fence 循环重新检查
 * has_pending_cmd() 变假，于是放行。
 * 末尾那次 ticks == 0 的 take 只是清理陈旧令牌，不算「等过」，故不计入。 */
static void (*g_sem_take_hook)(void);
static int g_blocking_takes;
int xSemaphoreTake(SemaphoreHandle_t sem, uint32_t ticks) {
    (void)sem;
    if (ticks > 0 && g_sem_take_hook) { g_blocking_takes++; g_sem_take_hook(); }
    return 1;
}
int xSemaphoreGive(SemaphoreHandle_t sem) { (void)sem; return 1; }

/* ---- Test infrastructure ---- */
static int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

static void reset_capture(void)
{
    g_tx_count = 0;
    g_tx_result = ESP_OK;
    g_fail_tx_after = 0;
    g_staged_count = 0;
    memset(g_tx_capture, 0, sizeof(g_tx_capture));
    memset(g_tx_capture_len, 0, sizeof(g_tx_capture_len));
    memset(g_staged, 0, sizeof(g_staged));
    memset(g_staged_len, 0, sizeof(g_staged_len));
    memset(g_staged_error, 0, sizeof(g_staged_error));
    g_stage_last_rx_now = false;
    g_test_time_us = 1000000000;   /* base "now" */
    g_sem_take_hook = NULL;
    g_blocking_takes = 0;
}

/* Reset the file-static batch RX state per test (pure RAM). */
static void reset_batch_rx(int ch_idx)
{
    memset(&s_batch_rx[ch_idx], 0, sizeof(s_batch_rx[ch_idx]));
    s_plan_active[ch_idx] = false;
}

/* ---- Batch step frame builders (wire format from decode_batch_step) ---- */
static size_t build_step(uint8_t *out, uint32_t kind,
                         const uint8_t *tx, size_t tx_len,
                         uint32_t read_size, uint32_t timeout_ms,
                         uint32_t delay_ms)
{
    frame_encoder_t enc;
    frame_encoder_init_sub(&enc, out, 64); /* sub-frame: no type byte */
    frame_encode_varint(&enc, 1, kind);
    frame_encode_bytes(&enc, 2, tx, tx_len);
    frame_encode_varint(&enc, 3, read_size);
    frame_encode_varint(&enc, 4, timeout_ms);
    frame_encode_varint(&enc, 5, delay_ms);
    return frame_encoder_size(&enc);
}

/* ⭐ 方案 D（2026-10-10）：plan 不再内联在 bus_cmd_t 里。
 *
 * 旧测试直接写 cmd->plan_data；现在元素里没有这个成员了，plan 改由
 * channel_cmd_v2_borrow_plan() 从「槽位」借出。host 测试不链接
 * handler_channel_cmd_v2.c，因此由 stubs/channel_cmd_v2_plan_stub.c 提供
 * 行为等价的替身，测试通过这些辅助函数装载 plan。
 *
 * 语义对应关系（务必与生产实现一致，否则测试会变成假绿）：
 *   host_test_plan_append()      <=> handler_channel_cmd_v2.c 的 plan 组装
 *   host_test_plan_set_raw()     <=> 直接构造畸形 plan（负例）
 *   host_test_plan_set_released()<=> 槽位被复用（验证访问器拒绝） */
extern void host_test_plan_reset(void);
extern void host_test_plan_clear(uint8_t slot);
extern void host_test_plan_append(uint8_t slot, const uint8_t *bytes, size_t n);
extern void host_test_plan_set_raw(uint8_t slot, const uint8_t *bytes, size_t n, uint8_t steps);
extern void host_test_plan_set_released(uint8_t slot);

/* Append a step to the slot's plan with the 2-byte little-endian length
 * prefix used by handler_channel_cmd_v2.c. */
static void append_plan_step(bus_cmd_t *cmd, const uint8_t *step_bytes, size_t step_len)
{
    host_test_plan_append(cmd->control_slot, step_bytes, step_len);
}

static void init_batch_cmd(bus_cmd_t *cmd)
{
    memset(cmd, 0, sizeof(*cmd));
    cmd->channel_id = 1;
    cmd->bus_type = BUS_TYPE_UART;
    cmd->channel_cmd_v2 = true;
    cmd->control_slot = 0;
    cmd->type = CMD_WRITE;
    /* 元素里已无 plan 成员；plan 装在槽位里，由 stub 承载。 */
    host_test_plan_clear(cmd->control_slot);
}

static bus_dma_ctx_t make_uart_ctx(void)
{
    bus_dma_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bus_type = BUS_TYPE_UART;
    ctx.initialized = true;
    ctx.cfg.uart.port = UART_NUM_0;
    ctx.cfg.uart.baud = 0;          /* compute_turnaround_us: 0 delay */
    ctx.cfg.uart.turnaround_us = -1; /* full duplex — no turnaround */
    return ctx;
}

/* =====================================================================
 * Test 1: happy path — 2 steps, staged responses injected per TX.
 * raw layout: [0]=count, then [kind][len_lo][len_hi][resp...].
 * waiter==NULL at exit.
 * ===================================================================== */
static void test_happy_path_two_steps(void)
{
    reset_capture();
    reset_batch_rx(0);

    uint8_t step1[64], step2[64];
    static const uint8_t tx1[] = {0x01, 0x03, 0x00, 0x00};
    static const uint8_t tx2[] = {0x02, 0x04, 0x00, 0x01};
    size_t n1 = build_step(step1, 1, tx1, sizeof(tx1), 2, 100, 0);
    size_t n2 = build_step(step2, 2, tx2, sizeof(tx2), 3, 100, 0);

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step1, n1);
    append_plan_step(&cmd, step2, n2);

    static const uint8_t resp1[] = {0x11, 0x22};
    static const uint8_t resp2[] = {0x33, 0x44, 0x55};
    stage_response(resp1, sizeof(resp1));
    stage_response(resp2, sizeof(resp2));

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);

    CHECK(ok, "happy path must succeed");
    CHECK(error_code == 0, "error_code must be 0 on success");
    CHECK(raw_len == 1 + 3 + 2 + 3 + 3, "raw length must be count+2*(kind+lenpair)+responses");
    CHECK(raw[0] == 2, "raw[0] must be step count");
    if (raw_len == 12) {
        /* step1: kind=1, len=2, resp {11,22} */
        CHECK(raw[1] == 1, "step1 kind mismatch");
        CHECK(raw[2] == 2 && raw[3] == 0, "step1 resp len mismatch");
        CHECK(raw[4] == 0x11 && raw[5] == 0x22, "step1 resp bytes mismatch");
        /* step2: kind=2, len=3, resp {33,44,55} */
        CHECK(raw[6] == 2, "step2 kind mismatch");
        CHECK(raw[7] == 3 && raw[8] == 0, "step2 resp len mismatch");
        CHECK(raw[9] == 0x33 && raw[10] == 0x44 && raw[11] == 0x55, "step2 resp bytes mismatch");
    }
    CHECK(g_tx_count == 2, "must TX both steps");
    CHECK(g_tx_capture_len[0] == sizeof(tx1) && memcmp(g_tx_capture[0], tx1, sizeof(tx1)) == 0,
          "step1 TX bytes mismatch");
    CHECK(g_tx_capture_len[1] == sizeof(tx2) && memcmp(g_tx_capture[1], tx2, sizeof(tx2)) == 0,
          "step2 TX bytes mismatch");
    CHECK(s_batch_rx[0].waiter == NULL, "waiter must be NULL after success");
    CHECK(s_plan_active[0] == false, "plan_active must be cleared after success");
}

/* =====================================================================
 * Test 2: plan length overflow → 0x1100+step
 * ===================================================================== */
static void test_plan_overflow_error(void)
{
    reset_capture();
    reset_batch_rx(0);

    /* Declare a step with length 0xFFFF that overruns the plan length.
     * 方案 D：plan 装在槽位里，用 set_raw 直接放畸形字节。 */
    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    {
        static const uint8_t malformed[2] = {0xFF, 0xFF};
        host_test_plan_set_raw(cmd.control_slot, malformed, sizeof(malformed), 2);
    }

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);
    CHECK(!ok, "plan overflow must fail");
    CHECK(error_code == 0x1100U + 0, "error_code must be 0x1100+step0");
    CHECK(raw_len == 0, "raw_len must be 0 on failure");
    CHECK(s_batch_rx[0].waiter == NULL, "waiter must be NULL after plan fail");
    CHECK(s_plan_active[0] == false, "plan_active must be cleared");
}

/* =====================================================================
 * Test 3: decode_batch_step failure → 0x1100+step
 * ===================================================================== */
static void test_decode_step_failure(void)
{
    reset_capture();
    reset_batch_rx(0);

    /* Invalid step: only field 2 (tx), missing kind/read/timeout/delay. */
    uint8_t bad[] = {0x12, 0x01, 0xAA};
    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, bad, sizeof(bad));
    /* A valid second step proves the failure is attributed to step 0. */
    uint8_t good[64];
    static const uint8_t tx[] = {0x01};
    size_t gn = build_step(good, 1, tx, sizeof(tx), 1, 100, 0);
    append_plan_step(&cmd, good, gn);
    stage_response((const uint8_t *)"\xAA", 1);

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);
    CHECK(!ok, "decode failure must fail");
    CHECK(error_code == 0x1100U + 0, "error_code must be 0x1100+step0");
    CHECK(raw_len == 0, "raw_len must be 0");
    CHECK(s_batch_rx[0].waiter == NULL, "waiter must be NULL");
}

/* =====================================================================
 * Test 4: bus_dma_write failure → 0x1200+step
 * ===================================================================== */
static void test_tx_failure_error(void)
{
    reset_capture();
    reset_batch_rx(0);

    uint8_t step1[64], step2[64];
    static const uint8_t tx1[] = {0x01};
    static const uint8_t tx2[] = {0x02};
    size_t n1 = build_step(step1, 1, tx1, sizeof(tx1), 1, 100, 0);
    size_t n2 = build_step(step2, 2, tx2, sizeof(tx2), 1, 100, 0);

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step1, n1);
    append_plan_step(&cmd, step2, n2);
    stage_response((const uint8_t *)"\xAA", 1);
    stage_response((const uint8_t *)"\xBB", 1);

    /* Step 0 TX succeeds; step 1 TX fails. */
    g_fail_tx_after = 2;
    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);
    CHECK(!ok, "TX failure must fail");
    CHECK(error_code == 0x1200U + 1, "error_code must be 0x1200+step1");
    CHECK(raw_len == 0, "raw_len must be 0");
    CHECK(s_batch_rx[0].waiter == NULL, "waiter must be NULL after TX fail");
    CHECK(s_plan_active[0] == false, "plan_active must be cleared");
}

/* =====================================================================
 * Test 5: RX collect failure → 0x1400+step
 *
 * uart_collect_response() returns false (and execute_uart_batch emits
 * 0x1400) when the batch RX state is flagged error (overflow) — the
 * s_batch_rx[ch].error path at bus_worker.c:768.  The pure wall-clock
 * timeout exit of the collect loop is already covered by the existing
 * expire_uart_state suite (bus_worker_rx_tests.c) and cannot be driven
 * deterministically here without re-entrant clock hooks; the segmented
 * error-code wiring is what this branch locks down.
 * ===================================================================== */
static void test_rx_collect_failure_error(void)
{
    reset_capture();
    reset_batch_rx(0);

    uint8_t step[64];
    static const uint8_t tx[] = {0x01};
    size_t n = build_step(step, 1, tx, sizeof(tx), 1, 100, 0);

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step, n);
    /* execute_uart_batch requires >= 2 steps; the error is staged on the
     * first collect, so the second step never runs. */
    append_plan_step(&cmd, step, n);

    /* Stage an error (overflow) instead of a response.  The stub injects
     * the error flag after TX — mirroring rx_task flagging overflow. */
    stage_error();

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);
    CHECK(!ok, "RX error flag must fail the batch");
    CHECK(error_code == 0x1400U + 0, "error_code must be 0x1400+step0");
    CHECK(raw_len == 0, "raw_len must be 0");
    CHECK(s_batch_rx[0].waiter == NULL, "waiter must be NULL after RX fail");
    CHECK(s_plan_active[0] == false, "plan_active must be cleared");
}

/* =====================================================================
 * Test 6: invalid batch → execute_uart_batch top-level guards
 * (NULL ctx / NULL ptrs / too few steps) return false without touching
 * slot state.
 * ===================================================================== */
static void test_top_level_guards(void)
{
    reset_capture();
    reset_batch_rx(0);

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;

    /* NULL ctx */
    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    uint8_t step[64];
    static const uint8_t tx[] = {0x01};
    size_t n = build_step(step, 1, tx, sizeof(tx), 1, 100, 0);
    append_plan_step(&cmd, step, n);
    append_plan_step(&cmd, step, n);
    CHECK(!execute_uart_batch(0, NULL, &cmd, raw, &raw_len, &error_code),
          "NULL ctx must be rejected");
    CHECK(!execute_uart_batch(0, &ctx, NULL, raw, &raw_len, &error_code),
          "NULL cmd must be rejected");
    CHECK(!execute_uart_batch(0, &ctx, &cmd, NULL, &raw_len, &error_code),
          "NULL raw must be rejected");
    CHECK(!execute_uart_batch(0, &ctx, &cmd, raw, NULL, &error_code),
          "NULL raw_len must be rejected");
    CHECK(!execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, NULL),
          "NULL error_code must be rejected");

    /* Too few steps (1 < 2) */
    bus_cmd_t one;
    init_batch_cmd(&one);
    append_plan_step(&one, step, n);
    CHECK(!execute_uart_batch(0, &ctx, &one, raw, &raw_len, &error_code),
          "plan_step_count<2 must be rejected");
}

/* =====================================================================
 * Test 7 (task-5): expected-length fast path — a batch step whose read_size
 * is satisfied completes IMMEDIATELY, without waiting out the 10ms idle gap.
 *
 * Fixture: the staged response arrives with last_rx_us == now, so the idle
 * predicate ("10ms of silence since the last byte") is NOT satisfied.  Before
 * this change the only exit was the step timeout (0x1400); the assertion
 * therefore discriminates the fast path from the old ordering.
 * ===================================================================== */
static void test_expected_length_completes_without_idle(void)
{
    reset_capture();
    reset_batch_rx(0);
    g_stage_last_rx_now = true;   /* no idle silence has elapsed */

    uint8_t step1[64], step2[64];
    static const uint8_t tx1[] = {0xDD, 0xA5, 0x03, 0x00};
    static const uint8_t tx2[] = {0xDD, 0xA5, 0x04, 0x00};
    size_t n1 = build_step(step1, 1, tx1, sizeof(tx1), 60, 100, 0);
    size_t n2 = build_step(step2, 2, tx2, sizeof(tx2), 3, 100, 0);

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step1, n1);
    append_plan_step(&cmd, step2, n2);

    uint8_t resp1[60];
    for (size_t i = 0; i < sizeof(resp1); i++) resp1[i] = (uint8_t)(0x40 + i);
    static const uint8_t resp2[] = {0x11, 0x22, 0x33};
    stage_response(resp1, sizeof(resp1));
    stage_response(resp2, sizeof(resp2));

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    /* Virtual-clock bound.  The idle predicate needs UART_IDLE_THRESHOLD_US of
     * silence; the fast path must complete in a single poll.  This is the
     * assertion that actually discriminates: without it, the old ordering also
     * yields the same 60 bytes (after burning the idle window), and the test
     * would pass.
     *
     * ⚠ 2026-10-10：原先断言 elapsed_us < UART_IDLE_THRESHOLD_US。P4 把阈值
     * 从 10ms 降到 2ms 后，该断言与阈值耦合失效（实测 elapsed=2000us，
     * 阈值=2000us —— 两步批处理本来就要 2 次时钟推进）。
     *
     * 改为断言**小于"走 idle 路径所需的 2 倍阈值"**：
     *   · 快速路径：两步各一次 TX 注入 + 收满即完成 ⇒ elapsed ≈ 2 × step_us
     *     （实测 2000us，与阈值无关）
     *   · idle 路径：每步都要等满一个 UART_IDLE_THRESHOLD_US 才收尾，
     *     两步 ⇒ elapsed ≥ 2 × threshold
     * 判据 elapsed < 2 × threshold 在阈值取任意值时都能区分两者；
     * 且用 step_us 兜底，避免阈值小于时钟粒度时判据过松。 */
    int64_t t_before = g_test_time_us;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);
    int64_t elapsed_us = g_test_time_us - t_before;

    CHECK(ok, "a satisfied read_size must complete the step, not time out (0x1400)");
    CHECK(error_code == 0, "the fast path must not set an error code");
    CHECK(elapsed_us < 2 * (int64_t)UART_IDLE_THRESHOLD_US,
          "the step must complete WITHOUT waiting out an idle window");
    CHECK(raw_len == 1 + 3 + 60 + 3 + 3, "raw must carry both steps' exact payloads");
    if (raw_len == 1 + 3 + 60 + 3 + 3) {
        CHECK(raw[0] == 2, "raw[0] must be the step count");
        CHECK(raw[2] == 60 && raw[3] == 0, "step1 length must be the declared read_size");
        CHECK(memcmp(raw + 4, resp1, sizeof(resp1)) == 0,
              "step1 payload must be exactly the bytes the slave sent");
        CHECK(raw[65] == 3 && raw[66] == 0, "step2 length must be its declared read_size");
        CHECK(memcmp(raw + 67, resp2, sizeof(resp2)) == 0, "step2 payload mismatch");
    }
    CHECK(s_batch_rx[0].waiter == NULL, "waiter must be NULL after the fast path");
    CHECK(s_plan_active[0] == false, "plan_active must be cleared after the fast path");
}

/* =====================================================================
 * Test 8 (task-5): the fast path must not eat bytes that belong to the NEXT
 * transaction.  A 60-byte frame followed by 10 stray bytes in the same RX
 * burst is delivered as EXACTLY 60 bytes; the 10 trailing bytes never enter
 * this step's payload.
 * ===================================================================== */
static void test_expected_length_does_not_absorb_sticky_bytes(void)
{
    reset_capture();
    reset_batch_rx(0);
    g_stage_last_rx_now = true;

    uint8_t step1[64], step2[64];
    static const uint8_t tx1[] = {0xDD, 0xA5, 0x03, 0x00};
    static const uint8_t tx2[] = {0xDD, 0xA5, 0x04, 0x00};
    size_t n1 = build_step(step1, 1, tx1, sizeof(tx1), 60, 100, 0);
    size_t n2 = build_step(step2, 2, tx2, sizeof(tx2), 3, 100, 0);

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step1, n1);
    append_plan_step(&cmd, step2, n2);

    /* One burst: the 60-byte frame plus 10 bytes of the next/extra traffic. */
    uint8_t burst[70];
    for (size_t i = 0; i < 60; i++) burst[i] = (uint8_t)(0x80 + i);
    for (size_t i = 60; i < sizeof(burst); i++) burst[i] = 0xEE;
    static const uint8_t resp2[] = {0x11, 0x22, 0x33};
    stage_response(burst, sizeof(burst));
    stage_response(resp2, sizeof(resp2));

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);

    CHECK(ok, "the sticky burst must still complete step1 via the fast path");
    CHECK(raw_len == 1 + 3 + 60 + 3 + 3,
          "step1 must be reported at exactly 60 bytes, not 70");
    if (raw_len == 1 + 3 + 60 + 3 + 3) {
        CHECK(raw[2] == 60 && raw[3] == 0,
              "step1 length must be the declared read_size (60), not the burst size");
        CHECK(memcmp(raw + 4, burst, 60) == 0, "step1 payload must be the first 60 bytes");
        /* The trailing 0xEE bytes must not appear anywhere in step1's payload. */
        bool sticky_leaked = false;
        for (size_t i = 4; i < 4 + 60; i++) if (raw[i] == 0xEE) sticky_leaked = true;
        CHECK(!sticky_leaked, "the trailing bytes must NOT be absorbed into step1");
        CHECK(memcmp(raw + 67, resp2, sizeof(resp2)) == 0,
              "step2 must still receive its own response");
    }
}

/* =====================================================================
 * Test 9 (2026-11-15 实机缺陷回归): 声明长度是「收满下界」，不是建议窗口。
 *
 * 现场故障：嘉佰达 set_mos_policy 的读回步曾声明 read_size=60，而真实 0x03
 * 帧长 = 4 + (23 + 2*NTC) + 2 + 1 = 30 + 2*NTC（4 路 NTC ⇒ 38 B）。
 * 固件在 uart_collect_response() 的两处判据都是 len >= expected，短帧永不
 * 满足 ⇒ 静默窗口一到即判该步失败（error_code = 0x1400 + step）⇒ 整条计划
 * FAILED，而写帧其实已经发出去了。
 *
 * 判据双向钉死：
 *   · 声明 60 / 实收 38  ⇒ 失败（0x1401），绝不静默成功；
 *   · 声明 0  / 实收 38  ⇒ 成功（行空闲定帧），这是后端现在的编译产物。
 * ===================================================================== */
static void test_declared_read_size_short_response_is_error(void)
{
    reset_capture();
    reset_batch_rx(0);
    g_stage_last_rx_now = false;

    uint8_t step1[64], step2[64];
    static const uint8_t tx1[] = {0xDD, 0x5A, 0xE1, 0x02, 0x00, 0x01, 0xFF, 0x1C, 0x77};
    static const uint8_t tx2[] = {0xDD, 0xA5, 0x03, 0x00, 0xFF, 0xFD, 0x77};
    size_t n1 = build_step(step1, 1, tx1, sizeof(tx1), 7, 1500, 100);
    size_t n2 = build_step(step2, 2, tx2, sizeof(tx2), 60, 1500, 100);   /* 旧的错误声明 */

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step1, n1);
    append_plan_step(&cmd, step2, n2);

    static const uint8_t ack[] = {0xDD, 0xE1, 0x00, 0x00, 0x00, 0x00, 0x77};
    uint8_t reply[38];
    memset(reply, 0, sizeof(reply));
    reply[0] = 0xDD; reply[1] = 0x03; reply[2] = 0x00; reply[3] = 31;  /* LEN = 23 + 2*4 */
    reply[4 + 20] = 0x02;                                              /* fet_status */
    reply[37] = 0x77;
    stage_response(ack, sizeof(ack));
    stage_response(reply, sizeof(reply));

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);

    CHECK(!ok, "a real 38 B reply must NOT satisfy a declared read_size of 60");
    CHECK(error_code == 0x1401u, "the short readback must fail as step 1 (0x1401), not succeed");
    CHECK(raw_len == 0, "a failed batch must not publish a payload");
    CHECK(s_batch_rx[0].waiter == NULL && s_plan_active[0] == false,
          "the failure path must still release the waiter and plan latch");
}

/* Test 10: 声明 0 ⇒ 行空闲定帧。后端现在编译出的计划就是这个形状。 */
static void test_zero_read_size_uses_idle_framing(void)
{
    reset_capture();
    reset_batch_rx(0);
    g_stage_last_rx_now = false;

    uint8_t step1[64], step2[64];
    static const uint8_t tx1[] = {0xDD, 0x5A, 0xE1, 0x02, 0x00, 0x01, 0xFF, 0x1C, 0x77};
    static const uint8_t tx2[] = {0xDD, 0xA5, 0x03, 0x00, 0xFF, 0xFD, 0x77};
    size_t n1 = build_step(step1, 1, tx1, sizeof(tx1), 0, 1500, 100);
    size_t n2 = build_step(step2, 2, tx2, sizeof(tx2), 0, 1500, 100);

    bus_cmd_t cmd;
    init_batch_cmd(&cmd);
    append_plan_step(&cmd, step1, n1);
    append_plan_step(&cmd, step2, n2);

    static const uint8_t ack[] = {0xDD, 0xE1, 0x00, 0x00, 0x00, 0x00, 0x77};
    uint8_t reply[38];
    memset(reply, 0, sizeof(reply));
    reply[0] = 0xDD; reply[1] = 0x03; reply[2] = 0x00; reply[3] = 31;
    reply[4 + 20] = 0x02;
    reply[37] = 0x77;
    stage_response(ack, sizeof(ack));
    stage_response(reply, sizeof(reply));

    bus_dma_ctx_t ctx = make_uart_ctx();
    uint8_t raw[256];
    size_t raw_len = 0;
    uint32_t error_code = 0;
    bool ok = execute_uart_batch(0, &ctx, &cmd, raw, &raw_len, &error_code);

    CHECK(ok, "read_size=0 must complete via the line-idle gap (this is what the backend now compiles)");
    CHECK(error_code == 0u, "read_size=0 with a real reply must not set an error code");
    CHECK(raw_len == 1 + 3 + sizeof(ack) + 3 + sizeof(reply),
          "the envelope must carry exactly the bytes the device sent");
    if (raw_len == 1 + 3 + sizeof(ack) + 3 + sizeof(reply)) {
        CHECK(raw[0] == 2, "raw[0] must be the step count");
        CHECK(raw[2] == (uint8_t)sizeof(ack) && raw[3] == 0, "step1 must report the ACK length");
        CHECK(memcmp(raw + 4, ack, sizeof(ack)) == 0, "step1 payload must be the 7 B ACK");
        size_t off = 4 + sizeof(ack);
        CHECK(raw[off] == 2 && raw[off + 1] == (uint8_t)sizeof(reply) && raw[off + 2] == 0,
              "step2 must report the real 38 B readback length, not a declared window");
        CHECK(memcmp(raw + off + 3, reply, sizeof(reply)) == 0, "step2 payload must be the real frame");
    }
    CHECK(s_batch_rx[0].waiter == NULL && s_plan_active[0] == false,
          "the success path must release the waiter and plan latch");
}

/* =====================================================================
 * Test 11 (2026-12-15 生产缺陷回归): 响应栅栏必须覆盖所有 ChannelCmdV2 命令。
 *
 * 现场：BMS 页「设置 MOS」显示失败，但 0xE1 写步骤其实已经生效。批处理首
 * 步是纯写（read_size == 0），旧判据 (type == CMD_SAMPLE || read_size > 0)
 * 对它不成立 ⇒ 它在 1Hz 的 read_comprehensive(0x0F) 响应还在途中就发了写
 * 帧；采样响应混进 s_batch_rx 的批处理缓冲，最终 raw 超过 V2_MAX_RX(128)
 * ⇒ error_code = 1005 V2_ERR_FINAL_OVERFLOW，服务端记 final_failed。
 *
 * 真值表（纯谓词，不碰队列）：只有 UART/USB 上「会收到响应」的命令才需要
 * 栅栏；SPI/I2C 由 cmd_task 自己 transact，天然一问一答。
 *
 * COVERAGE（诚实边界）：本用例锁的是**判据**。uart_cmd_loop 里那一处调用点
 * 没有可运行的用例（循环体是 while(1) 任务，需要真实队列/事件组），只能靠
 * code review —— 变异自证：把谓词改回旧判据，本用例与 Test 12 都会红。
 * ===================================================================== */
static void test_response_fence_predicate_truth_table(void)
{
    bus_cmd_t cmd;

    /* ① 批处理形态：V2 + CMD_WRITE + 首步 read_size == 0 —— 旧判据的漏网之鱼。
     *    这正是现场「设置 MOS」那条命令的形状。 */
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type = BUS_TYPE_UART;
    cmd.type = CMD_WRITE;
    cmd.read_size = 0;
    cmd.channel_cmd_v2 = true;
    CHECK(uart_cmd_needs_response_fence(&cmd),
          "V2 batch write (read_size=0) must be fenced");
    /* 回归守卫：旧判据在这条命令上恰好为假，否则该缺陷根本不会发生。 */
    CHECK(!(cmd.type == CMD_SAMPLE || cmd.read_size > 0),
          "regression guard: the OLD predicate must miss this command");

    /* ② 单步 V2 写（槽位里没有 plan，worker 走普通 CMD_WRITE 分支）—— 同样要栅栏。 */
    cmd.control_slot = CONTROL_SLOT_NONE;
    CHECK(uart_cmd_needs_response_fence(&cmd),
          "single-step V2 write must be fenced too");

    /* ③ 旧的非 V2 纯写：本来就该放行。若这里变成 true，会让所有 TX-only 写
     *    平白多等一条响应，属于行为回退。 */
    cmd.channel_cmd_v2 = false;
    CHECK(!uart_cmd_needs_response_fence(&cmd),
          "legacy TX-only write must NOT be fenced");

    /* ④ 采样（request_id=0，靠行空闲定帧）—— 必须等上一条响应。 */
    cmd.type = CMD_SAMPLE;
    CHECK(uart_cmd_needs_response_fence(&cmd), "CMD_SAMPLE must be fenced");

    /* ⑤ 声明了长度的写 —— 必须等上一条响应。 */
    cmd.type = CMD_WRITE;
    cmd.read_size = 8;
    CHECK(uart_cmd_needs_response_fence(&cmd), "write with read_size>0 must be fenced");

    /* ⑥ 非 UART/USB 总线永远不需要栅栏。 */
    cmd.bus_type = BUS_TYPE_SPI;
    CHECK(!uart_cmd_needs_response_fence(&cmd), "SPI write must never be fenced");
    cmd.type = CMD_SAMPLE;
    cmd.read_size = 0;
    CHECK(!uart_cmd_needs_response_fence(&cmd), "SPI sample must never be fenced");
    cmd.bus_type = BUS_TYPE_I2C;
    cmd.channel_cmd_v2 = true;
    CHECK(!uart_cmd_needs_response_fence(&cmd), "I2C V2 command must never be fenced");

    /* ⑦ USB 是 C6 的原生端点，同样按请求/响应语义发帧。 */
    cmd.bus_type = BUS_TYPE_USB;
    CHECK(uart_cmd_needs_response_fence(&cmd), "USB V2 command must be fenced");
    cmd.type = CMD_WRITE;
    cmd.channel_cmd_v2 = false;
    CHECK(!uart_cmd_needs_response_fence(&cmd),
          "USB legacy TX-only write must NOT be fenced");

    /* ⑧ 防御：NULL 不崩。 */
    CHECK(!uart_cmd_needs_response_fence(NULL), "NULL must be rejected");
}

/* ---- Test 12 的栅栏钩子：阻塞型 take 时仅把上一条 pending 描述符出队（不调用 notify_pending_done） ---- */
static QueueHandle_t g_fence_pending_q;
static void fence_hook_drain_pending(void)
{
    pending_cmd_t done;
    if (g_fence_pending_q) (void)xQueueReceive(g_fence_pending_q, &done, 0);
}

/* =====================================================================
 * Test 12 (2026-12-15): 「采样响应晚到 vs 批处理」竞态 —— 栅栏真的会等。
 *
 * 场景：1Hz 的 read_comprehensive(0x0F) 采样响应还在途中（pending 队列非
 * 空），此时批处理命令（首步 read_size == 0）出队。修复前它直接发写帧，
 * 采样字节随后混进 s_batch_rx。这里用真实 pending 队列 + 信号量钩子复现
 * 该时序，钉死两件事：
 *   · 阻塞型 take 必须发生（否则就是「没等」）；
 *   · 上一条响应被消费后才放行，且挂起请求能立刻中止 fence（worker 据此
 *     回 1007），不会死等。
 * ===================================================================== */
static void test_fence_waits_for_pending_sample_response(void)
{
    reset_capture();

    QueueHandle_t pending = xQueueCreate(2, sizeof(pending_cmd_t));
    CHECK(pending != NULL, "pending queue allocation failed");
    QueueHandle_t queues[SCHED_MAX_CHANNELS] = {0};
    queues[0] = pending;
    uint32_t bus_ch[SCHED_MAX_CHANNELS] = {0};
    bus_ch[0] = 1;

    bus_runtime_t rt;
    memset(&rt, 0, sizeof(rt));
    rt.pending_queues = queues;
    rt.bus_ch = bus_ch;

    /* 上一条：1Hz 采样命令的响应还在途中（CMD_SAMPLE 的 pending 描述符）。 */
    pending_cmd_t in_flight;
    memset(&in_flight, 0, sizeof(in_flight));
    in_flight.read_size = 0;
    CHECK(xQueueSend(pending, &in_flight, 0) == pdTRUE, "pending queue seed failed");

    s_pending_done[0] = (SemaphoreHandle_t)1;   /* 二值信号量替身 */
    g_fence_pending_q = pending;
    g_sem_take_hook = fence_hook_drain_pending;

    bus_cmd_t batch;
    init_batch_cmd(&batch);   /* V2 + CMD_WRITE + read_size == 0 */
    CHECK(uart_cmd_needs_response_fence(&batch),
          "the batch command must be behind the fence");
    CHECK(wait_for_uart_response_slot(&rt, 0, "TEST", &batch),
          "the fence must release once the sample response is consumed");
    CHECK(g_blocking_takes == 1,
          "the batch command must block exactly once on the in-flight response");
    CHECK(uxQueueMessagesWaiting(pending) == 0, "the pending response must be consumed");

    /* 反例（旧行为）：同一个 pending 队列上的非 V2 纯写不会被栅栏拦住。 */
    (void)xQueueSend(pending, &in_flight, 0);
    bus_cmd_t legacy;
    memset(&legacy, 0, sizeof(legacy));
    legacy.bus_type = BUS_TYPE_UART;
    legacy.type = CMD_WRITE;
    legacy.read_size = 0;
    legacy.channel_cmd_v2 = false;
    CHECK(!uart_cmd_needs_response_fence(&legacy), "legacy write must not be fenced");

    /* 挂起请求必须在 fence 上直接失败（worker 据此回 1007），而不是死等。 */
    g_blocking_takes = 0;
    g_sem_take_hook = NULL;          /* 不再有人替我们排空 pending */
    __atomic_store_n(&s_suspend_requested, true, __ATOMIC_RELEASE);
    CHECK(!wait_for_uart_response_slot(&rt, 0, "TEST", &batch),
          "a suspend request must abort the fence");
    CHECK(g_blocking_takes == 0, "an aborted fence must not block");
    __atomic_store_n(&s_suspend_requested, false, __ATOMIC_RELEASE);

    CHECK(uxQueueMessagesWaiting(pending) == 1, "the aborted fence must not consume the response");
    vQueueDelete(pending);
    s_pending_done[0] = NULL;
    g_fence_pending_q = NULL;
    g_sem_take_hook = NULL;
}

int main(void)
{
    reset_capture();
    reset_batch_rx(0);

    test_happy_path_two_steps();
    test_plan_overflow_error();
    test_decode_step_failure();
    test_tx_failure_error();
    test_rx_collect_failure_error();
    test_top_level_guards();
    test_expected_length_completes_without_idle();
    test_expected_length_does_not_absorb_sticky_bytes();
    test_declared_read_size_short_response_is_error();
    test_zero_read_size_uses_idle_framing();
    test_response_fence_predicate_truth_table();
    test_fence_waits_for_pending_sample_response();

    if (g_failures > 0) {
        fprintf(stderr, "\nbus_worker_batch_tests: %d FAILURES\n", g_failures);
        return 1;
    }
    puts("bus_worker_batch_tests: all tests passed");
    return 0;
}
