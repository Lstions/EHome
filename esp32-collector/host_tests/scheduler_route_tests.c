/*
 * Route and queue-metric tests for scheduler.c.
 *
 * This test includes scheduler.c directly to access the static functions
 * route_uart_port(), derive_uart_port(), queue_metric_index(),
 * and observe_queue_metrics().
 *
 * Coverage:
 *   1) route_uart_port returns leased port when uart_route callback is set
 *   2) route_uart_port falls back to derive_uart_port when no callback
 *   3) queue_metric_index returns correct index for U0/U1/U2/SPI/I2C
 *   4) observe_queue_metrics updates current_spaces and high_water_used
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <setjmp.h>

/* Host stubs */
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "driver/uart.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"

/* Config + hw_tables (for config_manifest_t, config_template_t, hw_derive_uart_port) */
#include "config_mgr.h"
#include "hw_tables.h"

/* Provide ESP_LOG and esp_err_to_name used by scheduler.c */
void host_test_log_record(char level, const char *tag, const char *format, ...) {
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err) {
    (void)err; return "ESP_OK";
}

/* ── Task/event-group hooks for scheduler.c (included below) ─────────
 * The resident scheduler task blocks on notifications and confirms parking
 * via an event-group bit. Host tests simulate that protocol through the
 * controllable wait hook and drive the loop one iteration at a time via
 * vTaskDelayUntil + longjmp. */
static bool s_auto_confirm;
static unsigned s_wait_calls;
static EventBits_t s_wait_entry_bits;

static EventBits_t scheduler_test_wait_hook(EventGroupHandle_t group, EventBits_t bits,
                                            int clear_on_exit, int wait_for_all,
                                            TickType_t wait_ticks)
{
    (void)group; (void)clear_on_exit; (void)wait_for_all; (void)wait_ticks;
    s_wait_calls++;
    s_wait_entry_bits = host_event_group_bits;
    if (!s_auto_confirm) return 0;
    host_event_group_bits |= bits;
    return bits;
}

static jmp_buf s_task_abort_jmp;
static bool s_task_abort_armed;
static unsigned s_delay_until_calls;
static TickType_t s_first_delay_wake_base;

static inline void vTaskDelayUntil(TickType_t *prev, TickType_t inc)
{
    s_delay_until_calls++;
    if (s_delay_until_calls == 1) s_first_delay_wake_base = *prev;
    *prev += inc;
    host_task_ticks += inc;
    if (s_task_abort_armed) longjmp(s_task_abort_jmp, 1);
}

/* ── config_mgr stubs ──────────────────────────────────────────────
 * scheduler.c calls config_mgr_get_manifest() (in scheduler_start) and
 * config_mgr_get_template() (in schedule_v1/v2_channel).  The template
 * lookup must return a real, sendable template so the command-level health
 * tests can drive schedule_v2_channel() to the enqueue branch.
 */
const config_manifest_t *config_mgr_get_manifest(void) { return NULL; }
const config_template_t *config_mgr_get_template(uint32_t id) {
    static config_template_t t;
    t.id = id;
    t.write_data[0] = 0x01;
    t.write_data[1] = 0x03;
    t.write_data_len = 2;
    t.read_length = 7;
    t.delay_ms = 0;
    return &t;
}

/* Now include scheduler.c to access static functions */
#include "../components/scheduler/scheduler.c"

/* scheduler.c（2026-10-05 起）在任务创建失败时会打印内存实况，用
 * free / largest-block / min-ever 区分"总量不够"与"碎片导致无连续块"。
 * 宿主机测试给出同名实现（与 esp_get_free_heap_size 的既有做法一致）：
 * 报恒定大值，使该诊断分支在测试中不因"内存不足"误触发。 */
size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 65536; }
size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return 32768; }
size_t esp_get_free_heap_size(void) { return 65536; }
size_t esp_get_minimum_free_heap_size(void) { return 32768; }

/* ── Test helpers ────────────────────────────────────────────────── */

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); \
        failures++; \
        return; \
    } \
} while (0)

/* Build a minimal UART channel config.
 * C6 UART0: TX=16 RX=17 → hw_derive_uart_port returns UART_NUM_0
 * C6 UART1: TX=20 RX=21 → hw_derive_uart_port returns UART_NUM_1
 */
static void make_uart_channel(config_channel_t *ch, uint32_t id,
                              int tx, int rx)
{
    memset(ch, 0, sizeof(*ch));
    ch->id = id;
    ch->bus_type = BUS_TYPE_UART;
    ch->enabled = true;
    ch->interval_ms = 5000;
    ch->bus_config[0] = (uint8_t)tx;
    ch->bus_config[1] = (uint8_t)rx;
    ch->bus_config_len = 2;
}

/* uart_route callback: returns a fixed leased port regardless of input */
static uart_port_t test_route_cb(void *ctx, uint32_t channel_id)
{
    (void)channel_id;
    /* ctx carries the port to return */
    return (uart_port_t)(intptr_t)ctx;
}

/* ── Reset scheduler state between tests ───────────────────────────
 * scheduler_init() parks the resident task and clears s_channels, queue
 * metrics and s_min_queue_spaces, but deliberately does not clear s_queues.
 * We install the host callbacks first, call init, then zero s_queues here.
 */
static void reset_scheduler_state(void)
{
    s_auto_confirm = true;
    s_wait_calls = 0;
    s_wait_entry_bits = 0;
    host_event_group_bits = 0;
    host_event_group_use_bits = true;
    host_event_group_wait_hook = scheduler_test_wait_hook;
    host_task_notify_give_calls = 0;
    host_task_delete_calls = 0;
    host_task_notify_take_hook = NULL;
    host_task_notify_give_hook = NULL;
    host_task_ticks = 0;
    s_delay_until_calls = 0;
    s_first_delay_wake_base = 0;
    s_task_abort_armed = false;
    scheduler_init();
    /* These are file-static and we include scheduler.c directly. */
    memset(&s_queues, 0, sizeof(s_queues));
    memset(&s_queue_metrics, 0, sizeof(s_queue_metrics));
    scheduler_set_sample_submit(NULL, NULL);
}

/* ── Test cases ──────────────────────────────────────────────────── */

/*
 * 1) route_uart_port returns leased port when uart_route callback is set.
 *    Set s_queues.uart_route to a callback that returns UART_NUM_1,
 *    then verify route_uart_port() returns UART_NUM_1 even for a channel
 *    whose pins map to UART_NUM_0.
 */
static void test_route_uart_port_returns_leased(void)
{
    reset_scheduler_state();

    config_channel_t ch;
    /* UART0 pins (TX=16, RX=17) → derive would give UART_NUM_0 */
    make_uart_channel(&ch, 42, 16, 17);

    /* Install a route callback that leases UART_NUM_1 */
    s_queues.uart_route = test_route_cb;
    s_queues.route_ctx  = (void *)(intptr_t)UART_NUM_1;

    uart_port_t port = route_uart_port(&ch);
    CHECK(port == UART_NUM_1, "route should return leased UART_NUM_1");
}

/*
 * 2) route_uart_port falls back to derive_uart_port when no callback.
 *    With uart_route == NULL, route_uart_port() must call derive_uart_port()
 *    which uses hw_derive_uart_port() on the pin pair.
 *    C6 UART0 pins (16,17) → UART_NUM_0
 *    C6 UART1 pins (20,21) → UART_NUM_1
 */
static void test_route_uart_port_falls_back_to_derive(void)
{
    reset_scheduler_state();

    /* No uart_route callback set (NULL) */

    config_channel_t ch0;
    make_uart_channel(&ch0, 1, 16, 17);  /* C6 UART0 pins */
    uart_port_t port0 = route_uart_port(&ch0);
    CHECK(port0 == UART_NUM_0, "derive should map (16,17)→UART0");

    config_channel_t ch1;
    make_uart_channel(&ch1, 2, 20, 21);  /* C6 UART1 pins */
    uart_port_t port1 = route_uart_port(&ch1);
    CHECK(port1 == UART_NUM_1, "derive should map (20,21)→UART1");
}

/*
 * 2b) route_uart_port with NULL channel should not crash (derives from NULL
 *     would segfault, but route_uart_port checks ch first).  Actually
 *     route_uart_port does `if (ch && s_queues.uart_route)` — if ch is NULL
 *     it skips to derive_uart_port(ch) which would deref ch.  So NULL ch
 *     is UB.  Skip this case.
 */

/*
 * 2c) route_uart_port falls back when callback returns invalid port
 *     (e.g., UART_NUM_MAX).  The guard `leased >= UART_NUM_0 && leased < UART_NUM_MAX`
 *     should reject it and fall through to derive_uart_port.
 */
static void test_route_uart_port_rejects_invalid_lease(void)
{
    reset_scheduler_state();

    config_channel_t ch;
    make_uart_channel(&ch, 5, 16, 17);  /* pins → UART_NUM_0 */

    /* Callback returns UART_NUM_MAX (invalid) */
    s_queues.uart_route = test_route_cb;
    s_queues.route_ctx  = (void *)(intptr_t)UART_NUM_MAX;

    uart_port_t port = route_uart_port(&ch);
    CHECK(port == UART_NUM_0, "invalid lease should fall back to derive→UART0");
}

/*
 * 3) queue_metric_index returns correct index for U0/U1/U2/SPI/I2C.
 *    SCHED_Q_UART0=0, SCHED_Q_UART1=1, SCHED_Q_UART2=2, SCHED_Q_SPI=3, SCHED_Q_I2C=4
 */
static void test_queue_metric_index_uart0(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type  = BUS_TYPE_UART;
    cmd.uart_port = UART_NUM_0;

    int idx = queue_metric_index(&cmd);
    CHECK(idx == 0, "UART0 → index 0");
}

static void test_queue_metric_index_uart1(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type  = BUS_TYPE_UART;
    cmd.uart_port = UART_NUM_1;

    int idx = queue_metric_index(&cmd);
    CHECK(idx == 1, "UART1 → index 1");
}

static void test_queue_metric_index_uart2(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type  = BUS_TYPE_UART;
    cmd.uart_port = UART_NUM_2;

    int idx = queue_metric_index(&cmd);
    CHECK(idx == 2, "UART2 → index 2");
}

static void test_queue_metric_index_spi(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type = BUS_TYPE_SPI;

    int idx = queue_metric_index(&cmd);
    CHECK(idx == 3, "SPI → index 3");
}

static void test_queue_metric_index_i2c(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type = BUS_TYPE_I2C;

    int idx = queue_metric_index(&cmd);
    CHECK(idx == 4, "I2C → index 4");
}

static void test_queue_metric_index_null_cmd(void)
{
    int idx = queue_metric_index(NULL);
    CHECK(idx == -1, "NULL cmd → -1");
}

static void test_queue_metric_index_unknown_uart_port(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type  = BUS_TYPE_UART;
    cmd.uart_port = 99;  /* invalid port */

    int idx = queue_metric_index(&cmd);
    CHECK(idx == -1, "unknown UART port → -1");
}

static void test_queue_metric_index_unknown_bus_type(void)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.bus_type = 0;  /* invalid */

    int idx = queue_metric_index(&cmd);
    CHECK(idx == -1, "unknown bus type → -1");
}

/*
 * 4) observe_queue_metrics updates current_spaces and high_water_used.
 *
 * Create real queues (xQueueCreate from stub), install them into s_queues,
 * fill some items, call observe_queue_metrics(), then verify:
 *   - current_spaces[i] matches uxQueueSpacesAvailable(queue)
 *   - high_water_used[i] reflects capacity - spaces (monotonically increasing)
 */
static void test_observe_queue_metrics_updates_spaces_and_high_water(void)
{
    reset_scheduler_state();

    /* Create 5 queues with known capacities.
     * queue_metric_capacity(): SPI/I2C → 8, UART0/1/2 → 16.
     * CMD_QUEUE_DEPTH = 16 (used by queue_spaces_or_depth for NULL queues).
     * We create real queues matching those capacities. */
    QueueHandle_t q_uart0 = xQueueCreate(16, sizeof(bus_cmd_t));
    QueueHandle_t q_uart1 = xQueueCreate(16, sizeof(bus_cmd_t));
    QueueHandle_t q_uart2 = xQueueCreate(16, sizeof(bus_cmd_t));
    QueueHandle_t q_spi   = xQueueCreate(8,  sizeof(bus_cmd_t));
    QueueHandle_t q_i2c   = xQueueCreate(8,  sizeof(bus_cmd_t));

    CHECK(q_uart0 != NULL, "xQueueCreate uart0 failed");
    CHECK(q_uart1 != NULL, "xQueueCreate uart1 failed");
    CHECK(q_uart2 != NULL, "xQueueCreate uart2 failed");
    CHECK(q_spi   != NULL, "xQueueCreate spi failed");
    CHECK(q_i2c   != NULL, "xQueueCreate i2c failed");

    s_queues.uart0_cmd_queue = q_uart0;
    s_queues.uart1_cmd_queue = q_uart1;
    s_queues.uart2_cmd_queue = q_uart2;
    s_queues.spi_cmd_queue   = q_spi;
    s_queues.i2c_cmd_queue   = q_i2c;

    /* Fill 4 items into uart0 (capacity 16 → spaces=12, used=4)
     * Fill 2 items into spi   (capacity 8  → spaces=6,  used=2) */
    bus_cmd_t dummy;
    memset(&dummy, 0, sizeof(dummy));
    for (int i = 0; i < 4; i++) xQueueSend(q_uart0, &dummy, 0);
    for (int i = 0; i < 2; i++) xQueueSend(q_spi,   &dummy, 0);

    /* First call: should set current_spaces and high_water_used */
    observe_queue_metrics();

    /* Verify current_spaces */
    CHECK(s_queue_metrics.current_spaces[0] == 12, "uart0 spaces should be 12");
    CHECK(s_queue_metrics.current_spaces[1] == 16, "uart1 spaces should be 16 (empty)");
    CHECK(s_queue_metrics.current_spaces[2] == 16, "uart2 spaces should be 16 (empty)");
    CHECK(s_queue_metrics.current_spaces[3] == 6,  "spi spaces should be 6");
    CHECK(s_queue_metrics.current_spaces[4] == 8,  "i2c spaces should be 8 (empty)");

    /* Verify high_water_used (capacity - spaces) */
    CHECK(s_queue_metrics.high_water_used[0] == 4, "uart0 high_water should be 4");
    CHECK(s_queue_metrics.high_water_used[1] == 0, "uart1 high_water should be 0");
    CHECK(s_queue_metrics.high_water_used[2] == 0, "uart2 high_water should be 0");
    CHECK(s_queue_metrics.high_water_used[3] == 2, "spi high_water should be 2");
    CHECK(s_queue_metrics.high_water_used[4] == 0, "i2c high_water should be 0");

    /* Add more items to uart0 (now 6 total → spaces=10, used=6)
     * high_water should increase to 6, not stay at 4 */
    for (int i = 0; i < 2; i++) xQueueSend(q_uart0, &dummy, 0);
    observe_queue_metrics();

    CHECK(s_queue_metrics.current_spaces[0] == 10, "uart0 spaces should be 10 after 6 items");
    CHECK(s_queue_metrics.high_water_used[0] == 6, "uart0 high_water should increase to 6");

    /* Drain some items from uart0 (back to 4 items → spaces=12, used=4)
     * high_water should remain at 6 (monotonic — only increases) */
    bus_cmd_t recv;
    xQueueReceive(q_uart0, &recv, 0);
    xQueueReceive(q_uart0, &recv, 0);
    observe_queue_metrics();

    CHECK(s_queue_metrics.current_spaces[0] == 12, "uart0 spaces should return to 12");
    CHECK(s_queue_metrics.high_water_used[0] == 6, "uart0 high_water should remain 6 (monotonic)");

    /* Cleanup */
    vQueueDelete(q_uart0);
    vQueueDelete(q_uart1);
    vQueueDelete(q_uart2);
    vQueueDelete(q_spi);
    vQueueDelete(q_i2c);
}

/* =====================================================================
 * 7) Command-level health counter (defect 2, statistics ownership)
 * =====================================================================
 *
 * handler_data.c publishes sched_command_t.error_count as EdgeDeviceHealth.
 * Before the fix an RX timeout only bumped the CHANNEL-level counter, and a
 * successful enqueue cleared the command counter, so a device that never
 * answered kept reporting error_code == 0 for 7 days.
 */

/* Fixture edge-device id: command identity is
 * (channel, edge_device, template, index) -- command_index alone is unique
 * only within one device, so the device id must take part in every lookup. */
#define EDGE_ID 7

/* Build a v2 channel with one edge device / one command, wired into the
 * scheduler so the reported command state exists. */
static void make_v2_channel(uint32_t channel_id, uint32_t template_id,
                            uint32_t interval_ms)
{
    config_channel_t ch;
    memset(&ch, 0, sizeof(ch));
    ch.id = channel_id;
    ch.bus_type = BUS_TYPE_UART;
    ch.enabled = true;
    ch.interval_ms = interval_ms;
    ch.bus_config[0] = 16;   /* C6 UART0 TX */
    ch.bus_config[1] = 17;   /* C6 UART0 RX */
    ch.bus_config_len = 2;
    ch.edge_device_count = 1;
    ch.edge_devices[0].edge_device_id = EDGE_ID;
    ch.edge_devices[0].hardware_id = EDGE_ID;
    ch.edge_devices[0].command_count = 1;
    /* 2026-10-21：config_edge_device_t.commands 自 2026-10-15 起是**按需分配的指针**
     * （改前是内联数组）。此处以前直接写 commands[0] 而没分配 ⇒ 空指针写 ⇒
     * CI 的 Firmware (host tests) 里 scheduler_route_tests 段错误（实测 SIGSEGV）。
     * 夹具给静态存储即可：scheduler_add_channel 只在本调用内读这份 config。 */
    static config_command_t fixture_cmds[1];
    memset(fixture_cmds, 0, sizeof(fixture_cmds));
    ch.edge_devices[0].commands = fixture_cmds;
    ch.edge_devices[0].commands[0].template_id = template_id;
    ch.edge_devices[0].commands[0].interval_ms = interval_ms;
    ch.edge_devices[0].commands[0].enabled = true;
    CHECK(scheduler_add_channel(&ch) == SCHED_OK, "fixture: add_channel must succeed");
}

/* Locate the reported command slot for (channel, template, index). */
static sched_command_t *reported_command(uint32_t channel_id,
                                         uint32_t edge_device_id,
                                         uint32_t template_id, uint8_t index)
{
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        if (s_channels[i].active && s_channels[i].config.id == channel_id) {
            for (int ed = 0; ed < s_channels[i].edge_device_count; ed++) {
                sched_edge_device_t *dev = &s_channels[i].edge_devices[ed];
                if (dev->edge_device_id != edge_device_id) continue;
                if (index < dev->command_count &&
                    dev->commands[index].template_id == template_id)
                    return &dev->commands[index];
            }
        }
    }
    return NULL;
}

/* An RX timeout must move the counter the server reads, on the exact command
 * identified by (channel_id, template_id, command_index). */
static void test_command_outcome_error_targets_reported_counter(void)
{
    reset_scheduler_state();
    make_v2_channel(100, 11, 5000);

    sched_command_t *cmd = reported_command(100, EDGE_ID, 11, 0);
    CHECK(cmd != NULL, "fixture: the v2 command must exist");
    CHECK(cmd->error_count == 0, "fixture: a fresh command starts healthy");

    bool hit = scheduler_notify_command_outcome(100, EDGE_ID, 11, 0, false);
    CHECK(hit, "the per-command slot must be found for (ch,template,index)");
    CHECK(cmd->error_count == 1,
          "an RX timeout must increment the REPORTED command error_count");

    /* A silent sensor must keep climbing: no reset happens elsewhere. */
    (void)scheduler_notify_command_outcome(100, EDGE_ID, 11, 0, false);
    (void)scheduler_notify_command_outcome(100, EDGE_ID, 11, 0, false);
    CHECK(cmd->error_count == 3,
          "consecutive timeouts must accumulate (server sees comm_status=FAULT)");

    /* An observed successful completion is the only thing that clears it. */
    (void)scheduler_notify_command_outcome(100, EDGE_ID, 11, 0, true);
    CHECK(cmd->error_count == 0,
          "a complete response must clear the reported command error_count");
}

/* The wrong command must not be touched, and an unknown template must not
 * silently count against an arbitrary slot. */
static void test_command_outcome_error_is_precisely_addressed(void)
{
    reset_scheduler_state();
    make_v2_channel(100, 11, 5000);

    bool hit = scheduler_notify_command_outcome(100, EDGE_ID, 999, 0, false);
    CHECK(!hit, "an unknown template_id must not match a command slot");
    CHECK(reported_command(100, EDGE_ID, 11, 0)->error_count == 0,
          "an unknown template must not move an unrelated command");

    hit = scheduler_notify_command_outcome(100, EDGE_ID, 11, 2, false);
    CHECK(!hit, "an out-of-range command_index must not match");

    hit = scheduler_notify_command_outcome(4242, EDGE_ID, 11, 0, false);
    CHECK(!hit, "an unknown channel_id must not match");

    /* edge_device_id must take part in matching.  command_index is unique only
     * *within* one device, so without it a second device on the same channel
     * that happens to share (template_id, command_index) would be charged with
     * the first device's timeout, and the server would name the wrong device. */
    hit = scheduler_notify_command_outcome(100, 999, 11, 0, false);
    CHECK(!hit, "an unknown edge_device_id must not match");
    CHECK(reported_command(100, EDGE_ID, 11, 0)->error_count == 0,
          "a foreign edge_device_id must not move this device's command");

    hit = scheduler_notify_command_outcome(100, 0, 11, 0, false);
    CHECK(!hit, "edge_device_id 0 means 'not addressable' and must not match");
}

/* Two edge devices on ONE channel sharing (template_id, command_index) must be
 * tracked independently.  This is the exact shape the (channel,template,index)
 * key could not distinguish: device 8's timeout must not be reported as
 * device 7's fault, or vice versa. */
static void test_command_outcome_separates_devices_on_same_channel(void)
{
    reset_scheduler_state();

    config_channel_t ch;
    memset(&ch, 0, sizeof(ch));
    ch.id = 100;
    ch.bus_type = BUS_TYPE_UART;
    ch.enabled = true;
    ch.interval_ms = 5000;
    ch.edge_device_count = 2;
    static config_command_t fixture_cmds[2][1];
    memset(fixture_cmds, 0, sizeof(fixture_cmds));
    for (int d = 0; d < 2; d++) {
        ch.edge_devices[d].edge_device_id = (uint32_t)(EDGE_ID + d); /* 7, 8 */
        ch.edge_devices[d].hardware_id = (uint32_t)(EDGE_ID + d);
        ch.edge_devices[d].command_count = 1;
        /* 同上：commands 是动态指针，夹具必须给每台设备一块静态存储。 */
        ch.edge_devices[d].commands = fixture_cmds[d];
        /* Same template_id AND same command_index on both devices. */
        ch.edge_devices[d].commands[0].template_id = 11;
        ch.edge_devices[d].commands[0].interval_ms = 5000;
        ch.edge_devices[d].commands[0].enabled = true;
    }
    CHECK(scheduler_add_channel(&ch) == SCHED_OK, "fixture: two-device channel");

    /* Only device 8 times out. */
    bool hit = scheduler_notify_command_outcome(100, 8, 11, 0, false);
    CHECK(hit, "device 8's command must be addressable");

    sched_command_t *dev8 = reported_command(100, 8, 11, 0);
    sched_command_t *dev7 = reported_command(100, 7, 11, 0);
    CHECK(dev8 != NULL && dev7 != NULL, "fixture: both command slots exist");
    CHECK(dev8->error_count == 1,
          "the timed-out device (8) must carry the error");
    CHECK(dev7->error_count == 0,
          "the innocent device (7) must NOT be charged with device 8's timeout");
}

/* Regression for the enqueue-clears-error defect: schedule_v2_channel used to
 * zero error_count on every successful enqueue.  A full queue must still be
 * able to raise the counter, and a successful enqueue must NOT clear it.
 *
 * This is a source-level guarantee: the scheduler task loop is not driven on
 * the host, so instead of faking a tick we assert the invariant that the
 * enqueue-success branch no longer resets the reported counter. */
static void test_enqueue_success_does_not_clear_error_count(void)
{
    reset_scheduler_state();
    make_v2_channel(100, 11, 5000);

    sched_command_t *cmd = reported_command(100, EDGE_ID, 11, 0);
    CHECK(cmd != NULL, "fixture: the v2 command must exist");
    cmd->error_count = 4;

    /* Drive the real scheduling body with an available queue.  The queue is
     * present and has space, so the enqueue succeeds -- the branch that used
     * to clear error_count. */
    QueueHandle_t q_uart0 = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q_uart0 != NULL, "fixture: uart0 queue must be creatable");
    s_queues.uart0_cmd_queue = q_uart0;

    uint32_t total_samples = 0, queue_full = 0;
    /* interval_ms = 0 so the independent-timing gate always passes. */
    s_channels[0].edge_devices[0].commands[0].interval_ms = 0;
    s_channels[0].edge_devices[0].commands[0].last_run_ms = 0;

    schedule_v2_channel(&s_channels[0], 1000, false, &total_samples, &queue_full);

    CHECK(total_samples == 1, "fixture: the sample must have been enqueued");
    CHECK(cmd->error_count == 4,
          "a successful enqueue must NOT clear the reported error_count "
          "(enqueue success is not channel health)");

    vQueueDelete(q_uart0);
    s_queues.uart0_cmd_queue = NULL;
}


/*
 * 4c) D-07 调用点回归（2026-10-06）：【本机队列满】不得计进设备健康计数。
 *
 * 为什么需要这条：sched_command_t.error_count 是服务端读的【唯一】健康量
 * （handler_data.c 映射成 comm_status：>=3 -> FAULT，>0 -> TIMEOUT）。
 * 旧代码在队列满时也把它 +1 => 100 Hz 下必然发生的队列满
 * （L-01c 实测 full=577~589）会被上报成"现场传感器故障"。
 *
 * 这条测的是【调用点】而不是纯函数 —— 变异自证时发现：
 * 只测 scheduler_health.c 的话，把 scheduler.c 改回 error_count++ 没有测试会红。
 * 与 L-02 的教训同型：纯函数测试不能证明调用点用对了。
 */
static void test_queue_full_does_not_bump_device_health(void)
{
    reset_scheduler_state();
    make_v2_channel(100, 11, 5000);

    sched_command_t *cmd = reported_command(100, EDGE_ID, 11, 0);
    CHECK(cmd != NULL, "fixture: the v2 command must exist");
    cmd->error_count = 0;
    cmd->queue_full_count = 0;

    /* 造一个【已满】的队列：深度 1 且填满 => spaces(0) <= RESERVE(2)
     * => 走 scheduler.c 的"队列满"分支。 */
    QueueHandle_t q = xQueueCreate(1, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture: queue must be creatable");
    s_queues.uart0_cmd_queue = q;
    bus_cmd_t filler;
    memset(&filler, 0, sizeof(filler));
    CHECK(xQueueSend(q, &filler, 0) == pdTRUE, "fixture: queue must be full");

    s_channels[0].edge_devices[0].commands[0].interval_ms = 0;
    s_channels[0].edge_devices[0].commands[0].last_run_ms = 0;

    uint32_t total_samples = 0, queue_full = 0;
    schedule_v2_channel(&s_channels[0], 1000, false, &total_samples, &queue_full);

    CHECK(queue_full == 1, "the queue-full path must be taken");
    CHECK(total_samples == 0, "nothing may be enqueued into a full queue");
    CHECK(cmd->queue_full_count == 1,
          "local backpressure must have its OWN counter (observable, not silent)");
    CHECK(cmd->error_count == 0,
          "D-07: a full LOCAL queue must NOT increment the device health counter -- "
          "the server reads it as sensor TIMEOUT/FAULT and would dispatch field "
          "maintenance for a sensor that is not broken");

    /* 再压几次也不能爬到 FAULT 阈值(3) */
    for (int i = 0; i < 10; i++) {
        s_channels[0].edge_devices[0].commands[0].last_run_ms = 0;
        schedule_v2_channel(&s_channels[0], 1000 + (uint32_t)i, false, &total_samples, &queue_full);
    }
    CHECK(cmd->error_count == 0,
          "repeated local backpressure must never reach the FAULT threshold (3)");
    CHECK(cmd->queue_full_count == 11, "every rejection must be counted");

    /* 对照：设备层面的失败【仍然】要推动健康计数（不能为了修 D-07 把这条路也堵死） */
    scheduler_notify_command_outcome(100, EDGE_ID, 11, 0, false);
    CHECK(cmd->error_count == 1,
          "a real device failure must still increment the reported health counter");

    vQueueDelete(q);
    s_queues.uart0_cmd_queue = NULL;
}

/*
 * 4b) observe_queue_metrics with NULL queues: queue_spaces_or_depth returns
 *     CMD_QUEUE_DEPTH (16) for NULL queues, so used = capacity - 16.
 *     For UART (cap=16): used = 16-16 = 0.
 *     For SPI/I2C (cap=8): spaces=16 > capacity=8, so used = 0 (clamped).
 */
static void test_observe_queue_metrics_null_queues(void)
{
    reset_scheduler_state();
    /* All queues NULL */

    observe_queue_metrics();

    /* NULL queue → queue_spaces_or_depth returns CMD_QUEUE_DEPTH=16.
     * capacity for UART = 16, so used = 16-16 = 0.
     * capacity for SPI/I2C = 8, spaces=16 > 8, so used = 0 (clamped). */
    CHECK(s_queue_metrics.current_spaces[0] == 16, "NULL uart0 → spaces=CMD_QUEUE_DEPTH");
    CHECK(s_queue_metrics.current_spaces[3] == 16, "NULL spi → spaces=CMD_QUEUE_DEPTH");
    CHECK(s_queue_metrics.high_water_used[0] == 0, "NULL uart0 → used=0");
    CHECK(s_queue_metrics.high_water_used[3] == 0, "NULL spi → used=0 (clamped)");
}

/* =====================================================================
 * 5) scheduler_get_queue_metrics — public API snapshot
 * ===================================================================== */
static void test_get_queue_metrics_snapshot(void)
{
    reset_scheduler_state();

    /* After init, all metrics should be zero */
    scheduler_queue_metrics_t out;
    memset(&out, 0xFF, sizeof(out));
    scheduler_get_queue_metrics(&out);
    for (int i = 0; i < SCHED_QUEUE_METRIC_COUNT; i++) {
        CHECK(out.current_spaces[i] == 0, "init: current_spaces should be 0");
        CHECK(out.high_water_used[i] == 0, "init: high_water_used should be 0");
        CHECK(out.sample_skipped[i] == 0, "init: sample_skipped should be 0");
        CHECK(out.sample_rejected[i] == 0, "init: sample_rejected should be 0");
    }

    /* NULL out → no crash */
    scheduler_get_queue_metrics(NULL);
    CHECK(1, "NULL out should not crash");
}

static void test_get_queue_metrics_reflects_internal_state(void)
{
    reset_scheduler_state();

    /* Manually set internal metrics, verify public API copies them */
    s_queue_metrics.current_spaces[0] = 12;
    s_queue_metrics.high_water_used[0] = 4;
    s_queue_metrics.sample_skipped[2] = 7;
    s_queue_metrics.sample_rejected[3] = 3;

    scheduler_queue_metrics_t out;
    scheduler_get_queue_metrics(&out);
    CHECK(out.current_spaces[0] == 12, "should copy current_spaces");
    CHECK(out.high_water_used[0] == 4, "should copy high_water_used");
    CHECK(out.sample_skipped[2] == 7, "should copy sample_skipped");
    CHECK(out.sample_rejected[3] == 3, "should copy sample_rejected");
    CHECK(out.current_spaces[1] == 0, "untouched fields should be 0");
}

/* =====================================================================
 * 6) sample_skipped / sample_rejected counters
 * ===================================================================== */
static void test_sample_skip_and_reject_counters(void)
{
    reset_scheduler_state();

    /* Simulate what schedule_v2_channel does on backpressure */
    s_queue_metrics.sample_skipped[0]++;
    s_queue_metrics.sample_skipped[0]++;
    s_queue_metrics.sample_rejected[1]++;

    scheduler_queue_metrics_t out;
    scheduler_get_queue_metrics(&out);
    CHECK(out.sample_skipped[0] == 2, "uart0 skipped should be 2");
    CHECK(out.sample_skipped[1] == 0, "uart1 skipped should be 0");
    CHECK(out.sample_rejected[1] == 1, "uart1 rejected should be 1");
    CHECK(out.sample_rejected[0] == 0, "uart0 rejected should be 0");
}

/* ── Lifecycle: resident task, handshake, prepare/activate/pause/resume ── */

static void make_manifest_with_channel(config_manifest_t *manifest, uint32_t channel_id)
{
    memset(manifest, 0, sizeof(*manifest));
    manifest->channel_count = 1;
    config_channel_t *ch = &manifest->channels[0];
    ch->id = channel_id;
    ch->bus_type = BUS_TYPE_UART;
    ch->enabled = true;
    ch->interval_ms = 5000;
    ch->bus_config[0] = 16;
    ch->bus_config[1] = 17;
    ch->bus_config_len = 2;
}

static void test_init_is_idempotent_and_keeps_single_task(void)
{
    reset_scheduler_state();
    CHECK(s_task_handle != NULL, "init must create the resident scheduler task");
    CHECK(host_task_create_static_pinned_calls == 1,
          "scheduler task must be created exactly once");
    TaskHandle_t handle = s_task_handle;

    scheduler_init();
    scheduler_init();
    CHECK(host_task_create_static_pinned_calls == 1,
          "repeated init must not create another static TCB");
    CHECK(s_task_handle == handle, "permanent task handle must survive init");
    CHECK(!s_running && !s_prepared && s_stopped_confirmed,
          "init leaves the task parked and unprepared");
    CHECK(host_task_delete_calls == 0, "init must never delete the task");

    /* Re-init while running parks the existing task instead of recreating it. */
    QueueHandle_t q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture queue");
    scheduler_queues_t qs = {0};
    qs.uart0_cmd_queue = q;
    config_manifest_t manifest;
    make_manifest_with_channel(&manifest, 3);
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK, "prepare for re-init test");
    scheduler_activate();
    scheduler_init();
    CHECK(!s_running && !s_prepared && s_stopped_confirmed,
          "re-init stops and clears state");
    CHECK(scheduler_get_channel_count() == 0, "re-init clears channels");
    CHECK(host_task_create_static_pinned_calls == 1,
          "re-init must not create another TCB");
    CHECK(s_task_handle == handle, "re-init keeps the permanent handle");
    vQueueDelete(q);
}

static void test_prepare_activate_stop_handshake(void)
{
    reset_scheduler_state();
    QueueHandle_t q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture queue");
    scheduler_queues_t qs = {0};
    qs.uart0_cmd_queue = q;
    config_manifest_t manifest;
    make_manifest_with_channel(&manifest, 7);

    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK,
          "prepare succeeds on parked task");
    CHECK(s_prepared && !s_running && s_stopped_confirmed,
          "prepare sets prepared without running");
    CHECK(scheduler_get_channel_count() == 1, "prepared channel is active");
    CHECK(host_task_create_static_pinned_calls == 1,
          "prepare must not create a task");
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_ERR_DUPLICATE,
          "prepare while already prepared is DUPLICATE");

    unsigned notifies = host_task_notify_give_calls;
    scheduler_activate();
    CHECK(s_running && !s_stopped_confirmed,
          "activate publishes RUNNING and clears confirmation");
    CHECK(host_task_notify_give_calls == notifies + 1,
          "activate wakes the resident task");
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_ERR_BUS,
          "prepare while running returns BUS");
    scheduler_activate();
    CHECK(host_task_notify_give_calls == notifies + 1,
          "second activate while running is a no-op");

    CHECK(scheduler_stop() == SCHED_OK, "stop handshake succeeds");
    CHECK(!s_running && !s_prepared && s_stopped_confirmed,
          "stop clears prepared and confirms parking");
    CHECK(scheduler_get_channel_count() == 0,
          "stop clears channel active flags");
    CHECK(s_task_handle != NULL && host_task_delete_calls == 0,
          "stop must not delete the resident task");
    CHECK((s_wait_entry_bits & SCHED_TASK_STOPPED_BIT) == 0,
          "stop clears the confirmation bit before waiting");
    CHECK(host_task_create_static_pinned_calls == 1,
          "stop must not recreate the task");

    /* Stop on an already-confirmed parked task still clears prepared/channels. */
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK,
          "prepare after stop succeeds");
    CHECK(s_prepared && scheduler_get_channel_count() == 1,
          "prepared channels active");
    unsigned waits = s_wait_calls;
    notifies = host_task_notify_give_calls;
    CHECK(scheduler_stop() == SCHED_OK, "stop on parked task returns OK");
    CHECK(s_wait_calls == waits && host_task_notify_give_calls == notifies,
          "confirmed parked stop skips handshake");
    CHECK(!s_prepared && scheduler_get_channel_count() == 0 &&
          s_stopped_confirmed,
          "confirmed parked stop clears prepared and channels");

    /* A stale confirmation bit must not satisfy a new stop after activate. */
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK, "re-prepare");
    host_event_group_bits |= SCHED_TASK_STOPPED_BIT;
    scheduler_activate();
    CHECK(scheduler_stop() == SCHED_OK, "stop after stale bit succeeds");
    CHECK((s_wait_entry_bits & SCHED_TASK_STOPPED_BIT) == 0,
          "stop clears stale confirmation before waiting");
    vQueueDelete(q);
}

static void test_stop_timeout_keeps_task_retryable(void)
{
    reset_scheduler_state();
    QueueHandle_t q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture queue");
    scheduler_queues_t qs = {0};
    qs.uart0_cmd_queue = q;
    config_manifest_t manifest;
    make_manifest_with_channel(&manifest, 9);

    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK, "prepare");
    scheduler_activate();
    s_auto_confirm = false;
    unsigned notifies = host_task_notify_give_calls;
    CHECK(scheduler_stop() == SCHED_ERR_BUS,
          "unconfirmed stop times out with SCHED_ERR_BUS");
    CHECK(host_task_notify_give_calls == notifies + 1,
          "stop notified the task once");
    CHECK(!s_running && !s_stopped_confirmed,
          "timeout leaves stop unconfirmed");
    CHECK(s_prepared, "timeout preserves channels and prepared state");
    CHECK(s_task_handle != NULL && host_task_delete_calls == 0,
          "timeout must not delete the task");
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_ERR_BUS,
          "prepare rejected until stop is confirmed");

    s_auto_confirm = true;
    CHECK(scheduler_stop() == SCHED_OK, "stop retry succeeds");
    CHECK(!s_prepared && s_stopped_confirmed &&
          scheduler_get_channel_count() == 0,
          "confirmed retry clears prepared and channels");
    vQueueDelete(q);
}

static void test_pause_resume_contract_and_paused_transaction(void)
{
    reset_scheduler_state();
    QueueHandle_t q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture queue");
    scheduler_queues_t qs = {0};
    qs.uart0_cmd_queue = q;
    config_manifest_t manifest;
    make_manifest_with_channel(&manifest, 11);

    CHECK(scheduler_pause() == SCHED_ERR_INVALID, "pause when not running is INVALID");
    CHECK(scheduler_resume(NULL) == SCHED_ERR_INVALID,
          "resume before prepare is INVALID");
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK, "prepare");
    scheduler_activate();
    CHECK(scheduler_pause() == SCHED_OK, "pause while running succeeds");
    CHECK(!s_running && s_stopped_confirmed && s_prepared,
          "pause keeps prepared state and confirms parking");
    CHECK(scheduler_get_channel_count() == 1,
          "pause preserves channel active flags");
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_ERR_DUPLICATE,
          "prepare while paused is DUPLICATE");

    unsigned notifies = host_task_notify_give_calls;
    CHECK(scheduler_resume(&qs) == SCHED_OK, "resume after pause succeeds");
    CHECK(s_running && !s_stopped_confirmed, "resume publishes RUNNING");
    CHECK(host_task_notify_give_calls == notifies + 1,
          "resume wakes the resident task");
    CHECK(scheduler_resume(&qs) == SCHED_ERR_DUPLICATE,
          "resume while running is DUPLICATE");

    CHECK(scheduler_pause() == SCHED_OK, "pause again");
    scheduler_queues_t empty = {0};
    CHECK(scheduler_resume(&empty) == SCHED_ERR_INVALID,
          "resume with all-NULL queues is INVALID");
    CHECK(scheduler_resume(NULL) == SCHED_OK,
          "resume with NULL queues reuses existing queues");
    CHECK(s_running, "resumed task is running");

    /* Paused state entering a config transaction: stop clears prepared and
     * channels without a handshake because the task is confirmed parked. */
    CHECK(scheduler_pause() == SCHED_OK, "pause before transaction");
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_ERR_DUPLICATE,
          "paused transaction cannot prepare before stop");
    unsigned waits = s_wait_calls;
    notifies = host_task_notify_give_calls;
    CHECK(scheduler_stop() == SCHED_OK, "stop from paused state succeeds");
    CHECK(s_wait_calls == waits && host_task_notify_give_calls == notifies,
          "stop from paused/confirmed skips handshake");
    CHECK(!s_prepared && scheduler_get_channel_count() == 0 &&
          s_stopped_confirmed,
          "stop from paused clears prepared and channels");
    CHECK(scheduler_resume(NULL) == SCHED_ERR_INVALID,
          "resume after stop is INVALID");

    /* Pause timeout keeps prepared/channels and leaves stop unconfirmed. */
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK, "prepare after pause stop");
    scheduler_activate();
    s_auto_confirm = false;
    CHECK(scheduler_pause() == SCHED_ERR_BUS, "pause timeout reports BUS");
    CHECK(!s_running && !s_stopped_confirmed && s_prepared,
          "pause timeout keeps prepared state");
    CHECK(scheduler_get_channel_count() == 1, "pause timeout keeps channels");
    CHECK(scheduler_resume(NULL) == SCHED_ERR_BUS,
          "resume before stop confirmation returns BUS");
    s_auto_confirm = true;
    CHECK(scheduler_stop() == SCHED_OK, "stop retry after pause timeout");
    CHECK(!s_prepared && s_stopped_confirmed,
          "stop converges after pause timeout");
    vQueueDelete(q);
}

static void test_rollback_repares_old_manifest_after_prepared_stop(void)
{
    reset_scheduler_state();
    QueueHandle_t q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture queue");
    scheduler_queues_t qs = {0};
    qs.uart0_cmd_queue = q;
    config_manifest_t old_manifest;
    config_manifest_t new_manifest;
    make_manifest_with_channel(&old_manifest, 21);
    make_manifest_with_channel(&new_manifest, 22);

    CHECK(scheduler_start_manifest(&qs, &old_manifest) == SCHED_OK,
          "initial old manifest starts");
    CHECK(s_running && s_prepared && scheduler_get_channel_count() == 1,
          "old config running");
    CHECK(scheduler_stop() == SCHED_OK, "tx_prepare stops old config");
    CHECK(!s_prepared && scheduler_get_channel_count() == 0,
          "tx_prepare clears prepared and channels");
    CHECK(scheduler_prepare(&qs, &new_manifest) == SCHED_OK,
          "staged manifest prepares");
    CHECK(s_prepared && !s_running, "commit has not activated yet");

    /* Commit/apply failure: rollback stops the prepared new manifest, then the
     * applied old manifest must prepare+activate again. */
    CHECK(scheduler_stop() == SCHED_OK,
          "rollback stop clears an unactivated prepared manifest");
    CHECK(!s_prepared && scheduler_get_channel_count() == 0 &&
          s_stopped_confirmed,
          "rollback stop resets prepared/channels without activate");
    CHECK(scheduler_start_manifest(&qs, &old_manifest) == SCHED_OK,
          "old manifest re-prepares and activates during rollback");
    CHECK(s_running && s_prepared && scheduler_get_channel_count() == 1,
          "old config resumes sampling");
    CHECK(s_channels[0].config.id == 21, "old channel config restored");
    CHECK(scheduler_stop() == SCHED_OK, "cleanup stop");
    vQueueDelete(q);
}

static void test_parked_then_running_resets_wake(void)
{
    reset_scheduler_state();
    QueueHandle_t q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(bus_cmd_t));
    CHECK(q != NULL, "fixture queue");
    scheduler_queues_t qs = {0};
    qs.uart0_cmd_queue = q;
    config_manifest_t manifest;
    memset(&manifest, 0, sizeof(manifest));
    CHECK(scheduler_prepare(&qs, &manifest) == SCHED_OK,
          "prepare empty manifest");

    host_task_ticks = 50000; /* long PARKED interval */
    scheduler_activate();
    s_delay_until_calls = 0;
    s_first_delay_wake_base = 0;
    if (setjmp(s_task_abort_jmp) == 0) {
        s_task_abort_armed = true;
        scheduler_task(NULL);
        CHECK(false, "scheduler_task must not return");
    }
    s_task_abort_armed = false;
    CHECK(s_delay_until_calls == 1, "task entered its work loop once");
    CHECK(s_first_delay_wake_base == 50000,
          "wake must reset to current tick when entering RUNNING");
    CHECK(scheduler_stop() == SCHED_OK, "cleanup stop");
    vQueueDelete(q);
}

/* ── task-4: bus_core pool submission mode ─────────────────────────── */
static unsigned g_pool_submit_calls;
static esp_err_t g_pool_submit_err = ESP_OK;
static uint32_t g_pool_free_slots = 16;
static uint32_t g_pool_last_channel;

static esp_err_t pool_fake_submit(uint32_t channel_id, const bus_cmd_t *cmd)
{
    (void)cmd;
    g_pool_submit_calls++;
    g_pool_last_channel = channel_id;
    return g_pool_submit_err;
}

static uint32_t pool_fake_free(void)
{
    return g_pool_free_slots;
}

static void test_pool_submit_mode_success_and_backpressure(void)
{
    reset_scheduler_state();
    scheduler_set_sample_submit(pool_fake_submit, pool_fake_free);
    g_pool_submit_calls = 0;
    g_pool_submit_err = ESP_OK;
    g_pool_free_slots = 16;

    /* All-NULL legacy queue set is valid once the pool callbacks are installed
     * (this is exactly what main/app_callbacks.c provides). */
    scheduler_queues_t empty_qs = {0};
    CHECK(queues_valid(&empty_qs), "pool mode must accept an all-NULL queue set");

    make_v2_channel(100, 11, 5000);
    sched_command_t *cmd = reported_command(100, EDGE_ID, 11, 0);
    CHECK(cmd != NULL, "fixture: v2 command must exist");
    cmd->error_count = 2;
    cmd->queue_full_count = 0;
    s_channels[0].edge_devices[0].commands[0].interval_ms = 0;
    s_channels[0].edge_devices[0].commands[0].last_run_ms = 0;

    uint32_t total = 0, full = 0;
    schedule_v2_channel(&s_channels[0], 1000, false, &total, &full);
    CHECK(total == 1 && full == 0, "a pool submission must count as a sample");
    CHECK(g_pool_submit_calls == 1 && g_pool_last_channel == 100,
          "sample must be submitted through the injected pool callback");
    CHECK(cmd->error_count == 2,
          "a successful pool enqueue must NOT clear the reported error_count");

    /* Sample-area free slots at/below the control reserve: local skip. */
    g_pool_free_slots = 2;
    s_channels[0].edge_devices[0].commands[0].last_run_ms = 0;
    schedule_v2_channel(&s_channels[0], 2000, false, &total, &full);
    CHECK(full == 1 && total == 1, "free<=reserve must skip without submitting");
    CHECK(g_pool_submit_calls == 1, "no submit call when the reserve threshold is hit");
    CHECK(s_queue_metrics.sample_skipped[SCHED_Q_UART0] == 1,
          "skip must be recorded in sample_skipped");
    CHECK(cmd->queue_full_count == 1, "queue_full_count keeps its backpressure meaning");
    CHECK(cmd->error_count == 2, "local backpressure must not bump device health");

    /* Pool rejects with ESP_ERR_NO_MEM: counted as sample_rejected. */
    g_pool_free_slots = 10;
    g_pool_submit_err = ESP_ERR_NO_MEM;
    s_channels[0].edge_devices[0].commands[0].last_run_ms = 0;
    schedule_v2_channel(&s_channels[0], 3000, false, &total, &full);
    CHECK(g_pool_submit_calls == 2, "the pool submit must have been attempted");
    CHECK(s_queue_metrics.sample_rejected[SCHED_Q_UART0] == 1,
          "ESP_ERR_NO_MEM must be recorded in sample_rejected");
    CHECK(full == 2 && total == 1, "rejected sample must count as queue_full");
    CHECK(cmd->error_count == 2, "a rejected enqueue is not a device fault");

    /* Metrics come from the shared sample pool free count. */
    s_queue_metrics.high_water_used[SCHED_Q_UART0] = 0;
    observe_queue_metrics();
    CHECK(s_queue_metrics.current_spaces[SCHED_Q_UART0] == 10,
          "pool mode metrics must report the shared free sample slots");
    CHECK(s_queue_metrics.high_water_used[SCHED_Q_UART0] == 6,
          "pool mode high-water must be capacity - free");
    g_pool_free_slots = 5;
    observe_queue_metrics();
    CHECK(s_queue_metrics.high_water_used[SCHED_Q_UART0] == 11,
          "pool mode high-water must grow with usage");
}

static void test_pool_mode_prepare_activate_with_null_queues(void)
{
    reset_scheduler_state();
    scheduler_set_sample_submit(pool_fake_submit, pool_fake_free);
    scheduler_queues_t empty_qs = {0};
    config_manifest_t manifest;
    make_manifest_with_channel(&manifest, 7);
    CHECK(scheduler_prepare(&empty_qs, &manifest) == SCHED_OK,
          "prepare must succeed with NULL legacy queues in pool mode");
    CHECK(s_prepared && scheduler_get_channel_count() == 1,
          "channel must be prepared");
    CHECK(scheduler_stop() == SCHED_OK, "cleanup stop");
    scheduler_set_sample_submit(NULL, NULL);
}

/* ── Main ─────────────────────────────────────────────────────────── */

int main(void)
{
    test_route_uart_port_returns_leased();
    test_route_uart_port_falls_back_to_derive();
    test_route_uart_port_rejects_invalid_lease();

    test_queue_metric_index_uart0();
    test_queue_metric_index_uart1();
    test_queue_metric_index_uart2();
    test_queue_metric_index_spi();
    test_queue_metric_index_i2c();
    test_queue_metric_index_null_cmd();
    test_queue_metric_index_unknown_uart_port();
    test_queue_metric_index_unknown_bus_type();

    test_observe_queue_metrics_updates_spaces_and_high_water();
    test_observe_queue_metrics_null_queues();

    test_get_queue_metrics_snapshot();
    test_get_queue_metrics_reflects_internal_state();
    test_sample_skip_and_reject_counters();

    test_command_outcome_error_targets_reported_counter();
    test_command_outcome_error_is_precisely_addressed();
    test_command_outcome_separates_devices_on_same_channel();
    test_enqueue_success_does_not_clear_error_count();
    test_queue_full_does_not_bump_device_health();

    test_init_is_idempotent_and_keeps_single_task();
    test_prepare_activate_stop_handshake();
    test_stop_timeout_keeps_task_retryable();
    test_pause_resume_contract_and_paused_transaction();
    test_rollback_repares_old_manifest_after_prepared_stop();
    test_parked_then_running_resets_wake();
    test_pool_submit_mode_success_and_backpressure();
    test_pool_mode_prepare_activate_with_null_queues();

    if (failures != 0) {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    puts("scheduler_route_tests: all tests passed");
    return 0;
}
