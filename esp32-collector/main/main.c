/**
 * @file main.c
 * @brief EHomeSystem ESP32-C6 v2.4 — Unified Bus DMA + Resource Reporting
 *
 * app_main() is the sole entry point.  All business logic lives in:
 *   app_state / app_callbacks / bus_manager / hello_handshake / bus_worker
 */

#include "app_state.h"
#include "board_profile.h"
#include "app_callbacks.h"
#include "bus_manager.h"
#include "hello_handshake.h"
#include "bus_worker.h"
#include "report_stats.h"   /* D-14：注册栈余量 provider */
#include "msg_handler.h"
#include "msg_handler_hooks.h"   /* B2：钩子的唯一声明处（禁止弱符号）*/
#include "crash_diag.h"
#include "boot_guard.h"
#include "device_link_wiring.h"
#include "session_transport.h"  /* 3.0 会话 → transport 适配（MQTT 已移除，唯一传输）*/
#include "mem_guard.h"
#include "msg_handler_internal.h"
#include "config_mgr.h"
#include "scheduler.h"
#include "sync_manager.h"
#include "ota.h"
#include "ota_local.h"   /* BLE OTA_END 真实版本 getter（ota_local_version） */
#include "rgb_led.h"
#include "factory_reset.h"
#include "wifi_mgr.h"
#include "esp_wifi.h"
#include "cert_store.h"
#include "link_cfg.h"
/* BLE 本地管理仅在 CONFIG_EHOME_BLE_ENABLED 打开时编入；关闭时连头文件也不
 * 引入，与 main/CMakeLists.txt 不链接 ble_mgr/ble_ota 的开关保持一致。 */
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)
#include "ble_mgr.h"
#include "ble_ota.h"
#endif
#include "handler_cert.h"
#include "transport.h"
#include "bus_dma.h"
#include "log_stream.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_async_memcpy.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>
#ifdef CONFIG_DEBUG_TCP_ENABLED
#include "ehome_tcp.h"
#endif
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_ota_ops.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_task_wdt.h"   /* 8.3: Task watchdog initialization */

/* RGB LED pin differs by board: S3=GPIO48, C6=GPIO8 */
#ifdef CONFIG_IDF_TARGET_ESP32S3
  #define BOARD_LED_GPIO  48
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
  #define BOARD_LED_GPIO  8
#else
  #define BOARD_LED_GPIO  8
#endif

#define TAG "EHOME"

/* 启动里程碑堆探针（2026-10-05）。
 *
 * 目的：S3 有 211+21+32 KiB 内部 RAM，但配置事务开始时只剩约 13KB 可用，
 * 事务内 apply_buses 又要约 12KB，把堆压到 844 字节，导致 MQTT 上报时
 * lwIP 分配 pbuf 失败（tcp_write errno=11 -> esp-mqtt 判定致命 -> 掉线）。
 *
 * 关键约束：**MQTT 未来要启用 TLS**，所以不能靠裁 mbedTLS / SSL 缓冲来省内存
 * —— TLS 会**增加**内存需求（TLS 上下文通常 16~40KB）。
 * 因此必须先搞清 258KB 内部 RAM 究竟被谁占用：只有找到"真正的过量预留"，
 * 才有空间既让当前明文 MQTT 稳定，又为将来的 TLS 留出余量。
 * 下面在每个子系统初始化后打印 free/largest，按步骤差分即可定位。 */
/* 启动里程碑堆探针只在 EHOME_MEM_DIAG 定义时编译进来。
 *
 * 2026-10-05 定位"配置事务后 MQTT 因内存不足掉线"时，这组探针是决定性的：
 * 它按步骤差分出 apply_buses 单独吃掉约 12KB，并证明 WiFi 启动另吃 63KB。
 * 但它在正常启动时会打 8 行日志，属于诊断噪声，因此默认关闭。
 * 需要时在 main/CMakeLists.txt 加 target_compile_definitions(main PRIVATE EHOME_MEM_DIAG=1)。
 * 注意：失败路径上的内存打印（bus_dma/scheduler/mqtt）**不在此开关内**，
 * 它们只在出错时各打一行，必须保持常开，否则下次同类故障又要重新反推。
 *
 * 口径（2026-10-06，task-7）：下面每个堆打印都**显式并上
 * MALLOC_CAP_INTERNAL**，且 internal 一律在前。开了 CONFIG_SPIRAM_USE_MALLOC
 * 的 s3p 上，裸 MALLOC_CAP_8BIT 是"内部 RAM + PSRAM"的合计：
 *   - largest 跨两个堆取最大值 ⇒ 恒等于 PSRAM 的 8.25 MB 连续块；
 *   - 而同一时刻门禁（mem_guard，2026-10-05 已修为内部口径）看的是 23,552 B。
 * 读数比判决大 350 倍 —— "看着还有 8 MB，下一个 malloc 就失败"正是原始缺陷
 * 报告抱怨的误导信号，所以读数必须与判决同口径。
 *
 * 本文件**两个口径都打**（internal + total）：internal 是门禁判决与"按步骤
 * 差分找消费者"用的口径，total 只在 PSRAM 型号上提供"内部紧、PSRAM 宽裕"的
 * 对照。只打 internal 的同类点各有理由，见 config_apply_transaction.c 与
 * bus_dma.c 的注释。
 *
 * 防回退：host_tests/diag_heap_metric_scan.py 全树断言"8BIT 必须与 INTERNAL
 * 同一语句出现"，任何一处退回裸 8BIT 都会让 ctest 变红。 */
#ifdef EHOME_MEM_DIAG
static void log_boot_heap(const char *stage)
{
    ESP_LOGI(TAG, "[bootheap] %-22s free=%u largest=%u min_ever=%u (internal) | "
                  "free=%u largest=%u min_ever=%u (total)",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
}

/* 60 s 栈采样后的一行堆总览，同样双口径（理由同上）。 */
static void log_stack_heap(void)
{
    ESP_LOGI(TAG, "[stack] ---- heap free=%u largest=%u (internal) | "
                  "free=%u largest=%u (total) ----",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}
#else
static void log_boot_heap(const char *stage) { (void)stage; }
#endif


/* status_task 的栈。6144 在 2026-10-04 被证明不够：设备在压测中两次以
 * reset_reason=4(PANIC) 崩溃，pc 落在 FreeRTOS 的 prvTaskCheckFreeStackSpace
 * （栈溢出检测点），crash_diag 记下的 task 名就是 "status"。
 *
 * 为什么 6144 不够：status_task 每秒调用 msg_handler_send_status，而该函数有
 * uint8_t buf[1400] 的栈上帧（components/msg_handler/handler_data.c:107），
 * 之后还要走 msg_handler_publish_checked → MQTT → lwIP，这条链本身有 1KB 以上
 * 开销 —— 与 log_tx 那次栈溢出是同一形态（见 log_stream.c 的同类修复）。
 * 1400 + 发布链 + 调用者帧，6144 的余量过薄。
 *
 * 取 8192：与 OTA 任务同量级（ota.c 的 OTA_TASK_STACK_BYTES），
 * 给 buf[1400] + 发布链留约 2 倍余量。
 *
 * ⚠ 这只是把余量做够，**没有**消除根因：msg_handler_send_status 仍把 1400 字节
 * 放在栈上。main/CMakeLists.txt 的 -Wframe-larger-than 门禁此前只作用于
 * app_callbacks.c 这一个文件，所以这个 1400 字节帧从未被门禁检查过；
 * handler_data.c 属于 msg_handler 组件，完全在门禁视野之外。 */
/* **由 8192 降到 5120（2026-10-05，实测依据）**。
 *
 * 依据：uxTaskGetStackHighWaterMark() 实测峰值 3996 字节（未用 4196）。
 * 5120 保留 1124 字节余量，相对峰值约 1.28 倍 —— 之所以不按 2 倍给，
 * 是因为这个任务的栈需求主要来自 buf[1400] 这一个固定帧，属于**已知常量**
 * 而非随负载增长的量；下面的警告也说明该帧已被门禁盯着。
 *
 * 为什么值得收：S3 的 14 个任务栈标称合计约 64KB（占内部 RAM 近四分之一），
 * 而配置事务后只剩 844 字节可用堆，导致 MQTT 上报时 lwIP 分配 pbuf 失败、
 * 连接被判定致命而断开。且 MQTT 未来要启用 TLS（上下文 16~40KB），
 * 现有余量完全不够 —— 只能先把无谓预留压下去。 */
#define STATUS_TASK_STACK 5120
/* 回滚确认任务（见 ota_confirm_task）：只做日志 + 一次 mark_valid，
 * 3072 足够（不像 status 要编码上报帧）。 */
#define OTA_CONFIRM_TASK_STACK 3072

/* StatusReport 上报周期 (毫秒)。1s 是节点离线可见时延预算的一部分：
 * 最坏 = 1s(本周期) + 3s(服务端 NodeOfflineThreshold) + 1s(服务端检测 ticker) = 5s。
 * 改这里必须同步 backend/internal/offlinedetector/offlinedetector.go 的
 * FirmwareStatusReportPeriod 常量与预算注释，否则指标会被静默破坏。
 * 关于 uptime：status_task 取的是真实单调时钟（app_state_uptime_sec_now），
 * 不是按本周期自增，所以把 5s 压到 1s 不会让 uptime 失真。 */
#define STATUS_REPORT_PERIOD_MS 1000

static bool s_ota_pending_verify = false;

/* ============================================================================
 * OTA 回滚确认（boot validation）—— 判据**全部本地可达成**，绝不依赖网络
 * ============================================================================
 *
 * 引导器语义（ESP-IDF bootloader_support/src/bootloader_utility.c:396-400 /
 * 445-447）：镜像处于 PENDING_VERIFY 时，**只要应用没把它标成 VALID 就复位**，
 * 下一次启动引导器把它置 ABORTED 并自动退回旧分区。⇒ “确认”这一步直接决定
 * 设备会不会回滚，所以它的判据**不能**包含任何外部条件。
 *
 * ⚠ 本文件此前把确认挂在“首条 StatusReport 发送成功”之后（旧 331-332 行）。
 *   那会让“应用完全正常，只是网线/路由/服务端不可用”的设备永远停在
 *   PENDING_VERIFY ⇒ 任何一次意外复位（掉电、看门狗、手动重启）都会把它误滚
 *   回旧固件。方案 §3.4 判断 2 / §6.6 判据对照 / AC-15 要求改为本地自检。
 *
 * 现判据 = uptime >= OTA_CONFIRM_DELAY_S && !安全模式 && 关键初始化完成
 *（见 ota.h 的 ota_confirm_due()，三个条件都是本地事实，秒级可达成）。
 * ============================================================================ */

/* 本地关键子系统就绪：**不含网络**的那一串初始化已经跑完。
 *
 * 判据口径（2026-11-19 实机验证后收紧）：
 *   · 关键初始化（NVS、配置/消息骨架、Hello 监督器、外设控制、OTA、
 *     调度器、传输、LED/恢复出厂）在 app_main 里顺序执行，失败路径直接
 *     esp_restart()；能走到本标志的置位点 ⇒ 这一串确实全部成功；
 *   · 唯一“不致命但确实不可用”的形态（handler_periph_init 失败）已由
 *     主动 invalid 覆盖（见 app_main），不混进本判据；
 *   · **WiFi 连接不在其中**：把它算进来等于让确认时刻依赖网络耗时。
 *     2026-11-19 实机实测：无 AP 时 wifi_mgr_start() 同步等满连接超时
 *     30.86s ⇒ 确认被从 30s 拖到 31.94s（联网时 31.45s）。若超时调大，
 *     未确认窗口会到分钟级，任何意外复位都会滚掉一个本来正常的镜像 ——
 *     这正是 §6.6 要避免的形态。
 *
 * ⇒ 置位点放在 wifi_mgr_start() **之前**，确认由独立的 ota_confirm 任务
 *   驱动（见 ota_confirm_task）。代价是 app_main 剩余部分（总线任务启动等）
 *   不在本判据内；那部分失败仍会被看门狗/panic 捕获，而“能不能用”由 30s
 *   存活本身验证。
 *
 * 它并非恒真：app_main 若**卡在**网络之前那段关键序列中途（死锁/长时间
 * 等待），本标志永远为 false ⇒ 永不确认 ⇒ 下次复位由引导器退回旧镜像。
 *
 * volatile：由 main 任务写、ota_confirm 任务读（与 s_mem_low_event 同形态）。 */
static volatile bool s_core_ready = false;

static inline bool critical_ready(void) { return s_core_ready; }

/* 由 ota_confirm 任务按 200ms 周期调用。只做两件事：到点确认 / 记录
 * “为什么暂不确认”。不阻塞、不分配、不碰网络 —— 这条路径必须在断网设备上
 * 照样走到（2026-11-19 实机：无 AP 时仍在 30.5s 内确认）。
 *
 * uptime_sec 由调用方按真实单调时钟给出，**不**读 s->uptime_sec：后者由
 * status_task 维护，而 status_task 可能晚于确认时刻才创建（无 AP 时要等
 * wifi 连接超时）—— 确认路径不能依赖它。 */
static void ota_boot_validation_poll(app_state_t *s, uint32_t uptime_sec)
{
    if (!s->ota_need_confirm) return;

    const bool safe_mode = boot_guard_in_safe_mode();
    const bool core_ready = critical_ready();

    if (ota_confirm_due(s->ota_need_confirm, uptime_sec, safe_mode, core_ready)) {
        const esp_err_t err = ota_confirm_valid();
        if (err == ESP_OK) {
            s->ota_need_confirm = false;
            ESP_LOGI(TAG, "OTA: boot validation PASSED - image marked valid at uptime=%us "
                          "(local criteria only; network not required)",
                     (unsigned)uptime_sec);
        } else {
            /* 不清标志、不放宽判据：下一轮（1s 后）再试（mark_valid 幂等）。
             * 失败也要留痕，但 1s 周期不能每轮一行 ⇒ 首行 + 每 60 行。 */
            static uint32_t s_tries = 0;
            if ((s_tries % 60u) == 0) {
                ESP_LOGE(TAG, "OTA: image confirm failed (%s); retrying (attempt %u, uptime=%us)",
                         esp_err_to_name(err), (unsigned)(s_tries + 1u),
                         (unsigned)uptime_sec);
            }
            s_tries++;
        }
        return;
    }

    /* 未达判据：只在**首次**因该原因跳过时打一行（1s 周期，逐轮打会把现场
     * 日志冲成噪声；但完全不打就等于“设备为什么没确认”无法回答）。 */
    if (safe_mode) {
        static bool s_logged_safe = false;
        if (!s_logged_safe) {
            s_logged_safe = true;
            ESP_LOGW(TAG, "OTA: boot validation deferred - boot_guard safe mode (%s); "
                          "NOT confirming (a degraded-but-alive image must not be pinned VALID); "
                          "if this persists the bootloader will roll back",
                     boot_guard_safe_mode_reason());
        }
    } else if (!core_ready) {
        static bool s_logged_core = false;
        if (!s_logged_core) {
            s_logged_core = true;
            ESP_LOGW(TAG, "OTA: boot validation deferred - critical init sequence not finished "
                          "(uptime=%us)", (unsigned)uptime_sec);
        }
    }
    /* 剩下的原因只有“还没到 OTA_CONFIRM_DELAY_S 秒”：正常倒计时，不打日志。 */
}

/* ============================================================================
 * 独立确认执行体 —— 必须有，且必须早于任何可能阻塞的网络初始化启动
 * ============================================================================
 *
 * 2026-11-19 实机实测（这就是本任务存在的理由）：
 *   · 修复前确认挂在 status_task 上，而 status_task 在 wifi_mgr_start() **之后**
 *     才创建；无 AP 时 wifi_mgr_start() 同步等满连接超时 30.86s
 *     ⇒ 确认时刻 = max(30s, app_main 走到 status_task 创建) = 31.94s（联网 31.45s）。
 *     判据本身全是本地事实，但**观察点**被网络耗时绑架。
 *   · 一旦连接超时调大（或改成同步重试循环），未确认窗口会到分钟级，任何一次
 *     意外复位都会滚掉一个本来正常的镜像 —— 正是 §6.6 要避免的形态。
 *
 * 本任务在 wifi_mgr_start() 之前创建，周期 200ms（要求“到点后 ~1s 内确认”，
 * 留 5 倍余量）；确认完成后转 1s 低频空转，开销可忽略。
 *
 * 为什么用独立任务而不是 esp_timer：确认动作里要打日志、要调 IDF 的
 * esp_ota_mark_app_valid_cancel_rollback()（内部有 flash 写），放定时器回调
 * 里不合适；独立任务还能在 MemReport 里被观测到（见 status_task 的名单）。
 */
static void ota_confirm_task(void *pv)
{
    app_state_t *s = (app_state_t *)pv;
    for (;;) {
        if (!s->ota_need_confirm) {
            /* 已确认 / 本来就不需要：不再需要 200ms 精度，转 1s 空转。 */
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        ota_boot_validation_poll(s, app_state_uptime_sec_now());
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* ==== WS-G: 运行期内存水位门禁 + 低频 MemReport(0x21) ==== */

/* 低内存事件只置标志，发布动作留到 status_task 且仅在 MQTT 已连接时执行。
 * 原因：low callback 由 mem_guard_poll() 在 status_task 上下文同步调用，
 * 在其中直接 publish 会让"内存已低"的路径再走 AT 分配/网络栈，正是要避免的。 */
static volatile bool s_mem_low_event = false;

static void mem_guard_low_memory_cb(size_t free_bytes, size_t largest_bytes)
{
    s_mem_low_event = true;
    /* 失败路径上的内存打印必须常开（方法论 §3）：每类事件一行，成本可忽略，
     * 缺了它下次故障又要从零反推。 */
    ESP_LOGW(TAG, "[memguard] low memory: free=%u largest=%u floor=%u; scheduling MemReport",
             (unsigned)free_bytes, (unsigned)largest_bytes,
             (unsigned)mem_guard_floor_bytes());
}

/* 编码并发布 MemReport(0x21)。帧很小（5 个 varint），栈缓冲 64B 足够，
 * 不引入新的堆分配；编码失败只记一行，不阻塞主循环。 */
static void send_mem_report(void)
{
    uint8_t buf[64];
    size_t n = mem_guard_encode_report(buf, sizeof(buf));
    if (n == 0) {
        ESP_LOGW(TAG, "MemReport encode failed");
        return;
    }
    msg_handler_publish(buf, n);
}

/* ---- status_task — still in main.c (single-loop, minimal dependency) ---- */

static void status_task(void *pv)
{
    app_state_t *s = (app_state_t *)pv;
    while (1) {
        /* uptime 必须取真实单调时钟，不能按上报周期自增：
         * 若改成每循环 +1，StatusReport field 1（单位=秒）就会变成
         * "真实运行秒数 / STATUS_REPORT_PERIOD_MS" 的比例值——周期从 5s
         * 收到 1s 后这个偏差会放大 5 倍。取 app_state_uptime_sec_now()
         * 与周期无关，所以收紧周期不会让 uptime 失真。 */
        s->uptime_sec = app_state_uptime_sec_now();
        /* 2026-12-17（task-10）：开机 10 s 后一次性打印内部 RAM 水位（此时 WiFi +
         * mTLS 链路已常驻；开启 BLE 时 BLE 本地管理也已常驻），供内存基线/
         * 故障取证；不再周期性刷日志。 */
        {
            static bool s_steady_heap_logged = false;
            if (!s_steady_heap_logged && s->uptime_sec >= 10) {
                s_steady_heap_logged = true;
                ESP_LOGI(TAG, "[heap] steady internal free=%u largest=%u",
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            }
        }
        /* 刷新启动熔断的"本次存活多久"。只写 RTC_NOINIT（几次 SRAM 写，零 flash 代价），
         * 所以可以放在这个周期任务里随手调用。不要放进 NVS —— 每 1s 写一次会磨损 flash。
         * 见 main/boot_guard.h 的说明。 */
        boot_guard_tick();
        /* OTA 回滚确认**不在本任务里**：它由独立的 ota_confirm 任务驱动
         * （在 wifi_mgr_start() 之前创建）。此处若再调用，会把确认重新绑回
         * “status_task 已创建”这条依赖上 —— 无 AP 时要先等满 30s 连接超时。 */
        /* WiFi 主动链路探针（2026-10-05）。
         *
         * 为什么不能只靠 WIFI_EVENT_STA_DISCONNECTED：实测出现过"驱动以为还连着、
         * 实际 L2 已经不在"的静默失联 —— 串口 0 条 WiFi 事件、0 条重连日志，
         * 而服务端 ping 100% 丢包、ARP 无表项，固件却一路正常运行。
         * 没有事件就没有重试，所以必须有一个主动探针。
         *
         * 放在这里（1s 周期）而不是新建任务：探针自带 5s 节流，
         * 无需额外栈与内存。 */
        /* 传入应用层信号：MQTT 是否已连接。
         * WiFi 自述 CONNECTED 而 MQTT 连不上，正是静默失联的特征组合 ——
         * 只看 WiFi 驱动状态是发现不了的（驱动缓存会说"一切正常"）。 */
        /* ---- 运行期水位门禁 + 每 60s 任务栈采样/内存上报（WS-G，2026-10-05）----
         *
         * 动机（沿用原诊断探针）：S3 的 14 个任务栈全部走堆分配（xTaskCreate），
         * 标称合计约 64KB，是配置事务（12KB）的 5 倍。压缩栈不能靠猜：
         * 栈不足表现为随机踩踏，比内存不足更难定位；必须先用
         * uxTaskGetStackHighWaterMark() 测真实峰值。
         *
         * 与原探针的区别：现在**不只在 EHOME_MEM_DIAG 下打日志**，而是把
         * "最小剩余字节"写入 mem_guard，并随 MemReport(0x21) 低频上报，
         * 使服务端能看到跨重启趋势（原探针默认编译不进来，服务端什么都看不到）。
         *
         * 单位：uxTaskGetStackHighWaterMark 返回**字**（FreeRTOS 约定），
         * 乘 sizeof(StackType_t) 才是字节。 */
        bool mem_periodic = false;
        {
            static uint32_t s_mem_report_tick = 0;
            if (++s_mem_report_tick >= 60) {
                s_mem_report_tick = 0;
                mem_periodic = true;
            }
        }
        if (mem_periodic) {
            static const char *names[] = {
                "status", "ota_confirm", "sync", "rx_task",
                "cmd_u0", "cmd_u1", "cmd_u2",
                "cmd_spi", "cmd_i2c", "report_tx",
                "hello_super", "periph_worker", "periph_rsp", "rgb_led",
                "factory_reset",
                /* ⭐ task-34：以下两个任务此前**不在采样名单里**。
                 *
                 * 3.0 的链路任务（8 KB 栈）漏得最要命：它是 3.0 引入的新任务，
                 * 水位既没被记录、也没进 MemReport ⇒ "3.0 到底占了多少栈"在真机上
                 * **无法回答**（只能靠猜），而本卡恰恰要求先测再改。
                 * 名单漏项本身就是一类静默缺陷：采样在跑、看着很全，
                 * 只是恰好漏掉了要观察的那个对象。 */
                "dev_link",
                /* S3 的 USB 数据泵（bus_dma.c:1189，栈 3072）—— 真实存在且常驻，
                 * 同理应当被观察。 */
                "usb_rx",
                /* ⚠ "uart0_dl"（bus_dma.c:169，栈 2048）**故意不加**：
                 * 它只在 USB 下载模式下创建，正常运行期不存在 ⇒ 加进来会
                 * 恒为 xTaskGetHandle==NULL，除了多一次无效查找没有任何信息。
                 * 写明理由是为了下一个人不必再查一遍"这是漏了还是有意为之"。
                 * 若将来该任务在正常启动路径上也被创建，必须加进来。 */
            };
            size_t min_stack_free = (size_t)-1;
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
                TaskHandle_t h = xTaskGetHandle(names[i]);
                if (h == NULL) continue;
                size_t hw = (size_t)uxTaskGetStackHighWaterMark(h) * sizeof(StackType_t);
                if (hw < min_stack_free) min_stack_free = hw;
#ifdef EHOME_MEM_DIAG
                ESP_LOGI(TAG, "[stack] %-14s high_water=%u bytes free (unused)",
                         names[i], (unsigned)hw);
#endif
            }
            if (min_stack_free != (size_t)-1) {
                mem_guard_set_min_stack_high_water(min_stack_free);
            }
#ifdef EHOME_MEM_DIAG
            log_stack_heap();
#endif
        }

        /* 1Hz 轮询水位；低于 floor 时回调置 s_mem_low_event（迟滞见 mem_guard.c）。 */
        mem_guard_poll();

        /* ⚠ task-34 修正一处 P1 违规：**上行可用 != MQTT 已连接**。
         *
         * 这里原先三处都写成 "&& mem_mqtt_connected"（MQTT 连上才发 MemReport），
         * 注释也写着"等 MQTT 连上再发"。到 §7.3 P3（MQTT 下线、只留 3.0 TCP）时，
         * 这条路径**永远不会执行** ⇒ 内存/栈水位**再也到不了服务端**，
         * 而"栈峰值是多少"这个问题就会**再次变得不可回答**
         * （与 §138 同族：3.0 已就绪，判据却还挂在 MQTT 上）。
         *
         * 判据改用 transport_any_connected()：
         *   - 它回答的正是这里要问的问题：**任一**传输已连接（3.0 TCP 或 MQTT）；
         *   - 实现已存在（transport.h:183），**不新增第二个判据**（P4）；
         *   - 发送本身走 msg_handler_publish → 当前传输/广播，两条路都通。
         *
         * ⚠ 注意本修正**不改变** MemReport 的内容与频率，只改"什么时候允许发"。 */
        const bool mem_uplink_ready = transport_any_connected();
        bool mem_send = false;
        {
            static bool s_mem_report_initial_sent = false;
            if (!s_mem_report_initial_sent && mem_uplink_ready) {
                s_mem_report_initial_sent = true;
                mem_send = true;   /* 启动后首报（等任一路上行可用再发）*/
            }
        }
        if (mem_periodic && mem_uplink_ready) mem_send = true;    /* 60s 周期 */
        if (s_mem_low_event && mem_uplink_ready) {                /* 低内存事件 */
            s_mem_low_event = false;
            mem_send = true;
        }
        if (mem_send) send_mem_report();

        /* ⚠ 判据是"**应用层还有没有可用上行**"，而不是"某个特定实现在不在线"。
         *
         * 这里有过一次真实缺陷（§193 修）：StatusReport 与 WiFi 活性判据都曾写死
         * mqtt_client_is_connected_impl()，而 msg_handler_send_status 的**唯一调用点
         * 就在下面这个 if 里**、它本体是**传输无关**的（handler_data.c:145 编码后走
         * msg_handler_publish → 当前传输）⇒ 一旦 MQTT 不可用，**3.0 明明能发却不发**，
         * 服务端再也看不到 StatusReport（连带 ota_confirm 永不确认）。
         * 更糟的是同一个信号被喂给 wifi_mgr_check_liveness 当 "app_network_ok"，
         * 而它与 WiFi 毫无关系 ⇒ 会**反复拆一条健康的 WiFi**（wifi_mgr.c:266-268 同形态）。
         *
         * ⇒ 用 transport_any_connected()（与上面 MemReport 同一谓词，**不新增第二份**，P4）。
         * ⚠ MQTT 已移除（§194）⇒ 现在它精确等于"3.0 会话已连接"。 */
        const bool uplink_ready = transport_any_connected();
        (void)wifi_mgr_check_liveness(uplink_ready);
        if (uplink_ready) {
            /* ⚠ 旧确认点（mark_valid 挂在“首条 StatusReport 成功”之后）已删除：
             * 那等于让确认依赖网络 ⇒ 断网设备永不确认 ⇒ 下次复位被引导器误滚回
             * 旧固件（方案 §6.6 实施要点 1）。确认改由独立任务 ota_confirm 按
             * **本地**判据完成（见 ota_confirm_task）；这里只负责上报，返回值不再
             * 参与任何决策（故显式丢弃，避免 unused 告警）。 */
            (void)msg_handler_send_status(
                s->uptime_sec, "online",
                (config_mgr_get_manifest() ? config_mgr_get_manifest()->channel_count : 0),
                scheduler_get_state());
        }
        vTaskDelay(pdMS_TO_TICKS(STATUS_REPORT_PERIOD_MS));
    }
}

/* ---- sync send_hello callback ---- */

static void on_sync_send_hello(void)
{
    (void)hello_handshake_request_sync();
}

/* ---- sync 的"有没有可用上行"（P4：一处定义）----
 *
 * ⭐ 2026-10-08（§194，MQTT 已彻底移除）：判据是"**3.0 传输是否已连接**"。
 *
 * ⚠ 这里有过一段真实的历史缺陷，留着当教训：sync_manager 早期**硬编码**判
 * `mqtt_client_is_connected_impl()`，于是在"Mqtt 连不上但 3.0 就绪"时
 * `sync_manager_request_sync()` 直接 return（只留一条 WARN）——
 * "周期 / 怀疑 / 无配置"三条**主动请求同步**的路径全部失效，而且**不报错**。
 * 真机实测（C6 + MQTT 死地址，§164）：t=334 与 t=31493 两次请求都被那条挡住。
 * ⇒ 教训：**判据要问"这件事需要什么"，不要问"某个特定实现是否在线"。**
 *
 * 现在只有一条传输 ⇒ 用 `transport_any_connected()`（transport.h:183）。
 * ⚠ 它是**注册表级**查询：遍历所有已注册 transport 的 is_connected()。
 *   当前只剩 session_transport（3.0）一个 ⇒ 语义精确等于"3.0 已连接"，
 *   且**不新增第二份判据**（P4）。 */
static bool on_sync_uplink_available(void)
{
    return transport_any_connected();
}

/* ---- Weak-symbol bridges for msg_handler callbacks ---- */

void on_write_cmd_received(uint32_t rid, uint32_t ch,
                           const uint8_t *d, size_t l, uint32_t rs,
                           uint32_t edge_device_id, uint32_t rx_timeout_ms)
{
    bus_manager_on_write_cmd(&app_state_get()->bus_runtime, rid, ch, d, l, rs,
                             edge_device_id, rx_timeout_ms);
}

const char *channel_cmd_v2_current_boot_id(void)
{
    return app_state_get()->boot_id;
}

uint64_t channel_cmd_v2_current_time_ms(void)
{
    return msg_handler_get_current_server_time_ms();
}

bool on_channel_cmd_v2_received(const channel_cmd_v2_t *cmd, uint8_t slot)
{
    if (!cmd) return false;
    /* ⭐ 方案 D（2026-10-10）：不再传 cmd->plan_data 指针。
     *
     * 队列元素已不再内联 plan buffer，plan 字节留在 msg_handler 的 control
     * 槽位里（就是本函数收到的 cmd 所在槽，见 handler_channel_cmd_v2.c 的
     * reserve_slot）。bus_worker 执行时按 slot 通过
     * channel_cmd_v2_borrow_plan() 借用 —— 由访问器校验槽位仍是 QUEUED，
     * 因此这里传指针既没必要、也会引入悬垂风险（cmd 是解析用的局部量）。
     * 这里只传两个**标量**给 bus_manager 做准入校验。 */
    return bus_manager_on_channel_cmd_v2(&app_state_get()->bus_runtime, cmd->channel_id,
        cmd->tx_data, cmd->tx_len, cmd->read_size, cmd->rx_timeout_ms,
        cmd->post_tx_delay_ms, cmd->plan_len, cmd->plan_step_count, slot);
}

void on_query_resources_received(const char *request_id)
{
    (void)request_id;
}

/* ⚠ 2026-10-09（用户要求："DMA 分不到降级为提示"）：
 * 把 bus_manager 的降级快照转给 msg_handler（声明见 msg_handler_hooks.h）。
 *
 * 为什么需要这一层转接：msg_handler 不能 REQUIRES bus_manager —— 会成环：
 *   bus_manager -> bus_worker -> msg_handler
 * 所以 msg_handler 只声明钩子，实现放在 main/（它已同时依赖两者）。
 *
 * ⚠ 声明是**普通 extern**（非弱符号）：漏实现则构建直接失败，
 *   而不是"降级提示静默消失"（本仓 B2 记录过那一族缺陷）。 */
int dma_degraded_channels(uint32_t *out_ids, int max)
{
    return bus_manager_get_dma_degraded_channels(out_ids, max);
}

/* ---- Modbus CRC16 helper ---- */

static uint16_t modbus_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 0x0001) {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

/* ---- Modbus scan callback (overrides weak in handler_writecmd.c) ---- */

/* B2（2026-10-06）：on_scan_req_received 原先**只有**一个 weak 空实现
 * （在 handler_writecmd.c 里，注释写"implemented in main.c"）——
 * 但 main.c **从来没有实现过它**。实测确认：全仓搜不到任何强定义。
 *
 * 也就是说：扫描请求这条路径一直是**静默无操作**的 ——
 * 编译通过、链接通过、测试通过，功能却不存在。
 * 这正是弱符号最坏的形态：它把"没实现"伪装成"已实现"。
 *
 * 现在给出一个**显式的**强实现：链接器能确认它存在，
 * 而运行期每条请求都会留下一条 WARN，让"未实现"变成可见事实。
 * 真要支持该功能时，替换本函数体即可（声明见 msg_handler_hooks.h）。 */
void on_scan_req_received(const char *request_id, uint32_t hardware_id)
{
    app_state_t *s = app_state_get();
    bus_dma_ctx_t *i2c_ctx = NULL;

    /* Backend contract: hardware_id is the logical channel id (see
     * SendScanRequest in sender.go). Resolve the exact I2C lease instead of
     * guessing the first I2C channel. */
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        if (s->bus_ctx[i].initialized && s->bus_ctx[i].bus_type == BUS_TYPE_I2C &&
            s->bus_ch[i] == hardware_id) {
            i2c_ctx = &s->bus_ctx[i];
            break;
        }
    }
    if (!i2c_ctx) {
        ESP_LOGE(TAG, "I2C scan: channel %u has no initialized I2C lease",
                 (unsigned)hardware_id);
        msg_handler_send_scan_rpt(request_id, hardware_id, false, NULL, 0);
        return;
    }

    uint8_t addresses[128];
    size_t count = 0;
    esp_err_t err = bus_dma_i2c_scan(i2c_ctx, 0x08, 0x77, 50,
                                     addresses, sizeof(addresses), &count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C scan failed on channel %u: %s",
                 (unsigned)hardware_id, esp_err_to_name(err));
        msg_handler_send_scan_rpt(request_id, hardware_id, false, NULL, 0);
        return;
    }

    uint32_t found[128];
    uint8_t found_count = count > 255 ? 255 : (uint8_t)count;
    for (uint8_t i = 0; i < found_count; i++) found[i] = addresses[i];
    ESP_LOGI(TAG, "I2C scan: channel=%u found=%u",
             (unsigned)hardware_id, (unsigned)found_count);
    msg_handler_send_scan_rpt(request_id, hardware_id, true, found, found_count);
}

/* ADC read hook: PeriphCmd type=3 action=0. The backend uses the logical
 * channel id as resource_id; resolve that exact ADC lease and return one raw
 * sample through the normal PeriphRsp queue. */
void on_adc_read_received(uint32_t request_id, uint32_t channel_id)
{
    app_state_t *s = app_state_get();
    bus_dma_ctx_t *adc_ctx = NULL;
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        if (s->bus_ctx[i].initialized &&
            s->bus_ctx[i].bus_type == BUS_TYPE_ADC &&
            s->bus_ch[i] == channel_id) {
            adc_ctx = &s->bus_ctx[i];
            break;
        }
    }

    int raw = 0;
    esp_err_t err = adc_ctx ? bus_dma_adc_read(adc_ctx, &raw)
                            : ESP_ERR_INVALID_STATE;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC read failed: channel=%u err=%s",
                 (unsigned)channel_id, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "ADC read: channel=%u raw=%d",
                 (unsigned)channel_id, raw);
    }
    msg_handler_send_periph_rsp(request_id, err == ESP_OK,
                                err == ESP_OK ? (uint32_t)raw : 0,
                                err == ESP_OK ? PERIPH_ERR_OK
                                              : PERIPH_ERR_HW_ERROR,
                                PERIPH_TYPE_ADC, (uint8_t)channel_id, 0);
}

#define DMA_SELFTEST_BYTES 2048

static bool dma_selftest_done_cb(async_memcpy_handle_t h, async_memcpy_event_t *event,
                                void *cb_args)
{
    (void)h; (void)event;
    BaseType_t high_task_woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)cb_args, &high_task_woken);
    return high_task_woken == pdTRUE;
}

/* Real AHB-GDMA memory-to-memory transfer. The logical dma_pool reservation
 * (CH1 -> uart/UART0) is control-plane bookkeeping; this hook separately
 * proves the C6 GDMA engine can move bytes and that the destination matches.
 */
void on_dma_selftest_received(uint32_t request_id)
{
    uint8_t *src = heap_caps_malloc(DMA_SELFTEST_BYTES,
                                     MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    uint8_t *dst = heap_caps_malloc(DMA_SELFTEST_BYTES,
                                     MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    async_memcpy_handle_t handle = NULL;
    esp_err_t err = ESP_OK;
    uint32_t checksum = 0;
    bool passed = false;

    if (!src || !dst || !done) { err = ESP_ERR_NO_MEM; goto out; }
    for (size_t i = 0; i < DMA_SELFTEST_BYTES; i++) src[i] = (uint8_t)(i * 31u + 7u);
    memset(dst, 0, DMA_SELFTEST_BYTES);

    async_memcpy_config_t cfg = ASYNC_MEMCPY_DEFAULT_CONFIG();
    err = esp_async_memcpy_install(&cfg, &handle);
    if (err != ESP_OK) goto out;
    err = esp_async_memcpy(handle, dst, src, DMA_SELFTEST_BYTES,
                           dma_selftest_done_cb, done);
    if (err != ESP_OK) goto out;
    if (xSemaphoreTake(done, pdMS_TO_TICKS(2000)) != pdTRUE) { err = ESP_ERR_TIMEOUT; goto out; }

    passed = memcmp(src, dst, DMA_SELFTEST_BYTES) == 0;
    for (size_t i = 0; i < DMA_SELFTEST_BYTES; i++) {
        checksum = (checksum ^ dst[i]) * 16777619u;
    }
    if (!passed) err = ESP_ERR_INVALID_CRC;

out:
    if (handle) esp_async_memcpy_uninstall(handle);
    if (done) vSemaphoreDelete(done);
    if (src) heap_caps_free(src);
    if (dst) heap_caps_free(dst);
    ESP_LOGI(TAG, "DMA selftest: passed=%d bytes=%u checksum=0x%08x err=%s",
             (int)passed, (unsigned)DMA_SELFTEST_BYTES, (unsigned)checksum,
             esp_err_to_name(err));
    msg_handler_send_periph_rsp(request_id, passed, checksum,
                                passed ? PERIPH_ERR_OK : PERIPH_ERR_HW_ERROR,
                                PERIPH_TYPE_DMA_SELFTEST, 0, 0);
}
void on_modbus_scan_req_received(const char *request_id,
    uint32_t start_addr, uint32_t end_addr, uint32_t timeout_ms)
{
    ESP_LOGI("MODBUS_SCAN", "Scanning addresses %lu-%lu, timeout=%lums",
             (unsigned long)start_addr, (unsigned long)end_addr, (unsigned long)timeout_ms);

    app_state_t *s = app_state_get();

    /* Find first UART channel */
    bus_dma_ctx_t *uart_ctx = NULL;
    uint32_t channel_id = 0;
    for (int i = 0; i < SCHED_MAX_CHANNELS; i++) {
        if (s->bus_ctx[i].initialized && s->bus_ctx[i].bus_type == BUS_TYPE_UART) {
            uart_ctx = &s->bus_ctx[i];
            channel_id = s->bus_ch[i];
            break;
        }
    }

    if (!uart_ctx) {
        ESP_LOGE("MODBUS_SCAN", "No UART channel found");
        msg_handler_send_scan_rpt(request_id, 0, false, NULL, 0);
        return;
    }

    /* Scan each address */
    uint32_t found[256];
    uint8_t found_count = 0;

    for (uint32_t addr = start_addr; addr <= end_addr && addr <= 247; addr++) {
        /* Build Modbus 03 command: read holding register
         * [addr] [03] [00] [00] [00] [01] [CRC_L] [CRC_H] */
        uint8_t cmd[8];
        cmd[0] = (uint8_t)addr;
        cmd[1] = 0x03;
        cmd[2] = 0x00;
        cmd[3] = 0x00;
        cmd[4] = 0x00;
        cmd[5] = 0x01;
        uint16_t crc = modbus_crc16(cmd, 6);
        cmd[6] = crc & 0xFF;
        cmd[7] = (crc >> 8) & 0xFF;

        /* Send */
        esp_err_t err = bus_dma_write(uart_ctx, cmd, sizeof(cmd));
        if (err != ESP_OK) {
            continue;
        }

        /* Wait for response */
        uint8_t rx[256];
        size_t rx_len = 0;
        TickType_t start_tick = xTaskGetTickCount();
        while ((xTaskGetTickCount() - start_tick) < pdMS_TO_TICKS(timeout_ms)) {
            rx_len = bus_dma_read(uart_ctx, rx, sizeof(rx));
            if (rx_len >= 5) { /* Modbus response minimum 5 bytes */
                if (rx[0] == addr && rx[1] == 0x03) {
                    found[found_count++] = addr;
                    ESP_LOGI("MODBUS_SCAN", "Found device at addr %lu", (unsigned long)addr);
                }
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    /* Send result */
    msg_handler_send_scan_rpt(request_id, channel_id, true, found, found_count);
    ESP_LOGI("MODBUS_SCAN", "Scan complete: %d devices found", found_count);
}

/* ================================================================== */
/*  NVS 启动策略（方案 v0.2 §4.1）                                       */
/* ================================================================== */

/* 为什么不再 nvs_flash_erase()
 * -----------------------------
 * 旧代码在 nvs_flash_init() 返回 NO_FREE_PAGES / NEW_VERSION_FOUND 时直接
 * `ESP_ERROR_CHECK(nvs_flash_erase())` —— 这会把整片 NVS 连同 `eh_tls`（尚未
 * 迁移到 certs 分区的设备证书）、`wifi_cfg`、`phy` 校准数据和配置元数据一起
 * 抹掉。设备随即失去身份材料，只能拆机 USB 恢复；而这台设备恰恰是"远程不可达
 * 时最需要 OTA/远程恢复"的那一类。
 *
 * 现在的策略：**永不自动擦**。记录精确错误码后按降级模式继续启动 —— 各子系统
 * 读 NVS 失败会各自记录并用编译期默认值运行（WiFi 有编译期默认凭据，链路地址
 * 有 Kconfig 默认值），设备仍可上线/可被串口访问（开启 BLE 时还包括 BLE 本地
 * 管理入口）。整片擦除只能是明确的运维动作（恢复出厂），见 factory_reset.c。
 *
 * 启动成功后统计 NVS 用量；空闲 entry 低于保留水位时只**告警**，不再自动擦除
 * 任何命名空间（评审 P2 #8）。
 *
 * 为什么连 "ota"/"crashdiag" 都不自动整片擦：
 *   - `ota` 命名空间在新实现里是单 key 单 blob（`ota_nvs_meta.h`），同一份记录
 *     里同时承载 replay 身份、下载/校验状态与最近进度 —— 它不是可以随手丢弃的
 *     "缓存"，而是 OTA 中断后的恢复元数据；整片 `nvs_erase_all("ota")` 会把
 *     恢复状态一并抹掉。需要清 replay 时由 ota 组件按 ota_id 精确清除
 *     （ota_meta_clear / ota_replay_forget），不在启动路径上无差别擦。
 *   - `crashdiag` 可能存有尚未上报的崩溃证据，启动时静默擦掉会让现场问题无法回溯。
 *   - 低空间本身不影响 PENDING_VERIFY 的 boot 确认/回退（那在 otadata 分区），
 *     但擦 NVS 会丢恢复上下文，因此这里只保留可观测的告警。
 * 真正需要整片清 NVS 的场景只有运维/恢复出厂（factory_reset，显式动作）。
 * eh_tls / wifi_cfg / phy / config 同样永远不在自动擦除范围内。 */
#define NVS_FREE_ENTRIES_RESERVE  32U  /* 低于此值打印告警（仅告警，不自动擦） */

/* NVS 是否可用。不可用时设备进入降级模式（仍然启动、仍然可被发现）。 */
static bool s_nvs_ready;

/* NVS 不可用时降级启动的本地恢复入口说明：BLE 关闭时不能暗示 BLE 入口存在。 */
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)
#define EHOME_NVS_RECOVERY_HINT "serial/BLE recovery"
#else
#define EHOME_NVS_RECOVERY_HINT "serial recovery"
#endif

static void nvs_log_usage(const char *stage, const nvs_stats_t *stats)
{
    ESP_LOGI(TAG, "NVS %s: used=%u free=%u total=%u namespaces=%u",
             stage,
             (unsigned)stats->used_entries,
             (unsigned)stats->free_entries,
             (unsigned)stats->total_entries,
             (unsigned)stats->namespace_count);
}

/**
 * @brief 启动后统计 NVS 用量；空闲 entry 低于保留水位时**只告警**。
 *
 * 刻意不自动擦除 `ota` / `crashdiag` / 其他任何命名空间（评审 P2 #8）：
 *   - `ota` 的 meta blob 同时承载 replay 身份与 OTA 恢复状态（下载/校验/进度），
 *     整片擦除会丢掉中断升级的恢复上下文；需要清某条 replay 时由 ota 组件按
 *     ota_id 精确清理（ota_replay_forget / ota_meta_clear）。
 *   - `crashdiag` 可能还有未上报的崩溃证据。
 * 低空间由运维/恢复出厂（显式动作）处理；启动路径保持只读，不改写 NVS。
 */
static void nvs_reclaim_if_needed(void)
{
    nvs_stats_t stats;
    esp_err_t err = nvs_get_stats(NULL, &stats);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS stats unavailable: %s", esp_err_to_name(err));
        return;
    }
    nvs_log_usage("boot", &stats);

    if (stats.free_entries >= NVS_FREE_ENTRIES_RESERVE) return;

    ESP_LOGW(TAG, "NVS free entries below reserve (%u < %u): NOT auto-erasing "
                  "any namespace (ota recovery metadata and crashdiag evidence "
                  "are preserved). Free space must be reclaimed by an explicit "
                  "maintenance action (factory reset / USB) if writes start "
                  "failing.",
             (unsigned)stats.free_entries, (unsigned)NVS_FREE_ENTRIES_RESERVE);
}

/**
 * @brief NVS 初始化 + 启动清理。永不自动擦整片（方案 v0.2 §4.1）。
 */
static void nvs_boot_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        s_nvs_ready = false;
        ESP_LOGE(TAG, "NVS init FAILED: %s (0x%x); NOT erasing the partition — "
                      "eh_tls / wifi_cfg / phy / config are preserved. "
                      "Continuing in DEGRADED mode: subsystems fall back to "
                      "compiled-in defaults and the device stays reachable for "
                      EHOME_NVS_RECOVERY_HINT ".",
                 esp_err_to_name(err), (unsigned)err);
        if (err == ESP_ERR_NVS_NO_FREE_PAGES) {
            ESP_LOGE(TAG, "NVS partition has no free pages: needs an explicit "
                          "maintenance erase (factory reset / USB), not an "
                          "automatic one at boot");
        } else if (err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_LOGE(TAG, "NVS format is newer than this firmware: this "
                          "firmware cannot read the partition; upgrade the "
                          "firmware instead of erasing the data");
        }
        return;
    }

    s_nvs_ready = true;
    nvs_reclaim_if_needed();
}

/* ================================================================== */
/*  本地管理接线：CERT_PUSH (mTLS) 与 BLE 本地管理（编译期开关隔离）      */
/* ================================================================== */

/* — CERT_PUSH (0x24) 的三个注入原语（试连 / ACK / 重载）— */

static esp_err_t cert_push_trial_connect(const cert_bundle_t *candidate)
{
    esp_err_t err = (esp_err_t)device_link_try_connect_with(candidate);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CERT_PUSH trial connect failed: %s (%s)",
                 esp_err_to_name(err), device_link_try_connect_reason());
    }
    return err;
}

static bool cert_push_send_ack(const uint8_t *payload, size_t len)
{
    if (payload == NULL || len == 0) return false;
    /* 走当前设备链路（mTLS）发送；无可用传输时 publish_checked 返回错误，
     * 由 handler_cert.c 记录“ACK 未发出”，不静默假装成功。 */
    return msg_handler_publish_checked(payload, len) == ESP_OK;
}

static void cert_push_apply(void)
{
    (void)device_link_reload_certs();
}

static const handler_cert_hooks_t s_cert_push_hooks = {
    .trial_connect = cert_push_trial_connect,
    .send_ack = cert_push_send_ack,
    .apply = cert_push_apply,
};

/* — cert_store 事务锁（评审 P1-4）—
 *
 * 一次证书轮换（stage → verify → 试连 → activate/discard）是跨多次调用的
 * 读-改-写事务：mTLS CERT_PUSH（handler_cert，内部持锁）与（开关打开时的）
 * BLE CERT_COMMIT 必须共用同一把锁，否则两个换证事务并发会互相踩
 * PROVISIONAL/STAGE 状态。锁由 main 无条件创建并注入：关闭 BLE 后
 * CERT_PUSH 自身仍需串行化，不能退化成 no-op。
 * 这里创建 FreeRTOS 互斥量并通过 cert_store_set_lock_ops 注入（早于
 * cert_store_init）；cert_store_lock()/unlock() 本身不可重入，调用方在事务
 * 边界成对调用，持有期间可任意调用 cert_store_* 普通接口。 */
static SemaphoreHandle_t s_cert_store_tx_lock;

static void cert_store_tx_lock(void *ctx)
{
    (void)ctx;
    if (s_cert_store_tx_lock != NULL) {
        (void)xSemaphoreTake(s_cert_store_tx_lock, portMAX_DELAY);
    }
}

static void cert_store_tx_unlock(void *ctx)
{
    (void)ctx;
    if (s_cert_store_tx_lock != NULL) {
        (void)xSemaphoreGive(s_cert_store_tx_lock);
    }
}

/** 创建事务锁并注入 cert_store；必须在任何 cert_store_init/load/事务之前调用。 */
static void cert_store_install_tx_lock(void)
{
    if (s_cert_store_tx_lock == NULL) {
        s_cert_store_tx_lock = xSemaphoreCreateMutex();
    }
    if (s_cert_store_tx_lock == NULL) {
        ESP_LOGE(TAG, "cert_store tx lock: failed to create mutex (cert mutations stay serialized only by protocol order)");
        return;
    }
    const cert_store_lock_ops_t ops = {
        .lock = cert_store_tx_lock,
        .unlock = cert_store_tx_unlock,
        .ctx = NULL,
    };
    cert_store_set_lock_ops(&ops);
    ESP_LOGI(TAG, "cert_store tx lock installed (FreeRTOS mutex)");
}

/* task-13：3.0 session transport 跟随 device_link_wiring 的当前 session。
 * main 保存唯一 transport 句柄；device_link_wiring 在会话重建安全点（销毁旧
 * 会话之前/新会话创建之后）回调这里，由 session_transport_rebind 串行更新。
 * 这属于 mTLS 3.0 上行，不是 BLE 本地管理，因此放在 BLE 开关之外。 */
static transport_t *s_sess_transport;
static SemaphoreHandle_t s_sess_bind_lock;

static void on_devlink_session_change(struct session *new_session, void *ctx)
{
    (void)ctx;
    if (s_sess_bind_lock != NULL) xSemaphoreTake(s_sess_bind_lock, portMAX_DELAY);
    if (s_sess_transport != NULL) {
        session_transport_rebind(s_sess_transport, (session_t *)new_session);
    }
    if (s_sess_bind_lock != NULL) xSemaphoreGive(s_sess_bind_lock);
}

/* ── BLE 本地管理（仅 CONFIG_EHOME_BLE_ENABLED=y）──────────────────────
 *
 * 下面整段（ops、证书上传缓冲/回收定时器、OTA 桥接、启动函数）只在 BLE
 * 本地管理编入固件时存在。开关关闭时 main/CMakeLists.txt 也不再链接
 * ble_mgr/ble_ota（开启时经 idf_component_optional_requires 补上），两侧必须
 * 同步，否则会链接到未编译的符号。
 * 注意：mTLS CERT_PUSH 的原语与共用事务锁在上面，不属于 BLE，不能包进来。 */
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)

/* — BLE 本地管理 ops（ble_proto_ops_t）— */

static SemaphoreHandle_t s_ble_cert_mutex;
static uint8_t *s_ble_cert_buf;
static size_t s_ble_cert_total;
static size_t s_ble_cert_received;
static uint8_t s_ble_cert_sha[32];
static uint8_t s_ble_cert_hint;
/* 评审 P2 #10：证书上传缓冲在 CERT_BEGIN 时按 total_len 分配（上限 16 KB，
 * 内部 RAM）。客户端中途断开或超时不来 COMMIT 时，原实现会一直占着它直到
 * 下一次 CERT_BEGIN（可能永远）。这里用 1 s 周期的看门任务回收：
 *   - ble_mgr_is_connected() == false（断开/重连中）立即释放；
 *   - 距最后一次 CERT_DATA 超过 BLE_CERT_IDLE_TIMEOUT_MS 释放。
 * 计时器只在缓冲存活期间重新装载，空闲时不产生周期唤醒。 */
static esp_timer_handle_t s_ble_cert_gc_timer;
static TickType_t s_ble_cert_last_tick;
#define BLE_CERT_GC_PERIOD_US        1000000LL
#define BLE_CERT_IDLE_TIMEOUT_MS     60000u

static SemaphoreHandle_t s_ble_commit_done;
static esp_err_t s_ble_commit_err;
static uint8_t s_ble_commit_slot;
static uint32_t s_ble_commit_epoch;

static bool s_ble_inited;

/* WIFI_SCAN：直接调 esp_wifi（wifi_mgr 无扫描 API）。记录数组走堆，避免
 * NimBLE host task（栈 4096 B）的栈帧超限。 */
static esp_err_t ble_wifi_scan_impl(ble_wifi_ap_t *out, size_t max_aps, size_t *count)
{
    if (out == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    *count = 0;
    if (max_aps == 0) return ESP_OK;

    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE WIFI_SCAN: esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        return err;
    }
    uint16_t ap_num = 0;
    err = esp_wifi_scan_get_ap_num(&ap_num);
    if (err != ESP_OK) return err;
    if (ap_num == 0) return ESP_OK;

    size_t want = (ap_num > max_aps) ? max_aps : (size_t)ap_num;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(want, sizeof(*recs));
    if (recs == NULL) return ESP_ERR_NO_MEM;
    uint16_t got = (uint16_t)want;
    err = esp_wifi_scan_get_ap_records(&got, recs);
    if (err == ESP_OK) {
        size_t n = (got > want) ? want : (size_t)got;
        for (size_t i = 0; i < n; i++) {
            memset(&out[i], 0, sizeof(out[i]));
            memcpy(out[i].ssid, recs[i].ssid, sizeof(out[i].ssid) - 1);
            out[i].ssid[sizeof(out[i].ssid) - 1] = 0;
            out[i].rssi = recs[i].rssi;
            out[i].authmode = (uint8_t)recs[i].authmode;
        }
        *count = n;
    }
    free(recs);
    return err;
}

/* WIFI_SCAN 同样 offload 到独立 4 KB 栈任务：esp_wifi_scan_start(block=true)
 * 会阻塞 1~3 s，且不能占用 NimBLE host task 的 4096 B 栈。 */
typedef struct {
    ble_wifi_ap_t *out;
    size_t         max_aps;
    size_t        *count;
    esp_err_t      err;
} ble_wifi_scan_job_t;

static SemaphoreHandle_t s_ble_scan_done;

static void ble_wifi_scan_task(void *arg)
{
    ble_wifi_scan_job_t *j = (ble_wifi_scan_job_t *)arg;
    j->err = ble_wifi_scan_impl(j->out, j->max_aps, j->count);
    xSemaphoreGive(s_ble_scan_done);
    vTaskDelete(NULL);
}

static esp_err_t ble_ops_wifi_scan(void *ctx, ble_wifi_ap_t *out, size_t max_aps, size_t *count)
{
    (void)ctx;
    if (out == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    *count = 0;
    if (s_ble_scan_done == NULL) return ESP_ERR_INVALID_STATE;
    while (xSemaphoreTake(s_ble_scan_done, 0) == pdTRUE) { /* drain stale */ }

    ble_wifi_scan_job_t job = {
        .out = out, .max_aps = max_aps, .count = count, .err = ESP_ERR_INVALID_STATE,
    };
    if (xTaskCreate(ble_wifi_scan_task, "ble_wifi_scan", 4096, &job, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_ble_scan_done, pdMS_TO_TICKS(20000)) != pdTRUE) {
        ESP_LOGE(TAG, "BLE WIFI_SCAN timed out");
        return ESP_ERR_TIMEOUT;
    }
    return job.err;
}

static esp_err_t ble_ops_wifi_set(void *ctx, const char *ssid, const char *password)
{
    (void)ctx;
    if (ssid == NULL || ssid[0] == '\0') return ESP_ERR_INVALID_ARG;
    const char *pwd = (password != NULL) ? password : "";
    /* 评审 P2 #11：WiFi 协议允许 SSID 最长 32 字节、WPA2-PSK 最长 64 字节
     * （64 位 hex）。wifi_config_t.sta.ssid/password 是**定长无 NUL 预留**的
     * 数组（32/64 字节），strlcpy 会把满长 SSID 的第 32 字节 / 满长 PSK 的
     * 第 64 字节截掉（strlcpy 始终为 NUL 预留 1 字节）。因此这里按真实长度
     * 校验后用 memcpy 写入，剩余字节由 memset(0) 保持 NUL 填充（短串仍以 0
     * 结尾，IDF 按 strnlen 取长度）。
     * 开放网络：空密码合法，threshold.authmode 必须设为 WIFI_AUTH_OPEN，
     * 否则 WPA2_PSK 门限会把开放 AP 过滤掉（与前端"开放网络可留空"一致）。 */
    size_t ssid_len = strlen(ssid);
    size_t pwd_len = strlen(pwd);
    if (ssid_len == 0 || ssid_len > sizeof(((wifi_config_t *)0)->sta.ssid)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pwd_len > sizeof(((wifi_config_t *)0)->sta.password)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wifi_mgr_save_credentials(ssid, pwd)) {
        ESP_LOGW(TAG, "BLE WIFI_SET: saving credentials failed (ssid_len=%u pwd_len=%u)",
                 (unsigned)ssid_len, (unsigned)pwd_len);
        return ESP_ERR_INVALID_ARG;
    }
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.sta.ssid, ssid, ssid_len);
    memcpy(wc.sta.password, pwd, pwd_len);
    wc.sta.threshold.authmode = (pwd_len == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) return err;
    (void)esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE WIFI_SET: esp_wifi_connect returned %s (event path will retry)",
                 esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "BLE WIFI_SET: credentials saved, reconnecting to SSID=%s", ssid);
    return ESP_OK;
}

/* 链路状态码（GET_INFO field 15 / GET_STATUS field 14）：
 * 0=DOWN/DISABLED, 1=WAIT_HANDSHAKE/BACKOFF, 2=READY, 3=FATAL。 */
static uint8_t ble_link_state_code(void)
{
    const char *st = device_link_wiring_state_name();
    if (st == NULL) return 0;
    if (strcmp(st, "READY") == 0) return 2;
    if (strcmp(st, "WAIT_HANDSHAKE") == 0 || strcmp(st, "BACKOFF") == 0) return 1;
    if (strcmp(st, "FATAL") == 0) return 3;
    return 0;
}

static esp_err_t ble_ops_link_cfg_get(void *ctx, ble_link_cfg_t *out)
{
    (void)ctx;
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    link_cfg_t c;
    memset(&c, 0, sizeof(c));
    esp_err_t err = link_cfg_load(&c);
    if (err != ESP_OK) return err;
    memset(out, 0, sizeof(*out));
    memcpy(out->host, c.host, sizeof(out->host));
    out->port = c.port;
    out->source = (uint8_t)link_cfg_get_source();
    return ESP_OK;
}

static esp_err_t ble_ops_link_cfg_set(void *ctx, const char *host, uint16_t port, bool *applied)
{
    (void)ctx;
    if (host == NULL || applied == NULL) return ESP_ERR_INVALID_ARG;
    link_cfg_t c;
    memset(&c, 0, sizeof(c));
    size_t n = strlen(host);
    if (n == 0 || n >= sizeof(c.host)) return ESP_ERR_INVALID_ARG;
    memcpy(c.host, host, n + 1);
    c.port = port;
    if (!link_cfg_validate(&c)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = link_cfg_save(&c);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE SET_LINK_CFG: link_cfg_save failed: %s", esp_err_to_name(err));
        return err;
    }
    *applied = false;
    int ar = device_link_apply_cfg(&c);
    if (ar == 0) {
        *applied = true;
        ESP_LOGI(TAG, "BLE SET_LINK_CFG: saved %s:%u and requested reconnect",
                 c.host, (unsigned)c.port);
    } else {
        /* 方案 §6.3：保存成功但当前链路未启用/未创建时配置仍保留，BLE 可再次修改。 */
        ESP_LOGW(TAG, "BLE SET_LINK_CFG: saved %s:%u; apply returned %s (config kept)",
                 c.host, (unsigned)c.port, esp_err_to_name((esp_err_t)ar));
    }
    return ESP_OK;
}

static esp_err_t ble_ops_info_get(void *ctx, ble_info_t *out)
{
    (void)ctx;
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    app_state_t *s = app_state_get();
    if (s == NULL) return ESP_ERR_INVALID_STATE;
    memset(out, 0, sizeof(*out));
    strlcpy(out->node_id, s->node_id, sizeof(out->node_id));
    strlcpy(out->hw_model, get_model_name(), sizeof(out->hw_model));
    strlcpy(out->fw_version, get_firmware_version(), sizeof(out->fw_version));
    /* GET_INFO 字段 19：编译档位（旧固件缺失 ⇒ 前端禁用 BLE 升级）。 */
    strlcpy(out->hw_profile, board_profile_compile_profile(), sizeof(out->hw_profile));
    /* GET_INFO 字段 20：app descriptor 中的 ELF 摘要（32B → 64 位小写 hex）。 */
    {
        static const char kHex[] = "0123456789abcdef";
        const esp_app_desc_t *desc = esp_app_get_description();
        if (desc != NULL) {
            for (int i = 0; i < 32; i++) {
                out->fw_elf_sha256[i * 2] = kHex[(desc->app_elf_sha256[i] >> 4) & 0x0F];
                out->fw_elf_sha256[i * 2 + 1] = kHex[desc->app_elf_sha256[i] & 0x0F];
            }
            out->fw_elf_sha256[64] = '\0';
        }
    }
    out->uptime_sec = app_state_uptime_sec_now();
    out->wifi_state = (uint8_t)wifi_mgr_get_state();
    out->link_state = ble_link_state_code();

    cert_store_status_t cs;
    memset(&cs, 0, sizeof(cs));
    if (cert_store_status_get(&cs) == ESP_OK &&
        (cs.slot_state[0] != CERT_SLOT_EMPTY || cs.slot_state[1] != CERT_SLOT_EMPTY)) {
        out->cert_active_slot = (uint8_t)cs.active;
        out->cert_epoch = cs.epoch;
    } else {
        out->cert_active_slot = 0xFF;
        out->cert_epoch = 0;
    }
    nvs_stats_t ns;
    if (nvs_get_stats(NULL, &ns) == ESP_OK) {
        out->nvs_free_entries = (uint32_t)ns.free_entries;
    }
    return ESP_OK;
}

static esp_err_t ble_ops_status_get(void *ctx, ble_status_t *out)
{
    (void)ctx;
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->free_heap = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    out->min_heap = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    out->last_error = 0;
    out->wifi_rssi = (int32_t)wifi_mgr_get_rssi_dbm();
    out->link_connected = (ble_link_state_code() == 2) ? 1 : 0;
    return ESP_OK;
}

/* 回收证书上传缓冲（评审 P2 #10）：先清零（缓冲含设备私钥 PEM）再释放。
 * 调用方必须持有 s_ble_cert_mutex 且确认缓冲未被 COMMIT 任务接管
 * （COMMIT 在进入事务前已把 s_ble_cert_buf 置 NULL）。 */
static void ble_cert_buf_release_locked(void)
{
    if (s_ble_cert_buf != NULL) {
        if (s_ble_cert_total > 0) memset(s_ble_cert_buf, 0, s_ble_cert_total);
        free(s_ble_cert_buf);
    }
    s_ble_cert_buf = NULL;
    s_ble_cert_total = 0;
    s_ble_cert_received = 0;
    s_ble_cert_hint = 0xFF;
    memset(s_ble_cert_sha, 0, sizeof(s_ble_cert_sha));
}

/* 1 s 周期的看门回调：缓冲存活期间由 begin 启动并在每次 tick 自我续期；
 * 缓冲为空/已被 COMMIT 接管时不续期，计时器自然停止。 */
static void ble_cert_gc_tick(void *arg)
{
    (void)arg;
    if (s_ble_cert_mutex == NULL) return;
    if (xSemaphoreTake(s_ble_cert_mutex, 0) != pdTRUE) {
        /* 恰好有 CERT_DATA/COMMIT 在持锁，下一秒再看。 */
        if (s_ble_cert_gc_timer != NULL) {
            (void)esp_timer_start_once(s_ble_cert_gc_timer, BLE_CERT_GC_PERIOD_US);
        }
        return;
    }
    bool rearm = false;
    if (s_ble_cert_buf != NULL) {
        const bool connected = ble_mgr_is_connected();
        const TickType_t now = xTaskGetTickCount();
        const uint32_t idle_ms = (uint32_t)((now - s_ble_cert_last_tick) * portTICK_PERIOD_MS);
        if (!connected || idle_ms >= BLE_CERT_IDLE_TIMEOUT_MS) {
            ESP_LOGW(TAG, "BLE cert upload buffer released (%s, idle=%u ms, %u bytes)",
                     connected ? "timeout" : "client disconnected",
                     (unsigned)idle_ms, (unsigned)s_ble_cert_total);
            ble_cert_buf_release_locked();
        } else {
            rearm = true;
        }
    }
    xSemaphoreGive(s_ble_cert_mutex);
    if (rearm && s_ble_cert_gc_timer != NULL) {
        (void)esp_timer_start_once(s_ble_cert_gc_timer, BLE_CERT_GC_PERIOD_US);
    }
}

/* CERT_BEGIN/DATA/COMMIT：cert_store 的 BLE 流接口一次吃整条
 * [u16 ca_len][ca_pem]... 流，因此这里在堆上缓冲整条流（上限 16 KB，
 * s3p 上可落 PSRAM）；COMMIT 时校验 SHA-256 → stage_ble_stream → verify →
 * load_slot → 试连 → activate → 重载会话。失败只丢弃非激活槽。 */
static esp_err_t ble_ops_cert_begin(void *ctx, uint32_t total_len, const uint8_t sha256[32], uint8_t slot_hint)
{
    (void)ctx;
    if (sha256 == NULL || total_len == 0 || total_len > BLE_PROTO_MAX_CERT_LEN) return ESP_ERR_INVALID_ARG;
    if (slot_hint != 0xFF && slot_hint > 1) return ESP_ERR_INVALID_ARG;
    if (s_ble_cert_mutex == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_ble_cert_mutex, portMAX_DELAY);
    uint8_t *buf = (uint8_t *)malloc(total_len);
    if (buf == NULL) {
        xSemaphoreGive(s_ble_cert_mutex);
        return ESP_ERR_NO_MEM;
    }
    ble_cert_buf_release_locked();   /* 重传/重开会话：释放上一次的缓冲 */
    s_ble_cert_buf = buf;
    s_ble_cert_total = total_len;
    s_ble_cert_received = 0;
    memcpy(s_ble_cert_sha, sha256, 32);
    s_ble_cert_hint = slot_hint;
    s_ble_cert_last_tick = xTaskGetTickCount();
    xSemaphoreGive(s_ble_cert_mutex);
    if (s_ble_cert_gc_timer != NULL) {
        (void)esp_timer_start_once(s_ble_cert_gc_timer, BLE_CERT_GC_PERIOD_US);
    }
    return ESP_OK;
}

static esp_err_t ble_ops_cert_write(void *ctx, uint32_t offset, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (data == NULL || len == 0) return ESP_ERR_INVALID_ARG;
    if (s_ble_cert_mutex == NULL) return ESP_ERR_INVALID_STATE;
    esp_err_t rc = ESP_OK;
    xSemaphoreTake(s_ble_cert_mutex, portMAX_DELAY);
    if (s_ble_cert_buf == NULL) {
        rc = ESP_ERR_INVALID_STATE;
    } else if (offset > s_ble_cert_received) {
        rc = ESP_ERR_INVALID_ARG;   /* 偏移不连续：丢弃，让 App 重传 */
    } else if ((uint64_t)offset + len > (uint64_t)s_ble_cert_total) {
        rc = ESP_ERR_INVALID_ARG;
    } else {
        memcpy(s_ble_cert_buf + offset, data, len);
        if ((size_t)offset + len > s_ble_cert_received) {
            s_ble_cert_received = (size_t)offset + len;
        }
        s_ble_cert_last_tick = xTaskGetTickCount();   /* 续期超时回收 */
    }
    xSemaphoreGive(s_ble_cert_mutex);
    return rc;
}

static void ble_cert_commit_task(void *arg)
{
    (void)arg;
    uint8_t *buf = NULL;
    size_t total = 0;
    uint8_t hint = 0xFF;
    uint8_t sha[32];
    esp_err_t rc = ESP_OK;
    bool cert_tx_locked = false;

    xSemaphoreTake(s_ble_cert_mutex, portMAX_DELAY);
    if (s_ble_cert_buf == NULL || s_ble_cert_total == 0 ||
        s_ble_cert_received != s_ble_cert_total) {
        xSemaphoreGive(s_ble_cert_mutex);
        s_ble_commit_err = ESP_ERR_INVALID_STATE;
        xSemaphoreGive(s_ble_commit_done);
        vTaskDelete(NULL);
        return;
    }
    buf = s_ble_cert_buf;
    total = s_ble_cert_total;
    hint = s_ble_cert_hint;
    memcpy(sha, s_ble_cert_sha, sizeof(sha));
    s_ble_cert_buf = NULL;
    s_ble_cert_total = 0;
    s_ble_cert_received = 0;
    s_ble_cert_hint = 0xFF;
    xSemaphoreGive(s_ble_cert_mutex);

    uint8_t digest[32];
    cert_store_sha256(buf, total, digest);
    if (memcmp(digest, sha, sizeof(digest)) != 0) {
        ESP_LOGE(TAG, "BLE cert commit: sha256 mismatch");
        rc = ESP_ERR_INVALID_CRC;
        goto done;
    }

    /* 评审 P1-4：与 handler_cert（mTLS CERT_PUSH）共用 cert_store 事务锁。
     * 从读状态到 activate/回读状态整段持锁；锁不可重入，本函数内不嵌套
     * 其他 cert_store_lock 调用（cert_store_* 普通接口内部不加锁）。
     * 所有 goto done 分支都经 done: 统一解锁。 */
    cert_store_lock();
    cert_tx_locked = true;

    cert_store_status_t st;
    memset(&st, 0, sizeof(st));
    rc = cert_store_status_get(&st);
    if (rc != ESP_OK) goto done;
    if (!st.partition_ready) {
        ESP_LOGE(TAG, "BLE cert commit: certs partition unavailable");
        rc = ESP_ERR_NOT_FOUND;
        goto done;
    }
    cert_slot_t target = (hint <= 1) ? (cert_slot_t)hint : cert_store_other_slot(st.active);

    rc = cert_store_stage_ble_stream(target, buf, total);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "BLE cert commit: stage %s failed: %s",
                 cert_store_slot_name(target), esp_err_to_name(rc));
        goto done;
    }
    rc = cert_store_verify(target);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "BLE cert commit: verify %s failed: %s",
                 cert_store_slot_name(target), esp_err_to_name(rc));
        (void)cert_store_discard(target);
        goto done;
    }

    cert_bundle_t cand;
    memset(&cand, 0, sizeof(cand));
    rc = cert_store_load_slot(target, &cand);
    if (rc != ESP_OK) {
        (void)cert_store_discard(target);
        goto done;
    }
    esp_err_t trial = (esp_err_t)device_link_try_connect_with(&cand);
    cert_store_bundle_free(&cand);
    if (trial != ESP_OK) {
        ESP_LOGE(TAG, "BLE cert commit: trial connect failed: %s (%s) -> discard %s",
                 esp_err_to_name(trial), device_link_try_connect_reason(),
                 cert_store_slot_name(target));
        (void)cert_store_discard(target);
        rc = ESP_FAIL;
        goto done;
    }

    rc = cert_store_activate(target);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "BLE cert commit: activate %s failed: %s",
                 cert_store_slot_name(target), esp_err_to_name(rc));
        goto done;
    }
    cert_store_status_t after;
    memset(&after, 0, sizeof(after));
    if (cert_store_status_get(&after) == ESP_OK) {
        s_ble_commit_slot = (uint8_t)after.active;
        s_ble_commit_epoch = after.epoch;
    }
    /* 事务结束：先解锁再重载在役会话（与 handler_cert 一致：apply 在锁外，
     * 避免会话重建/网络等待拉长证书事务临界区）。 */
    cert_store_unlock();
    cert_tx_locked = false;
    (void)device_link_reload_certs();
    ESP_LOGI(TAG, "BLE cert commit: activated slot=%s epoch=%u",
             cert_store_slot_name(after.active), (unsigned)after.epoch);

done:
    if (cert_tx_locked) {
        cert_store_unlock();
    }
    if (buf != NULL && total > 0) {
        memset(buf, 0, total);   /* 含设备私钥 PEM，释放前清零 */
    }
    free(buf);
    s_ble_commit_err = rc;
    xSemaphoreGive(s_ble_commit_done);
    vTaskDelete(NULL);
}

/* BLE 证书 COMMIT 需要 TLS 试连（mbedTLS 握手栈用量超过 NimBLE host task
 * 的 4096 B 栈），因此在独立 8 KB 栈任务里执行，host task 等完成信号。
 * 与 handler_cert 共用 device_link_try_connect_with（同一判据）。 */
static esp_err_t ble_ops_cert_commit(void *ctx, uint8_t *active_slot, uint32_t *epoch)
{
    (void)ctx;
    if (active_slot == NULL || epoch == NULL) return ESP_ERR_INVALID_ARG;
    if (s_ble_commit_done == NULL || s_ble_cert_mutex == NULL) return ESP_ERR_INVALID_STATE;
    while (xSemaphoreTake(s_ble_commit_done, 0) == pdTRUE) { /* drain stale */ }
    xSemaphoreTake(s_ble_cert_mutex, portMAX_DELAY);
    bool ready = (s_ble_cert_buf != NULL && s_ble_cert_total > 0 &&
                  s_ble_cert_received == s_ble_cert_total);
    xSemaphoreGive(s_ble_cert_mutex);
    if (!ready) return ESP_ERR_INVALID_STATE;

    s_ble_commit_err = ESP_ERR_INVALID_STATE;
    s_ble_commit_slot = 0xFF;
    s_ble_commit_epoch = 0;
    if (xTaskCreate(ble_cert_commit_task, "ble_cert_commit", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "BLE cert commit: failed to create worker task");
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_ble_commit_done, pdMS_TO_TICKS(60000)) != pdTRUE) {
        ESP_LOGE(TAG, "BLE cert commit: worker timed out");
        return ESP_ERR_TIMEOUT;
    }
    if (s_ble_commit_err == ESP_OK) {
        *active_slot = s_ble_commit_slot;
        *epoch = s_ble_commit_epoch;
    }
    return s_ble_commit_err;
}

static esp_err_t ble_ops_cert_status(void *ctx, ble_cert_status_t *out)
{
    (void)ctx;
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    cert_store_status_t cs;
    memset(&cs, 0, sizeof(cs));
    esp_err_t err = cert_store_status_get(&cs);
    if (err != ESP_OK) return err;
    memset(out, 0, sizeof(*out));
    out->slot_a_state = (uint8_t)cs.slot_state[0];
    out->slot_b_state = (uint8_t)cs.slot_state[1];
    if (cs.slot_state[0] != CERT_SLOT_EMPTY || cs.slot_state[1] != CERT_SLOT_EMPTY) {
        out->active_slot = (uint8_t)cs.active;
        out->epoch = cs.epoch;
    } else {
        out->active_slot = 0xFF;
        out->epoch = 0;
    }
    out->legacy_nvs = cs.legacy_nvs ? 1 : 0;
    return ESP_OK;
}

static void ble_delayed_restart_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300));   /* 让 Notify 响应先发出 */
    esp_restart();
}

static void ble_ops_reboot(void *ctx)
{
    (void)ctx;
    if (xTaskCreate(ble_delayed_restart_task, "ble_reboot", 2048, NULL, 5, NULL) != pdPASS) {
        ESP_LOGW(TAG, "BLE REBOOT: task create failed, restarting immediately");
        esp_restart();
    }
}

static void ble_delayed_factory_reset_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300));   /* 先让响应发出 */
    factory_reset_trigger();          /* 白名单 NVS 擦除 → 2 s → 重启；certs 槽保留 */
    vTaskDelete(NULL);
}

static esp_err_t ble_ops_factory_reset(void *ctx)
{
    (void)ctx;
    /* ble_proto 在 ops 返回后才发响应；factory_reset_trigger() 会阻塞 2 s 后
     * 重启，因此必须异步执行，否则 App 永远收不到确认响应。 */
    if (xTaskCreate(ble_delayed_factory_reset_task, "ble_factory", 3072, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* BLE OTA（0x40~0x43）适配：ble_proto 只依赖 ops 类型，不直接依赖 ble_ota。 */
static esp_err_t ble_ops_ota_begin(void *ctx, uint64_t total_size,
                                   const uint8_t sha256[32], const char *version,
                                   ble_ota_begin_info_t *out)
{
    (void)ctx;
    ble_ota_begin_result_t r;
    memset(&r, 0, sizeof r);
    esp_err_t err = ble_ota_begin(total_size, sha256, version, &r);
    if (err == ESP_OK && out != NULL) {
        out->chunk_max = r.chunk_max;
        out->window_bytes = r.window_bytes;
        out->max_image_size = r.max_image_size;
        out->partition_size = r.partition_size;
    }
    return err;
}

static esp_err_t ble_ops_ota_status(void *ctx, ble_ota_status_info_t *out)
{
    (void)ctx;
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    ble_ota_status_t st;
    memset(&st, 0, sizeof st);
    ble_ota_status(&st);
    out->state = st.state;
    out->bytes_received = st.bytes_received;
    out->bytes_written = st.bytes_written;
    out->total_size = st.total_size;
    out->last_error = st.last_error;
    return ESP_OK;
}

static esp_err_t ble_ops_ota_end(void *ctx, const uint8_t *sha256_opt,
                                 ble_ota_end_info_t *out)
{
    (void)ctx;
    esp_err_t err = ble_ota_finish_checked(sha256_opt);
    if (err != ESP_OK) {
        return err;
    }
    if (out != NULL) {
        ble_ota_status_t st;
        memset(&st, 0, sizeof st);
        ble_ota_status(&st);
        memset(out, 0, sizeof *out);
        out->bytes = st.total_size;
        out->verified = 1;
        /* OTA_END 回显从镜像解析出的真实版本（不再回显 OTA_BEGIN 入参）。 */
        const char *v = ota_local_version();
        if (v == NULL || v[0] == '\0') {
            v = ble_ota_version();
        }
        if (v != NULL) {
            strlcpy(out->version, v, sizeof out->version);
        }
    }
    return ESP_OK;
}

static esp_err_t ble_ops_ota_abort(void *ctx, bool *aborted)
{
    (void)ctx;
    ble_ota_abort();
    ble_ota_status_t st;
    memset(&st, 0, sizeof st);
    ble_ota_status(&st);
    if (aborted != NULL) {
        *aborted = (st.state == BLE_OTA_STATE_ABORTED);
    }
    return ESP_OK;
}

static bool ble_ops_ota_active(void *ctx)
{
    (void)ctx;
    return ble_ota_active();
}

/* ble_mgr 的 BULK(0x0005) 写回调：只做非阻塞入队（鉴权/当前连接由 ble_mgr 门控）。 */
static void ble_bulk_write_bridge(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    (void)ble_ota_push(data, len);
}

/* 连接建立/断开/复位回调：中止当前 BLE OTA（非阻塞，由写入任务异步清句柄）。 */
static void ble_link_state_bridge(void *ctx, bool connected)
{
    (void)ctx;
    (void)connected;
    ble_ota_abort();
}

static const ble_proto_ops_t s_ble_ops = {
    .ctx = NULL,
    .wifi_scan = ble_ops_wifi_scan,
    .wifi_set = ble_ops_wifi_set,
    .link_cfg_get = ble_ops_link_cfg_get,
    .link_cfg_set = ble_ops_link_cfg_set,
    .info_get = ble_ops_info_get,
    .status_get = ble_ops_status_get,
    .cert_begin = ble_ops_cert_begin,
    .cert_write = ble_ops_cert_write,
    .cert_commit = ble_ops_cert_commit,
    .cert_status = ble_ops_cert_status,
    .ota_begin = ble_ops_ota_begin,
    .ota_status = ble_ops_ota_status,
    .ota_end = ble_ops_ota_end,
    .ota_abort = ble_ops_ota_abort,
    .ota_active = ble_ops_ota_active,
    .reboot = ble_ops_reboot,
    .factory_reset = ble_ops_factory_reset,
};

/* BLE 鉴权密钥 provider：从 cert_store 的 ble_auth_key 读取（密钥不编入固件）。
 * 旧 NVS eh_tls 布局没有 ble_auth_key（且不调用 legacy loader，避免其
 * 静态缓冲被重复加载覆盖/泄漏）：fail closed ⇒ has_key_out=false。 */
static esp_err_t ble_auth_key_provider(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN], bool *has_key_out)
{
    (void)ctx;
    if (key_out == NULL || has_key_out == NULL) return ESP_ERR_INVALID_ARG;
    *has_key_out = false;

    cert_store_status_t st;
    memset(&st, 0, sizeof(st));
    if (cert_store_status_get(&st) != ESP_OK || !st.partition_ready) return ESP_OK;
    if (st.slot_state[0] == CERT_SLOT_EMPTY && st.slot_state[1] == CERT_SLOT_EMPTY) return ESP_OK;

    cert_bundle_t b;
    memset(&b, 0, sizeof(b));
    esp_err_t err = cert_store_load(&b, NULL);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NOT_FOUND) return ESP_OK;
        return err;
    }
    if (b.has_ble_auth_key) {
        memcpy(key_out, b.ble_auth_key, BLE_AUTH_KEY_LEN);
        *has_key_out = true;
    }
    cert_store_bundle_free(&b);
    return ESP_OK;
}

/* 初始化/启动 BLE 本地管理（不阻塞：ble_mgr_start 只创建 host 任务）。 */
static void ble_local_init(void)
{
    if (s_ble_inited) return;
    app_state_t *s = app_state_get();
    if (s == NULL || s->node_id[0] == '\0') {
        ESP_LOGW(TAG, "BLE local management skipped: node_id unavailable");
        return;
    }
    if (s_ble_cert_mutex == NULL) s_ble_cert_mutex = xSemaphoreCreateMutex();
    if (s_ble_commit_done == NULL) s_ble_commit_done = xSemaphoreCreateBinary();
    if (s_ble_scan_done == NULL) s_ble_scan_done = xSemaphoreCreateBinary();
    if (s_ble_cert_mutex == NULL || s_ble_commit_done == NULL || s_ble_scan_done == NULL) {
        ESP_LOGE(TAG, "BLE local management: failed to create mutexes");
        return;
    }
    /* P2 #10：证书上传缓冲回收计时器（仅在缓冲存活期间自我续期）。创建失败
     * 不致命：COMMIT/下一次 CERT_BEGIN 仍会释放，只是断开/超时回收失效。 */
    if (s_ble_cert_gc_timer == NULL) {
        const esp_timer_create_args_t targs = {
            .callback = ble_cert_gc_tick,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ble_cert_gc",
            .skip_unhandled_events = true,
        };
        esp_err_t terr = esp_timer_create(&targs, &s_ble_cert_gc_timer);
        if (terr != ESP_OK) {
            ESP_LOGW(TAG, "BLE cert buffer GC timer create failed: %s "
                          "(buffer will only be freed by COMMIT/next BEGIN)",
                     esp_err_to_name(terr));
            s_ble_cert_gc_timer = NULL;
        }
    }

    ESP_LOGI(TAG, "BLE init: internal free=%u largest=%u (before init)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    ble_mgr_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.node_id = s->node_id;
    cfg.ops = s_ble_ops;
    cfg.key_provider = ble_auth_key_provider;
    cfg.key_provider_ctx = NULL;
    cfg.bulk_write = ble_bulk_write_bridge;
    cfg.bulk_write_ctx = NULL;
    cfg.link_state_changed = ble_link_state_bridge;
    cfg.link_state_ctx = NULL;

    esp_err_t err = ble_mgr_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE local management init failed: %s (disabled/unsupported; device continues)",
                 esp_err_to_name(err));
        return;
    }
    /* BLE OTA 会话层：分配内部 RAM 8 KB 环形队列 + 4 KB 写入任务栈并创建
     * 写入任务。失败非致命：BLE 本地管理继续可用，OTA 命令返回 busy/错误。 */
    esp_err_t ota_err = ble_ota_init();
    if (ota_err != ESP_OK) {
        ESP_LOGW(TAG, "BLE OTA init failed: %s (local firmware upgrade unavailable)",
                 esp_err_to_name(ota_err));
    }
    err = ble_mgr_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BLE local management start failed: %s", esp_err_to_name(err));
        return;
    }
    s_ble_inited = true;
    ESP_LOGI(TAG, "BLE local management started: advertising EHome-%s", s->node_id);
    ESP_LOGI(TAG, "BLE init: internal free=%u largest=%u (after start)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

#endif /* defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1) */

/* ================================================================== */
/*  app_main                                                          */
/* ================================================================== */

void app_main(void)
{
    ESP_LOGI(TAG, "EHomeSystem v%s unified bus DMA", get_firmware_version());

    /* ---- NVS ---- */
    /* 初始化失败不再 ESP_ERROR_CHECK（那会 abort 重启 → 无限重启循环），
     * 也不自动擦整片（会丢 eh_tls / wifi_cfg / phy）。见 nvs_boot_init()。 */
    nvs_boot_init();
    if (!s_nvs_ready) {
        ESP_LOGW(TAG, "NVS unavailable: starting in degraded mode "
                      "(wifi/OTA/cert NVS reads will fail soft; partition preserved)");
    }

    /* ---- Board profile (方案 §3.4)：Flash/NVS 初始化完成后探测运行时 Flash/PSRAM ----
     * 必须在 Hello 启动前完成；编译档位来自构建期注入的身份块/CMake 事实。
     * 运行时与编译档位不一致时如实上报并在所有 OTA 入口拒绝升级（fail-closed）。 */
    board_profile_init();

    /* ---- OTA: boot validation ---- */
    /* 只**读**运行分区状态，不在这里确认（方案 §6.6）。
     * PENDING_VERIFY = 本次启动的镜像来自一次 OTA 且尚未被标 VALID ⇒ 置标志，
     * 交给独立的 ota_confirm 任务（ota_boot_validation_poll，200ms 周期）：
     *   uptime >= OTA_CONFIRM_DELAY_S && !boot_guard_in_safe_mode() && critical_ready()
     * ⚠ 绝不要把确认挂到 WiFi / Hello / 首条 StatusReport 上，也不要在这里直接
     *   mark_valid —— “没确认就复位 ⇒ 引导器回退旧分区”，确认条件必须本地可达成。 */
    {
        esp_ota_img_states_t ota_state;
        const esp_partition_t *running = esp_ota_get_running_partition();
        if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
            if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
                ESP_LOGW(TAG, "OTA: running partition is PENDING_VERIFY — boot validation active");
                /* Confirmation is NOT done here and NOT in app_callbacks:
                 * it happens in the dedicated ota_confirm task
                 * (ota_boot_validation_poll) once the local criteria hold;
                 * that task is created before wifi_mgr_start(). Do not cancel
                 * rollback at boot. */
                s_ota_pending_verify = true;
            }
        }
        /* A non-zero download NVS state is recovery metadata, not proof that
         * the running image passed boot validation. Preserve it for OTA
         * recovery logic and never cancel rollback from here. */
        if (ota_get_nvs_state() != 0) {
            ESP_LOGW(TAG, "OTA: NVS state=%d (power-loss recovery pending)", ota_get_nvs_state());
        }
    }

    /* ---- App state (singleton — node_id from MAC, cmd_queue, spinlock) ---- */
    app_state_t *s = app_state_init();
	s->ota_need_confirm = s_ota_pending_verify;

    /* ---- Crash diagnostics (v2.6) ----
     * 必须在 nvs_flash_init() 之后：把上次 panic 留在 RTC_NOINIT 里的记录
     * 搬进 NVS。设备此前完全不记录复位原因，导致"反复重启"无法定性；
     * 这一步让每次启动都带一个可上报的原因。 */
    crash_diag_init();

    /* ---- 启动熔断（v2.7，2026-10-04）----
     * 必须在 nvs_flash_init() 之后、各子系统启动之前：它要根据"上一次启动存活了多久"
     * 决定本次是否进入安全模式，而安全模式会影响后续子系统（尤其是日志上报）的选择。
     *
     * 为什么需要：实测满负载 + 日志上传会让设备每 20~110 秒崩一次，而日志配置随
     * ConfigManifest 持久化、重启后重新应用 -> 无限重启循环，只能人工接触设备恢复。
     * 详见 main/boot_guard.h。 */
    if (boot_guard_init()) {
        ESP_LOGE(TAG, "BOOT_GUARD: entering safe mode: %s", boot_guard_safe_mode_reason());
    }
    boot_guard_start_watchdog();

    /* ---- UART0 boot mode check (MUST be before any UART0 driver install) ---- */
    /* If BOOT held at startup, UART0 reserved for download — task blocks here */
    if (!bus_dma_uart0_boot_init()) {
        ESP_LOGW(TAG, "UART0 in download mode, normal init skipped");
        /* bus_dma spawns a wait task; we just spin */
        while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
    }

    log_boot_heap("after app_state");

    /* ---- Subsystem init (dma_pool already initialized in app_state_init) ---- */
    config_mgr_init();
    log_boot_heap("after config_mgr");
    
    /* DIP: inject dma_pool into components that need it */
    config_mgr_set_dma_pool(s->dma_pool);
    msg_handler_set_dma_pool(s->dma_pool);

    /* Server is single source of truth — no NVS config load at boot.
     * Config will arrive via ConfigManifest after Hello handshake. */
    
    sync_manager_init();
    sync_manager_register_send_hello_cb(on_sync_send_hello);
    /* 见 on_sync_uplink_available 的说明：不接这条，"主动请求同步"在 P4 后永久失效。 */
    sync_manager_register_uplink_available_cb(on_sync_uplink_available);
    msg_handler_init();
    log_boot_heap("after msg_handler");
    /* Create the long-lived Hello supervisor before MQTT can start. */
    hello_handshake_start(s);
    log_stream_set_publish_callback(msg_handler_publish);
    if (handler_periph_init() != ESP_OK) {
        /* ⭐「能跑但确定不可用」是**唯一**允许主动 invalid 的形态（方案 §6.6）：
         * 应用起得来，但采集/控制这条核心能力没就绪 ⇒ 即使把它标 VALID 也没有
         * 价值。仅在镜像**尚未确认**（本次 OTA 的新镜像）时这么做：已稳定运行过
         * 并被标 VALID 的镜像遇到同样的初始化失败，更可能是硬件/配置问题，主动
         * invalid 只会让设备在两个分区之间反复乒乓（每次启动换一个分区），既磨损
         * otadata 又让日志里的版本号乱跳 ⇒ 保留原有的“复位 + boot_guard 熔断”。 */
        ESP_LOGE(TAG, "Peripheral handler initialization failed; restarting");
        crash_diag_mark_reboot_reason("periph_init_failed");
        if (s->ota_need_confirm) {
            /* 不返回：能回退就直接退回旧分区；不可回退时函数内部记日志并复位。 */
            ota_mark_invalid_rollback(OTA_ROLLBACK_ON_BOOT_FAIL);
        }
        esp_restart();
    }   /* v3.0: GPIO/PWM peripheral control queues + tasks */
    log_boot_heap("after periph");
    ota_init();
    scheduler_init();
    log_boot_heap("after ota+sched");

    /* ---- Transports ---- */
    /* ⭐ 2026-10-08（§194）：**MQTT 已彻底移除** —— 3.0 TCP+TLS 是**唯一**传输。
     *
     * 随之删掉的三样东西（它们的存在理由**只是**"在 MQTT 与 3.0 之间选一条"）：
     *   · components/ehome_mqtt/ + link_mqtt/    —— MQTT 客户端与链路
     *   · components/transport_sel/              —— "TCP 优先 / MQTT 兜底"选路
     *   · main/uplink_arbiter.{c,h}              —— 让两条门互斥以**防双发**
     *   · session_transport 的 gate 注入         —— 同上，只剩一条传输后无意义
     * 只剩一条传输 ⇒ **双发在结构上不可能** ⇒ 那一整套互斥机制失去对象。
     */
    transport_manager_init();
    log_boot_heap("after transport_init");

    /* ---- WiFi + callbacks ---- */
    wifi_mgr_register_state_cb(on_wifi_state_cb, s);

    rgb_led_init(BOARD_LED_GPIO);
    rgb_led_start();
    factory_reset_init();

    /* ---- Device identity / server link cfg / CERT_PUSH hooks (task-7) ----
     * cert_store 绑定 certs 分区双槽（旧 NVS eh_tls 兼容由 device_link_wiring_init
     * 注入 legacy loader 后生效）；link_cfg 读取 NVS 覆盖值（无/坏则编译期默认）。
     * 这里是 mTLS/CERT_PUSH 的通用初始化，必须无条件执行；BLE 开关打开时，
     * 随后（早于 wifi_mgr_start）启动的 BLE 本地管理也会复用已初始化的
     * cert_store（读取证书槽状态与 ble_auth_key）和 link_cfg。 */
    {
        /* 评审 P1-4：先注入事务锁，再 init/load。handler_cert（mTLS）的
         * CERT_PUSH 事务无条件依赖这把锁；BLE CERT_COMMIT 仅在开关打开时共用。
         * 不注入时 cert_store_lock 为 no-op，两个换证路径都会失去串行化保护。 */
        cert_store_install_tx_lock();
        esp_err_t cs_err = cert_store_init();
        if (cs_err == ESP_OK) {
            ESP_LOGI(TAG, "cert_store initialized (certs partition A/B)");
        } else {
            ESP_LOGW(TAG, "cert_store_init: %s (certs partition unavailable; device link "
                          "will fall back to legacy NVS eh_tls / embedded certs)",
                     esp_err_to_name(cs_err));
        }
        link_cfg_t lcfg;
        memset(&lcfg, 0, sizeof(lcfg));
        esp_err_t lc_err = link_cfg_load(&lcfg);
        if (lc_err == ESP_OK) {
            ESP_LOGI(TAG, "link_cfg: %s:%u (source=%s)",
                     lcfg.host, (unsigned)lcfg.port,
                     link_cfg_source_name(link_cfg_get_source()));
        } else {
            ESP_LOGW(TAG, "link_cfg_load failed: %s (device link will use compiled defaults)",
                     esp_err_to_name(lc_err));
        }
        /* CERT_PUSH 的试连 / ACK / 重载注入（msg_handler 路由表已注册 0x24）。 */
        handler_cert_set_hooks(&s_cert_push_hooks);
    }

    /* ---- OTA 回滚确认：独立执行体，必须早于 wifi_mgr_start() ----
     *
     * s_core_ready 的置位点与确认任务的创建点都在这里：此时本地关键初始化
     * 已完成（NVS/配置/消息/Hello/外设/OTA/调度/传输/LED/恢复出厂），而
     * wifi_mgr_init() 是本地操作、wifi_mgr_start() 可能阻塞满连接超时。
     * ⇒ 无论 WiFi 是否连通、是否正在超时等待，确认都在 uptime≈30s 发生。
     * 详见 s_core_ready 与 ota_confirm_task 的注释。 */
    s_core_ready = true;
    if (xTaskCreate(ota_confirm_task, "ota_confirm", OTA_CONFIRM_TASK_STACK,
                    (void *)s, 3, NULL) != pdPASS) {
        /* 建任务失败 ⇒ 设备会永远停在 PENDING_VERIFY，下次复位被引导器回滚。
         * 这与 handler_periph_init 失败同级：当前镜像不可能被确认，直接处理。 */
        ESP_LOGE(TAG, "failed to create ota_confirm task; boot validation cannot run");
        if (s->ota_need_confirm) {
            ota_mark_invalid_rollback(OTA_ROLLBACK_ON_BOOT_FAIL);
        }
        esp_restart();
    }

    log_boot_heap("before wifi");
    wifi_mgr_init();
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)
    /* BLE 本地管理：在 wifi_mgr_start() 之前启动（wifi_mgr_start 会阻塞等待连接
     * 最长 30 s；若放在其后，WiFi 不可用时本地恢复通道会被一起拖延）。
     * 依赖：NVS 已初始化、cert_store 已初始化、wifi 驱动初始化（scan 需要）。
     * 失败非致命：仅记录日志，设备继续正常运行。 */
    ble_local_init();
    log_boot_heap("after ble_init");
#endif
    wifi_mgr_start();
    log_boot_heap("after wifi_start");

    /* ---- Background tasks ---- */
    /* StatusReport now carries runtime queue/performance metrics and nested
     * channel health.  Its bounded encoder buffers live on this call stack;
     * keep a dedicated budget so a valid report cannot trip the stack guard
     * while UART RX workers are active. */
    mem_guard_register_low_cb(mem_guard_low_memory_cb);
    xTaskCreate(status_task, "status", STATUS_TASK_STACK, (void *)s, 3, NULL);
    xTaskCreate(sync_manager_periodic_task, "sync", 3072, NULL, 2, NULL);
    /* Inject msg_handler callbacks into bus_worker and bus_manager (eliminates extern) */
    bus_worker_set_callbacks(msg_handler_send_write_rsp, msg_handler_send_data_report);
    bus_worker_set_channel_cmd_v2_final_cb(handler_channel_cmd_v2_complete);
    /* D-06（2026-10-06）：DataBatch(0x20) 编码器【显式】注入。
     * 此前靠 bus_worker.c 里的 __attribute__((weak)) 默认实现，
     * 生效与否取决于链接顺序，且宿主测试走另一套符号表 ——
     * 弱定义一旦生效，聚合静默退化为逐样本 0x03 而【没有测试会红】。
     * 现在与上面两行同一风格：依赖方向单向（main -> 双方），一步到位。 */
    bus_worker_set_data_batch_cb(msg_handler_send_data_batch);

    /* D-14（2026-10-06）：把"最小栈余量"的提供者注册给中立组件 report_stats。
     *
     * 为什么需要这一行：为了让 msg_handler 不再 REQUIRES bus_worker（破除依赖环），
     * 三个上报统计量搬到了 report_stats。其中 drop_count 与 queue_high_water
     * 是纯计数器，可以直接搬；而 min_stack_watermark 需要 **bus_worker 的任务句柄**
     * 按需计算（uxTaskGetStackHighWaterMark）⇒ 不能搬，只能由 bus_worker
     * 在此注册一个 provider，由 report_stats 转发。
     *
     * 不注册的后果：report_stats 会返回 UINT32_MAX（"无低水位"）。
     * 这**不会**造成假告警（0 才会），但会让上报帧里该字段**恒为无低水位** ——
     * 也就是丢失真实观测。所以这不是可选项。 */
    report_stats_set_stack_watermark_provider(bus_worker_get_min_stack_watermark);
    /* 启动期断言（P6：读一手事实，而不是假设刚才那行生效了）。
     * 未接上不会有假告警，但会让上报字段恒为"无低水位" —— 沉默地丢观测，
     * 所以这里必须【看得见】。 */
    if (!report_stats_has_stack_watermark_provider()) {
        ESP_LOGE(TAG, "report_stats stack-watermark provider NOT registered: "
                      "PerformanceReport will lose real stack observations");
    }
    bus_manager_set_write_rsp_cb(msg_handler_send_write_rsp);

    /* Inject OTA progress callback (eliminates ota → msg_handler cycle) */
    ota_set_progress_callback(msg_handler_send_ota_prog);

    /* Inject crash-record ack callback (v2.6): msg_handler cannot depend on
     * main, so the release-on-ACK handler is injected here. */
    msg_handler_set_diag_ack_cb(crash_diag_on_ack);

    /* 远程运维（0x22 重启 / 恢复出厂）的三个原语。
     * 注入点刻意放在传输启动之前：晚注入的话，一条早到的 0x22 会命中
     * "未注入 ⇒ 拒绝执行"分支，而操作员看到的是"设备没反应"。 */
    device_op_wiring_init();

    /* ⚠ 2026-10-07（heap tracing 实测）**本顺序是敏感的** —— 原注释的"顺序不敏感"已被否证。
     *
     * trace 窗口 = 一次 mTLS 连接，实测到的机制：
     *   · `device_link_wiring_init()` 建 devlink 任务后，该任务**立刻**开始连接
     *     （WiFi 此时已就绪）⇒ 进入 mbedTLS 握手；
     *   · 而 app_main 继续往下走到 `bus_worker_start()`，它要建 **7 个任务**
     *     （report_tx + rx_task + cmd_u0..2 + cmd_spi + cmd_i2c），
     *     **每个栈 4096 B、全在内部 RAM**（trace 里 7 条 4096 B 记录，调用栈指向
     *     `xTaskCreatePinnedToCore` ← `report_path_init`/`bus_worker_start`）；
     *   · 两者**并发** ⇒ 7×4096 的连续块需求与握手缓冲交错 ⇒ largest 塌到 7680。
     *
     * ⚠ **但"提前到链路之前"实测更差**（before_connect 的 largest 从 31744 掉到 12288）——
     *   提前分配只是让堆**先被切碎**。⇒ **顺序改变不了总量**：
     *   7×4096 栈 + TLS 缓冲之和本身就超出可用连续块。详见设计文档 §155。
     * 默认关闭（CONFIG_EHOME_DEVICE_LINK_ENABLED=n）⇒ 本段对默认构建无影响。 */
    /* task-13：注册会话生命周期回调（必须在 init 之前，确保重建路径不漏通知）。 */
    if (s_sess_bind_lock == NULL) s_sess_bind_lock = xSemaphoreCreateMutex();
    device_link_set_session_change_cb(on_devlink_session_change, NULL);
    device_link_wiring_init();

    /* task-21：把 3.0 会话注册成一条 transport，并注入**仲裁闸**。
     *
     * 为什么注册放在这里（而不是上面的 Transports 块）：
     *   session 由 device_link_wiring_init() 创建并**持有**；上面那块跑的时候
     *   device_link_wiring_session() 还是 NULL（未启用或尚未创建）。
     *   本函数内部有运行期早退（CONFIG=n 时直接 return）⇒ 这里取到 NULL 即
     *   "链路未启用"，静默跳过是**正确**的，不是失败。
     *
     * 为什么闸要单独注入：session_transport.c 是"纯判定 + 薄胶水"，让它直接
     * include 仲裁层会把 IDF 依赖带进 SESSION_TRANSPORT_HOST_TEST 构建，
     * 破坏那组宿主用例的可测性（见 session_transport.h 的说明）。
     *
     * ⚠ 不注册也不报错的原因：默认构建（CONFIG=n）本来就该**逐位不变**，
     *   报错会让默认构建变吵；而"启用了却拿不到 session"才是真异常，
     *   那种情况下面单独判并报错。 */
    {
        struct session *sess = device_link_wiring_session();
        if (sess != NULL) {
            transport_t *t3 = session_transport_create(sess);
            if (t3 == NULL) {
                /* ⚠ 2026-10-08（§194）：MQTT 已移除 ⇒ 这里**没有兜底**了。
                 * 注册失败就是**完全没有上行**，必须响亮报错（不再说"仍走 MQTT"）。 */
                ESP_LOGE(TAG, "3.0 transport 注册失败 ⇒ **没有任何可用上行**（MQTT 已移除，无兜底）");
            } else {
                if (s_sess_bind_lock == NULL) s_sess_bind_lock = xSemaphoreCreateMutex();
                xSemaphoreTake(s_sess_bind_lock, portMAX_DELAY);
                s_sess_transport = t3;
                /* 创建期间若已发生重建（回调未见 transport），以此刻 wiring 当前
                 * session 为准再绑定一次，避免仍指向旧会话。 */
                session_transport_rebind(t3, device_link_wiring_session());
                xSemaphoreGive(s_sess_bind_lock);
                ESP_LOGI(TAG, "3.0 session transport registered (follows session rebuilds)");
            }
            /* 不再注入 session_transport_set_gate()：那个闸的唯一用途是
             * "在 MQTT 与 3.0 之间选一条以防双发"，只剩一条传输后无意义。 */
        }
    }

    /* 8.3: Initialize task watchdog — 10 second timeout, panic on timeout
     * ESP-IDF v6.0 CONFIG_ESP_TASK_WDT_INIT=1 auto-initializes TWDT (5s)
     * before app_main. We must deinit first, then reinit with our config. */
    esp_task_wdt_deinit();
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms = 10000,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    ESP_ERROR_CHECK(esp_task_wdt_init(&wdt_config));

    bus_worker_start(&s->bus_runtime);

#ifdef CONFIG_DEBUG_TCP_ENABLED
    /* TCP transport (parallel with MQTT, debug only) */
    ESP_LOGI(TAG, "Starting TCP transport on port %d", CONFIG_DEBUG_TCP_PORT);
    tcp_transport_config_t tcp_cfg = {
        .port        = CONFIG_DEBUG_TCP_PORT,
        .max_clients = 4,
    };
    s->tcp_transport = tcp_transport_create(&tcp_cfg);
    if (s->tcp_transport) {
        s->tcp_transport->msg_cb = on_transport_msg_cb;
        s->tcp_transport->msg_cb_ctx = s;
        s->tcp_transport->state_cb = on_transport_state_cb;
        s->tcp_transport->state_cb_ctx = NULL;
        s->tcp_transport->ops->init(s->tcp_transport, NULL);
        transport_register(s->tcp_transport);

        if (wifi_mgr_get_state() == WIFI_MGR_CONNECTED
            && s->tcp_transport->state != TRANSPORT_CONNECTED
            && s->tcp_transport->ops->start) {
            s->tcp_transport->ops->start(s->tcp_transport);
        }
    }
#endif

    ESP_LOGI(TAG, "Init done, node=%s internal free=%u largest=%u",
             s->node_id,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    /* ⚠ s_core_ready **不**在这里置位（2026-11-19 起）：它已前移到
     * wifi_mgr_start() 之前（见那里的注释）。本行以下若再增加关键初始化，
     * 需要重新评估“确认判据不含网络”这条约束，而不是把标志挪回最后。 */
}
