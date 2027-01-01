/**
 * @file scheduler.h
 * @brief Channel Scheduler - periodic sampling via per-controller queues
 *
 * The scheduler is a pure policy library driven by bus_engine's tick.  It owns
 * no task, stack, TCB, event group or queue; all time comes from the now_us
 * argument so the policy can be tested with a fake clock.  Samples are
 * submitted through the injected callback (bus_core command pool).
 *
 * v2.3: supports per-edge-device per-command independent timing.
 * When a channel has edge_devices, the scheduler walks a three-level loop
 * (channel → edge_device → command) with independent intervals.
 * Channels without edge_devices fall back to the legacy template_ids[0] path.
 */

#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "driver/uart.h"
#include "config_mgr.h"
#include "cmd_queue.h"
#include "esp_err.h"

/* ESP-IDF omits UART_NUM_2 on targets that expose only HP UART0/1 (for
 * example C6's third UART is LP-only).  Keep the dynamic route value
 * representable; the hardware planner still rejects unavailable resources. */
#ifndef UART_NUM_2
#define UART_NUM_2 ((uart_port_t)2)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* === Limits (must match config_mgr.h) ===
 *
 * Derived, not a second literal: the two arrays (config_mgr's channels[] and
 * scheduler's s_channels[]) must have identical bounds or a manifest that fits
 * one is silently truncated by the other.  config_mgr.h is included above. */
#define SCHED_MAX_CHANNELS  MAX_CHANNELS
_Static_assert(SCHED_MAX_CHANNELS == MAX_CHANNELS,
               "SCHED_MAX_CHANNELS must stay derived from config_mgr MAX_CHANNELS");
_Static_assert(SCHED_MAX_CHANNELS >= 4,
               "physical capability floor: every supported target has >=4 buses");
/* The scheduler is driven by bus_engine: call scheduler_tick(now_us) every
 * pass and include scheduler_next_due_ms(now_us) in the engine's wait time. */

/* === Error codes === */
typedef enum {
    SCHED_OK              =  0,
    SCHED_ERR_INVALID     = -1,
    SCHED_ERR_DUPLICATE   = -2,
    SCHED_ERR_FULL        = -3,
    SCHED_ERR_NOT_FOUND   = -4,
    SCHED_ERR_BUS         = -5,
    SCHED_ERR_NOT_INIT    = -6,
} sched_err_t;

/* === v2.3: per-command scheduler state === */
typedef struct {
    uint32_t template_id;
    uint32_t interval_ms;
    bool     enabled;
    TickType_t last_run_ms;     /* independent timing per command */
    uint32_t error_count;       /* consecutive errors for health reporting */
    /* D-07（2026-10-06）：【本机】背压的独立计数 —— 队列满、投递不进。
     * 它【绝不】进 error_count：后者是服务端读的健康量（映射成 TIMEOUT/FAULT），
     * 把"我们自己处理不过来"混进去会让现场看到一批没坏的传感器报故障。
     * 该计数只用于诊断，规则见 scheduler_health.h。 */
    uint32_t queue_full_count;
} sched_command_t;

/* === v2.3: per-edge-device scheduler state === */
typedef struct {
    uint32_t edge_device_id;
    uint32_t hardware_id;
    /* 动态分配，长度恰为 command_count（0 时为 NULL）。
     *
     * 2026-10-15：与 config_mgr 的 config_edge_device_t.commands 同步改为按需分配。
     * 改前这里是 sched_command_t commands[3]，而 scheduler_refresh 从 config 拷贝时写的是
     *   `if (cmd_count > MAX_COMMANDS_PER_DEVICE) cmd_count = MAX_COMMANDS_PER_DEVICE;`
     * —— 也就是**静默截断**：配置侧一旦允许超过 3 条，调度器会默默只跑前 3 条，
     * 用户看到"配置生效了但只有 3 条在轮询"，且没有任何日志。改成动态后截断消失。
     *
     * 所有权在 scheduler（scheduler_refresh 释放旧的、分配新的）。 */
    sched_command_t *commands;
    uint8_t  command_count;
} sched_edge_device_t;

/* === per-channel scheduler state === */
typedef struct {
    config_channel_t config;
    uint32_t         last_sequence;
    TickType_t       last_sample_time;  /* kept for v1 compat path */
    bool             active;
    uint32_t         error_count;       /* backoff for v1 path */
    uint32_t         skip_count;        /* backoff for v1 path */
    /* v2.3: per edge_device + command scheduling */
    sched_edge_device_t edge_devices[MAX_EDGE_DEVICES_PER_CH];
    uint8_t             edge_device_count;
} sched_channel_t;

/* === Per-bus queue set (injected by caller, avoids app_state_t coupling) === */
/* The scheduler asks the active runtime lease for the physical UART.  The
 * fallback remains pin-derived for compatibility with callers that do not
 * provide a route callback. */
typedef uart_port_t (*scheduler_uart_route_fn)(void *route_ctx,
                                               uint32_t channel_id);

typedef struct {
    QueueHandle_t uart0_cmd_queue;
    QueueHandle_t uart1_cmd_queue;
    QueueHandle_t uart2_cmd_queue;
    QueueHandle_t spi_cmd_queue;
    QueueHandle_t i2c_cmd_queue;
    scheduler_uart_route_fn uart_route;
    void *route_ctx;
} scheduler_queues_t;

/* === bus_core command-pool submission (2027-01-01, task-4) ===
 *
 * The scheduler no longer needs per-bus FreeRTOS queues: bus_core owns one
 * shared command pool and the single bus_engine task.  bus_worker_start()
 * injects the pool callbacks below; when they are installed the scheduler
 * submits every sample through bus_core_submit_sample() and takes its
 * backpressure numbers from the pool's free sample slots instead of
 * uxQueueSpacesAvailable().
 *
 * The legacy queue fields in scheduler_queues_t stay populated by
 * app_callbacks for source compatibility; queues_valid() accepts an all-NULL
 * queue set once the pool callbacks are installed.
 */
typedef esp_err_t (*scheduler_sample_submit_fn)(uint32_t channel_id,
                                                const bus_cmd_t *cmd);
typedef uint32_t (*scheduler_sample_free_fn)(void);
void scheduler_set_sample_submit(scheduler_sample_submit_fn submit,
                                 scheduler_sample_free_fn free_slots);

/* === Public API === */
/* Initialise/reset policy state only (no task creation). Idempotent. */
void scheduler_init(void);
sched_err_t scheduler_start(const scheduler_queues_t *queues);
sched_err_t scheduler_start_manifest(const scheduler_queues_t *queues,
                                     const config_manifest_t *manifest);
/* Prepare channels while stopped (bus_engine is suspended by the config
 * transaction). Returns SCHED_ERR_BUS while running, SCHED_ERR_DUPLICATE when
 * already prepared, SCHED_ERR_INVALID for bad arguments/channels. */
sched_err_t scheduler_prepare(const scheduler_queues_t *queues,
                              const config_manifest_t *manifest);
/* Publishes RUNNING only when prepared and not already running; wakes the
 * engine through the injected wake callback if one is registered. */
void scheduler_activate(void);
/* Stops immediately (no task acknowledgement): clears running/prepared and
 * channel active flags. Safe to call repeatedly. */
sched_err_t scheduler_stop(void);
sched_err_t scheduler_add_channel(const config_channel_t *channel);
sched_err_t scheduler_remove_channel(uint32_t channel_id);
sched_err_t scheduler_update_channel(const config_channel_t *channel);  /* v2.4: in-place update */
/* Pause only when running: sets running=false while preserving channels,
 * queues and s_prepared. Returns SCHED_ERR_INVALID if not running. */
sched_err_t scheduler_pause(void);
/* Resume only when prepared and not running: validates/updates queues and
 * wakes the engine through the wake callback. */
sched_err_t scheduler_resume(const scheduler_queues_t *queues);
bool scheduler_is_running(void);
uint8_t scheduler_get_channel_count(void);

/* Drive scheduling policy. now_us is the monotonic microsecond timestamp
 * (esp_timer_get_time()); the policy never calls xTaskGetTickCount(). Called
 * by bus_engine every pass before dispatching commands. */
void scheduler_tick(uint64_t now_us);
/* Milliseconds until the next sample is due (0 = due now), capped to the
 * legacy granularity (1 ms when any interval < 100 ms, else 10 ms). Returns
 * UINT32_MAX when nothing is scheduled/running. */
uint32_t scheduler_next_due_ms(uint64_t now_us);

/* Injected observability/host integration:
 *  - stack watermark provider supplies the engine stack watermark (words) for
 *    scheduler_get_performance().stack_high_water_words;
 *  - wake callback wakes bus_engine when activate/resume makes work runnable. */
typedef uint32_t (*scheduler_stack_water_fn)(void);
typedef void (*scheduler_wake_fn)(void);
void scheduler_set_stack_water_provider(scheduler_stack_water_fn fn);
void scheduler_set_wake_cb(scheduler_wake_fn fn);

/* === v2.3: scheduler state snapshot for StatusReport === */
typedef struct {
    const sched_channel_t *channels;
    uint8_t                channel_count;
} scheduler_state_t;

/**
 * @brief Get a snapshot of the scheduler state (read-only).
 * The returned pointer is to a static struct — do NOT free.
 * Valid only while scheduler is running or stopped (channels array persists).
 */
const scheduler_state_t *scheduler_get_state(void);

/* === Performance tracking ===
 *
 * scheduler_notify_channel_error/success update the CHANNEL-level counter
 * only.  That counter feeds the legacy v1 adaptive backoff and is NOT what
 * StatusReport publishes.
 *
 * StatusReport's EdgeDeviceHealth sub-frame is built from
 * sched_command_t.error_count (handler_data.c).  Use
 * scheduler_notify_command_outcome() to move that counter: it is the only
 * field the server can observe.  It also updates the channel-level counter,
 * preserving the legacy v1 backoff behaviour.
 *
 *   success true  -> clear the command's consecutive-error count
 *   success false -> increment it (saturating at 100)
 *
 * Matching key is (channel_id, edge_device_id, command_template_id,
 * command_index).  edge_device_id is required, not optional: one channel may
 * host several edge devices, and command_index is only unique *within* a
 * device.  Matching on (channel, template, index) alone could attribute one
 * device's timeout to a different device that happens to share the template
 * and index -- the reported health would then name the wrong device.
 * A zero edge_device_id therefore means "cannot address a command" and the
 * call falls back to the channel-level counter only.
 *
 * Returns true when a per-command slot matched and was updated.
 */
void scheduler_notify_channel_error(uint32_t channel_id);
void scheduler_notify_channel_success(uint32_t channel_id);
bool scheduler_notify_command_outcome(uint32_t channel_id,
                                      uint32_t edge_device_id,
                                      uint32_t command_template_id,
                                      uint8_t command_index,
                                      bool success);

/* Bounded runtime observability for performance gates.  All values are
 * measured since boot/config start; zero means the corresponding task has not
 * been created yet. */
typedef struct {
    uint32_t min_queue_spaces;
    uint32_t stack_high_water_words;
} scheduler_performance_t;
void scheduler_get_performance(scheduler_performance_t *out);

#define SCHED_QUEUE_METRIC_COUNT 5
typedef struct {
    uint32_t current_spaces[SCHED_QUEUE_METRIC_COUNT];
    uint32_t high_water_used[SCHED_QUEUE_METRIC_COUNT];
    uint32_t sample_skipped[SCHED_QUEUE_METRIC_COUNT];
    uint32_t sample_rejected[SCHED_QUEUE_METRIC_COUNT];
} scheduler_queue_metrics_t;
void scheduler_get_queue_metrics(scheduler_queue_metrics_t *out);

#ifdef __cplusplus
}
#endif

#endif
