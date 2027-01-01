/*
 * bus_core_engine_tests.c
 *
 * Host tests for the single event-driven bus_engine + shared command pool
 * integration (task-4, design §15.5).  Includes bus_worker.c directly (same
 * injection style as bus_worker_batch_tests.c) and drives the engine's
 * per-pass entry point synchronously:
 *
 *   1. control priority over a queued sample (old per-bus policy preserved)
 *   2. non-blocking response fence: a channel with an outstanding response is
 *      skipped while another sample stays queued; RX timeout frees it
 *   3. pool capacity through bus_core_submit_* (16 sample + 4 control reserve)
 *   4. ChannelCmdV2 batch through the engine's non-blocking state machine
 *   5. batch step timeout reports 0x1400+step through control_final
 *   6. suspend aborts an in-flight batch with code 1007
 *   7. SPI/I2C fallback partition (engine UART-only vs bus_sync SPI/I2C-only)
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

/* ---- Controllable time (1 ms per esp_timer_get_time() call) ---- */
int64_t g_test_time_us = 0;
int64_t g_test_time_step_us = 1000;

/* ---- ESP stubs ---- */
void host_test_log_record(char level, const char *tag, const char *format, ...) {
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err) { (void)err; return "ESP_OK"; }
void esp_restart(void) { }

/* ---- scheduler stubs ---- */
static unsigned g_sched_errors;
static unsigned g_sched_successes;
void scheduler_notify_channel_error(uint32_t channel_id) { (void)channel_id; g_sched_errors++; }
void scheduler_notify_channel_success(uint32_t channel_id) { (void)channel_id; g_sched_successes++; }
bool scheduler_notify_command_outcome(uint32_t channel_id,
                                      uint32_t edge_device_id,
                                      uint32_t command_template_id,
                                      uint8_t command_index, bool success) {
    (void)channel_id; (void)edge_device_id; (void)command_template_id;
    (void)command_index; (void)success;
    return false;
}
static scheduler_sample_submit_fn g_sched_submit_cb;
static scheduler_sample_free_fn g_sched_free_cb;
void scheduler_set_sample_submit(scheduler_sample_submit_fn submit,
                                 scheduler_sample_free_fn free_slots) {
    g_sched_submit_cb = submit;
    g_sched_free_cb = free_slots;
}

/* R4.1: bus_engine drives the pure scheduler policy.  These stubs let the
 * engine tests control the tick and inspect the injected hooks. */
static unsigned g_sched_tick_calls;
static uint64_t g_sched_last_now_us;
static uint32_t g_sched_next_due = UINT32_MAX;
static scheduler_wake_fn g_sched_wake_cb;
static scheduler_stack_water_fn g_sched_stack_provider;
static void (*g_sched_tick_hook)(uint64_t now_us);

void scheduler_tick(uint64_t now_us)
{
    g_sched_tick_calls++;
    g_sched_last_now_us = now_us;
    if (g_sched_tick_hook) g_sched_tick_hook(now_us);
}
uint32_t scheduler_next_due_ms(uint64_t now_us)
{
    (void)now_us;
    return g_sched_next_due;
}
void scheduler_set_stack_water_provider(scheduler_stack_water_fn fn)
{
    g_sched_stack_provider = fn;
}
void scheduler_set_wake_cb(scheduler_wake_fn fn)
{
    g_sched_wake_cb = fn;
}

/* ---- batch response staging (injected after each TX) ---- */
#define STAGED_RESP_MAX 8
static uint8_t  g_staged[STAGED_RESP_MAX][128];
static size_t   g_staged_len[STAGED_RESP_MAX];
static unsigned g_staged_count;

static void stage_response(const uint8_t *data, size_t len)
{
    if (g_staged_count >= STAGED_RESP_MAX) return;
    memcpy(g_staged[g_staged_count], data, len);
    g_staged_len[g_staged_count] = len;
    g_staged_count++;
}

/* ---- Include bus_worker.c directly to access static engine functions ---- */
#define BUS_ENGINE_HOST_SCHEDULER 1
#include "../components/bus_worker/bus_worker.c"

/* ---- bus_dma stubs ---- */
#define TX_CAPTURE_MAX 32
static unsigned g_tx_count;
static uint8_t g_tx_capture[TX_CAPTURE_MAX][CMD_TX_MAX];
static size_t g_tx_capture_len[TX_CAPTURE_MAX];
static unsigned g_transact_count;
static uint8_t g_last_transact_tx[CMD_TX_MAX];
static size_t g_last_transact_tx_len;
static esp_err_t g_tx_result = ESP_OK;

esp_err_t bus_dma_write(bus_dma_ctx_t *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (g_tx_result != ESP_OK) return g_tx_result;
    if (g_tx_count < TX_CAPTURE_MAX) {
        size_t n = len < CMD_TX_MAX ? len : CMD_TX_MAX;
        memcpy(g_tx_capture[g_tx_count], data, n);
        g_tx_capture_len[g_tx_count] = n;
    }
    g_tx_count++;
    if (g_staged_count > 0 && g_tx_count <= g_staged_count) {
        unsigned idx = g_tx_count - 1;
        memset(&s_batch_rx[0], 0, sizeof(s_batch_rx[0]));
        memcpy(s_batch_rx[0].data, g_staged[idx], g_staged_len[idx]);
        s_batch_rx[0].len = g_staged_len[idx];
        s_batch_rx[0].last_rx_us = g_test_time_us;
    }
    return ESP_OK;
}
size_t bus_dma_read(bus_dma_ctx_t *ctx, uint8_t *buf, size_t buf_size)
{
    (void)ctx; (void)buf; (void)buf_size; return 0;
}
esp_err_t bus_dma_transact(bus_dma_ctx_t *ctx, const uint8_t *tx, size_t tx_len,
                           uint8_t *rx, size_t rx_size, size_t *rx_len)
{
    (void)ctx; (void)rx; (void)rx_size;
    g_transact_count++;
    if (tx && tx_len <= sizeof(g_last_transact_tx)) {
        memcpy(g_last_transact_tx, tx, tx_len);
        g_last_transact_tx_len = tx_len;
    }
    if (rx_len) *rx_len = 0;
    return ESP_OK;
}
QueueHandle_t bus_dma_uart_event_queue(const bus_dma_ctx_t *ctx) { (void)ctx; return NULL; }
esp_err_t bus_dma_flush_input(const bus_dma_ctx_t *ctx) { (void)ctx; return ESP_OK; }

/* ---- semaphore stubs ---- */
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)1; }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return (SemaphoreHandle_t)1; }
void vSemaphoreDelete(SemaphoreHandle_t sem) { (void)sem; }
int xSemaphoreTake(SemaphoreHandle_t sem, uint32_t ticks) { (void)sem; (void)ticks; return 1; }
int xSemaphoreGive(SemaphoreHandle_t sem) { (void)sem; return 1; }

/* ---- plan-slot stub API (stubs/channel_cmd_v2_plan_stub.c) ---- */
extern void host_test_plan_reset(void);
extern void host_test_plan_clear(uint8_t slot);
extern void host_test_plan_append(uint8_t slot, const uint8_t *bytes, size_t n);

/* ---- test helpers ---- */
static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

static bus_dma_ctx_t g_bus_ctx[SCHED_MAX_CHANNELS];
static uint32_t g_bus_ch[SCHED_MAX_CHANNELS];
static char g_bus_hw_id[SCHED_MAX_CHANNELS][16];
static bus_runtime_t g_rt;

static bus_dma_ctx_t *bus_manager_find_ctx_stub(bus_runtime_t *rt, uint32_t channel_id);

static void reset_all(void)
{
    g_test_time_us = 1000000;
    g_tx_count = 0;
    g_transact_count = 0;
    g_tx_result = ESP_OK;
    g_staged_count = 0;
    g_sched_errors = 0;
    g_sched_successes = 0;
    g_sched_tick_calls = 0;
    g_sched_last_now_us = 0;
    g_sched_next_due = UINT32_MAX;
    g_sched_wake_cb = NULL;
    g_sched_stack_provider = NULL;
    g_sched_submit_cb = NULL;
    g_sched_free_cb = NULL;
    g_sched_tick_hook = NULL;
    memset(g_tx_capture, 0, sizeof(g_tx_capture));
    memset(g_tx_capture_len, 0, sizeof(g_tx_capture_len));
    memset(&g_rt, 0, sizeof(g_rt));
    memset(g_bus_ctx, 0, sizeof(g_bus_ctx));
    memset(g_bus_ch, 0, sizeof(g_bus_ch));
    memset(g_bus_hw_id, 0, sizeof(g_bus_hw_id));
    g_rt.bus_ctx = g_bus_ctx;
    g_rt.bus_ch = g_bus_ch;
    g_rt.bus_hw_id = &g_bus_hw_id[0][0];
    g_rt.find_ctx = bus_manager_find_ctx_stub;
    __atomic_store_n(&s_suspend_requested, false, __ATOMIC_RELEASE);
    bus_core_reset_all_state();
    /* Drain report queues between tests (report_path_init ran in main). */
    report_desc_t desc;
    control_final_desc_t final;
    write_rsp_desc_t wrsp;
    while (s_report_critical_q && xQueueReceive(s_report_critical_q, &desc, 0) == pdTRUE)
        report_free_block(desc.critical, desc.block_index);
    while (s_report_critical_emergency_q && xQueueReceive(s_report_critical_emergency_q, &desc, 0) == pdTRUE)
        report_free_emergency_block(desc.block_index);
    while (s_report_telemetry_q && xQueueReceive(s_report_telemetry_q, &desc, 0) == pdTRUE)
        report_free_block(false, desc.block_index);
    while (s_control_final_q && xQueueReceive(s_control_final_q, &final, 0) == pdTRUE) { }
    while (s_write_rsp_q && xQueueReceive(s_write_rsp_q, &wrsp, 0) == pdTRUE) { }
}

static bus_dma_ctx_t *bus_manager_find_ctx_stub(bus_runtime_t *rt, uint32_t channel_id)
{
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        if (rt->bus_ch[i] == channel_id && rt->bus_ctx[i].initialized) return &rt->bus_ctx[i];
    }
    return NULL;
}

static void add_uart_channel(int slot, uint32_t channel_id)
{
    g_bus_ctx[slot].initialized = true;
    g_bus_ctx[slot].bus_type = BUS_TYPE_UART;
    g_bus_ctx[slot].cfg.uart.port = UART_NUM_0;
    g_bus_ctx[slot].cfg.uart.baud = 0;
    g_bus_ctx[slot].cfg.uart.turnaround_us = -1;   /* full duplex */
    g_bus_ch[slot] = channel_id;
}

static bus_cmd_t make_sample(uint32_t channel_id, uint32_t read_size,
                             uint32_t template_id, uint8_t cmd_index)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.channel_id = channel_id;
    cmd.bus_type = BUS_TYPE_UART;
    cmd.type = CMD_SAMPLE;
    cmd.tx_len = 3;
    cmd.tx_data[0] = 0x01;
    cmd.tx_data[1] = 0x03;
    cmd.tx_data[2] = (uint8_t)template_id;
    cmd.read_size = read_size;
    cmd.edge_device_id = 7;
    cmd.command_template_id = template_id;
    cmd.command_index = cmd_index;
    return cmd;
}

static bus_cmd_t make_write(uint32_t channel_id, uint32_t rid, uint32_t read_size,
                            bool v2, uint8_t slot)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.channel_id = channel_id;
    cmd.bus_type = BUS_TYPE_UART;
    cmd.type = CMD_WRITE;
    cmd.request_id = rid;
    cmd.tx_len = 2;
    cmd.tx_data[0] = 0xAA;
    cmd.tx_data[1] = (uint8_t)(rid & 0xff);
    cmd.read_size = read_size;
    cmd.rx_timeout_ms = 100;
    cmd.channel_cmd_v2 = v2;
    cmd.control_slot = v2 ? slot : CONTROL_SLOT_NONE;
    return cmd;
}

/* 1) control priority over a queued sample */
static void test_engine_control_priority(void)
{
    reset_all();
    add_uart_channel(0, 100);

    bus_cmd_t sample = make_sample(100, 0, 11, 0);
    bus_cmd_t control = make_write(100, 42, 0, false, CONTROL_SLOT_NONE);
    CHECK(bus_core_submit_sample(100, &sample) == ESP_OK, "sample submit");
    CHECK(bus_core_submit_control(100, &control) == ESP_OK, "control submit");

    engine_run_once(&g_rt, false, false);

    CHECK(g_tx_count == 1, "engine must dispatch exactly one command per channel per pass");
    CHECK(g_tx_capture_len[0] == 2 && g_tx_capture[0][0] == 0xAA && g_tx_capture[0][1] == 42,
          "control must be transmitted before the queued sample");
    CHECK(g_sched_successes == 1, "legacy write TX success is reported");

    write_rsp_desc_t wrsp;
    bool got_rsp = s_write_rsp_q && xQueueReceive(s_write_rsp_q, &wrsp, 0) == pdTRUE;
    CHECK(got_rsp && wrsp.request_id == 42 && wrsp.success,
          "legacy WriteRsp must be queued on success");

    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 2, "the sample is dispatched on the next pass");
    CHECK(g_tx_capture[1][0] == 0x01 && g_tx_capture[1][1] == 0x03,
          "sample bytes must follow the control");
}

/* 2) non-blocking fence + RX timeout release */
static void test_engine_nonblocking_fence_and_timeout(void)
{
    reset_all();
    add_uart_channel(0, 100);

    bus_cmd_t s1 = make_sample(100, 7, 11, 0);
    bus_cmd_t s2 = make_sample(100, 7, 12, 1);
    CHECK(bus_core_submit_sample(100, &s1) == ESP_OK, "s1 submit");
    CHECK(bus_core_submit_sample(100, &s2) == ESP_OK, "s2 submit");

    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 1, "only s1 is transmitted");
    CHECK(bus_pending_has(0), "s1 must register a pending response descriptor");

    /* The channel now has an outstanding response: the fenced sample stays in
     * the pool and the engine returns without blocking. */
    g_test_time_us += 500 * 1000;   /* 500 ms, still below the 1000 ms sample timeout */
    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 1, "s2 must NOT be transmitted while s1's response is outstanding");
    CHECK(bus_core_get_queued_sample() == 1, "s2 must remain queued in the pool");

    /* Another channel is unaffected (single engine keeps making progress). */
    add_uart_channel(1, 101);
    bus_cmd_t other = make_sample(101, 0, 13, 0);
    other.bus_type = BUS_TYPE_UART;
    CHECK(bus_core_submit_sample(101, &other) == ESP_OK, "other channel submit");
    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 2, "an idle channel must dispatch even while ch100 is fenced");
    CHECK(g_tx_capture[1][2] == 13, "other channel's sample is the second TX");

    /* Expire s1's pending response (rx_task timeout path). */
    g_test_time_us += 1200 * 1000;
    (void)expire_uart_state(&g_rt);
    CHECK(!bus_pending_has(0), "timeout must clear the pending descriptor");
    CHECK(s_rx_timeout_count[0] == 1, "RX timeout counter must increment");

    report_desc_t desc;
    bool got_timeout = s_report_critical_q &&
                       xQueueReceive(s_report_critical_q, &desc, 0) == pdTRUE;
    CHECK(got_timeout && desc.error_code == 0x01,
          "timeout must enqueue a critical DataReport with error_code 0x01");
    if (got_timeout) report_free_block(true, desc.block_index);

    /* Pending cleared -> engine dispatches s2. */
    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 3, "s2 must be dispatched once the response fence clears");
    CHECK(g_tx_capture[2][2] == 12, "FIFO: s2 follows s1 on channel 100");
}

/* 3) pool capacity through the bus_core public submit API */
static void test_engine_pool_reservation_via_api(void)
{
    reset_all();
    add_uart_channel(0, 100);

    for (uint32_t i = 0; i < BUS_CMD_POOL_SAMPLE_SLOTS; i++) {
        bus_cmd_t s = make_sample(100, 0, 20 + i, (uint8_t)i);
        CHECK(bus_core_submit_sample(100, &s) == ESP_OK, "sample within pool capacity");
    }
    bus_cmd_t extra = make_sample(100, 0, 99, 0);
    CHECK(bus_core_submit_sample(100, &extra) == ESP_ERR_NO_MEM,
          "17th sample must fail with ESP_ERR_NO_MEM");
    CHECK(bus_core_get_sample_free_slots() == 0, "sample free slots must be 0");

    for (uint32_t i = 0; i < BUS_CMD_POOL_CONTROL_SLOTS; i++) {
        bus_cmd_t c = make_write(100, 200 + i, 0, false, CONTROL_SLOT_NONE);
        CHECK(bus_core_submit_control(100, &c) == ESP_OK,
              "control reserve slot must accept a control after 16 samples");
    }
    bus_cmd_t c5 = make_write(100, 300, 0, false, CONTROL_SLOT_NONE);
    CHECK(bus_core_submit_control(100, &c5) == ESP_ERR_NO_MEM,
          "5th control must fail when the whole pool is full");
    CHECK(bus_core_get_queued_sample() == 16 && bus_core_get_queued_control() == 4,
          "queued counters must match the pool state");
}

/* 4) ChannelCmdV2 batch through the non-blocking engine state machine */
static void test_engine_batch_success(void)
{
    reset_all();
    add_uart_channel(0, 100);
    host_test_plan_reset();
    host_test_plan_clear(0);

    /* Build a 2-step plan: step1 read_size=2, step2 read_size=0 (idle). */
    uint8_t step1[64], step2[64];
    frame_encoder_t enc;
    static const uint8_t tx1[] = {0x01, 0x03, 0x00, 0x00};
    static const uint8_t tx2[] = {0x02, 0x04, 0x00, 0x01};

    frame_encoder_init_sub(&enc, step1, sizeof(step1));
    frame_encode_varint(&enc, 1, 1); frame_encode_bytes(&enc, 2, tx1, sizeof(tx1));
    frame_encode_varint(&enc, 3, 2); frame_encode_varint(&enc, 4, 100);
    frame_encode_varint(&enc, 5, 0);
    size_t n1 = frame_encoder_size(&enc);

    frame_encoder_init_sub(&enc, step2, sizeof(step2));
    frame_encode_varint(&enc, 1, 2); frame_encode_bytes(&enc, 2, tx2, sizeof(tx2));
    frame_encode_varint(&enc, 3, 0); frame_encode_varint(&enc, 4, 100);
    frame_encode_varint(&enc, 5, 0);
    size_t n2 = frame_encoder_size(&enc);

    host_test_plan_append(0, step1, n1);
    host_test_plan_append(0, step2, n2);

    static const uint8_t resp1[] = {0x11, 0x22};
    static const uint8_t resp2[] = {0x33, 0x44, 0x55};
    stage_response(resp1, sizeof(resp1));
    stage_response(resp2, sizeof(resp2));

    bus_cmd_t batch = make_write(100, 0, 0, true, 0);
    batch.tx_len = sizeof(tx1);
    memcpy(batch.tx_data, tx1, sizeof(tx1));
    CHECK(bus_core_submit_control(100, &batch) == ESP_OK, "batch submit");


    /* First pass: step 1 completes on its declared read_size (2 B), then step 2
     * (read_size=0) is TX'd and waits for the 10 ms line-idle gap.  The engine
     * must return with the batch still active instead of blocking. */
    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 2, "engine must TX both batch steps across the pass");
    CHECK(s_plan_active[0], "batch must stay active while step 2 waits for line idle");
    CHECK(s_control_final_q && uxQueueMessagesWaiting(s_control_final_q) == 0,
          "no final may be published before the last step completes");

    /* Advance virtual time until the line-idle boundary closes step 2. */
    for (int i = 0; i < 30 && s_plan_active[0]; i++) {
        engine_run_once(&g_rt, false, false);
    }
    CHECK(!s_plan_active[0], "plan latch must be released after completion");

    control_final_desc_t final;
    bool got = s_control_final_q && xQueueReceive(s_control_final_q, &final, 0) == pdTRUE;
    CHECK(got, "batch completion must queue a control_final");
    if (got) {
        CHECK(final.slot == 0, "control slot preserved");
        CHECK(final.success, "batch must succeed");
        CHECK(final.raw_len == 1 + 3 + 2 + 3 + 3, "raw envelope length");
        CHECK(final.raw[0] == 2, "raw[0] = step count");
        CHECK(final.raw[1] == 1 && final.raw[2] == 2, "step1 kind/len");
        CHECK(final.raw[6] == 2 && final.raw[7] == 3, "step2 kind/len");
    }
}

/* 5) batch step timeout -> 0x1400+step through control_final */
static void test_engine_batch_timeout(void)
{
    reset_all();
    add_uart_channel(0, 100);
    host_test_plan_reset();
    host_test_plan_clear(0);

    uint8_t step1[64], step2[64];
    frame_encoder_t enc;
    static const uint8_t tx1[] = {0x01, 0x03, 0x00, 0x00};
    frame_encoder_init_sub(&enc, step1, sizeof(step1));
    frame_encode_varint(&enc, 1, 1); frame_encode_bytes(&enc, 2, tx1, sizeof(tx1));
    frame_encode_varint(&enc, 3, 2); frame_encode_varint(&enc, 4, 50);
    frame_encode_varint(&enc, 5, 0);
    size_t n1 = frame_encoder_size(&enc);
    frame_encoder_init_sub(&enc, step2, sizeof(step2));
    frame_encode_varint(&enc, 1, 2); frame_encode_bytes(&enc, 2, tx1, sizeof(tx1));
    frame_encode_varint(&enc, 3, 2); frame_encode_varint(&enc, 4, 100);
    frame_encode_varint(&enc, 5, 0);
    size_t n2 = frame_encoder_size(&enc);
    host_test_plan_append(0, step1, n1);
    host_test_plan_append(0, step2, n2);

    bus_cmd_t batch = make_write(100, 0, 0, true, 0);
    batch.tx_len = sizeof(tx1);
    memcpy(batch.tx_data, tx1, sizeof(tx1));
    CHECK(bus_core_submit_control(100, &batch) == ESP_OK, "batch submit");

    /* No staged response.  First pass starts the batch (TX step 1); further
     * passes advance the virtual clock until the 50 ms step timeout fires. */
    engine_run_once(&g_rt, false, false);
    CHECK(s_plan_active[0], "batch must be active while waiting for a response");
    for (int i = 0; i < 200 && s_plan_active[0]; i++) {
        engine_run_once(&g_rt, false, false);
    }
    CHECK(!s_plan_active[0], "timed-out batch must release the plan latch");

    control_final_desc_t final;
    bool got = s_control_final_q && xQueueReceive(s_control_final_q, &final, 0) == pdTRUE;
    CHECK(got, "timeout must queue a control_final");
    if (got) {
        CHECK(!final.success, "timed-out batch must fail");
        CHECK(final.error_code == 0x1400U, "step 0 timeout code must be 0x1400");
        CHECK(final.raw_len == 0, "failed batch must not publish raw bytes");
    }
    CHECK(g_sched_errors >= 1, "batch failure must report a channel error");
}

/* 6) suspend aborts an in-flight batch with 1007 */
static void test_engine_suspend_aborts_batch(void)
{
    reset_all();
    add_uart_channel(0, 100);
    host_test_plan_reset();
    host_test_plan_clear(0);

    uint8_t step1[64], step2[64];
    frame_encoder_t enc;
    static const uint8_t tx1[] = {0x01};
    frame_encoder_init_sub(&enc, step1, sizeof(step1));
    frame_encode_varint(&enc, 1, 1); frame_encode_bytes(&enc, 2, tx1, sizeof(tx1));
    frame_encode_varint(&enc, 3, 1); frame_encode_varint(&enc, 4, 500);
    frame_encode_varint(&enc, 5, 0);
    size_t n1 = frame_encoder_size(&enc);
    frame_encoder_init_sub(&enc, step2, sizeof(step2));
    frame_encode_varint(&enc, 1, 2); frame_encode_bytes(&enc, 2, tx1, sizeof(tx1));
    frame_encode_varint(&enc, 3, 1); frame_encode_varint(&enc, 4, 500);
    frame_encode_varint(&enc, 5, 0);
    size_t n2 = frame_encoder_size(&enc);
    host_test_plan_append(0, step1, n1);
    host_test_plan_append(0, step2, n2);

    bus_cmd_t batch = make_write(100, 0, 0, true, 0);
    batch.tx_len = sizeof(tx1);
    memcpy(batch.tx_data, tx1, sizeof(tx1));
    CHECK(bus_core_submit_control(100, &batch) == ESP_OK, "batch submit");
    engine_run_once(&g_rt, false, false);
    CHECK(s_plan_active[0], "batch must be active after TX");

    __atomic_store_n(&s_suspend_requested, true, __ATOMIC_RELEASE);
    engine_run_once(&g_rt, false, false);
    __atomic_store_n(&s_suspend_requested, false, __ATOMIC_RELEASE);

    CHECK(!s_plan_active[0], "suspend must terminate the in-flight batch");
    control_final_desc_t final;
    bool got = s_control_final_q && xQueueReceive(s_control_final_q, &final, 0) == pdTRUE;
    CHECK(got && !final.success && final.error_code == 1007,
          "suspend-aborted batch must report error 1007");
}

/* 7) SPI/I2C fallback partition: engine (UART-only) vs bus_sync (SPI/I2C-only) */
static void test_engine_sync_task_fallback_partition(void)
{
    reset_all();
    add_uart_channel(0, 100);
    g_bus_ctx[1].initialized = true;
    g_bus_ctx[1].bus_type = BUS_TYPE_SPI;
    g_bus_ch[1] = 101;

    bus_cmd_t uart_sample = make_sample(100, 0, 11, 0);
    bus_cmd_t spi_sample = make_sample(101, 0, 12, 0);
    spi_sample.bus_type = BUS_TYPE_SPI;
    memcpy(spi_sample.tx_data, (const uint8_t[]){0xDE, 0xAD, 0x55}, 3);
    CHECK(bus_core_submit_sample(100, &uart_sample) == ESP_OK, "uart submit");
    CHECK(bus_core_submit_sample(101, &spi_sample) == ESP_OK, "spi submit");

    /* stream_only pass (bus_engine role in fallback mode): UART only. */
    engine_run_once(&g_rt, true, false);
    CHECK(g_tx_count == 1 && g_transact_count == 0,
          "stream_only pass must dispatch UART but never touch SPI");
    CHECK(bus_core_get_queued_sample() == 1, "SPI sample must remain queued");

    /* sync_only pass (bus_sync role): SPI/I2C only. */
    engine_run_once(&g_rt, false, true);
    CHECK(g_transact_count == 1, "sync_only pass must transact the SPI sample");
    CHECK(g_tx_count == 1, "sync_only pass must not dispatch UART");
    CHECK(g_last_transact_tx_len == 3 && g_last_transact_tx[0] == 0xDE &&
          g_last_transact_tx[2] == 0x55, "SPI transact payload preserved");
    CHECK(bus_core_get_queued_sample() == 0, "pool must be drained");
}

/* 8) legacy "no ctx" outcome: a command whose channel has no live bus context
 *    is completed with code 4 instead of lingering in the shared pool. */
static void test_engine_orphan_command_completes_with_no_ctx(void)
{
    reset_all();
    add_uart_channel(0, 100);

    bus_cmd_t unknown = make_write(999, 77, 0, false, CONTROL_SLOT_NONE);
    CHECK(bus_core_submit_control(999, &unknown) == ESP_OK, "orphan submit");

    engine_run_once(&g_rt, false, false);
    CHECK(bus_core_get_queued_control() == 0 && bus_core_get_queued_sample() == 0,
          "orphan command must be drained from the pool");
    write_rsp_desc_t wrsp;
    bool got = s_write_rsp_q && xQueueReceive(s_write_rsp_q, &wrsp, 0) == pdTRUE;
    CHECK(got && wrsp.request_id == 77 && !wrsp.success && wrsp.error_code == 4,
          "legacy no-ctx WriteRsp must carry request_id and code 4");
    CHECK(g_sched_errors >= 1, "no-ctx failure must report a channel error");
}

/* 9) heap state lifecycle: stop frees the pool/state, a later init allocates
 *    it again and the engine still works (no dangling/NULL state). */
static void test_engine_state_stop_frees_and_reallocates(void)
{
    reset_all();
    add_uart_channel(0, 100);
    bus_cmd_t sample = make_sample(100, 0, 11, 0);
    CHECK(bus_core_submit_sample(100, &sample) == ESP_OK, "precondition submit");
    CHECK(bus_core_get_queued_sample() == 1, "precondition queued");

    bus_core_stop();   /* frees s_cmd_pool / s_pending / s_chan (and report path) */
    CHECK(bus_core_get_queued_sample() == 0,
          "a stopped bus_core must report an empty pool (allocated fresh)");

    bus_core_stop();   /* idempotent stop on an already-freed state */
    report_path_init();
    CHECK(s_report_path_started, "fixture: report path restart");

    reset_all();
    add_uart_channel(0, 100);
    bus_cmd_t again = make_sample(100, 0, 12, 0);
    CHECK(bus_core_submit_sample(100, &again) == ESP_OK, "submit after re-init");
    engine_run_once(&g_rt, false, false);
    CHECK(g_tx_count == 1 && g_tx_capture[0][2] == 12,
          "engine must work after stop + re-allocation");
}

/* 10) scheduler_tick -> bus_core_submit_sample -> engine TX in one iteration */
static void sched_tick_submit_once(uint64_t now_us)
{
    (void)now_us;
    bus_cmd_t sample = make_sample(100, 0, 31, 0);
    (void)bus_core_submit_sample(100, &sample);
}

static void test_engine_scheduler_tick_submits_and_engine_tx(void)
{
    reset_all();
    add_uart_channel(0, 100);
    g_sched_tick_hook = sched_tick_submit_once;

    bus_engine_tick_once(&g_rt, false, false);
    CHECK(g_sched_tick_calls == 1, "engine iteration calls scheduler_tick once");
    CHECK(g_sched_last_now_us > 0, "scheduler_tick receives the engine microsecond clock");
    CHECK(g_tx_count == 1, "sample submitted from scheduler_tick is dispatched in the same pass");
    CHECK(g_tx_capture[0][2] == 31, "dispatched sample carries the scheduled template");
}

/* 10b) only the main bus_engine drives the scheduler; sync fallback does not */
static void test_engine_sync_task_does_not_tick_scheduler(void)
{
    reset_all();
    add_uart_channel(0, 100);

    bus_engine_tick_once(&g_rt, false, true);   /* bus_sync task role */
    CHECK(g_sched_tick_calls == 0,
          "spi_i2c_sync_task (sync_only) must not call scheduler_tick");

    bus_engine_tick_once(&g_rt, false, false);  /* main bus_engine role */
    CHECK(g_sched_tick_calls == 1,
          "main bus_engine (!sync_only) calls scheduler_tick");

    g_sched_next_due = 5;
    TickType_t main_wait = bus_engine_wait_ticks(&g_rt, false, false);
    TickType_t sync_wait = bus_engine_wait_ticks(&g_rt, false, true);
    CHECK(main_wait == 5, "main engine wait shrinks to scheduler next due");
    CHECK(sync_wait != 5 && sync_wait > 5,
          "sync fallback wait ignores scheduler next due");
}

/* 10c) bus_engine_wake must not notify the calling engine task itself */
static void test_engine_wake_skips_self(void)
{
    reset_all();
    TaskHandle_t saved_engine = s_engine_task_h;
    TaskHandle_t saved_sync = s_sync_task_h;
    s_sync_task_h = NULL;

    s_engine_task_h = (TaskHandle_t)0xE1;   /* != stub current task handle (1) */
    unsigned notifies = host_task_notify_give_calls;
    bus_engine_wake();
    CHECK(host_task_notify_give_calls == notifies + 1,
          "wake notifies the engine task when called from another task");

    s_engine_task_h = xTaskGetCurrentTaskHandle();
    notifies = host_task_notify_give_calls;
    bus_engine_wake();
    CHECK(host_task_notify_give_calls == notifies,
          "self-wake must not notify the calling bus_engine task");

    s_engine_task_h = saved_engine;
    s_sync_task_h = saved_sync;
}

/* 11) engine wait budget includes scheduler_next_due_ms (never sleeps past it) */
static void test_engine_wait_includes_scheduler_due(void)
{
    reset_all();
    add_uart_channel(0, 100);
    g_sched_next_due = 5;
    TickType_t wait = bus_engine_wait_ticks(&g_rt, false, false);
    CHECK(wait == 5, "wait must shrink to scheduler next due (5 ms)");

    g_sched_next_due = UINT32_MAX;
    wait = bus_engine_wait_ticks(&g_rt, false, false);
    CHECK(wait > 5 && wait <= 50,
          "without scheduler due the engine keeps its own <=50 ms budget");
}

/* 12) bus_core_start registers wake callback + stack watermark provider */
static void test_engine_registers_scheduler_hooks(void)
{
    reset_all();
    add_uart_channel(0, 100);
    bus_core_start(&g_rt);
    CHECK(g_sched_wake_cb != NULL, "bus_core_start registers scheduler wake callback");
    CHECK(g_sched_stack_provider != NULL, "bus_core_start registers stack watermark provider");
    CHECK(g_sched_submit_cb == bus_core_submit_sample,
          "pool sample submit callback registered");
    CHECK(g_sched_free_cb == bus_core_get_sample_free_slots,
          "pool free-slot callback registered");
    CHECK(g_sched_stack_provider() == 4096,
          "provider returns bus_engine stack watermark (host task stub)");

    TaskHandle_t saved_engine = s_engine_task_h;
    s_engine_task_h = (TaskHandle_t)0xE1;   /* force "other task" for wake check */
    unsigned notifies = host_task_notify_give_calls;
    g_sched_wake_cb();
    CHECK(host_task_notify_give_calls == notifies + 1,
          "scheduler wake callback notifies bus_engine");
    s_engine_task_h = saved_engine;

    bus_core_stop();
    CHECK(g_sched_wake_cb == NULL && g_sched_stack_provider == NULL,
          "bus_core_stop clears scheduler hooks");
    report_path_init();
}

int main(void)
{
    host_test_plan_reset();
    report_path_init();
    CHECK(s_report_path_started, "fixture: report path must start");

    test_engine_control_priority();
    test_engine_nonblocking_fence_and_timeout();
    test_engine_pool_reservation_via_api();
    test_engine_batch_success();
    test_engine_batch_timeout();
    test_engine_suspend_aborts_batch();
    test_engine_sync_task_fallback_partition();
    test_engine_orphan_command_completes_with_no_ctx();
    test_engine_state_stop_frees_and_reallocates();
    test_engine_scheduler_tick_submits_and_engine_tx();
    test_engine_sync_task_does_not_tick_scheduler();
    test_engine_wake_skips_self();
    test_engine_wait_includes_scheduler_due();
    test_engine_registers_scheduler_hooks();

    report_path_deinit();

    if (g_failures > 0) {
        fprintf(stderr, "\nbus_core_engine_tests: %d FAILURES\n", g_failures);
        return 1;
    }
    puts("bus_core_engine_tests: all tests passed");
    return 0;
}
