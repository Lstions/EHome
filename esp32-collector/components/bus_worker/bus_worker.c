/**
 * @file bus_worker.c
 * @brief bus_core: shared command pool + single event-driven bus_engine +
 *        shared rx_task + report_tx.
 *
 * Architecture (task-4, 2027-01-01, design §15.5):
 * - One bus_engine task (priority 6, 6144 B stack) drives every channel's
 *   TX/RX state machine.  It never blocks waiting for one channel's response:
 *   a channel with an outstanding UART/USB response is simply skipped while
 *   other channels keep making progress.  ChannelCmdV2 multi-step plans run
 *   as a per-channel state machine advanced on each engine pass.
 * - Shared rx_task (priority 7, 4096 B) owns UART/USB driver events, stream
 *   accumulation, idle completion and RX timeout expiration.  It wakes the
 *   engine through a task notification whenever a pending response completes.
 * - report_tx (priority 5, 6144 B) owns the async report/response queues.
 * - Commands no longer use per-bus FreeRTOS queues: producers submit into the
 *   fixed shared pool (bus_pool.h: 16 sample slots + 4 control reserve).
 *   Each channel has one in-flight pending descriptor (the old depth-10
 *   pending queue was never deeper than 1 thanks to the response fence).
 * - SPI/I2C bus_dma_transact() is executed inline in bus_engine by default.
 *   If real 5x100 Hz timing proves that inline synchronous transactions starve
 *   UART channels, bus_core_config_t.spi_i2c_sync_task enables the documented
 *   fallback: a dedicated "bus_sync" task handles SPI/I2C while bus_engine
 *   handles UART/USB only (4 bus tasks total, still well under the legacy 7).
 *
 * UART: TX is fire-and-forget (bus_engine). RX is event-driven (rx_task).
 * SPI/I2C: atomic transact(write+read) in bus_engine (or the optional sync
 * task), then enqueue the response/report for the publisher task.
 *
 * P3 rx_task: ESP32 remains a transparent UART byte pipe, but uses one
 * automatic boundary policy: explicit read_size, fixed report blocks for
 * continuous input, and idle completion for the final partial block. No user
 * selectable receive mode or protocol-specific parser is introduced.
 *
 * P1-6: RX timeout drain — if a pending cmd has rx_timeout_ms > 0 and no
 * data received within that window, rx_task emits DataReport with error_code=0x01.
 *
 * P2-8: Decoupled from app_state_t — uses bus_runtime_t for DI.
 */

#include "bus_worker.h"
#include "bus_pool.h"
#include "report_stats.h"   /* D-14：上报统计量已搬到中立组件，打破依赖环 */
/* ⭐ 2026-10-10：命令 fence 的事件等待用二值信号量（替代 5ms 轮询）。
 * 见 UART_RESPONSE_WAIT_MS 与 s_pending_done 的说明。 */
#include "freertos/semphr.h"
#include "data_batch_codec.h"   /* D-18：帧长算术的唯一定义处 */
#include "bus_queue_policy.h"
#include "bus_rx_boundary.h"
#include "bus_dma.h"
#include "cmd_queue.h"
#include "scheduler.h"
#include "collector_mem.h"
#include "frame_codec.h"
/* ⭐ 2026-10-08：HW_UART_COUNT —— UART 任务数必须**由硬件表派生**。
 * 原先无条件建 cmd_u0/u1/u2 三个任务，而 C6 只有 2 个 UART ⇒
 * cmd_u2 的 4096 B 内部栈与队列在 C6 上**永远收不到命令**（纯浪费）：
 *   · 后端只知道 2 个 UART（ResourceReport 只含 hw_uarts 的 2 条）
 *   · bus_manager 按 hw_uarts 校验 controller_id ⇒ UART2 无法注册
 *   · scheduler.dispatch_queue 的 UART_NUM_2 分支永不命中
 * ⇒ 这是 P8（型号差异只影响放置/大小，且差异必须显式）没做到的地方：
 *   "有几个 UART"已经在 hw_tables 里写清楚了，任务数却还写死 3。
 * ⚠ 只加 REQUIRES，不加行为差异：S3/S3P 的 HW_UART_COUNT=3 ⇒ 建 3 个，与改动前一致。 */
#include "hw_tables.h"
/* V3-2a：能力位读取（契约 §1）。只取这个轻量头，刻意**不**引入
 * msg_handler.h —— 它会把 scheduler/config_mgr/esp_err 整条头链拖进
 * bus_worker。DataBatch 的**编码**不在这里：见 bus_worker.h 的
 * data_batch_cb_t 注释（组件门禁 1024 B，而一帧需要 1400 B 缓冲）。 */
#include "handler_hello.h"
/* ⭐ 方案 D（2026-10-10）：channel_cmd_v2_borrow_plan() —— 按 control_slot 借用
 * msg_handler 槽位里的 batch plan（队列元素已不再内联 plan buffer）。
 * bus_worker 本来就 REQUIRES msg_handler（见 CMakeLists 的说明），故无新增依赖。 */
#include "msg_handler_hooks.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"  // Task watchdog
#include "esp_heap_caps.h"
#include "rom/ets_sys.h"   // ets_delay_us — busy-wait without disabling interrupts
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <limits.h>
#include <inttypes.h>
#include <string.h>

/* Firmware and host tests that include the real scheduler.c drive the
 * scheduler policy from the engine loop.  Tests that include only
 * bus_worker.c stub scheduler_notify_* and do not link scheduler.c, so the
 * tick hooks are compiled out there to keep their link surface unchanged. */
#if defined(ESP_PLATFORM) || defined(BUS_ENGINE_HOST_SCHEDULER)
#define BUS_ENGINE_USE_SCHEDULER 1
#else
#define BUS_ENGINE_USE_SCHEDULER 0
#endif

#define TAG_U0  "CMD_U0"
#define TAG_U1  "CMD_U1"
#define TAG_SPI "CMD_SPI"
#define TAG_I2C "CMD_I2C"
#define TAG_RX  "RX_TASK"
#define TAG_ENGINE "BUS_ENGINE"

#define CMD_PRIO      6
#define RX_PRIO       7
/* Single event-driven bus engine (replaces the 5 x 4096 B per-bus cmd tasks).
 * 6144 B covers the deepest synchronous SPI/I2C transact path (old 4096 B
 * cmd_spi/cmd_i2c stack, which itself needed the 864 B spi_transact frame)
 * plus the dispatch/batch state machine frames. */
#define ENGINE_STACK  6144
/* Fallback synchronous-transaction task (design §15.5): only created when
 * bus_core_config_t.spi_i2c_sync_task is set.  Matches the old SPI/I2C task
 * stack that was sized for spi_transact. */
#define SYNC_STACK    4096
#define RX_STACK      4096
#define UART_EVENT_QUEUE_DEPTH 32
#define UART_EVENT_SET_CAPACITY (SCHED_MAX_CHANNELS * UART_EVENT_QUEUE_DEPTH)
#define RX_WAKE_PERIOD_MS 250  /* lifecycle/timeout wake, not RX polling */
/* ⭐ 2026-10-10 压测修复：命令 fence 从"轮询"改为"事件等待"。
 *
 * 旧实现 while (has_pending_cmd) vTaskDelay(5ms) 实测每次循环耗 **21ms**：
 *   · vTaskDelay(5) 只是 5ms 粒度；
 *   · 但 pending 队列要等 rx_task 完成才清空，而 rx_task 的完成判据包含
 *     UART_IDLE_THRESHOLD_US(10ms) 静默窗口；
 *   · 加上 cmd_task(prio=6) 与 rx_task(prio=7) 的调度交错。
 * 后果：单通道吞吐被钉死在 ~27 req/s，**且与波特率无关**
 *   （实测 115200 与 921600 都是 21.26ms/事务）。
 *
 * 现在改为事件驱动：pending 的**出队方**（rx_task 的各完成路径、超时路径、
 * 丢弃路径）在清空 pending 之后唤醒等待者；等待者用二值信号量阻塞。
 *
 * 为什么用**独立信号量**而不是复用 s_batch_rx[].waiter：
 *   同一个 cmd_task 既可能在 execute_uart_batch 里等批处理响应
 *   （notify_batch_waiter），也可能在 wait_for_uart_response_slot 里等 fence。
 *   复用同一 task 的通知槽会互相吞唤醒（ulTaskNotifyTake(pdTRUE) 会清零计数），
 *   先到的唤醒被后到的等待吃掉 ⇒ 死等。用独立二值信号量则语义互不干扰。
 *
 * UART_RESPONSE_WAIT_MS 保留为**超时兜底**（不再是轮询周期）：
 * 任何漏唤醒最多多等这么多毫秒，不会死等。 */
#define UART_RESPONSE_WAIT_MS 5 /* 事件等待的超时兜底，不再是轮询周期 */
#define WORKER_SUSPEND_TIMEOUT_MS 2000

/* P3: bus workers never publish MQTT from an RX/cmd task.  A descriptor owns
 * one fixed payload block until the report task has encoded and published it.
 * Separate pools make telemetry pressure unable to consume the critical
 * response reserve. */
#define REPORT_PAYLOAD_BLOCK_SIZE 1024
#define REPORT_CRITICAL_BLOCKS 4
#define REPORT_CRITICAL_EMERGENCY_BLOCKS 1
/* WS-C: 12 -> 8, per Lead 2026-10-05.  Backpressure model at full population
 * (S3: 5 x 100 Hz = 500 samples/s): a telemetry block is held from enqueue
 * until report_tx calls msg_handler_send_data_report() and MQTT enqueue
 * returns -- ~1-5 ms, NOT until the network ACK.  Mean in-flight is therefore
 * ~500/s x 5 ms = 2.5 blocks; 8 gives ~3x margin.  Judgement variable is
 * bus_worker_get_report_drop_count()==0 under the task-4 stress run; if drops
 * appear, raise this back to 12 rather than relaxing the criterion.  The
 * critical/emergency reserves stay internal RAM and are deliberately NOT
 * reduced (they carry errors and V2 control finals). */
#define REPORT_TELEMETRY_BLOCKS 8
#define REPORT_CRITICAL_QUEUE_DEPTH REPORT_CRITICAL_BLOCKS
#define REPORT_TELEMETRY_QUEUE_DEPTH REPORT_TELEMETRY_BLOCKS
#define CONTROL_FINAL_QUEUE_DEPTH 8
#define WRITE_RSP_QUEUE_DEPTH 8
#define WRITE_RSP_MSG_MAX 64
#define CONTROL_FINAL_RAW_MAX 256
/* report_tx 的栈。4096 在 2026-10-04 的排查中被判定**不安全**：本任务通过
 *   bus_worker_set_callbacks(..., msg_handler_send_data_report)
 * 直接调用 msg_handler_send_data_report，而该函数有 2416 字节的栈帧
 * （components/msg_handler/handler_data.c:254，其中 uint8_t buf[1400] 是
 * "至少 1024 字节数据块 + 报头开销"所必需的，注释里写明了不能缩小），
 * 之后还要走 msg_handler_publish → MQTT → lwIP 这条 1KB 以上的链。
 * 2416 + 1000+ 已超过 4096 —— 与 status_task 那次栈溢出同形，只是触发它需要
 * 特定的数据块尺寸，所以此前没有被观测到。
 *
 * 取 6144：给 2416 帧 + 发布链留约 2 倍余量。这是**栈空间换确定性**的选择：
 * 栈在任务创建时一次性预留，不像堆分配那样有失败路径与碎片风险。
 * 同类修复见 components/log_stream/log_stream.c（LOG_TX_STACK 1536→4096）。
 *
 * ⚠ 根因未消除：send_data_report 仍把 2416 字节放在栈上。新加的组件级
 * -Wframe-larger-than 门禁会盯着它，若将来再叠大缓冲，构建即失败。 */
/* 报告任务栈。**由 6144 降到 4096（2026-10-05，实测依据）**。
 *
 * 依据：uxTaskGetStackHighWaterMark() 实测该任务峰值只用 3464 字节
 * （未用余量 2680）。取 4096 保留约 630 字节余量，相对峰值约 1.18 倍。
 *
 * 为什么现在敢按实测值收紧：S3 的 14 个任务栈全部走堆分配，标称合计
 * 约 64KB，而配置事务后只剩 844 字节可用堆，导致 MQTT 上报时 lwIP 分配
 * pbuf 失败、整个连接被判定为致命错误而断开。
 * 且 MQTT 未来要启用 TLS（TLS 上下文通常 16~40KB），当前余量根本不够，
 * 必须先把无谓的栈预留压下去。
 *
 * 注意上面那段警告仍然成立：send_data_report 把 2416 字节放在栈上，
 * 组件级 -Wframe-larger-than 门禁会继续盯着它。4096 相对 2416 的帧
 * 有 1680 字节余量，仍高于该门禁要求。若将来再叠大缓冲，构建会失败，
 * 那时应提高此值而不是放宽门禁。 */
/* ⚠⚠ 2026-10-09（§201，压测实测）：4096 **不够**，已改回 6144。
 *
 * 真机证据（三路 UART 同时满载压测，S3 profile）：
 *   ***ERROR*** A stack overflow in task report_tx has been detected.
 *   Backtrace: 0x40381fd5 ... |<-CORRUPTED
 *   rst:0xc (RTC_SW_CPU_RST)      ⇒ **150 秒内重启 12 次**
 *
 * 触发条件（正是上面 2026-10-04 那段注释预测的"特定数据块尺寸"）：
 *   三路 UART **同时**在等从机响应 → RX_TASK 同时报多个超时
 *     CMD_U0/U1/U2: waiting for pending UART response ch=34/35/36
 *     RX_TASK: RX timeout slot0/slot2 type=1 reqID=0 (1001ms)
 *   ⇒ report_tx 一轮要处理**多个**超时报告 ⇒ 2416 B 栈帧叠加 ⇒ 溢出。
 *
 * ⚠ 教训：**按实测峰值收紧栈，等于把余量押在"峰值不会变"上**。
 *   2026-10-05 依据"峰值 3464、余量 2680"把 6144 收到 4096（留 ~630 B），
 *   当时结论是安全的 —— 但那是在**单通道、有应答**的条件下测的。
 *   压测把条件换成"三路同时超时"，峰值立刻越界。
 *   ⇒ 收紧栈的理由（省内部 RAM 给 lwIP/TLS）仍成立，但余量不能只按均值场景定。
 *
 * 回到 6144 的代价（S3 profile 无 PSRAM，实测）：崩溃前 free=32860 largest=12800，
 *   多占 2048 B 后 free≈30812；xTaskCreate 要连续块，6144 < largest(12800) ⇒ 无风险。
 * ⚠ 根因仍在：send_data_report 把 2416 字节放在栈上（handler_data.c 的 buf[1400]）。
 *   彻底消除应把那块缓冲移出栈，而不是继续加大栈。
 *   组件级 -Wframe-larger-than 门禁会继续盯着它。 */
#define REPORT_TASK_STACK 6144
#define REPORT_TASK_PRIO 5

/* ------------------------------------------------------------------ *
 *  V3-2a DataBatch(0x20) 聚合参数（契约 §3）
 * ------------------------------------------------------------------ */

/* 聚合窗口。100 Hz 每通道间隔 10 ms，20 ms 通常能攒 2 个，且远低于契约
 * 提到的 50 ms 上限。 */
#define DATA_BATCH_WINDOW_MS 20
/* 契约 §2.1.3：一帧最多 4 个样本。 */
#define DATA_BATCH_MAX_SAMPLES 4
/* 编码缓冲预算。真正的 buf[1400] 在 msg_handler 的批量编码器里（契约
 * §2.2 所指），bus_worker 只用这个常量做"降 n"的**尺寸预言**，自身不分配
 * 任何编码缓冲 —— 见 bus_worker.h 的 data_batch_cb_t 注释。 */
#define DATA_BATCH_BUF_SIZE 1400

typedef struct {
 uint32_t channel_id;
 uint64_t timestamp_us;
 uint32_t sequence;
 uint32_t error_code;
 uint32_t request_id;
 uint32_t edge_device_id;
 uint32_t command_template_id;
 uint8_t command_index;
 uint8_t block_index;
 uint16_t len;
 bool critical;
 bool emergency;
} report_desc_t;

typedef struct {
 uint8_t slot;
 bool success;
 uint32_t error_code;
 uint16_t raw_len;
 uint8_t raw[CONTROL_FINAL_RAW_MAX];
} control_final_desc_t;

typedef struct {
 uint32_t request_id;
 bool success;
 uint32_t error_code;
 char error_msg[WRITE_RSP_MSG_MAX];
} write_rsp_desc_t;

/* Critical and emergency payload reserves are small and directly tied to the
 * error/control path: they stay INTERNAL RAM unconditionally.  The telemetry
 * pool (REPORT_TELEMETRY_BLOCKS x 1 KiB) is pure CPU-accessed sample data and
 * moves to PSRAM on PSRAM models, allocated in report_path_init(); the
 * internal-only models keep the static array so their layout and host-test
 * behaviour are unchanged. */
static uint8_t s_critical_payload[REPORT_CRITICAL_BLOCKS][REPORT_PAYLOAD_BLOCK_SIZE];
static uint8_t s_critical_emergency_payload[REPORT_CRITICAL_EMERGENCY_BLOCKS][REPORT_PAYLOAD_BLOCK_SIZE];
#if COLLECTOR_MEM_PSRAM_ENABLED
static uint8_t (*s_telemetry_payload)[REPORT_PAYLOAD_BLOCK_SIZE];
#else
static uint8_t s_telemetry_payload[REPORT_TELEMETRY_BLOCKS][REPORT_PAYLOAD_BLOCK_SIZE];
#endif

/* s_streams is rx_task's CPU-side linearisation buffer (no DMA, no ISR): on
 * PSRAM models it is allocated here in report_path_init() alongside the
 * telemetry pool; internal-only models keep the static array.  The storage is
 * declared BEFORE report_path_init()/deinit() so the PSRAM branch can see it.
 * See collector_mem.h for the placement policy. */
#if COLLECTOR_MEM_PSRAM_ENABLED
static stream_rx_t *s_streams;
#else
static stream_rx_t s_streams[SCHED_MAX_CHANNELS];
#endif

/* Branch-local readiness: comparing an array address to NULL trips
 * -Werror=address in the non-PSRAM branch, so the test lives in one place. */
static bool worker_buffers_ready(void)
{
#if COLLECTOR_MEM_PSRAM_ENABLED
    return s_streams != NULL && s_telemetry_payload != NULL;
#else
    return true;
#endif
}
static QueueHandle_t s_report_critical_free;
static QueueHandle_t s_report_critical_emergency_free;
static QueueHandle_t s_report_telemetry_free;
static QueueHandle_t s_report_critical_q;
static QueueHandle_t s_report_critical_emergency_q;
static QueueHandle_t s_report_telemetry_q;
static QueueHandle_t s_control_final_q;
static QueueHandle_t s_write_rsp_q;
static QueueSetHandle_t s_report_ready_set;
static TaskHandle_t s_report_task_h;
/* D-14：这两个计数器已搬到 components/report_stats ——
 * msg_handler 要在上报帧里读它们，而它不该为了两个计数器就
 * REQUIRES 整个 bus_worker（那正是唯一的组件依赖环）。 */
static bool s_report_path_started;

static bool report_is_critical(uint32_t error_code, uint32_t request_id,
                               uint32_t edge_device_id, uint32_t command_template_id)
{
 /* Routing metadata (edge/template IDs) is present on ordinary scheduled
  * samples too.  Only an error or an explicit request/response correlation is
  * critical and receives the reserved pool. */
 (void)edge_device_id;
 (void)command_template_id;
 return error_code != 0 || request_id != 0;
}

static void report_path_init(void);
static void report_path_deinit(void);
static uint32_t next_report_sequence(bus_runtime_t *rt, uint32_t channel_id);
static void queue_control_final(uint8_t slot, bool success, uint32_t error_code,
                                const uint8_t *raw, size_t raw_len);
static void queue_write_rsp(uint32_t request_id, bool success, uint32_t error_code,
                            const char *error_msg);
static void complete_control(const bus_cmd_t *cmd, bool success, uint32_t code,
                             const uint8_t *raw, size_t raw_len);
static void report_enqueue(uint32_t channel_id, uint64_t timestamp_us,
                           uint32_t sequence, const uint8_t *data, size_t len,
                           uint32_t error_code, uint32_t request_id,
                           uint32_t edge_device_id, uint32_t command_template_id,
                           uint8_t command_index);

/* Injected callbacks */
static write_rsp_cb_t s_write_rsp_cb = NULL;
static data_rpt_cb_t s_data_rpt_cb = NULL;
/* V3-2a DataBatch 编码回调（由 main 注入 msg_handler 的实现）。为 NULL 时
 * DataBatch 完全不启用，即使能力位为 1。 */
static data_batch_cb_t s_data_batch_cb = NULL;
/* D-06：编码器未注入（配置错误）—— 供启动门禁/诊断查询，避免"静默降级"。 */
static bool s_data_batch_missing = false;
static channel_cmd_v2_final_cb_t s_channel_cmd_v2_final_cb = NULL;

#define SUSPEND_RX_BIT   BIT0
#define SUSPEND_ENGINE_BIT BIT1
#define SUSPEND_SYNC_BIT   BIT2
#define SUSPEND_ALL_BITS (SUSPEND_RX_BIT | SUSPEND_ENGINE_BIT | SUSPEND_SYNC_BIT)
static EventGroupHandle_t s_suspend_events;
static bool s_suspend_requested;
static bus_runtime_t *s_runtime;

static bool ensure_suspend_events(void) {
 if (!s_suspend_events) s_suspend_events = xEventGroupCreate();
 return s_suspend_events != NULL;
}

static void wait_if_suspended(EventBits_t bit) {
 if (!__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) return;
 if (!ensure_suspend_events()) return;
 xEventGroupSetBits(s_suspend_events, bit);
 while (__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) vTaskDelay(pdMS_TO_TICKS(1));
}

/* Task handles */
static TaskHandle_t s_engine_task_h = NULL;
static TaskHandle_t s_sync_task_h = NULL;
static TaskHandle_t s_rx_task_h = NULL;
static QueueSetHandle_t s_uart_event_set = NULL;
static QueueHandle_t s_uart_event_members[SCHED_MAX_CHANNELS];
static size_t s_uart_event_member_count;

/* ------------------------------------------------------------------ *
 *  bus_core shared command pool + per-channel runtime state
 * ------------------------------------------------------------------ */

static bus_core_config_t s_core_cfg = {
    .engine_task_count = 1,
    .spi_i2c_sync_task = false,
};

/* One lock serialises the pool, the per-channel pending slot and the
 * engine's pool picks.  All critical sections are short (array scan +
 * 180 B command copy), so a portMUX spinlock is safe and avoids a mutex
 * dependency during early boot. */
static portMUX_TYPE s_bus_state_mux = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    bool valid;
    pending_cmd_t pending;
} bus_pending_slot_t;

typedef struct {
    uint8_t  control_burst;      /* bus_queue_policy fairness counter */
    int64_t  next_tx_us;         /* turnaround/cooldown gate for this channel */
    bool     batch_active;       /* ChannelCmdV2 multi-step plan in progress */
    bus_cmd_t batch_cmd;         /* copy of the running control command */
    uint8_t  batch_steps;
    uint8_t  batch_index;
    size_t   batch_cursor;       /* plan byte cursor for the next step */
    size_t   batch_encoded;      /* bytes already written to batch_raw */
    uint8_t  batch_raw[CONTROL_FINAL_RAW_MAX];
    uint32_t batch_read_size;    /* current step declared read_size */
    uint32_t batch_timeout_ms;   /* current step rx timeout */
    uint8_t  batch_kind;         /* current step kind byte */
    int64_t  batch_ready_us;     /* step completion checks start here */
    int64_t  batch_deadline_us;  /* hard step timeout deadline */
    bool     batch_waiting;      /* step TX done, waiting for its response */
    uint32_t batch_error_code;
} bus_channel_state_t;

/* The pool + per-channel runtime state (~6.5 KB target) is allocated once on
 * first bus_core_init/start (or first host-test reset) and freed in
 * bus_core_stop/deinit.  Keeping it off .bss matters for the DIRAM static
 * budget gate; the heap cost is still ~14.5 KB below the old 21 KB of
 * per-bus FreeRTOS queues.  All accesses must tolerate a failed allocation
 * (NULL pointers are checked) and allocate at most once. */
static bus_cmd_pool_t *s_cmd_pool;
static bus_pending_slot_t *s_pending;
static bus_channel_state_t *s_chan;
static bool s_core_state_ready;

static bool bus_core_state_ensure(void)
{
    if (s_core_state_ready) return true;
    if (!s_cmd_pool) {
        s_cmd_pool = (bus_cmd_pool_t *)heap_caps_calloc(
            1, sizeof(*s_cmd_pool), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_pending) {
        s_pending = (bus_pending_slot_t *)heap_caps_calloc(
            SCHED_MAX_CHANNELS, sizeof(*s_pending),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_chan) {
        s_chan = (bus_channel_state_t *)heap_caps_calloc(
            SCHED_MAX_CHANNELS, sizeof(*s_chan),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_cmd_pool || !s_pending || !s_chan) {
        ESP_LOGE(TAG_ENGINE, "bus_core state allocation failed");
        heap_caps_free(s_cmd_pool); s_cmd_pool = NULL;
        heap_caps_free(s_pending); s_pending = NULL;
        heap_caps_free(s_chan); s_chan = NULL;
        return false;
    }
    s_core_state_ready = true;
    return true;
}

static void bus_core_state_free(void)
{
    heap_caps_free(s_cmd_pool); s_cmd_pool = NULL;
    heap_caps_free(s_pending); s_pending = NULL;
    heap_caps_free(s_chan); s_chan = NULL;
    s_core_state_ready = false;
}

static volatile bool s_plan_active[SCHED_MAX_CHANNELS];

/* ChannelCmdV2 batch RX hand-off.  rx_task owns the bytes (same event owner
 * as ordinary traffic); the engine's batch state machine polls/consumes it. */
typedef struct {
 uint8_t data[CONTROL_FINAL_RAW_MAX];
 volatile size_t len;
 volatile int64_t last_rx_us;
 volatile bool error;
 TaskHandle_t waiter;   /* legacy fence waiter; NULL under the engine */
} batch_rx_state_t;
static batch_rx_state_t s_batch_rx[SCHED_MAX_CHANNELS];

static void bus_engine_wake(void)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    TaskHandle_t engine = s_engine_task_h;
    /* Do not self-wake: scheduler_tick() submits samples from inside the
     * engine task, and notifying itself would cost an extra pass every
     * submission.  rx_task / control / activate callers are different tasks
     * and still wake the engine (and the sync task when present). */
    if (engine && engine != self) (void)xTaskNotifyGive(engine);
    TaskHandle_t sync = s_sync_task_h;
    if (sync && sync != self) (void)xTaskNotifyGive(sync);
}

void bus_core_set_config(const bus_core_config_t *cfg)
{
    if (!cfg) return;
    s_core_cfg = *cfg;
    if (s_core_cfg.engine_task_count == 0) s_core_cfg.engine_task_count = 1;
}

esp_err_t bus_core_submit_sample(uint32_t channel_id, const bus_cmd_t *cmd)
{
    if (!cmd || channel_id == 0 || cmd->channel_id != channel_id)
        return ESP_ERR_INVALID_ARG;
    if (!bus_core_state_ensure()) return ESP_ERR_NO_MEM;
    esp_err_t err;
    taskENTER_CRITICAL(&s_bus_state_mux);
    err = bus_pool_submit(s_cmd_pool, cmd, BUS_CMD_PRIO_SAMPLE);
    taskEXIT_CRITICAL(&s_bus_state_mux);
    if (err == ESP_OK) bus_engine_wake();
    return err;
}

esp_err_t bus_core_submit_control(uint32_t channel_id, const bus_cmd_t *cmd)
{
    if (!cmd || channel_id == 0 || cmd->channel_id != channel_id)
        return ESP_ERR_INVALID_ARG;
    if (!bus_core_state_ensure()) return ESP_ERR_NO_MEM;
    esp_err_t err;
    taskENTER_CRITICAL(&s_bus_state_mux);
    err = bus_pool_submit(s_cmd_pool, cmd, BUS_CMD_PRIO_CONTROL);
    taskEXIT_CRITICAL(&s_bus_state_mux);
    if (err == ESP_OK) bus_engine_wake();
    return err;
}

uint32_t bus_core_get_sample_free_slots(void)
{
    if (!bus_core_state_ensure()) return 0;
    uint32_t free_slots;
    taskENTER_CRITICAL(&s_bus_state_mux);
    free_slots = bus_pool_sample_free(s_cmd_pool);
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return free_slots;
}

uint32_t bus_core_get_queued_sample(void)
{
    if (!bus_core_state_ensure()) return 0;
    uint32_t n;
    taskENTER_CRITICAL(&s_bus_state_mux);
    n = bus_pool_queued_sample(s_cmd_pool);
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return n;
}

uint32_t bus_core_get_queued_control(void)
{
    if (!bus_core_state_ensure()) return 0;
    uint32_t n;
    taskENTER_CRITICAL(&s_bus_state_mux);
    n = bus_pool_queued_control(s_cmd_pool);
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return n;
}

static bool pool_pick_for_channel(uint32_t channel_id, bool allow_fenced,
                                  uint8_t *control_burst, bus_cmd_t *out)
{
    if (!bus_core_state_ensure()) return false;
    bool ok;
    taskENTER_CRITICAL(&s_bus_state_mux);
    ok = bus_pool_pick(s_cmd_pool, channel_id, allow_fenced, control_burst, out);
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return ok;
}

static bool pool_channel_has_queued(uint32_t channel_id)
{
    if (!s_cmd_pool) return false;
    bool found = false;
    taskENTER_CRITICAL(&s_bus_state_mux);
    for (uint32_t i = 0; i < BUS_CMD_POOL_SLOTS; i++) {
        if (s_cmd_pool->slots[i].used && s_cmd_pool->slots[i].cmd.channel_id == channel_id) {
            found = true;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return found;
}

/* Remove one queued command whose channel_id no longer maps to an initialized
 * bus context.  The legacy per-bus worker resolved the context AFTER taking a
 * command off the queue and completed it with code 4 ("no ctx"); with the
 * shared pool the engine has no per-channel slot to visit for such a command,
 * so it is drained here instead of lingering forever. */
static bool pool_take_orphan(bus_runtime_t *rt, bus_cmd_t *out)
{
    if (!rt || !rt->bus_ch || !rt->bus_ctx || !out || !s_cmd_pool) return false;
    bool found = false;
    taskENTER_CRITICAL(&s_bus_state_mux);
    for (uint32_t s = 0; s < BUS_CMD_POOL_SLOTS && !found; s++) {
        bus_cmd_pool_slot_t *slot = &s_cmd_pool->slots[s];
        if (!slot->used) continue;
        bool known = false;
        for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
            if (rt->bus_ch[i] == slot->cmd.channel_id && rt->bus_ctx[i].initialized) {
                known = true;
                break;
            }
        }
        if (known) continue;
        *out = slot->cmd;
        if (slot->priority == BUS_CMD_PRIO_CONTROL) s_cmd_pool->queued_control--;
        else s_cmd_pool->queued_sample--;
        slot->used = false;
        found = true;
    }
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return found;
}

static void engine_purge_orphan_commands(bus_runtime_t *rt)
{
    bus_cmd_t orphan;
    while (pool_take_orphan(rt, &orphan)) {
        if (orphan.channel_cmd_v2) complete_control(&orphan, false, 4, NULL, 0);
        else if (orphan.type == CMD_WRITE)
            queue_write_rsp(orphan.request_id, false, 4, "no ctx");
        scheduler_notify_channel_error(orphan.channel_id);
    }
}

/* ---- Per-channel in-flight pending descriptor (replaces the pending queue) ----
 *
 * The old per-channel pending queue had depth 10, but the response fence
 * guaranteed at most one request was ever outstanding per channel.  A single
 * slot with the same accessors keeps the exact completion semantics while
 * dropping 5 x 10 x sizeof(pending_cmd_t) of queue storage. */
static bool bus_pending_push(int idx, const pending_cmd_t *pcmd)
{
    if (idx < 0 || idx >= SCHED_MAX_CHANNELS || !pcmd || !s_pending) return false;
    bool ok = false;
    taskENTER_CRITICAL(&s_bus_state_mux);
    if (!s_pending[idx].valid) {
        s_pending[idx].pending = *pcmd;
        s_pending[idx].valid = true;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return ok;
}

static bool bus_pending_has(int idx)
{
    if (idx < 0 || idx >= SCHED_MAX_CHANNELS || !s_pending) return false;
    bool valid;
    taskENTER_CRITICAL(&s_bus_state_mux);
    valid = s_pending[idx].valid;
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return valid;
}

static bool bus_pending_peek(int idx, pending_cmd_t *out)
{
    if (idx < 0 || idx >= SCHED_MAX_CHANNELS || !out || !s_pending) return false;
    bool valid;
    taskENTER_CRITICAL(&s_bus_state_mux);
    valid = s_pending[idx].valid;
    if (valid) *out = s_pending[idx].pending;
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return valid;
}

static bool bus_pending_take(int idx, pending_cmd_t *out)
{
    if (idx < 0 || idx >= SCHED_MAX_CHANNELS || !s_pending) return false;
    bool valid;
    taskENTER_CRITICAL(&s_bus_state_mux);
    valid = s_pending[idx].valid;
    if (valid) {
        if (out) *out = s_pending[idx].pending;
        s_pending[idx].valid = false;
    }
    taskEXIT_CRITICAL(&s_bus_state_mux);
    return valid;
}

static void bus_pending_clear(int idx)
{
    if (idx < 0 || idx >= SCHED_MAX_CHANNELS || !s_pending) return;
    taskENTER_CRITICAL(&s_bus_state_mux);
    s_pending[idx].valid = false;
    taskEXIT_CRITICAL(&s_bus_state_mux);
}

static void bus_core_reset_all_state(void)
{
    if (!bus_core_state_ensure()) return;
    taskENTER_CRITICAL(&s_bus_state_mux);
    bus_pool_init(s_cmd_pool);
    memset(s_pending, 0, (SCHED_MAX_CHANNELS * sizeof(*s_pending)));
    taskEXIT_CRITICAL(&s_bus_state_mux);
    memset(s_chan, 0, (SCHED_MAX_CHANNELS * sizeof(*s_chan)));
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        s_plan_active[i] = false;
        s_batch_rx[i].waiter = NULL;
    }
}

/* Drop the in-flight pending descriptor for one channel slot (bus_manager
 * calls this when a lease is released).  Engine must be suspended. */
void bus_core_reset_pending(int slot)
{
    if (slot < 0 || slot >= SCHED_MAX_CHANNELS) return;
    bus_pending_clear(slot);
    if (!s_chan) {
        s_plan_active[slot] = false;
        return;
    }
    s_chan[slot].next_tx_us = 0;
    s_chan[slot].control_burst = 0;
    s_chan[slot].batch_active = false;
    s_chan[slot].batch_waiting = false;
    s_plan_active[slot] = false;
}

/* Serialises "drain the driver event queue, then attach it to the set".
 * Without it an RX ISR could enqueue between the drain and xQueueAddToSet,
 * reintroducing exactly the non-empty rejection this fix exists to prevent. */
static portMUX_TYPE s_uart_set_mux = portMUX_INITIALIZER_UNLOCKED;

static void destroy_uart_event_set(void)
{
 if (!s_uart_event_set) return;
 for (size_t i = 0; i < s_uart_event_member_count; i++) {
  if (s_uart_event_members[i]) {
   /* All workers have acknowledged suspend before this function is called.
    * Drop stale driver notifications before removing a non-empty queue from
    * the QueueSet; bytes are discarded with the old driver during the same
    * configuration transaction and must not leak into the new lease. */
   (void)xQueueReset(s_uart_event_members[i]);
   (void)xQueueRemoveFromSet(s_uart_event_members[i], s_uart_event_set);
  }
 }
 vQueueDelete(s_uart_event_set);
 s_uart_event_set = NULL;
 memset(s_uart_event_members, 0, sizeof(s_uart_event_members));
 s_uart_event_member_count = 0;
}

static void report_free_block(bool critical, uint8_t index)
{
 QueueHandle_t free_q = critical ? s_report_critical_free : s_report_telemetry_free;
 if (free_q) (void)xQueueSend(free_q, &index, 0);
}

static void report_free_emergency_block(uint8_t index)
{
 if (s_report_critical_emergency_free)
  (void)xQueueSend(s_report_critical_emergency_free, &index, 0);
}

/* ------------------------------------------------------------------ *
 *  V3-2a DataBatch(0x20) 聚合（契约 §3）
 *
 *  为什么把聚合与"编码进帧"分成两步：
 *    report_tx 主循环拿到第一个 telemetry desc 后，可能还想并入队列里
 *    紧随其后的 1..3 个同源非关键样本。但契约 §2.2 要求"缓冲剩余不足时
 *    降 n，不得截断"，而"够不够"只有在算出确切帧长之后才知道。因此：
 *      1) data_batch_collect() 只做**非破坏性**的窥视（xQueuePeek），
 *         把"若按当前候选集发包会占多少字节"报给调用方；
 *      2) 调用方挑出第一个放得下的 n，再真正 xQueueReceive 取出这 n 个
 *         并编码。
 *    这样"放回队列"的代价为零（peek 不移动 head），不丢样本，也不会有
 *    "取出来又放回去"的次序扰动。
 *
 *  为什么不存在临时数组里：DESC_BATCH_MAX(4) 个 report_desc_t 只有约
 *  4x40=160 B 栈，属于 report_tx 4096 B 预算内的可接受开销（同函数内
 *  handler 链的 2416 B 栈帧才是大头，且那部分本函数不进入）。
 * ------------------------------------------------------------------ */

/* 从 telemetry 队列取出 desc 引用的 payload。与 report_task 主循环里的
 * 同一套选择逻辑，避免"两处漂移"。 */
static const uint8_t *report_payload_of(const report_desc_t *desc)
{
 return desc->emergency ? s_critical_emergency_payload[desc->block_index]
                        : (desc->critical ? s_critical_payload[desc->block_index]
                                          : s_telemetry_payload[desc->block_index]);
}

/* 判断 desc 能否并入以 base 为起点的同一批（契约 §2.1.1 的路由元数据
 * 同源要求 + §3 的 critical==false 要求）。 */
static bool data_batch_compatible(const report_desc_t *base, const report_desc_t *cand)
{
 if (!base || !cand) return false;
 /* 关键样本（error_code != 0 或 request_id != 0）永不入批：契约 §2.1.6。
  * 队列层面本不该出现（关键样本走 s_report_critical_q），这里是第二道锁。 */
 if (cand->critical || cand->emergency) return false;
 if (base->critical || base->emergency) return false;
 if (cand->channel_id != base->channel_id) return false;
 if (cand->edge_device_id != base->edge_device_id) return false;
 if (cand->command_template_id != base->command_template_id) return false;
 if (cand->command_index != base->command_index) return false;
 /* 契约 §2.1.4 要求 delta 非递减；时间戳倒退的样本不能并入同一批。 */
 if (cand->timestamp_us < base->timestamp_us) return false;
 /* 契约 §2.1.5：空 raw_data 拒绝。0 长样本留给 0x03 路径，不入批。 */
 if (cand->len == 0) return false;
 return true;
}

/* D-18 修复（2026-10-06）：此处原先【复刻】了编码器的字节算术
 * （db_varint_size / db_field_varint_size / db_field_bytes_size /
 *   data_batch_frame_size，约 50 行），注释自陈"与 data_batch_codec.c 的
 * data_batch_encoded_size() 同式"，靠一句"两侧若漂移测试会红"约束。
 *
 * 为什么要删掉复刻：
 *   1. 帧布局若有两处定义，漂移时的症状是【静默】的 —— 尺寸算小了会写出
 *      超长帧或提前降 n，算大了会白白少聚合；两者都不会让编译失败；
 *   2. 复刻【没有换来任何解耦】：bus_worker 本就 REQUIRES msg_handler
 *      （其 CMakeLists 注释明确写着就是为了 data_batch_encode()），
 *      宿主测试也早已链接 data_batch_codec.c ⇒ 只是多了一份会漂移的副本；
 *   3. 这正是 P4（语义只有一处定义）。
 *
 * 现在唯一来源是 data_batch_encoded_size()：bus_worker 只做
 * report_desc_t -> data_batch_sample_t 的**字段搬运**，不含任何布局知识。
 * 字段号/宽度/省略规则一旦改动，两侧不可能再各自漂移 —— 因为只剩一侧。 */
static size_t data_batch_frame_size(uint32_t channel_id, uint64_t base_ts,
                                    uint32_t first_seq,
                                    const report_desc_t *cands, size_t n,
                                    uint32_t edge, uint32_t tmpl, uint8_t cmd_idx)
{
    if (cands == NULL || n == 0 || n > DATA_BATCH_MAX_SAMPLES) return 0;

    data_batch_sample_t samples[DATA_BATCH_MAX_SAMPLES];
    for (size_t i = 0; i < n; i++) {
        /* 只搬字段，不做算术 —— 布局知识全部留在编码器里。 */
        samples[i].delta_us = cands[i].timestamp_us - base_ts;
        samples[i].raw_data = report_payload_of(&cands[i]);
        samples[i].raw_len  = cands[i].len;
    }
    return data_batch_encoded_size(channel_id, base_ts, first_seq,
                                   samples, n, edge, tmpl, cmd_idx);
}

/* 时间戳是否落在聚合窗口内（契约 §3：ts - start_us < WINDOW_MS）。 */
static bool data_batch_in_window(uint64_t ts, uint64_t start_us)
{
 return ts >= start_us && (ts - start_us) < (uint64_t)DATA_BATCH_WINDOW_MS * 1000ULL;
}

/* 把已选中的 n 个样本交给注入的 DataBatch 编码回调（msg_handler 在它的
 * 1400 B 编码预算内完成编码与发布）。返回 false 表示编码失败 —— 按契约
 * 不得截断，调用方据此退回逐样本 0x03。
 *
 * 本函数刻意**不**在 bus_worker 里放编码缓冲：见 bus_worker.h 中
 * data_batch_cb_t 的注释（组件门禁 1024 B vs 一帧需要 1400 B）。 */
static bool data_batch_publish(const report_desc_t *descs, size_t n)
{
 /* 未注入编码器 = 配置错误（【不是】"这一批装不下"）——
  * 两者都返回 false，但前者在 start() 时已经 ERROR 过，这里不再重复刷屏。 */
 if (!s_data_batch_cb) return false;
 if (!descs || n < 2 || n > DATA_BATCH_MAX_SAMPLES) return false;

 const uint8_t *raw[DATA_BATCH_MAX_SAMPLES];
 size_t raw_lens[DATA_BATCH_MAX_SAMPLES];
 uint64_t timestamps[DATA_BATCH_MAX_SAMPLES];
 for (size_t i = 0; i < n; i++) {
  timestamps[i] = descs[i].timestamp_us;
  raw[i] = report_payload_of(&descs[i]);
  raw_lens[i] = descs[i].len;
 }
 bool ok = s_data_batch_cb(descs[0].channel_id, descs[0].sequence,
                           timestamps, raw, raw_lens, n,
                           descs[0].edge_device_id,
                           descs[0].command_template_id,
                           descs[0].command_index);
 if (!ok) {
  ESP_LOGW(TAG_RX, "DataBatch encode failed for n=%u; falling back to 0x03",
           (unsigned)n);
 }
 return ok;
}

/* 尝试把 desc（来自 member 队列）与其后续同源非关键样本聚合成一帧
 * DataBatch(0x20)。返回 true 表示 desc 已被本函数消费（调用方不得再按
 * 0x03 路径上报它）；false 表示走了现状路径。
 *
 * 抽成独立函数而不是内联在 report_task 里，是为了让宿主测试能**不经
 * FreeRTOS 任务**直接驱动这段逻辑（report_tx 的循环体依赖真实任务调度）。
 * 这也让"能力位为 0 时逐字节一致"这条红线有一个可执行的断言点。 */
static bool report_try_data_batch(QueueSetMemberHandle_t member, report_desc_t *desc)
{
 /* 兼容性红线：能力位为 0 时本函数立即返回，report_tx 的代码路径与
  * V3-2a 之前**逐字节一致**（只发 0x03）。所有窥视/编码动作都在
  * CAP_DATA_BATCH_V1 为真之后才可能发生。
  *
  * 只对 telemetry 队列聚合：关键/紧急样本走各自队列，既有告警路径不受
  * 影响（契约 §2.1.6）。 */
 if ((hello_get_server_caps() & CAP_DATA_BATCH_V1) == 0) return false;
 if (member != s_report_telemetry_q || !desc) return false;
 if (desc->critical || desc->emergency || desc->len == 0) return false;

 report_desc_t cands[DATA_BATCH_MAX_SAMPLES];
 cands[0] = *desc;
 size_t n = 1;
 /* 非阻塞地窥视后续 desc，只并入同源、非关键、窗口内的样本。
  * xQueuePeek 不移动队列 head —— "不满足条件即放回队列"因此是零代价的，
  * 不丢样本、也不扰动次序。 */
 while (n < DATA_BATCH_MAX_SAMPLES) {
  report_desc_t peek;
  if (xQueuePeek(s_report_telemetry_q, &peek, 0) != pdTRUE) break;
  if (!data_batch_compatible(desc, &peek)) break;
  if (!data_batch_in_window(peek.timestamp_us, desc->timestamp_us)) break;
  /* 契约 §2.2：先算"若并入这个样本"的确切帧长，超出编码缓冲就停在这里
   * （降 n），绝不截断。 */
  report_desc_t probe[DATA_BATCH_MAX_SAMPLES];
  for (size_t i = 0; i < n; i++) probe[i] = cands[i];
  probe[n] = peek;
  size_t projected = data_batch_frame_size(desc->channel_id, desc->timestamp_us,
                                           desc->sequence, probe, n + 1,
                                           desc->edge_device_id,
                                           desc->command_template_id,
                                           desc->command_index);
  if (projected > DATA_BATCH_BUF_SIZE) break;
  /* report_tx 是本队列唯一消费者，peek 到的元素必然仍是同一个，可以安全
   * 地取出。 */
  if (xQueueReceive(s_report_telemetry_q, &peek, 0) != pdTRUE) break;
  cands[n++] = peek;
 }

 if (n < 2) return false;

 if (data_batch_publish(cands, n)) {
  /* 编码完成后才归还遥测池：编码期间这些 block 必须保持有效。 */
  for (size_t i = 0; i < n; i++) report_free_block(false, cands[i].block_index);
  return true;
 }

 /* 编码失败：把已取出的样本**放回队列头**，绝不丢样本。逆序回填以保持
  * 原顺序；刚刚取走过 n 个，容量必然够，失败分支只是防御。放回后返回
  * true —— desc 仍是"已被本函数接管"，由这里负责归位，调用方不得重复
  * 归还。 */
 for (size_t i = n; i-- > 0; ) {
  if (xQueueSendToFront(s_report_telemetry_q, &cands[i], 0) != pdTRUE) {
   report_free_block(false, cands[i].block_index);
   report_stats_note_drop();
  }
 }
 return true;
}

static void report_task(void *pv)
{
 (void)pv;
 report_desc_t desc;
 control_final_desc_t final;
 write_rsp_desc_t write_rsp;
 ESP_LOGI(TAG_RX, "Report task started (prio=%d)", uxTaskPriorityGet(NULL));
 esp_task_wdt_add(NULL);
 for (;;) {
  esp_task_wdt_reset();
  if (s_control_final_q && xQueueReceive(s_control_final_q, &final, 0) == pdTRUE) {
   if (s_channel_cmd_v2_final_cb)
   s_channel_cmd_v2_final_cb(final.slot, final.success, final.error_code,
                              final.raw_len ? final.raw : NULL, final.raw_len);
   esp_task_wdt_reset();
   continue;
  }
  if (s_write_rsp_q && xQueueReceive(s_write_rsp_q, &write_rsp, 0) == pdTRUE) {
   if (s_write_rsp_cb)
    s_write_rsp_cb(write_rsp.request_id, write_rsp.success, write_rsp.error_code,
                   write_rsp.error_msg[0] ? write_rsp.error_msg : NULL);
   esp_task_wdt_reset();
   continue;
  }
  /* report_tx participates in the task watchdog.  A permanent queue-set
   * wait would therefore look like a hung task during idle periods; use a
   * bounded wait so the loop can reset the watchdog even when no report is
   * pending.
   *
   * F8.2: the explicit critical/emergency pre-scan was removed per the
   * approved plan (边缘设备修复优化方案-v2.md F8.2).  Selection among the
   * ready-set members is FreeRTOS arrival-order FIFO: each member queue that
   * transitions empty→non-empty posts its handle to the set's internal event
   * queue, and xQueueSelectFromSet pops that FIFO.  Therefore when telemetry
   * becomes ready before a critical report, telemetry is serviced first —
   * critical/emergency priority is best-effort, not strict, under this
   * approved tradeoff (the plan's "add-to-set order" mitigation does not
   * change arrival order).  control_final/write_rsp keep strict priority via
   * the pre-scans above. */
  bool got_desc = false;
  QueueSetMemberHandle_t member = NULL;
  {
   member = s_report_ready_set
    ? xQueueSelectFromSet(s_report_ready_set, pdMS_TO_TICKS(1000)) : NULL;
   if (!member) continue;
   if (member == s_control_final_q) {
    if (xQueueReceive(member, &final, 0) == pdTRUE && s_channel_cmd_v2_final_cb)
     s_channel_cmd_v2_final_cb(final.slot, final.success, final.error_code,
                               final.raw_len ? final.raw : NULL, final.raw_len);
    continue;
   }
   if (member == s_write_rsp_q) {
    if (xQueueReceive(member, &write_rsp, 0) == pdTRUE && s_write_rsp_cb)
     s_write_rsp_cb(write_rsp.request_id, write_rsp.success, write_rsp.error_code,
                    write_rsp.error_msg[0] ? write_rsp.error_msg : NULL);
    continue;
   }
   got_desc = xQueueReceive(member, &desc, 0) == pdTRUE;
   if (!got_desc) continue;
  }

  /* ---- V3-2a DataBatch(0x20) 聚合（契约 §3） ---- */
  if (report_try_data_batch(member, &desc)) {
   esp_task_wdt_reset();
   continue;
  }

  const uint8_t *payload = desc.emergency
    ? s_critical_emergency_payload[desc.block_index]
    : (desc.critical ? s_critical_payload[desc.block_index]
                     : s_telemetry_payload[desc.block_index]);
  if (s_data_rpt_cb) {
   s_data_rpt_cb(desc.channel_id, desc.timestamp_us, desc.sequence,
                 payload, desc.len, desc.error_code, desc.request_id,
                 desc.edge_device_id, desc.command_template_id,
                 desc.command_index);
  }
  esp_task_wdt_reset();
  if (desc.emergency) report_free_emergency_block(desc.block_index);
  else report_free_block(desc.critical, desc.block_index);
 }
}

static void queue_control_final(uint8_t slot, bool success, uint32_t error_code,
                                const uint8_t *raw, size_t raw_len)
{
 if (raw_len > CONTROL_FINAL_RAW_MAX) {
  success = false;
  error_code = 0x1005U; /* bounded final payload */
  raw_len = 0;
 }
 control_final_desc_t final = {
  .slot = slot, .success = success, .error_code = error_code,
  .raw_len = (uint16_t)raw_len,
 };
 if (raw_len && raw) memcpy(final.raw, raw, raw_len);
 if (s_control_final_q && xQueueSend(s_control_final_q, &final, 0) == pdTRUE) return;
 /* The callback publishes a transport message.  Never invoke it from a bus
  * worker when the bounded hand-off is unavailable; dropping here preserves
  * the worker/transport isolation contract and is observable in the log. */
 ESP_LOGE(TAG_RX, "control final queue unavailable/full; dropping final");
}

static void queue_write_rsp(uint32_t request_id, bool success, uint32_t error_code,
                            const char *error_msg)
{
 write_rsp_desc_t rsp = {
  .request_id = request_id,
  .success = success,
  .error_code = error_code,
 };
 if (error_msg) {
  strncpy(rsp.error_msg, error_msg, sizeof(rsp.error_msg) - 1);
  rsp.error_msg[sizeof(rsp.error_msg) - 1] = '\0';
 }
 if (s_write_rsp_q && xQueueSend(s_write_rsp_q, &rsp, 0) == pdTRUE) return;
 /* WriteRsp is a transport-bearing response; do not call the callback from a
  * bus worker when the bounded hand-off is unavailable. */
 ESP_LOGE(TAG_RX, "write response queue unavailable/full; dropping request=%" PRIu32,
          request_id);
}

static bool report_alloc_block(bool critical, uint8_t *index)
{
 QueueHandle_t free_q = critical ? s_report_critical_free : s_report_telemetry_free;
 if (!free_q || !index) return false;
 return xQueueReceive(free_q, index, 0) == pdTRUE;
}

static bool report_alloc_emergency_block(uint8_t *index)
{
 if (!s_report_critical_emergency_free || !index) return false;
 return xQueueReceive(s_report_critical_emergency_free, index, 0) == pdTRUE;
}

static void report_enqueue(uint32_t channel_id, uint64_t timestamp_us,
                           uint32_t sequence, const uint8_t *data, size_t len,
                           uint32_t error_code, uint32_t request_id,
                           uint32_t edge_device_id, uint32_t command_template_id,
                           uint8_t command_index)
{
 bool critical = report_is_critical(error_code, request_id, edge_device_id,
                                    command_template_id);
 if (len > REPORT_PAYLOAD_BLOCK_SIZE || (!data && len != 0)) {
  ESP_LOGW(TAG_RX, "DataReport payload too large (%u > %u)",
           (unsigned)len, (unsigned)REPORT_PAYLOAD_BLOCK_SIZE);
  if (!critical) {
   report_stats_note_drop();
   return;
  }
  /* Keep error reporting on the publisher task even for malformed oversized
   * critical responses; never call the transport callback from RX/cmd code. */
  error_code = 0x02;
  data = NULL;
  len = 0;
 }

 uint8_t index = 0;
 bool emergency = false;
 if (!report_alloc_block(critical, &index)) {
  if (!critical) {
   report_stats_note_drop();
   return;
  }
  emergency = report_alloc_emergency_block(&index);
  if (!emergency) {
   /* This is only possible when the reserved normal and emergency slots are
    * both occupied.  Count it explicitly; transport remains off this task. */
   ESP_LOGE(TAG_RX, "critical report pools exhausted");
   report_stats_note_drop();
   return;
  }
 }

 uint8_t *dst = emergency ? s_critical_emergency_payload[index]
                          : (critical ? s_critical_payload[index]
                                      : s_telemetry_payload[index]);
 if (len) memcpy(dst, data, len);
 report_desc_t desc = {
  .channel_id = channel_id, .timestamp_us = timestamp_us, .sequence = sequence,
  .error_code = error_code, .request_id = request_id,
  .edge_device_id = edge_device_id, .command_template_id = command_template_id,
  .command_index = command_index, .block_index = index, .len = (uint16_t)len,
  .critical = critical, .emergency = emergency,
 };
 QueueHandle_t q = emergency ? s_report_critical_emergency_q
                             : (critical ? s_report_critical_q : s_report_telemetry_q);
 if (!q || xQueueSend(q, &desc, 0) != pdTRUE) {
  if (emergency) report_free_emergency_block(index);
  else report_free_block(critical, index);
  report_stats_note_drop();
  return;
 }
 UBaseType_t queued = uxQueueMessagesWaiting(s_report_critical_q) +
                      uxQueueMessagesWaiting(s_report_critical_emergency_q) +
                      uxQueueMessagesWaiting(s_report_telemetry_q);
 /* D-14：高水位由中立组件维护（CAS 逻辑一并搬过去）。 */
 report_stats_note_queue_depth((uint32_t)queued);
}

static void report_path_init(void)
{
 if (s_report_path_started) return;
#if COLLECTOR_MEM_PSRAM_ENABLED
 /* Prefer PSRAM, fall back to internal RAM.  Fail closed: a NULL pool would
  * turn the first sample into a load from address 0, so the whole report path
  * (and therefore bus_worker_start) refuses to come up instead. */
 if (s_telemetry_payload == NULL) {
  s_telemetry_payload = collector_mem_alloc_pref_psram(
      (size_t)REPORT_TELEMETRY_BLOCKS * REPORT_PAYLOAD_BLOCK_SIZE);
 }
 if (s_streams == NULL) {
  s_streams = collector_mem_alloc_pref_psram(
      (size_t)SCHED_MAX_CHANNELS * sizeof(stream_rx_t));
  if (s_streams) memset(s_streams, 0, (size_t)SCHED_MAX_CHANNELS * sizeof(stream_rx_t));
 }
 if (!worker_buffers_ready()) {
  ESP_LOGE(TAG_RX, "report/stream buffer allocation failed; report path not started");
  collector_mem_free(s_telemetry_payload); s_telemetry_payload = NULL;
  collector_mem_free(s_streams); s_streams = NULL;
  return;
 }
#endif
 s_report_critical_free = xQueueCreate(REPORT_CRITICAL_BLOCKS, sizeof(uint8_t));
 s_report_critical_emergency_free = xQueueCreate(REPORT_CRITICAL_EMERGENCY_BLOCKS, sizeof(uint8_t));
 s_report_telemetry_free = xQueueCreate(REPORT_TELEMETRY_BLOCKS, sizeof(uint8_t));
 s_report_critical_q = xQueueCreate(REPORT_CRITICAL_QUEUE_DEPTH, sizeof(report_desc_t));
 s_report_critical_emergency_q = xQueueCreate(REPORT_CRITICAL_EMERGENCY_BLOCKS, sizeof(report_desc_t));
 s_report_telemetry_q = xQueueCreate(REPORT_TELEMETRY_QUEUE_DEPTH, sizeof(report_desc_t));
 s_control_final_q = xQueueCreate(CONTROL_FINAL_QUEUE_DEPTH, sizeof(control_final_desc_t));
 s_write_rsp_q = xQueueCreate(WRITE_RSP_QUEUE_DEPTH, sizeof(write_rsp_desc_t));
 s_report_ready_set = xQueueCreateSet(CONTROL_FINAL_QUEUE_DEPTH + WRITE_RSP_QUEUE_DEPTH +
                                      REPORT_CRITICAL_QUEUE_DEPTH +
                                      REPORT_CRITICAL_EMERGENCY_BLOCKS + REPORT_TELEMETRY_QUEUE_DEPTH);
 if (!s_report_critical_free || !s_report_telemetry_free || !s_report_critical_q ||
     !s_report_critical_emergency_free || !s_report_critical_emergency_q ||
     !s_report_telemetry_q || !s_control_final_q || !s_write_rsp_q || !s_report_ready_set ||
     xQueueAddToSet(s_control_final_q, s_report_ready_set) != pdPASS ||
     xQueueAddToSet(s_write_rsp_q, s_report_ready_set) != pdPASS ||
     xQueueAddToSet(s_report_critical_q, s_report_ready_set) != pdPASS ||
     xQueueAddToSet(s_report_critical_emergency_q, s_report_ready_set) != pdPASS ||
     xQueueAddToSet(s_report_telemetry_q, s_report_ready_set) != pdPASS) {
  ESP_LOGE(TAG_RX, "report path initialization failed");
  report_path_deinit();
  return;
 }
 for (uint8_t i = 0; i < REPORT_CRITICAL_BLOCKS; i++) (void)xQueueSend(s_report_critical_free, &i, 0);
 for (uint8_t i = 0; i < REPORT_CRITICAL_EMERGENCY_BLOCKS; i++) (void)xQueueSend(s_report_critical_emergency_free, &i, 0);
 for (uint8_t i = 0; i < REPORT_TELEMETRY_BLOCKS; i++) (void)xQueueSend(s_report_telemetry_free, &i, 0);
 report_stats_reset();
 s_report_path_started = true;
 if (xTaskCreate(report_task, "report_tx", REPORT_TASK_STACK, NULL,
                 REPORT_TASK_PRIO, &s_report_task_h) != pdPASS) {
  ESP_LOGE(TAG_RX, "report task creation failed");
  s_report_path_started = false;
  report_path_deinit();
 }
}

static void report_path_deinit(void)
{
 if (s_report_task_h) { vTaskDelete(s_report_task_h); s_report_task_h = NULL; }
 if (s_report_ready_set) {
 if (s_control_final_q) (void)xQueueRemoveFromSet(s_control_final_q, s_report_ready_set);
 if (s_write_rsp_q) (void)xQueueRemoveFromSet(s_write_rsp_q, s_report_ready_set);
 if (s_report_critical_q) (void)xQueueRemoveFromSet(s_report_critical_q, s_report_ready_set);
  if (s_report_critical_emergency_q) (void)xQueueRemoveFromSet(s_report_critical_emergency_q, s_report_ready_set);
 if (s_report_telemetry_q) (void)xQueueRemoveFromSet(s_report_telemetry_q, s_report_ready_set);
  vQueueDelete(s_report_ready_set);
  s_report_ready_set = NULL;
 }
 if (s_report_critical_q) { vQueueDelete(s_report_critical_q); s_report_critical_q = NULL; }
 if (s_report_critical_emergency_q) { vQueueDelete(s_report_critical_emergency_q); s_report_critical_emergency_q = NULL; }
 if (s_report_telemetry_q) { vQueueDelete(s_report_telemetry_q); s_report_telemetry_q = NULL; }
 if (s_control_final_q) { vQueueDelete(s_control_final_q); s_control_final_q = NULL; }
 if (s_write_rsp_q) { vQueueDelete(s_write_rsp_q); s_write_rsp_q = NULL; }
 if (s_report_critical_free) { vQueueDelete(s_report_critical_free); s_report_critical_free = NULL; }
 if (s_report_critical_emergency_free) { vQueueDelete(s_report_critical_emergency_free); s_report_critical_emergency_free = NULL; }
 if (s_report_telemetry_free) { vQueueDelete(s_report_telemetry_free); s_report_telemetry_free = NULL; }
#if COLLECTOR_MEM_PSRAM_ENABLED
 /* Free only after the queues and the report task are gone, so no descriptor
  * can still reference a block.  Restart re-allocates in report_path_init(). */
 collector_mem_free(s_telemetry_payload); s_telemetry_payload = NULL;
 collector_mem_free(s_streams); s_streams = NULL;
#endif
 s_report_path_started = false;
}

/* 8.1: Runtime counters */
static uint32_t s_rx_timeout_count[SCHED_MAX_CHANNELS];

/* ⭐ 2026-10-10：命令 fence 的事件等待对象（每总线槽一个）。
 *
 * 语义：**二值信号量**，由 pending 出队方 give，由 cmd_task 在
 * wait_for_uart_response_slot 里 take。见 UART_RESPONSE_WAIT_MS 处的说明
 * （为什么不用 task notification 复用 s_batch_rx[].waiter）。
 *
 * 生命周期：与 pending 队列一同在 bus_worker 启动时创建、停止时删除。
 * 为 NULL 时等待路径退化为原来的轮询（安全降级，不会崩）。 */
static SemaphoreHandle_t s_pending_done[SCHED_MAX_CHANNELS];

/* 唤醒在 fence 上等待的 cmd_task。
 *
 * 调用点：**每一个把 pending 队列清空的路径**都要调用它，否则等待者只能靠
 * UART_RESPONSE_WAIT_MS 超时兜底 —— 那会让本次优化失效（退化成慢轮询）。
 * 用 xSemaphoreGive（而非 FromISR）：全部调用点都在任务上下文。 */
static void notify_pending_done(int ch_idx)
{
 if (ch_idx < 0 || ch_idx >= SCHED_MAX_CHANNELS) return;
 SemaphoreHandle_t sem = s_pending_done[ch_idx];
 if (sem) (void)xSemaphoreGive(sem);
 bus_engine_wake();
}

static void notify_batch_waiter(batch_rx_state_t *state)
{
 if (!state) return;
 TaskHandle_t waiter = state->waiter;
 if (waiter) xTaskNotifyGive(waiter);
 bus_engine_wake();
}

static bool has_pending_cmd(bus_runtime_t *rt, int ch_idx);
static bool wait_for_uart_response_slot(bus_runtime_t *rt, int ch_idx,
                                        const char *tag, const bus_cmd_t *cmd);

/* Queue-set membership is rebuilt only while all workers are suspended.  A
 * manifest may move a logical Channel between UART0 and UART1, so the RX
 * path must discover event queues from the active runtime rather than keeping
 * a fixed port-to-device table. */
static void rebuild_uart_event_set(bus_runtime_t *rt)
{
 destroy_uart_event_set();
 if (!rt) return;

 QueueSetHandle_t set = xQueueCreateSet(UART_EVENT_SET_CAPACITY);
 if (!set) {
  ESP_LOGE(TAG_RX, "failed to create UART event queue set");
  return;
 }

 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  /* STREAM buses: UART and USB both deliver uart_event_t notifications, so both
   * join the same queue set and share rx_task's single wait path.  USB is the
   * native C6 USB endpoint (no baud, no pins); it is NOT a UART controller. */
  if (!rt->bus_ctx[i].initialized ||
      (rt->bus_ctx[i].bus_type != BUS_TYPE_UART &&
       rt->bus_ctx[i].bus_type != BUS_TYPE_USB))
   continue;
  QueueHandle_t event_queue = bus_dma_uart_event_queue(&rt->bus_ctx[i]);
  if (!event_queue) {
   ESP_LOGE(TAG_RX, "UART channel slot %d has no event queue", i);
   continue;
  }
  bool already_added = false;
  for (int j = 0; j < i; j++) {
   if (rt->bus_ctx[j].initialized &&
       bus_dma_uart_event_queue(&rt->bus_ctx[j]) == event_queue) {
    already_added = true;
    break;
   }
  }
  if (already_added) continue;

  /* FreeRTOS xQueueAddToSet REFUSES a member whose queue is not empty
   * (FreeRTOS-Kernel/queue.c: "Cannot add a queue/semaphore to a queue set
   * if there are already items in the queue/semaphore" -> pdFAIL).
   *
   * This is not theoretical: a UART driver starts delivering RX events from
   * the instant uart_driver_install() registers its ISR, so any byte arriving
   * between driver install and this rebuild leaves the event queue non-empty
   * and makes the attach FAIL.  The failure is SELF-LOCKING: a queue that
   * never enters the set is never selected by rx_task, so it is never drained,
   * so it stays non-empty and every later rebuild fails too.  The old code
   * only logged, and the queue was never recorded in s_uart_event_members[],
   * so destroy_uart_event_set() could not even reset it.  Field impact
   * (2026-09-22): a real rain gauge stayed unreadable for 7 hours with
   * RX_TASK events=0, while the health path reported the channel as OK.
   *
   * Draining first satisfies the kernel precondition and breaks the lock.
   * No payload is lost: these entries are "there is data" notifications;
   * rx_append_from_event() keeps reading the driver ring via bus_dma_read()
   * until it is empty, so the bytes are picked up on the next wake-up. */
  taskENTER_CRITICAL(&s_uart_set_mux);
  uart_event_t stale;
  while (xQueueReceive(event_queue, &stale, 0) == pdTRUE) { /* drain */ }
  BaseType_t added = xQueueAddToSet(event_queue, set);
  taskEXIT_CRITICAL(&s_uart_set_mux);

  if (added != pdPASS) {
   /* Not survivable: without membership the channel is invisible to rx_task.
    * Record it anyway so the next destroy_uart_event_set() can reset it, and
    * keep the failure loud instead of leaving a silent, permanently
    * unreadable channel behind. */
   ESP_LOGE(TAG_RX, "failed to add UART channel slot %d event queue (attach refused; channel will be unreadable)", i);
  }
  if (s_uart_event_member_count < SCHED_MAX_CHANNELS) {
   s_uart_event_members[s_uart_event_member_count++] = event_queue;
  }
 }
 s_uart_event_set = set;
}

void bus_worker_set_callbacks(write_rsp_cb_t wr_cb, data_rpt_cb_t dr_cb)
{
 s_write_rsp_cb = wr_cb;
 s_data_rpt_cb  = dr_cb;
}

void bus_worker_set_channel_cmd_v2_final_cb(channel_cmd_v2_final_cb_t cb)
{
 s_channel_cmd_v2_final_cb = cb;
}

void bus_worker_set_data_batch_cb(data_batch_cb_t cb)
{
 s_data_batch_cb = cb;
}
/* D-06：编码器是否已注入。
 * 存在的理由：未注入时 DataBatch 会静默退回逐样本 0x03 ——
 * 该状态此前【无法从外部观测】（弱符号让它看起来总是"已注入"）。
 * 启动门禁与诊断据此判断，而不是靠人猜。 */
bool bus_worker_data_batch_encoder_present(void)
{
    return s_data_batch_cb != NULL;
}


/* ------------------------------------------------------------------ */
/*  P2-2: Turnaround delay helpers                                    */
/* ------------------------------------------------------------------ */

static uint32_t compute_turnaround_us(const bus_dma_ctx_t *ctx)
{
 /* The USB transport is a full-duplex virtual serial port with no wire-level
  * turnaround, and cfg is a union -- reading cfg.uart here would alias the USB
  * member and produce a garbage delay. */
 if (ctx->bus_type == BUS_TYPE_USB) return 0;
 int32_t cfg = ctx->cfg.uart.turnaround_us;
 if (cfg == -1) return 0; /* Full duplex — no turnaround */
 uint32_t us;
 if (cfg == 0) {
  uint32_t baud = ctx->cfg.uart.baud;
  if (!baud) return 0;
  us = 38500000UL / baud; /* Modbus RTU 3.5 char interval */
 } else {
  us = (uint32_t)cfg;
 }
 if (us > 100000) us = 100000; /* Cap at 100ms */
 return us;
}

/* ------------------------------------------------------------------ */
/*  Enqueue pending cmd for rx_task correlation                       */
/* ------------------------------------------------------------------ */

static bool enqueue_pending(bus_runtime_t *rt, int ch_idx, const bus_cmd_t *cmd)
{
 pending_cmd_t pcmd = {
  .edge_device_id  = cmd->edge_device_id,
  .command_template_id = cmd->command_template_id,
  .command_index   = cmd->command_index,
  .request_id      = (cmd->type == CMD_SAMPLE) ? 0 : cmd->request_id,
  .read_size       = cmd->read_size,
  .tx_timestamp    = esp_timer_get_time(),
  .rx_timeout_ms   = (cmd->type == CMD_WRITE) ? cmd->rx_timeout_ms : 1000,
  .channel_cmd_v2  = cmd->channel_cmd_v2,
  .control_slot    = cmd->control_slot,
 };
 pcmd.cmd_data_len = (cmd->tx_len < PENDING_CMD_DATA_MAX)
   ? cmd->tx_len : PENDING_CMD_DATA_MAX;
 if (pcmd.cmd_data_len > 0) {
  memcpy(pcmd.cmd_data, cmd->tx_data, pcmd.cmd_data_len);
 }
 (void)rt;
 if (!bus_pending_push(ch_idx, &pcmd)) {
         ESP_LOGW(TAG_ENGINE, "pending slot busy ch%d, dropping", ch_idx);
         return false;
 }
 return true;
}

static void complete_control(const bus_cmd_t *cmd, bool success, uint32_t code,
                             const uint8_t *raw, size_t raw_len)
{
 if (cmd->channel_cmd_v2)
  queue_control_final(cmd->control_slot, success, code, raw, raw_len);
}

typedef struct {
 uint32_t kind;
 uint8_t tx[CMD_TX_MAX];
 size_t tx_len;
 uint32_t read_size;
 uint32_t rx_timeout_ms;
 uint32_t post_tx_delay_ms;
} batch_step_t;

static bool decode_batch_step(const uint8_t *data, size_t len, batch_step_t *step)
{
 if (!data || !step) return false;
 frame_decoder_t dec;
 frame_field_t field;
 bool seen[6] = {false};
 memset(step, 0, sizeof(*step));
 if (frame_decoder_init_sub(&dec, data, len) != FRAME_OK) return false;
 for (;;) {
  frame_err_t err = frame_decoder_next(&dec, &field);
  if (err == FRAME_DONE) break;
  if (err != FRAME_OK || field.field_num == 0 || field.field_num > 5 || seen[field.field_num]) return false;
  seen[field.field_num] = true;
  if (field.field_num == 2) {
   if (field.wire_type != WIRE_LENGTH_DELIMITED || field.value.bytes.len == 0 || field.value.bytes.len > CMD_TX_MAX) return false;
   memcpy(step->tx, field.value.bytes.ptr, field.value.bytes.len);
   step->tx_len = field.value.bytes.len;
   continue;
  }
  if (field.wire_type != WIRE_VARINT || field.value.varint > UINT32_MAX) return false;
  switch (field.field_num) {
  case 1: step->kind = (uint32_t)field.value.varint; break;
  case 3: step->read_size = (uint32_t)field.value.varint; break;
  case 4: step->rx_timeout_ms = (uint32_t)field.value.varint; break;
  case 5: step->post_tx_delay_ms = (uint32_t)field.value.varint; break;
  default: break;
  }
 }
 return seen[1] && seen[2] && seen[3] && seen[4] && seen[5] && step->kind <= 3 &&
        step->tx_len > 0 && step->read_size <= 256 && step->rx_timeout_ms > 0 &&
        step->rx_timeout_ms <= 30000 && step->post_tx_delay_ms <= 30000;
}

/* ================================================================== */
/*  ChannelCmdV2 multi-step batch state machine (non-blocking)        */
/*                                                                    */
/*  The engine never blocks for a batch step: each step is TX'd, then  */
/*  polled against s_batch_rx[ch] (filled by rx_task) on later engine  */
/*  passes.  execute_uart_batch() below keeps the old synchronous      */
/*  driver signature for host tests by pumping the same state machine. */
/* ================================================================== */

#define UART_BATCH_IDLE_GAP_US 10000

enum { BATCH_STEP_START_FAIL = 0, BATCH_STEP_STARTED = 1 };
enum {
    BATCH_POLL_RUNNING = 0,
    BATCH_POLL_STEP_DONE = 1,
    BATCH_POLL_ALL_DONE = 2,
    BATCH_POLL_FAIL = 3,
};

static void batch_clear_state(int ch_idx)
{
    s_plan_active[ch_idx] = false;
    s_chan[ch_idx].batch_active = false;
    s_chan[ch_idx].batch_waiting = false;
    s_batch_rx[ch_idx].waiter = NULL;
}

/* Claim a batch: borrow the plan from the msg_handler slot, drain stale
 * driver bytes and initialise the per-channel state machine.  Mirrors the
 * legacy execute_uart_batch() prologue (top-level guards leave the caller's
 * error_code untouched). */
static bool batch_begin(int ch_idx, bus_dma_ctx_t *ctx, const bus_cmd_t *cmd)
{
    if (ch_idx < 0 || ch_idx >= SCHED_MAX_CHANNELS || !ctx || !cmd) return false;
    const uint8_t *plan = NULL;
    size_t plan_len = 0;
    uint8_t plan_steps = 0;
    if (!channel_cmd_v2_borrow_plan(cmd->control_slot, &plan, &plan_len, &plan_steps))
        return false;
    if (plan_steps < 2 || plan_steps > CMD_BATCH_MAX_STEPS || plan_len == 0) return false;

    bus_channel_state_t *cs = &s_chan[ch_idx];
    uint8_t drain[128];
    while (bus_dma_read(ctx, drain, sizeof(drain)) > 0) { }
    memset(&s_batch_rx[ch_idx], 0, sizeof(s_batch_rx[ch_idx]));
    memset(cs->batch_raw, 0, sizeof(cs->batch_raw));
    cs->batch_active = true;
    cs->batch_cmd = *cmd;
    cs->batch_steps = plan_steps;
    cs->batch_index = 0;
    cs->batch_cursor = 0;
    cs->batch_encoded = 1;
    cs->batch_raw[0] = plan_steps;
    cs->batch_read_size = 0;
    cs->batch_timeout_ms = 0;
    cs->batch_kind = 0;
    cs->batch_ready_us = 0;
    cs->batch_deadline_us = 0;
    cs->batch_waiting = false;
    cs->batch_error_code = 0;
    s_plan_active[ch_idx] = true;
    return true;
}

/* Decode + transmit the next step.  Sets batch_error_code on failure using
 * the legacy segmented codes: 0x1100+step (plan/decode), 0x1200+step (TX),
 * 0x1300+step (final raw buffer overflow). */
static int batch_start_step(int ch_idx, bus_dma_ctx_t *ctx, int64_t now)
{
    bus_channel_state_t *cs = &s_chan[ch_idx];
    uint8_t i = cs->batch_index;
    const uint8_t *plan = NULL;
    size_t plan_len = 0;
    uint8_t plan_steps = 0;
    if (!channel_cmd_v2_borrow_plan(cs->batch_cmd.control_slot, &plan, &plan_len,
                                    &plan_steps) ||
        plan_steps != cs->batch_steps || plan_len == 0) {
        cs->batch_error_code = 0x1100U + i;
        return BATCH_STEP_START_FAIL;
    }
    if (cs->batch_cursor + 2 > plan_len) {
        cs->batch_error_code = 0x1100U + i;
        return BATCH_STEP_START_FAIL;
    }
    uint16_t step_len = (uint16_t)plan[cs->batch_cursor] |
                        ((uint16_t)plan[cs->batch_cursor + 1] << 8);
    cs->batch_cursor += 2;
    if (step_len == 0 || cs->batch_cursor + step_len > plan_len) {
        cs->batch_error_code = 0x1100U + i;
        return BATCH_STEP_START_FAIL;
    }
    batch_step_t step;
    if (!decode_batch_step(plan + cs->batch_cursor, step_len, &step)) {
        cs->batch_error_code = 0x1100U + i;
        return BATCH_STEP_START_FAIL;
    }
    cs->batch_cursor += step_len;

    /* Reset the hand-off before TX so a fast peripheral response cannot race
     * a post-write reset. */
    s_batch_rx[ch_idx].len = 0;
    s_batch_rx[ch_idx].last_rx_us = 0;
    s_batch_rx[ch_idx].error = false;
    if (bus_dma_write(ctx, step.tx, step.tx_len) != ESP_OK) {
        cs->batch_error_code = 0x1200U + i;
        return BATCH_STEP_START_FAIL;
    }

    /* Turnaround + post-TX delay become a not-before deadline instead of a
     * blocking delay: other channels and the RX task keep running. */
    uint32_t turn_us = compute_turnaround_us(ctx);
    int64_t ready = now;
    if (turn_us > 10000) ready += (int64_t)(((turn_us + 999) / 1000) * 1000);
    else if (turn_us > 1000) ready += (int64_t)turn_us;
    if (step.post_tx_delay_ms > 0) ready += (int64_t)step.post_tx_delay_ms * 1000;

    if (cs->batch_encoded + 3 > CONTROL_FINAL_RAW_MAX) {
        cs->batch_error_code = 0x1300U + i;
        return BATCH_STEP_START_FAIL;
    }
    cs->batch_raw[cs->batch_encoded] = (uint8_t)step.kind;
    cs->batch_raw[cs->batch_encoded + 1] = 0;
    cs->batch_raw[cs->batch_encoded + 2] = 0;
    cs->batch_kind = (uint8_t)step.kind;
    cs->batch_read_size = step.read_size;
    cs->batch_timeout_ms = step.rx_timeout_ms;
    cs->batch_ready_us = ready;
    cs->batch_deadline_us = ready + (int64_t)step.rx_timeout_ms * 1000;
    cs->batch_waiting = true;
    return BATCH_STEP_STARTED;
}

/* Non-blocking response predicate for the active step.
 *   1. suspend/error/overflow => fail 0x1400+step;
 *   2. expected > 0 && len >= expected => complete with exactly expected B;
 *   3. line idle (>= 10 ms since last byte): expected==0 => complete with
 *      len B; expected>0 && len < expected => fail 0x1400+step;
 *   4. hard timeout => fail 0x1400+step. */
static int batch_poll_step(int ch_idx, int64_t now)
{
    bus_channel_state_t *cs = &s_chan[ch_idx];
    if (!cs->batch_waiting) return BATCH_POLL_RUNNING;
    batch_rx_state_t *rx = &s_batch_rx[ch_idx];
    uint8_t i = cs->batch_index;
    if (__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE) || rx->error) {
        cs->batch_error_code = 0x1400U + i;
        return BATCH_POLL_FAIL;
    }
    if (now < cs->batch_ready_us) return BATCH_POLL_RUNNING;

    size_t len = rx->len;
    size_t cap = (cs->batch_encoded + 2 <= CONTROL_FINAL_RAW_MAX)
        ? (CONTROL_FINAL_RAW_MAX - cs->batch_encoded - 2) : 0;
    if (len > cap) {
        cs->batch_error_code = 0x1400U + i;
        return BATCH_POLL_FAIL;
    }
    uint32_t expected = cs->batch_read_size;
    size_t out_len = 0;
    bool complete = false;
    if (expected > 0 && len >= expected) {
        out_len = expected;   /* declared length is a lower bound */
        complete = true;
    } else if (len > 0 && rx->last_rx_us > 0 &&
               now - rx->last_rx_us >= UART_BATCH_IDLE_GAP_US) {
        if (expected == 0 || len >= expected) {
            out_len = len;
            complete = true;
        } else {
            cs->batch_error_code = 0x1400U + i;
            return BATCH_POLL_FAIL;
        }
    }
    if (!complete) {
        if (now - cs->batch_ready_us >= ((int64_t)cs->batch_timeout_ms + 1) * 1000) {
            cs->batch_error_code = 0x1400U + i;
            return BATCH_POLL_FAIL;
        }
        return BATCH_POLL_RUNNING;
    }
    if (out_len > cap) {
        cs->batch_error_code = 0x1400U + i;
        return BATCH_POLL_FAIL;
    }
    cs->batch_raw[cs->batch_encoded] = cs->batch_kind;
    cs->batch_raw[cs->batch_encoded + 1] = (uint8_t)(out_len & 0xffU);
    cs->batch_raw[cs->batch_encoded + 2] = (uint8_t)(out_len >> 8);
    if (out_len > 0) memcpy(cs->batch_raw + cs->batch_encoded + 3, rx->data, out_len);
    cs->batch_encoded += 3 + out_len;
    cs->batch_index++;
    cs->batch_waiting = false;
    s_batch_rx[ch_idx].len = 0;
    s_batch_rx[ch_idx].last_rx_us = 0;
    s_batch_rx[ch_idx].error = false;
    if (cs->batch_index >= cs->batch_steps) return BATCH_POLL_ALL_DONE;
    return BATCH_POLL_STEP_DONE;
}

/* Synchronous driver kept for host tests (and any future blocking caller):
 * pumps the same per-channel state machine until completion. */
static bool __attribute__((unused)) execute_uart_batch(int ch_idx, bus_dma_ctx_t *ctx,
                               const bus_cmd_t *cmd, uint8_t *raw, size_t *raw_len,
                               uint32_t *error_code)
{
    if (ch_idx < 0 || ch_idx >= SCHED_MAX_CHANNELS || !ctx || !cmd || !raw ||
        !raw_len || !error_code) return false;
    if (!bus_core_state_ensure()) return false;
    batch_clear_state(ch_idx);
    if (!batch_begin(ch_idx, ctx, cmd)) return false;
    int64_t now = esp_timer_get_time();
    for (;;) {
        if (!s_chan[ch_idx].batch_waiting) {
            if (batch_start_step(ch_idx, ctx, now) != BATCH_STEP_STARTED) {
                *error_code = s_chan[ch_idx].batch_error_code;
                batch_clear_state(ch_idx);
                *raw_len = 0;
                return false;
            }
        }
        int poll = batch_poll_step(ch_idx, now);
        if (poll == BATCH_POLL_RUNNING) { now = esp_timer_get_time(); continue; }
        if (poll == BATCH_POLL_FAIL) {
            *error_code = s_chan[ch_idx].batch_error_code;
            batch_clear_state(ch_idx);
            *raw_len = 0;
            return false;
        }
        if (poll == BATCH_POLL_ALL_DONE) {
            memcpy(raw, s_chan[ch_idx].batch_raw, s_chan[ch_idx].batch_encoded);
            *raw_len = s_chan[ch_idx].batch_encoded;
            batch_clear_state(ch_idx);
            return true;
        }
        now = esp_timer_get_time();
    }
}

/* 响应栅栏判据：这条命令发出前，是否必须先等上一条 UART/USB 响应收完。
 *
 * 为什么需要栅栏：UART/USB 的响应不带 request id，FIFO 里先到的字节会被算给
 * 后发的那条命令。所以只要一条命令「会收到响应」，就必须等上一条 pending
 * 响应被 rx_task 收完再发。
 *
 * 为什么要把 channel_cmd_v2 也算进来（2026-12-15 生产缺陷）：
 *   ChannelCmdV2 批处理的首步常常声明 read_size == 0（只写不读，靠行空闲定
 *   帧），旧判据 (type == CMD_SAMPLE || read_size > 0) 对它不成立，于是它会
 *   在 1Hz 的 read_comprehensive(0x0F) 响应还在途中时直接发写帧。采样响应
 *   混进 s_batch_rx 的批处理缓冲后，最终 raw 超过 V2_MAX_RX(128) ⇒
 *   error_code = 1005 V2_ERR_FINAL_OVERFLOW ⇒ 服务端记 final_failed，但 0xE1
 *   写步骤其实已经执行 —— 现场表现就是「显示失败、实际已开关」。
 *
 * 仅看标量字段：plan 属于 control 槽位，借用契约不允许跨阻塞等待持有，
 * 而新引擎用「通道有 pending 时暂不出队」替代了原来的阻塞等待，
 * 因此这里不做 channel_cmd_v2_borrow_plan() 探测。
 *
 * 非 UART/USB 总线（SPI/I2C）由引擎自己 transact，天然一问一答，
 * 不需要栅栏。 */
static bool __attribute__((unused)) uart_cmd_needs_response_fence(const bus_cmd_t *cmd)
{
    return bus_cmd_requires_response_fence(cmd);
}

/* ================================================================== */
/*  bus_engine — single event-driven engine for every channel         */
/* ================================================================== */

static bool engine_is_stream_bus(const bus_dma_ctx_t *ctx)
{
    return ctx && (ctx->bus_type == BUS_TYPE_UART || ctx->bus_type == BUS_TYPE_USB);
}

static int64_t engine_turnaround_delay_us(const bus_dma_ctx_t *ctx)
{
    uint32_t us = compute_turnaround_us(ctx);
    /* Legacy apply_turnaround_delay(): <=1 ms was ignored, 1-10 ms was a
     * busy-wait, >10 ms was a tick-rounded vTaskDelay.  The engine turns the
     * same amount into a per-channel not-before deadline. */
    if (us > 10000) return (int64_t)(((us + 999) / 1000) * 1000);
    if (us > 1000) return (int64_t)us;
    return 0;
}

static void engine_finish_batch(int ch_idx, bool ok, uint32_t code)
{
    bus_channel_state_t *cs = &s_chan[ch_idx];
    bus_cmd_t cmd = cs->batch_cmd;
    size_t raw_len = ok ? cs->batch_encoded : 0;
    const uint8_t *raw = ok ? cs->batch_raw : NULL;
    if (!ok && __atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) code = 1007;
    batch_clear_state(ch_idx);
    complete_control(&cmd, ok, ok ? 0 : code, raw, raw_len);
    if (ok) scheduler_notify_channel_success(cmd.channel_id);
    else scheduler_notify_channel_error(cmd.channel_id);
}

static void engine_batch_advance(int ch_idx, bus_dma_ctx_t *ctx, int64_t now)
{
    bus_channel_state_t *cs = &s_chan[ch_idx];
    for (;;) {
        if (!cs->batch_active) return;
        if (!cs->batch_waiting) {
            if (__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) {
                engine_finish_batch(ch_idx, false, 1007);
                return;
            }
            if (batch_start_step(ch_idx, ctx, now) != BATCH_STEP_STARTED) {
                engine_finish_batch(ch_idx, false, cs->batch_error_code);
                return;
            }
        }
        int poll = batch_poll_step(ch_idx, now);
        if (poll == BATCH_POLL_RUNNING) return;
        if (poll == BATCH_POLL_FAIL) {
            engine_finish_batch(ch_idx, false, cs->batch_error_code);
            return;
        }
        if (poll == BATCH_POLL_ALL_DONE) {
            engine_finish_batch(ch_idx, true, 0);
            return;
        }
        now = esp_timer_get_time();
    }
}

/* UART/USB single command: TX + pending registration.  Never blocks: the
 * response is completed later by rx_task, and the channel's turnaround /
 * post-TX delay is recorded as next_tx_us so other channels keep flowing. */
static void engine_dispatch_uart_cmd(bus_runtime_t *rt, int ch_idx, bus_dma_ctx_t *ctx,
                                     const bus_cmd_t *cmd, int64_t now)
{
    bus_channel_state_t *cs = &s_chan[ch_idx];
    const uint8_t *probe_plan = NULL;
    size_t probe_len = 0;
    uint8_t probe_steps = 0;
    bool has_plan = cmd->channel_cmd_v2 &&
                    channel_cmd_v2_borrow_plan(cmd->control_slot, &probe_plan,
                                               &probe_len, &probe_steps) &&
                    probe_steps > 0;
    if (has_plan) {
        if (!batch_begin(ch_idx, ctx, cmd)) {
            complete_control(cmd, false, 0x1000, NULL, 0);
            scheduler_notify_channel_error(cmd->channel_id);
            return;
        }
        engine_batch_advance(ch_idx, ctx, now);
        return;
    }

    if (cmd->type == CMD_WRITE) {
        esp_err_t e = bus_dma_write(ctx, cmd->tx_data, cmd->tx_len);
        if (e == ESP_OK) {
            if (cmd->read_size > 0) {
                /* Register correlation immediately after TX.  A fast Modbus
                 * slave can start replying before the configured post-TX
                 * delay expires; delaying this enqueue would turn that valid
                 * reply into uncorrelated telemetry. */
                bool pending_enqueued = enqueue_pending(rt, ch_idx, cmd);
                if (!pending_enqueued) complete_control(cmd, false, 0xFFFF, NULL, 0);
                int64_t cooldown = engine_turnaround_delay_us(ctx);
                if (cmd->channel_cmd_v2 && cmd->delay_ms > 0)
                    cooldown += (int64_t)cmd->delay_ms * 1000;
                cs->next_tx_us = now + cooldown;
            } else if (cmd->channel_cmd_v2) {
                complete_control(cmd, true, 0, NULL, 0);
            }
            if (!cmd->channel_cmd_v2) queue_write_rsp(cmd->request_id, true, 0, NULL);
            scheduler_notify_channel_success(cmd->channel_id);
        } else {
            if (cmd->channel_cmd_v2) complete_control(cmd, false, (uint32_t)e, NULL, 0);
            else queue_write_rsp(cmd->request_id, false, (uint32_t)e, "bus err");
            scheduler_notify_channel_error(cmd->channel_id);
        }
    } else if (cmd->type == CMD_SAMPLE) {
        esp_err_t e = bus_dma_write(ctx, cmd->tx_data, cmd->tx_len);
        if (e != ESP_OK) {
            /* Do NOT report success here (2026-09-22 field fix): a sampled
             * channel's health is owned solely by rx_task, which observes the
             * actual response (or its timeout). */
            scheduler_notify_channel_error(cmd->channel_id);
        } else {
            (void)enqueue_pending(rt, ch_idx, cmd);
        }
        cs->next_tx_us = now + engine_turnaround_delay_us(ctx);
    }
}

/* SPI/I2C single command: atomic transact, executed inline by default (or
 * by the optional bus_sync task when spi_i2c_sync_task is configured). */
static void engine_dispatch_sync_cmd(bus_runtime_t *rt, bus_dma_ctx_t *ctx,
                                     const bus_cmd_t *cmd)
{
    uint8_t rx[256];
    size_t rl = 0;
    if (cmd->type == CMD_WRITE) {
        esp_err_t e;
        if (cmd->read_size > 0) {
            size_t cap = cmd->read_size < sizeof(rx) ? cmd->read_size : sizeof(rx);
            e = bus_dma_transact(ctx, cmd->tx_data, cmd->tx_len, rx, cap, &rl);
        } else {
            e = bus_dma_transact(ctx, cmd->tx_data, cmd->tx_len, rx, sizeof(rx), &rl);
        }
        if (e == ESP_OK) {
            if (cmd->channel_cmd_v2) complete_control(cmd, true, 0, rx, rl);
            else queue_write_rsp(cmd->request_id, true, 0, NULL);
            scheduler_notify_channel_success(cmd->channel_id);
            if (cmd->read_size > 0 && rl > 0) {
                uint64_t ts = (uint64_t)esp_timer_get_time();
                report_enqueue(cmd->channel_id, ts,
                               next_report_sequence(rt, cmd->channel_id), rx, rl, 0,
                               cmd->request_id, cmd->edge_device_id,
                               cmd->command_template_id, cmd->command_index);
            }
        } else {
            if (cmd->channel_cmd_v2) complete_control(cmd, false, (uint32_t)e, NULL, 0);
            else queue_write_rsp(cmd->request_id, false, (uint32_t)e, "bus err");
            scheduler_notify_channel_error(cmd->channel_id);
        }
    } else if (cmd->type == CMD_SAMPLE) {
        esp_err_t e = bus_dma_transact(ctx, cmd->tx_data, cmd->tx_len, rx, sizeof(rx), &rl);
        if (e == ESP_OK) {
            scheduler_notify_channel_success(cmd->channel_id);
            if (rl > 0) {
                uint64_t ts = (uint64_t)esp_timer_get_time();
                report_enqueue(cmd->channel_id, ts,
                               next_report_sequence(rt, cmd->channel_id), rx, rl, 0,
                               0, cmd->edge_device_id, cmd->command_template_id,
                               cmd->command_index);
            }
        } else {
            /* Legacy spi_i2c_cmd_loop never reported a channel error when a
             * sample transact failed (its else branch was attached to the
             * type check, not to e == ESP_OK).  Keep the observable outcome
             * consistent for both bus types: a failed transact is an error. */
            scheduler_notify_channel_error(cmd->channel_id);
        }
    }
}

/* Try to hand one queued command to channel ch_idx.  Returns true when a
 * command left the pool (whether it completed immediately or is now in
 * flight).  Responses are never awaited here. */
static bool engine_dispatch_channel(bus_runtime_t *rt, int ch_idx, int64_t now,
                                    bool stream_only, bool sync_only)
{
    if (!rt || ch_idx < 0 || ch_idx >= SCHED_MAX_CHANNELS) return false;
    bus_dma_ctx_t *ctx = &rt->bus_ctx[ch_idx];
    if (!ctx->initialized || rt->bus_ch[ch_idx] == 0) return false;
    bool stream = engine_is_stream_bus(ctx);
    if (stream_only && !stream) return false;
    if (sync_only && stream) return false;
    bus_channel_state_t *cs = &s_chan[ch_idx];
    if (cs->batch_active) return false;
    if (now < cs->next_tx_us) return false;
    bool allow_fenced = !bus_pending_has(ch_idx);
    bus_cmd_t cmd;
    if (!pool_pick_for_channel(rt->bus_ch[ch_idx], allow_fenced,
                               &cs->control_burst, &cmd)) return false;
    if (cmd.channel_cmd_v2) {
        ESP_LOGI(TAG_ENGINE, "V2 execute ch=%lu tx=%u read=%lu timeout=%lu slot=%u",
                 (unsigned long)cmd.channel_id, (unsigned)cmd.tx_len,
                 (unsigned long)cmd.read_size, (unsigned long)cmd.rx_timeout_ms,
                 (unsigned)cmd.control_slot);
    }
    if (stream) engine_dispatch_uart_cmd(rt, ch_idx, ctx, &cmd, now);
    else engine_dispatch_sync_cmd(rt, ctx, &cmd);
    return true;
}

static void engine_run_once(bus_runtime_t *rt, bool stream_only, bool sync_only)
{
    if (!bus_core_state_ensure()) return;
    int64_t now = esp_timer_get_time();
    engine_purge_orphan_commands(rt);
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        bus_dma_ctx_t *ctx = &rt->bus_ctx[i];
        if (!ctx->initialized || rt->bus_ch[i] == 0) continue;
        bool stream = engine_is_stream_bus(ctx);
        if (stream_only && !stream) continue;
        if (sync_only && stream) continue;
        if (s_chan[i].batch_active) engine_batch_advance(i, ctx, now);
    }
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        (void)engine_dispatch_channel(rt, i, now, stream_only, sync_only);
    }
}

/* Next wake-up deadline: batch step readiness/idle/timeout, per-channel TX
 * cooldown, or an immediate pass when a queued command is dispatchable. */
#define ENGINE_WAKE_PERIOD_MS 50
static TickType_t engine_next_wait_ticks(bus_runtime_t *rt, bool stream_only, bool sync_only)
{
    int64_t now = esp_timer_get_time();
    int64_t next_us = now + (int64_t)ENGINE_WAKE_PERIOD_MS * 1000;
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        bus_dma_ctx_t *ctx = &rt->bus_ctx[i];
        if (!ctx->initialized || rt->bus_ch[i] == 0) continue;
        bool stream = engine_is_stream_bus(ctx);
        if (stream_only && !stream) continue;
        if (sync_only && stream) continue;
        bus_channel_state_t *cs = &s_chan[i];
        if (cs->batch_active) {
            if (!cs->batch_waiting) return 0;
            int64_t wake = cs->batch_deadline_us;
            if (cs->batch_ready_us > now && cs->batch_ready_us < wake)
                wake = cs->batch_ready_us;
            if (s_batch_rx[i].len > 0 && s_batch_rx[i].last_rx_us > 0) {
                int64_t idle = s_batch_rx[i].last_rx_us + UART_BATCH_IDLE_GAP_US;
                if (idle < wake) wake = idle;
            }
            if (wake < next_us) next_us = wake;
            continue;
        }
        if (bus_pending_has(i)) continue;   /* completion wakes the engine */
        if (!pool_channel_has_queued(rt->bus_ch[i])) continue;
        if (now < cs->next_tx_us) {
            if (cs->next_tx_us < next_us) next_us = cs->next_tx_us;
        } else {
            return 0;
        }
    }
    int64_t delta = next_us - now;
    if (delta <= 0) return 0;
    TickType_t ticks = pdMS_TO_TICKS((uint32_t)((delta + 999) / 1000));
    return ticks == 0 ? 1 : ticks;
}

/* bus_engine stack watermark (words) for scheduler_get_performance(). */
static uint32_t bus_engine_stack_high_water_words(void)
{
    TaskHandle_t engine = s_engine_task_h;
    return engine ? (uint32_t)uxTaskGetStackHighWaterMark(engine) : 0;
}

/* One engine iteration: run scheduler policy against the same monotonic
 * microsecond clock, then advance/dispatch bus channels. */
static void bus_engine_tick_once(bus_runtime_t *rt, bool stream_only, bool sync_only)
{
    uint64_t now_us = (uint64_t)esp_timer_get_time();
#if BUS_ENGINE_USE_SCHEDULER
    /* Only the main bus_engine task drives the scheduler policy; the optional
     * spi_i2c_sync_task fallback (sync_only) must not tick or wait on it. */
    if (!sync_only) scheduler_tick(now_us);
#else
    (void)now_us;
#endif
    engine_run_once(rt, stream_only, sync_only);
}

/* Wait budget = min(engine deadlines, scheduler next due).  The scheduler cap
 * prevents an idle engine's 50 ms wait from missing 10 ms samples. */
static TickType_t bus_engine_wait_ticks(bus_runtime_t *rt, bool stream_only, bool sync_only)
{
    TickType_t wait = engine_next_wait_ticks(rt, stream_only, sync_only);
#if BUS_ENGINE_USE_SCHEDULER
    if (!sync_only) {
        uint64_t now_us = (uint64_t)esp_timer_get_time();
        uint32_t due_ms = scheduler_next_due_ms(now_us);
        if (due_ms != UINT32_MAX) {
            TickType_t due_ticks = pdMS_TO_TICKS(due_ms);
            if (due_ticks < wait) wait = due_ticks;
        }
    }
#endif
    return wait;
}

static void bus_engine_task_loop(bus_runtime_t *rt, bool stream_only, bool sync_only,
                                 EventBits_t suspend_bit)
{
    ESP_LOGI(TAG_ENGINE, "Started (prio=%d, %s)", (int)uxTaskPriorityGet(NULL),
             sync_only ? "SPI/I2C sync" : "event-driven");
    esp_task_wdt_add(NULL);
    for (;;) {
        esp_task_wdt_reset();
        wait_if_suspended(suspend_bit);
        bus_engine_tick_once(rt, stream_only, sync_only);
        TickType_t wait = bus_engine_wait_ticks(rt, stream_only, sync_only);
        if (wait == 0) {
            vTaskDelay(0);   /* yield, then re-check the drainable work */
            continue;
        }
        (void)ulTaskNotifyTake(pdTRUE, wait);
    }
}

static void bus_engine_task(void *pv)
{
    bus_runtime_t *rt = (bus_runtime_t *)pv;
    /* With the sync fallback enabled, bus_sync owns SPI/I2C channels and the
     * main engine owns UART/USB only. */
    bus_engine_task_loop(rt, s_core_cfg.spi_i2c_sync_task, false, SUSPEND_ENGINE_BIT);
}

static void bus_sync_task(void *pv)
{
    bus_runtime_t *rt = (bus_runtime_t *)pv;
    bus_engine_task_loop(rt, false, true, SUSPEND_SYNC_BIT);
}

/* ------------------------------------------------------------------ */
/*  P3: rx_task — transparent UART byte pipe with automatic boundary   */
/*  Explicit lengths complete immediately; length-less input is emitted */
/*  in fixed blocks and closed by the common 10ms idle timeout.         */
/* ------------------------------------------------------------------ */

/* ⭐ 2026-10-10 压测修复（待办 3）：软 idle 兜底从 10ms 降到 2ms。
 *
 * 定位过程（先证明它是不是瓶颈，再决定改不改）：
 *   · **主动轮询路径（有 pending + read_size）不经过这里** ——
 *     bus_rx_boundary_length 一收满 read_size 就返回，既不等本常量、
 *     也不依赖硬件 timeout_flag。所以 10ms **不是** 27 req/s 的原因
 *     （那个已由 P2 的 21ms 轮询 fence 解释并修复）。
 *   · 本常量只影响两类"长度未声明"的场景：
 *       (a) length-less 协议（GPS NMEA 等）—— 但 P3-1 已让**硬件
 *           timeout_flag**（uart_set_rx_timeout(port, 4) = 4 字符静默）
 *           优先成为权威边界，软兜底只是它缺席时的后备；
 *       (b) **真被动数据**（无 pending 命令）—— 见 bus_rx_boundary.h 的 P3 修复。
 *
 * 取值依据（不是拍脑袋）：
 *   · 硬件 timeout 在 115200 下是 4 字符 = 347 us、921600 下 43 us；
 *     2ms 给硬件事件留了 5.8x（115200）～46x（921600）的余量，
 *     足够覆盖 rx_task 被更高优先级任务抢占后的调度延迟。
 *   · 旧值 10ms 是被动路径的**最坏延迟下限**，对 100Hz 级采集明显过大。
 *   · 不能降到 ~0：IDF 不保证 FIFO 溢出时一定发 TOUT 事件（见 P3-1 注释），
 *     软兜底必须在硬件事件缺席时仍能把帧关掉，否则该帧会一直挂在缓冲区
 *     直到 rx_timeout_ms（默认 1000ms）才失败。
 *   · 也不能降到低于一次任务切换的量级，否则会与硬件事件竞争、把
 *     同一个帧的两次完成路径都触发（虽然 emit_buffered_frame 是唯一写者、
 *     不会重复完成，但会增加无谓唤醒）。
 *   ⇒ 2ms 是"远大于硬件窗口 + 远小于采集周期"的折中。 */
#define UART_IDLE_THRESHOLD_US 2000  /* protocol-neutral idle completion deadline */

/* s_streams storage is declared next to s_telemetry_payload above (the PSRAM
 * branch must be visible to report_path_init before this point). */
static int64_t     s_last_rx_us[SCHED_MAX_CHANNELS];
static uint32_t    s_rx_sequence[SCHED_MAX_CHANNELS];
static bool        s_stream_chunked[SCHED_MAX_CHANNELS];
static uint32_t    s_rx_overflow_count[SCHED_MAX_CHANNELS];
static uint32_t    s_rx_error_count[SCHED_MAX_CHANNELS];

static bool has_pending_cmd(bus_runtime_t *rt, int ch_idx)
{
 (void)rt;
 return bus_pending_has(ch_idx);
}

/* Emit complete fixed-size chunks as soon as they are available.  A command
 * with an explicit read_size is emitted exactly at that length; a generic
 * command with no length is chunked at the common boundary and remains tied
 * to the pending descriptor until the final idle gap. */
static void emit_ready_stream_chunks(bus_runtime_t *rt, int idx, int64_t now_us)
{
 stream_rx_t *s = &s_streams[idx];
 while (s->len > 0) {
  pending_cmd_t pcmd;
  bool pending = bus_pending_peek(idx, &pcmd);
  size_t target = bus_rx_boundary_length(s->len, pending,
                                         pending && pcmd.channel_cmd_v2,
                                         pending ? pcmd.read_size : 0);
  if (target == 0) return;
  bool consume_pending = false;
  if (pending && pcmd.read_size > 0) {
   consume_pending = true;
  }

  if (pending && pcmd.channel_cmd_v2) {
   queue_control_final(pcmd.control_slot, true, 0, s->buffer, target);
  } else {
   report_enqueue(rt->bus_ch[idx], (uint64_t)now_us, ++s_rx_sequence[idx],
    s->buffer, target, 0, pending ? pcmd.request_id : 0,
    pending ? pcmd.edge_device_id : 0,
    pending ? pcmd.command_template_id : 0,
    pending ? pcmd.command_index : 0);
  }
  if (pending && consume_pending) (void)bus_pending_take(idx, &pcmd);
  if (pending && consume_pending) notify_pending_done(idx);
  if (pending && !consume_pending) s_stream_chunked[idx] = true;
  s->len -= target;
  if (s->len > 0) memmove(s->buffer, s->buffer + target, s->len);
  if (consume_pending && s->len == 0) s_last_rx_us[idx] = 0;
 }
}

static uint32_t next_report_sequence(bus_runtime_t *rt, uint32_t channel_id)
{
 if (rt) {
  for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
   if (rt->bus_ch[i] == channel_id) return ++s_rx_sequence[i];
  }
 }
 static uint32_t fallback_sequence;
 return ++fallback_sequence;
}

/* A UART response has no inherent request ID.  Sending a second read before
 * rx_task has consumed the first response makes the FIFO head own the next
 * bytes, associating a control reply with a periodic sample (or vice versa).
 * rx_task releases this bounded fence after a complete response or timeout. */
static bool __attribute__((unused)) wait_for_uart_response_slot(bus_runtime_t *rt, int ch_idx,
                                        const char *tag, const bus_cmd_t *cmd)
{
 if (__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) return false;
 if (ch_idx < 0 || !has_pending_cmd(rt, ch_idx)) return true;
 ESP_LOGI(tag, "waiting for pending UART response ch=%lu before %s",
          (unsigned long)cmd->channel_id,
          cmd->channel_cmd_v2 ? "V2 command" : "next command");
 /* ⭐ 2026-10-10：事件等待替代轮询（原来每轮 5ms 的 vTaskDelay 实测耗 21ms，
  * 把单通道吞吐钉死在 ~27 req/s 且与波特率无关 —— 见 UART_RESPONSE_WAIT_MS
  * 处的完整分析）。
  *
  * 语义要点（改动时必须保持）：
  *   1. 超时用 UART_RESPONSE_WAIT_MS 兜底：任何漏唤醒最多多等这么久，不会死等。
  *      超时后回到循环顶部重新判断，行为与旧轮询一致（只是不再固定睡 5ms）。
  *   2. 信号量为 NULL（未初始化/已释放）时退化为原来的 vTaskDelay 轮询，
  *      保证生命周期边界上不崩。
  *   3. 循环结束后主动非阻塞 take 一次，清掉可能残留的 give，
  *      避免把陈旧唤醒"透支"给下一次 fence 等待。 */
 SemaphoreHandle_t sem = s_pending_done[ch_idx];
 while (has_pending_cmd(rt, ch_idx)) {
  if (__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) return false;
  if (sem) {
   (void)xSemaphoreTake(sem, pdMS_TO_TICKS(UART_RESPONSE_WAIT_MS));
  } else {
   vTaskDelay(pdMS_TO_TICKS(UART_RESPONSE_WAIT_MS));
  }
 }
 if (sem) (void)xSemaphoreTake(sem, 0);
 return !__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE);
}

static int uart_slot_from_event_queue(bus_runtime_t *rt,
                                      QueueSetMemberHandle_t member)
{
 if (!rt || !member) return -1;
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  if (!rt->bus_ctx[i].initialized ||
      (rt->bus_ctx[i].bus_type != BUS_TYPE_UART &&
       rt->bus_ctx[i].bus_type != BUS_TYPE_USB))
   continue;
  if (bus_dma_uart_event_queue(&rt->bus_ctx[i]) == member) return i;
 }
 return -1;
}

static void rx_append_from_event(bus_runtime_t *rt, int idx, uint8_t *rx,
                                 size_t rx_cap)
{
 stream_rx_t *s = &s_streams[idx];
 for (;;) {
  size_t n = bus_dma_read(&rt->bus_ctx[idx], rx, rx_cap);
  if (n == 0) break;
  s_last_rx_us[idx] = esp_timer_get_time();
  if (s->overflow) {
   /* Continue draining the controller ring, but do not append bytes to an
    * already invalid frame.  The idle path emits one explicit failure. */
   continue;
  }
  if (s->len + n > STREAM_RX_BUF_SIZE) {
   s_rx_overflow_count[idx]++;
   ESP_LOGW(TAG_RX, "ch%d rx overflow (len=%d+%d > %d), flushing boundary",
    idx, (int)s->len, (int)n, (int)STREAM_RX_BUF_SIZE);
   emit_ready_stream_chunks(rt, idx, s_last_rx_us[idx]);
   if (s->len + n > STREAM_RX_BUF_SIZE) {
    /* The current response is no longer frameable.  Do not clear the
     * condition into a successful idle/short response. */
    s->overflow = true;
    s->len = 0;
    continue;
   }
  }
  if (n > STREAM_RX_BUF_SIZE) {
   s_rx_overflow_count[idx]++;
   s->overflow = true;
   s->len = 0;
   continue;
  }
  memcpy(s->buffer + s->len, rx, n);
  s->len += n;
  emit_ready_stream_chunks(rt, idx, s_last_rx_us[idx]);
  if (n < rx_cap) break;
 }
}

/* P3 (2026-10-10): the frame-emission body was split out of
 * complete_idle_response so the hardware frame boundary (UART RX timeout,
 * reported as uart_event_t::timeout_flag) can reuse it verbatim instead of
 * going through the boundary-length heuristic, which is a no-op for
 * length-less protocols (bus_rx_boundary_length returns 0 while
 * buffered < BUS_RX_FIXED_BLOCK_SIZE).
 *
 * This function is the SINGLE writer that closes a frame.  It clears
 * s->len / s_stream_chunked / s_last_rx_us under the caller's critical
 * section, so whichever caller wins (idle fallback or hardware TOUT) makes
 * the other one a no-op: the loser sees s_last_rx_us == 0 and returns
 * immediately.  A frame therefore cannot be completed twice. */
static bool emit_buffered_frame(bus_runtime_t *rt, int idx, int64_t now_us)
{
 stream_rx_t *s = &s_streams[idx];

 if (s->overflow) {
  pending_cmd_t pcmd;
  bool pending = bus_pending_take(idx, &pcmd);
   if (pending) notify_pending_done(idx);
  if (pending && pcmd.channel_cmd_v2) {
   queue_control_final(pcmd.control_slot, false, 0x02, NULL, 0);
  } else if (pending) {
   report_enqueue(rt->bus_ch[idx], (uint64_t)now_us, ++s_rx_sequence[idx],
    NULL, 0, 0x02, pcmd.request_id, pcmd.edge_device_id,
    pcmd.command_template_id, pcmd.command_index);
  } else {
   report_enqueue(rt->bus_ch[idx], (uint64_t)now_us, ++s_rx_sequence[idx],
    NULL, 0, 0x02, 0, 0, 0, 0);
  }
  s->len = 0;
  s->overflow = false;
  s_stream_chunked[idx] = false;
  s_last_rx_us[idx] = 0;
  return true;
 }

 /* A length-less pending response may have emitted one or more full chunks.
  * The idle gap closes that descriptor even when the final chunk ended
  * exactly on a boundary and there are no residual bytes. */
 if (s->len == 0 && s_stream_chunked[idx] && has_pending_cmd(rt, idx)) {
  pending_cmd_t pcmd;
  if (bus_pending_take(idx, &pcmd)) {
   notify_pending_done(idx);
   s_stream_chunked[idx] = false;
   s_last_rx_us[idx] = 0;
   return true;
  }
 }
 if (s->len == 0) return false;

 if (has_pending_cmd(rt, idx)) {
  pending_cmd_t pcmd;
  if (!bus_pending_peek(idx, &pcmd)) return false;
  /* Short-read rule.  For the legacy write-response path a reply shorter than
   * read_size means the slave answered incompletely, and that must stay an
   * error.  ChannelCmdV2 is different (2026-10-03): read_size there is the
   * node's RX *window* (<=256, the size of the control-final buffer), not a
   * promise about the vendor frame length.  A single-step V2 command always
   * reaches the node as CMD_WRITE (bus_manager.c:1064), and V2 carries no
   * per-action length: an ASCII sensor reply is one line of ~15-40 bytes
   * whose exact length is not knowable to the node.  Erroring on it made
   * every variable-length read permanently fail with 0x03 (a Techfine
   * "HBAT\r" -> "(...)\r" read could never satisfy a fixed length), while
   * declaring read_size == 0 instead completed the control with NO data at
   * all (:985).  So for V2 the line-idle gap is the authoritative frame
   * boundary: deliver what arrived and let the server, which owns the
   * per-action verifier (VerifyControlAction), decide whether it is valid.
   * A genuinely silent sensor still fails, via expire_uart_state() timeout. */
  if (pcmd.read_size > 0 && s->len < pcmd.read_size && !pcmd.channel_cmd_v2) {
   (void)bus_pending_take(idx, &pcmd);
   notify_pending_done(idx);
   /* Short read = the sensor answered incompletely: a command error.
    * 2026-09-30: move the counter the server reads (sched_command_t), not
    * only the channel-level backoff counter. */
   (void)scheduler_notify_command_outcome(rt->bus_ch[idx], pcmd.edge_device_id,
                                          pcmd.command_template_id,
                                         pcmd.command_index, false);
   if (pcmd.channel_cmd_v2) {
    queue_control_final(pcmd.control_slot, false, 0x03, NULL, 0);
   } else {
    report_enqueue(rt->bus_ch[idx], (uint64_t)now_us, ++s_rx_sequence[idx],
     NULL, 0, 0x03, pcmd.request_id, pcmd.edge_device_id,
     pcmd.command_template_id, pcmd.command_index);
   }
   s->len = 0;
   s_stream_chunked[idx] = false;
   s_last_rx_us[idx] = 0;
   return true;
  }
  /* A complete response for a pending descriptor is the ONE place a sampled
   * channel is genuinely healthy, so this is where success is reported
   * (2026-09-22 field fix).  CMD_SAMPLE no longer reports success at
   * TX-accept time.  It is also the only place that clears the per-command
   * error streak, so the reported counter can fall back to 0 on recovery. */
  (void)scheduler_notify_command_outcome(rt->bus_ch[idx], pcmd.edge_device_id,
                                          pcmd.command_template_id,
                                         pcmd.command_index, true);
  if (pcmd.channel_cmd_v2) {
   queue_control_final(pcmd.control_slot, true, 0, s->buffer, s->len);
  } else {
   report_enqueue(rt->bus_ch[idx], (uint64_t)now_us, ++s_rx_sequence[idx],
    s->buffer, s->len, 0, pcmd.request_id, pcmd.edge_device_id,
    pcmd.command_template_id, pcmd.command_index);
  }
  (void)bus_pending_take(idx, &pcmd);
   notify_pending_done(idx);
 } else {
  /* Passive/terminal data follows the same automatic boundary path. */
  report_enqueue(rt->bus_ch[idx], (uint64_t)now_us, ++s_rx_sequence[idx],
   s->buffer, s->len, 0, 0, 0, 0, 0);
 }
 s->len = 0;
 s_stream_chunked[idx] = false;
 s_last_rx_us[idx] = 0;
 return true;
}

/* P3-2 (2026-10-10): is a hardware frame boundary still in flight for this
 * slot?  The UART driver reports the end of an idle-less frame through
 * uart_event_t::timeout_flag, which is queued asynchronously.  If the 10 ms
 * software fallback fired first, it would emit the bytes received so far as
 * one frame, and the still-queued TOUT would then emit the remainder as a
 * second frame — one response split in two.  The fallback therefore yields
 * whenever the slot's UART event queue is non-empty: a TOUT arrives within
 * ~0.35 ms at 115200 (4 character times), so a 10 ms quiet period with an
 * empty event queue is genuine idle. */
static bool hw_boundary_pending(bus_runtime_t *rt, int idx)
{
#ifdef EHOME_HOST_TESTS
    /* The host stub has no event queue; its driver is synchronous. */
    (void)rt; (void)idx;
    return false;
#else
    QueueHandle_t q = bus_dma_uart_event_queue(&rt->bus_ctx[idx]);
    return q != NULL && uxQueueMessagesWaiting(q) > 0;
#endif
}

static bool complete_idle_response(bus_runtime_t *rt, int idx, int64_t now_us)
{
 if (s_last_rx_us[idx] == 0 ||
     now_us - s_last_rx_us[idx] < UART_IDLE_THRESHOLD_US)
  return false;

 /* P3-2: let a queued hardware boundary win; it is the authoritative frame
  * end for length-less protocols.  See hw_boundary_pending(). */
 if (hw_boundary_pending(rt, idx)) return false;

 return emit_buffered_frame(rt, idx, now_us);
}

/* 行状态事件（BREAK/PARITY/FRAME）的日志限流。
 *
 * 2026-10-04 实机观察：某台 S3 上 slot1 的 UART_BREAK（type=1）以约 50 次/秒
 * 持续触发，55 秒内打出 2826 行同样的 WARN。后果不是"日志多"这么轻：
 *
 *   1) 串口控制台被灌满，出现大量交错/截断的半行（实测 70 秒内 32 行损坏），
 *      而**真正要看的错误日志恰好被挤掉** —— 我因此连续多轮拿不到配置事务的
 *      拒绝原因，只能靠猜，浪费了大量时间；
 *   2) 该 WARN 会被 log_capture 收进日志环（它是 WARN，manifest level>=1 即捕获），
 *      一旦日志上传链路打开，就是每秒约 50 条 MQTT 帧的洪水。
 *
 * 只对**重复的同一类行状态事件**限流：窗口内前几条立即打印，之后打一条聚合摘要
 * （含被抑制条数），再安静到下一个周期。
 *
 * 重要：限的是**日志**，不是**计量**。s_rx_error_count 等计数器照常累加，
 * 任何依赖计数的健康上报都不受影响。
 */
#define RX_LINESTATUS_LOG_PERIOD_MS 5000
#define RX_LINESTATUS_LOG_BURST 3

typedef struct {
    int64_t window_start_us;
    uint32_t in_window;
    uint32_t suppressed;
} rx_linestatus_log_t;

static rx_linestatus_log_t s_rx_linestatus_log[SCHED_MAX_CHANNELS];

/* 返回 true 表示调用方应当打印；false 表示已被限流（并已在本窗口补过摘要）。 */
static bool rx_linestatus_log_should_emit(int idx)
{
    if (idx < 0 || idx >= SCHED_MAX_CHANNELS) return true;
    rx_linestatus_log_t *st = &s_rx_linestatus_log[idx];
    const int64_t now = esp_timer_get_time();
    const int64_t period = (int64_t)RX_LINESTATUS_LOG_PERIOD_MS * 1000;
    if (st->window_start_us == 0 || now - st->window_start_us >= period) {
        st->window_start_us = now;
        st->in_window = 0;
        st->suppressed = 0;
    }
    st->in_window++;
    if (st->in_window <= RX_LINESTATUS_LOG_BURST) return true;
    st->suppressed++;
    /* 抑制开始后补一条摘要，之后安静到下一个窗口。 */
    return st->suppressed == 1;
}

static void handle_uart_event(bus_runtime_t *rt, int idx,
                              const uart_event_t *event, uint8_t *rx,
                              size_t rx_cap)
{
 if (!rt || idx < 0 || idx >= SCHED_MAX_CHANNELS || !event || !rx || rx_cap == 0)
  return;

 /* ChannelCmdV2 batch responses share the same UART event owner as ordinary
  * traffic.  While a batch is active, hand bytes to its bounded response
  * buffer and wake the command task; never let this path fall back to a
  * second reader or to the transparent stream accumulator. */
 if (s_plan_active[idx]) {
  batch_rx_state_t *state = &s_batch_rx[idx];
  switch (event->type) {
  case UART_DATA:
  case UART_PATTERN_DET:
   for (;;) {
    size_t n = bus_dma_read(&rt->bus_ctx[idx], rx, rx_cap);
    if (n == 0) break;
    if (state->len + n > sizeof(state->data)) {
     state->error = true;
     (void)bus_dma_flush_input(&rt->bus_ctx[idx]);
     break;
    }
    memcpy(state->data + state->len, rx, n);
    state->len += n;
    state->last_rx_us = esp_timer_get_time();
    if (n < rx_cap) break;
   }
   notify_batch_waiter(state);
   break;
  case UART_FIFO_OVF:
  case UART_BUFFER_FULL:
  case UART_BREAK:
  case UART_PARITY_ERR:
  case UART_FRAME_ERR:
   state->error = true;
   s_rx_error_count[idx]++;
   (void)bus_dma_flush_input(&rt->bus_ctx[idx]);
   notify_batch_waiter(state);
   break;
  default:
   notify_batch_waiter(state);
   break;
  }
  return;
 }

 switch (event->type) {
 case UART_DATA:
 case UART_PATTERN_DET:
  rx_append_from_event(rt, idx, rx, rx_cap);
  /* P3-1 (2026-10-10): use the hardware frame boundary when the driver
   * reports one.  A UART_DATA event carries timeout_flag == false when the
   * FIFO filled up (frame not necessarily over) and true when the RX timeout
   * fired, which means the line went idle for uart_set_rx_timeout() character
   * times — that is the end of a length-less frame (GPS NMEA and friends).
   * Before this, the flag was never read anywhere in the repository and such
   * frames only completed after the 10 ms software fallback.
   *
   * The software fallback stays: the IDF driver does not promise a TOUT event
   * when the FIFO overflowed, so a frame can still be closed by the idle gap.
   * Both paths funnel into emit_buffered_frame(), which is the single writer,
   * so a frame cannot be completed twice. */
  if (event->type == UART_DATA && event->timeout_flag) {
   (void)emit_buffered_frame(rt, idx, esp_timer_get_time());
  }
  break;
 case UART_FIFO_OVF:
 case UART_BUFFER_FULL:
  s_rx_error_count[idx]++;
  s_rx_overflow_count[idx]++;
  s_streams[idx].len = 0;
  s_streams[idx].overflow = true;
  s_last_rx_us[idx] = esp_timer_get_time();
  (void)bus_dma_flush_input(&rt->bus_ctx[idx]);
  /* Do not print cfg.uart.port here: cfg is a union and this branch also runs for
   * USB contexts, where it would read the USB member as a port number. */
  ESP_LOGW(TAG_RX, "slot%d type=%d event=%d size=%" PRIu32 "; input reset",
   idx, (int)rt->bus_ctx[idx].bus_type, (int)event->type,
   (uint32_t)event->size);
  break;
 case UART_BREAK:
 case UART_PARITY_ERR:
 case UART_FRAME_ERR:
  /* USB-UART bridges can leave a line-status event queued while valid bytes
   * arrive immediately afterwards.  Flushing here would discard those
   * bytes before their UART_DATA event is consumed.  Drain any bytes already
   * buffered and preserve the stream boundary; only FIFO/buffer overflow
   * above unconditionally resets the input ring. */
  s_rx_error_count[idx]++;
  rx_append_from_event(rt, idx, rx, rx_cap);
  /* 计数照常（上一行），只有日志受限流 —— 见 rx_linestatus_log_should_emit 的说明。 */
  if (rx_linestatus_log_should_emit(idx)) {
   rx_linestatus_log_t *st = &s_rx_linestatus_log[idx];
   if (st->suppressed > 0) {
    ESP_LOGW(TAG_RX, "slot%d type=%d event=%d size=%" PRIu32
     "; retained buffered input (%" PRIu32 " more like this suppressed in the last %d ms)",
     idx, (int)rt->bus_ctx[idx].bus_type, (int)event->type,
     (uint32_t)event->size, st->suppressed, RX_LINESTATUS_LOG_PERIOD_MS);
   } else {
    ESP_LOGW(TAG_RX, "slot%d type=%d event=%d size=%" PRIu32 "; retained buffered input",
     idx, (int)rt->bus_ctx[idx].bus_type, (int)event->type,
     (uint32_t)event->size);
   }
  }
  break;
 default:
  /* Wakeup and other target-specific events do not carry payload, but are
   * intentionally consumed so they cannot starve DATA events. */
  break;
 }
}

static uint32_t expire_uart_state(bus_runtime_t *rt)
{
 int64_t now_us = esp_timer_get_time();
 uint32_t completions = 0;
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  if (!rt->bus_ctx[i].initialized ||
      (rt->bus_ctx[i].bus_type != BUS_TYPE_UART &&
       rt->bus_ctx[i].bus_type != BUS_TYPE_USB)) continue;

  if (complete_idle_response(rt, i, now_us)) completions++;

  pending_cmd_t pcmd;
  if (!bus_pending_peek(i, &pcmd) ||
      pcmd.rx_timeout_ms == 0 || pcmd.tx_timestamp == 0) continue;
  int64_t elapsed_ms = (now_us - pcmd.tx_timestamp) / 1000;
  if (elapsed_ms <= (int64_t)pcmd.rx_timeout_ms) continue;
  if (!bus_pending_take(i, &pcmd)) continue;
   notify_pending_done(i);
  completions++;
  s_rx_timeout_count[i]++;
  /* This loop covers BUS_TYPE_UART *and* BUS_TYPE_USB (the native USB CDC
   * endpoint speaks the same request/response protocol), so neither the
   * message nor the channel identity may be hardcoded.  Report slot/type
   * like the other rx_task diagnostics in this file (cf. the FIFO-overflow
   * and line-status branches, which print slot%d type=%d). */
  ESP_LOGW(TAG_RX, "RX timeout slot%d type=%d reqID=%lu (%lldms)",
   i, (int)rt->bus_ctx[i].bus_type,
   (unsigned long)pcmd.request_id, (long long)elapsed_ms);
  /* Channel health is owned by rx_task (2026-09-22 field fix): a request that
   * got no answer is a channel error, and only this path can observe that.
   * Previously CMD_SAMPLE reported success at TX-accept time, so a completely
   * unresponsive sensor DECREMENTED error_count and handler_data.c then
   * omitted the EdgeDeviceHealth sub-frame entirely -- the server saw a
   * healthy channel throughout a 7-hour outage.
   *
   * 2026-09-30 (defect 2, statistics-ownership migration): the counter the
   * server actually reads is sched_command_t.error_count, not the channel
   * counter that scheduler_notify_channel_error() bumps.  The channel counter
   * only fed the legacy v1 backoff, so a silent sensor still reported
   * error_code=0.  Address the exact command that was outstanding -- the
   * peeked descriptor carries the (template_id, command_index) pair the
   * scheduler used to build it.  The helper also updates the channel-level
   * counter, so the legacy v1 backoff keeps working unchanged. */
  (void)scheduler_notify_command_outcome(rt->bus_ch[i], pcmd.edge_device_id,
                                          pcmd.command_template_id,
                                         pcmd.command_index, false);
  if (pcmd.channel_cmd_v2) {
   queue_control_final(pcmd.control_slot, false, 1, NULL, 0);
  } else {
   report_enqueue(rt->bus_ch[i], (uint64_t)now_us, ++s_rx_sequence[i], NULL, 0, 0x01,
    pcmd.request_id, pcmd.edge_device_id, pcmd.command_template_id,
    pcmd.command_index);
  }
  /* The timeout already completed the pending descriptor.  Discard every
   * residual stream fragment, not only an overflow marker: a short response
   * that reaches the hard timeout before the idle boundary must never be
   * reclassified as passive telemetry on a later tick. */
  s_streams[i].len = 0;
  s_streams[i].overflow = false;
  s_stream_chunked[i] = false;
  s_last_rx_us[i] = 0;
 }
 return completions;
}

static TickType_t rx_wait_ticks(bus_runtime_t *rt)
{
 int64_t now_us = esp_timer_get_time();
 int64_t next_us = now_us + (int64_t)RX_WAKE_PERIOD_MS * 1000;
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  if (!rt->bus_ctx[i].initialized ||
      (rt->bus_ctx[i].bus_type != BUS_TYPE_UART &&
       rt->bus_ctx[i].bus_type != BUS_TYPE_USB))
   continue;
  if ((s_streams[i].len > 0 || s_streams[i].overflow) && s_last_rx_us[i] > 0) {
   int64_t deadline = s_last_rx_us[i] + UART_IDLE_THRESHOLD_US;
   if (deadline < next_us) next_us = deadline;
  }
  pending_cmd_t pcmd;
  if (bus_pending_peek(i, &pcmd) &&
      pcmd.rx_timeout_ms > 0 && pcmd.tx_timestamp > 0) {
   int64_t deadline = pcmd.tx_timestamp + (int64_t)pcmd.rx_timeout_ms * 1000;
   if (deadline < next_us) next_us = deadline;
  }
 }
 int64_t delta_us = next_us - now_us;
 if (delta_us <= 0) return 0;
 TickType_t ticks = pdMS_TO_TICKS((uint32_t)((delta_us + 999) / 1000));
 return ticks == 0 ? 1 : ticks;
}

static void rx_task(void *pv)
{
 bus_runtime_t *rt = (bus_runtime_t *)pv;
 uint8_t rx[256];

 ESP_LOGI(TAG_RX, "Started (prio=%d, event-driven)", uxTaskPriorityGet(NULL));
 esp_task_wdt_add(NULL);

 uint32_t events = 0, completions = 0;
 TickType_t last_stats = xTaskGetTickCount();

 while (1) {
  esp_task_wdt_reset();
  wait_if_suspended(SUSPEND_RX_BIT);

  QueueSetMemberHandle_t member = NULL;
  if (s_uart_event_set)
   member = xQueueSelectFromSet(s_uart_event_set, rx_wait_ticks(rt));
  if (member) {
   uart_event_t event;
   while (xQueueReceive(member, &event, 0) == pdTRUE) {
    int idx = uart_slot_from_event_queue(rt, member);
    if (idx >= 0) {
     handle_uart_event(rt, idx, &event, rx, sizeof(rx));
     events++;
    }
   }
  }

  completions += expire_uart_state(rt);

  TickType_t now = xTaskGetTickCount();
  if (now - last_stats > pdMS_TO_TICKS(10000)) {
   ESP_LOGI(TAG_RX, "Stats: events=%" PRIu32 " completions=%" PRIu32
    " report_drop=%" PRIu32 " report_q_high=%" PRIu32,
    events, completions, bus_worker_get_report_drop_count(),
    bus_worker_get_report_queue_high_water());
   events = 0;
   completions = 0;
   last_stats = now;
  }
 }
}

/* ------------------------------------------------------------------ */
/*  Public API                                                        */
/* ------------------------------------------------------------------ */

/* D-06 修复（2026-10-06）：此处原有一个 __attribute__((weak)) 的
 * msg_handler_send_data_batch 默认实现 + "若未注入则用它"。
 *
 * 为什么删掉它：
 *   1. 它【违反本组件自己的契约】—— bus_worker.h 里 data_batch_cb_t 的注释
 *      明确写着"Not injected => DataBatch stays disabled"，
 *      弱符号却偷偷给了一个默认实现；
 *   2. 生效与否取决于【链接顺序】（msg_handler 的强符号是否被拉进镜像），
 *      而宿主测试走的是另一套符号表 ⇒ **弱定义一旦生效，DataBatch 静默
 *      退化为逐样本 0x03，且【没有测试会红】**；
 *   3. 它与仓库里既有的做法【不一致】—— main.c 已经对另外两个回调
 *      (bus_worker_set_callbacks / bus_worker_set_channel_cmd_v2_final_cb)
 *      做显式注入，只有这一个用弱符号走捷径。
 *
 * 现在：依赖方向保持单向（main -> bus_worker / main -> msg_handler），
 * 由 main.c 显式注入；未注入时【可见地】失败，而不是静默降级。 */

void bus_core_start(bus_runtime_t *rt)
{
 ensure_suspend_events();
 s_runtime = rt;
 if (!bus_core_state_ensure()) {
  ESP_LOGE("BUS_WORKER", "bus_core state allocation failed; not starting bus workers");
  return;
 }
 bus_core_reset_all_state();

 /* ⭐ 2026-10-10：创建命令 fence 的事件等待对象（每总线槽一个二值信号量）。
  * 见 s_pending_done / UART_RESPONSE_WAIT_MS 的说明。
  * 创建失败不致命：等待路径会退化为 vTaskDelay 轮询（行为正确，只是慢），
  * 因此这里只告警、不中止启动 —— 吞吐退化比"设备起不来"轻得多。 */
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  if (s_pending_done[i]) continue;   /* 重复 start 不重复创建 */
  s_pending_done[i] = xSemaphoreCreateBinary();
  if (!s_pending_done[i]) {
   ESP_LOGW("BUS_WORKER",
            "pending-done semaphore %d unavailable; command fence falls back "
            "to %d ms polling (throughput will be lower)", i, UART_RESPONSE_WAIT_MS);
  }
 }
 /* D-06：未注入就是配置错误，必须【看得见】。静默降级（悄悄退回逐样本
  * 0x03）正是弱符号时代最难查的故障形态。 */
 if (s_data_batch_cb == NULL) {
  ESP_LOGE(TAG_RX, "DataBatch encoder NOT injected: aggregation disabled "
                   "(capability bit may be advertised but 0x20 will never be sent). "
                   "main.c must call bus_worker_set_data_batch_cb().");
  s_data_batch_missing = true;
 }
 report_path_init();
 if (!s_report_path_started) {
  /* report_path_init() failed (or was never able to build its pool).  Starting
   * the RX/engine tasks here would let rx_task write into a NULL stream buffer. */
  ESP_LOGE("BUS_WORKER", "report path unavailable; not starting bus workers");
  return;
 }
 /* The scheduler submits samples through the shared command pool from now on
  * (app_callbacks' scheduler_queues_t handles are all NULL and ignored). */
 scheduler_set_sample_submit(bus_core_submit_sample, bus_core_get_sample_free_slots);
#if BUS_ENGINE_USE_SCHEDULER
 /* Waking from activate/resume must not wait for the 50 ms idle poll; the
 * engine stack watermark feeds scheduler_get_performance(). */
 scheduler_set_wake_cb(bus_engine_wake);
 scheduler_set_stack_water_provider(bus_engine_stack_high_water_words);
#endif
 rebuild_uart_event_set(rt);
 xTaskCreate(rx_task, "rx_task", RX_STACK,
  (void *)rt, RX_PRIO, &s_rx_task_h);
 /* Single event-driven engine replaces the five per-bus cmd tasks
  * (design §15.5).  Task stack total with rx_task + report_tx:
  * 6144 + 4096 + 6144 = 16384 B (was 30720 B). */
 xTaskCreate(bus_engine_task, "bus_engine", ENGINE_STACK,
  (void *)rt, CMD_PRIO, &s_engine_task_h);
 if (s_core_cfg.spi_i2c_sync_task) {
  ESP_LOGW("BUS_WORKER", "fallback enabled: dedicated bus_sync task handles SPI/I2C");
  xTaskCreate(bus_sync_task, "bus_sync", SYNC_STACK,
   (void *)rt, CMD_PRIO, &s_sync_task_h);
 }
}

void bus_worker_start(bus_runtime_t *rt)
{
 bus_core_start(rt);
}

bool bus_core_suspend(void)
{
 if (!ensure_suspend_events()) {
  ESP_LOGE("BUS_WORKER", "Cannot suspend: event group unavailable");
  return false;
 }
 ESP_LOGI("BUS_WORKER", "Suspending and waiting for in-flight transactions");
 xEventGroupClearBits(s_suspend_events, SUSPEND_ALL_BITS);
 __atomic_store_n(&s_suspend_requested, true, __ATOMIC_RELEASE);
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  if (s_plan_active[i]) notify_batch_waiter(&s_batch_rx[i]);
 }
 bus_engine_wake();
 EventBits_t active = 0;
 if (s_rx_task_h) active |= SUSPEND_RX_BIT;
 if (s_engine_task_h) active |= SUSPEND_ENGINE_BIT;
 if (s_sync_task_h) active |= SUSPEND_SYNC_BIT;
 if (active) {
  EventBits_t observed = xEventGroupWaitBits(
      s_suspend_events, active, pdFALSE, pdTRUE,
      pdMS_TO_TICKS(WORKER_SUSPEND_TIMEOUT_MS));
  if ((observed & active) != active) {
   ESP_LOGE("BUS_WORKER", "Suspend timeout: active=0x%02x observed=0x%02x",
            (unsigned)active, (unsigned)observed);
   __atomic_store_n(&s_suspend_requested, false, __ATOMIC_RELEASE);
   xEventGroupClearBits(s_suspend_events, SUSPEND_ALL_BITS);
   return false;
  }
 }
 /* Detach before bus teardown can delete UART driver event queues.  The set
  * is rebuilt after the new dynamic channel/controller assignment is live. */
 destroy_uart_event_set();
 return true;
}

bool bus_worker_suspend(void)
{
 return bus_core_suspend();
}

void bus_core_resume(void)
{
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  s_streams[i].len = 0;
  s_streams[i].overflow = false;
  s_stream_chunked[i] = false;
  s_last_rx_us[i] = 0;
 }
 rebuild_uart_event_set(s_runtime);
 __atomic_store_n(&s_suspend_requested, false, __ATOMIC_RELEASE);
 if (s_suspend_events) xEventGroupClearBits(s_suspend_events, SUSPEND_ALL_BITS);
 bus_engine_wake();
 ESP_LOGI("BUS_WORKER", "Resumed");
}

void bus_worker_resume(void)
{
 bus_core_resume();
}

static void discard_pool_commands(void)
{
 if (!s_cmd_pool) return;
 for (;;) {
  bus_cmd_t cmd;
  bool got = false;
  taskENTER_CRITICAL(&s_bus_state_mux);
  int pick = -1;
  uint32_t seq = UINT32_MAX;
  for (uint32_t i = 0; i < BUS_CMD_POOL_SLOTS; i++) {
   if (s_cmd_pool->slots[i].used && s_cmd_pool->slots[i].sequence < seq) {
    seq = s_cmd_pool->slots[i].sequence;
    pick = (int)i;
   }
  }
  if (pick >= 0) {
   cmd = s_cmd_pool->slots[pick].cmd;
   if (s_cmd_pool->slots[pick].priority == BUS_CMD_PRIO_CONTROL)
    s_cmd_pool->queued_control--;
   else
    s_cmd_pool->queued_sample--;
   s_cmd_pool->slots[pick].used = false;
   got = true;
  }
  taskEXIT_CRITICAL(&s_bus_state_mux);
  if (!got) return;
  if (cmd.channel_cmd_v2) complete_control(&cmd, false, 1007, NULL, 0);
  else if (cmd.type == CMD_WRITE)
   queue_write_rsp(cmd.request_id, false, 1007, "configuration changed before dispatch");
 }
}

void bus_worker_discard_queued(bus_runtime_t *rt)
{
 if (!rt || rt != s_runtime || !__atomic_load_n(&s_suspend_requested, __ATOMIC_ACQUIRE)) return;
 discard_pool_commands();
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  pending_cmd_t pending;
  bool drained = bus_pending_take(i, &pending);
  if (drained) {
   if (pending.channel_cmd_v2)
    queue_control_final(pending.control_slot, false, 1007, NULL, 0);
   else if (pending.request_id)
    queue_write_rsp(pending.request_id, false, 1007, "configuration changed before response");
   notify_pending_done(i);
  }
 }
}

void bus_core_stop(void)
{
 if (s_sync_task_h) { vTaskDelete(s_sync_task_h); s_sync_task_h = NULL; }
 if (s_engine_task_h) { vTaskDelete(s_engine_task_h); s_engine_task_h = NULL; }
 if (s_rx_task_h)  { vTaskDelete(s_rx_task_h);  s_rx_task_h  = NULL; }
 destroy_uart_event_set();
 /* ⭐ 2026-10-10：任务已全部删除，等待者不存在了 —— 释放 fence 信号量。
  * 顺序：必须在 vTaskDelete 之后（否则被删除的任务可能仍持有/等待它）。 */
 for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
  if (s_pending_done[i]) {
   vSemaphoreDelete(s_pending_done[i]);
   s_pending_done[i] = NULL;
  }
 }
 report_path_deinit();
#if BUS_ENGINE_USE_SCHEDULER
 scheduler_set_wake_cb(NULL);
 scheduler_set_stack_water_provider(NULL);
#endif
 bus_core_state_free();
}

void bus_worker_stop(void)
{
 bus_core_stop();
}

uint32_t bus_worker_get_rx_timeout_count(int channel)
{
 if (channel >= 0 && channel < SCHED_MAX_CHANNELS) return s_rx_timeout_count[channel];
 return 0;
}

uint32_t bus_core_get_rx_timeout_count(uint32_t channel_id)
{
 if (s_runtime && s_runtime->bus_ch) {
  for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
   if (s_runtime->bus_ch[i] == channel_id) return s_rx_timeout_count[i];
  }
 }
 return channel_id < SCHED_MAX_CHANNELS ? s_rx_timeout_count[channel_id] : 0;
}

/* D-14：这些 getter 保留为【兼容转发】—— 仍可能有调用方（如诊断打印）。
 * 真正的数据源已在中立组件 report_stats；msg_handler 不再经由这里读取，
 * 因此不再产生依赖环。 */
uint32_t bus_core_get_report_drop_count(void)
{
 return report_stats_get_drop_count();
}

uint32_t bus_core_get_report_queue_high_water(void)
{
 return report_stats_get_queue_high_water();
}

uint32_t bus_worker_get_report_drop_count(void)
{
 return bus_core_get_report_drop_count();
}

uint32_t bus_worker_get_report_queue_high_water(void)
{
 return bus_core_get_report_queue_high_water();
}

bool bus_core_data_batch_encoder_present(void)
{
 return bus_worker_data_batch_encoder_present();
}

uint32_t bus_worker_get_min_stack_watermark(void)
{
 TaskHandle_t handles[] = {s_engine_task_h, s_sync_task_h, s_rx_task_h};
 uint32_t minimum = UINT32_MAX;
 for (size_t i = 0; i < sizeof(handles) / sizeof(handles[0]); i++) {
  if (!handles[i]) continue;
  uint32_t value = (uint32_t)uxTaskGetStackHighWaterMark(handles[i]);
  if (value < minimum) minimum = value;
 }
 return minimum == UINT32_MAX ? 0 : minimum;
}
