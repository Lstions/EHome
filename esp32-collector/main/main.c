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
#include "device_link.h"
#include "sntp_mgr.h"
#include "tls_guard.h"
#include "hello_builder.h"
#include "mem_guard.h"
#include "msg_handler_internal.h"
#include "config_mgr.h"
#include "scheduler.h"
#include "sync_manager.h"
#include "ota.h"
#include "ota_local.h"   /* BLE OTA_END 真实版本 getter（ota_local_version） */
#include "ota_internal.h" /* R4.4/R4.2：ota_abort_source(OTA_SOURCE_BLE) 统一入口 */
#include "rgb_led.h"
#include "factory_reset.h"
#include "wifi_mgr.h"
#include "esp_wifi.h"
#include "link_cfg.h"
#include "link_psk.h"
#include "tls_esp.h"
/* BLE 本地管理仅在 CONFIG_EHOME_BLE_ENABLED 打开时编入；关闭时连头文件也不
 * 引入，与 main/CMakeLists.txt 不链接 ble_mgr/ble_ota 的开关保持一致。 */
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)
#include "ble_mgr.h"
#include "ble_ota.h"
#include "device_provisioning.h"
#endif
#include "bus_dma.h"
#include "log_stream.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include <time.h>
#include "esp_async_memcpy.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>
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
/* R4.1：ota_confirm 任务仅 PENDING_VERIFY 启动创建；句柄用于状态任务按需采样
 * （非 PENDING_VERIFY 启动时保持 NULL，避免对不存在的任务做 xTaskGetHandle）。 */
static TaskHandle_t s_ota_confirm_task = NULL;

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
 * 里不合适；独立任务还能在 MemReport 里被观测到（见 status_task 按句柄采样）。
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

/* ---- SNTP（R4.4：sntp_mgr 归 main；device_link 只通过 now_epoch 回调取时间）----
 *
 * 所有判定（何时发起/等多久/退避/是否可信）仍在 sntp_mgr + tls_guard；
 * 这里只做 esp_sntp 薄适配与 1 Hz 轮询（status_task）。 */
#ifndef CONFIG_EHOME_NTP_SERVER
#define CONFIG_EHOME_NTP_SERVER ""
#endif

static sntp_mgr_t *s_sntp;
static bool s_sntp_started;
static bool s_sntp_net_up;
static sntp_mgr_state_t s_sntp_last = SNTP_MGR_DISABLED;

static void sntp_io_start(void *ctx, const char *server)
{
    (void)ctx;
    if (server == NULL || server[0] == '\0') return;
    if (!s_sntp_started) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, server);
        esp_sntp_init();
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP 已发起（server=%s）", server);
        return;
    }
    if (!esp_sntp_restart()) {
        ESP_LOGW(TAG, "esp_sntp_restart 返回 false（SNTP 未启用？）—— 本轮重试没有真正发出");
    }
}

static bool sntp_io_get_time(void *ctx, uint64_t *epoch_out)
{
    (void)ctx;
    if (epoch_out == NULL) return false;
    time_t now = 0;
    time(&now);
    if (now <= 0) return false;
    *epoch_out = (uint64_t)now;
    return true;
}

static uint64_t sntp_io_now_ms(void *ctx)
{
    (void)ctx;
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static const sntp_mgr_io_t s_sntp_io = {
    .start = sntp_io_start,
    .get_time = sntp_io_get_time,
    .now_ms = sntp_io_now_ms,
};

static void main_sntp_init(void)
{
    sntp_mgr_config_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.io = &s_sntp_io;
    scfg.server = CONFIG_EHOME_NTP_SERVER;
    scfg.wait_ms = 0;
    scfg.is_time_trusted = tls_guard_time_is_trusted;
    s_sntp = sntp_mgr_create(&scfg);
    if (s_sntp != NULL) s_sntp_last = sntp_mgr_state(s_sntp);
    if (s_sntp == NULL) {
        ESP_LOGE(TAG, "sntp_mgr_create 失败（内存？）—— now_epoch 将返回 0");
    } else if (sntp_mgr_state(s_sntp) == SNTP_MGR_DISABLED) {
        ESP_LOGW(TAG, "未配置 NTP 服务器（CONFIG_EHOME_NTP_SERVER 为空）=> SNTP DISABLED");
    } else {
        ESP_LOGI(TAG, "SNTP 已装载：server=%s（网络就绪后发起）", CONFIG_EHOME_NTP_SERVER);
    }
}

static uint64_t main_now_epoch(void)
{
    uint64_t epoch = 0;
    bool have = (s_sntp != NULL) && sntp_mgr_now(s_sntp, &epoch);
    return devlink_now_epoch_value(have, epoch);
}

static void main_sntp_poll(void)
{
    if (s_sntp == NULL) return;
    bool net_up = (wifi_mgr_get_state() == WIFI_MGR_CONNECTED);
    switch (devlink_net_edge(s_sntp_net_up, net_up)) {
    case DEVLINK_NET_EDGE_UP:
        s_sntp_net_up = true;
        sntp_mgr_network_up(s_sntp);
        break;
    case DEVLINK_NET_EDGE_DOWN:
        s_sntp_net_up = false;
        sntp_mgr_network_down(s_sntp);
        break;
    case DEVLINK_NET_EDGE_NONE:
    default:
        break;
    }
    uint64_t epoch = 0;
    sntp_mgr_state_t sst = sntp_mgr_poll(s_sntp, &epoch);
    if (sst != s_sntp_last) {
        ESP_LOGI(TAG, "SNTP %s -> %s（epoch=%llu）",
                 sntp_mgr_state_name(s_sntp_last), sntp_mgr_state_name(sst),
                 (unsigned long long)epoch);
        s_sntp_last = sst;
    }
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
        main_sntp_poll();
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
                "status", "sync", "rx_task",
                /* task-4（2027-01-01）：5 个按总线拆分的 cmd_u0/u1/u2/spi/i2c
                 * 任务已收敛为单个事件驱动 bus_engine（6144 B 栈）。 */
                "bus_engine", "report_tx",
                /* task-3（periph-merge）：periph_rsp 任务已删除，只保留
                 * periph_worker；继续采样一个不存在的名字只会带来每 60 s
                 * 一次无效的 xTaskGetHandle 查找。 */
                "hello_super", "periph_worker",
                /* R4.1（管家合并）：rgb_led / factory_reset 任务已并入
                 * periph_worker，不再单独存在；其栈水位随 periph_worker 观测。
                 * ota_confirm 仅在 PENDING_VERIFY 启动创建，下面按句柄条件采样。 */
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
            /* ota_confirm 仅待确认启动存在（R4.1）：有句柄才采样，避免无效查找。 */
            if (s_ota_confirm_task != NULL) {
                const size_t hw = (size_t)uxTaskGetStackHighWaterMark(s_ota_confirm_task) *
                                   sizeof(StackType_t);
                if (hw < min_stack_free) min_stack_free = hw;
#ifdef EHOME_MEM_DIAG
                ESP_LOGI(TAG, "[stack] %-14s high_water=%u bytes free (unused)",
                         "ota_confirm", (unsigned)hw);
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
         * 判据改用 device_link_is_ready()：
         *   - 它回答的正是这里要问的问题：**任一**传输已连接（3.0 TCP 或 MQTT）；
         *   - 实现已存在（transport.h:183），**不新增第二个判据**（P4）；
         *   - 发送本身走 msg_handler_publish → 当前传输/广播，两条路都通。
         *
         * ⚠ 注意本修正**不改变** MemReport 的内容与频率，只改"什么时候允许发"。 */
        const bool mem_uplink_ready = device_link_is_ready();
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
         * ⇒ 用 device_link_is_ready()（与上面 MemReport 同一谓词，**不新增第二份**，P4）。
         * ⚠ MQTT 已移除（§194）⇒ 现在它精确等于"3.0 会话已连接"。 */
        const bool uplink_ready = device_link_is_ready();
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
 * 现在只有一条链路 ⇒ 用 `device_link_is_ready()`（会话 READY 的唯一判据），
 * 不再经过 transport 注册表/广播，也不新增第二份判据（P4）。 */
static bool on_sync_uplink_available(void)
{
    return device_link_is_ready();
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
 * `ESP_ERROR_CHECK(nvs_flash_erase())` —— 这会把整片 NVS 连同 `wifi_cfg`、
 * `phy` 校准数据和配置元数据一起抹掉。设备随即失去配置与校准，只能拆机
 * USB 恢复；而这台设备恰恰是"远程不可达
 * 时最需要 OTA/远程恢复"的那一类。
 *
 * 现在的策略：**永不自动擦**。记录精确错误码后按降级模式继续启动 —— 各子系统
 * 读 NVS 失败会各自记录并降级运行（WiFi 无凭据时仅启动 STA 射频不连接、链路地址
 * 回退 Kconfig 默认值、BLE 管理对未配置设备开放待配网白名单），设备仍可被串口
 * 访问/蓝牙配网（开启 BLE 时）。整片擦除只能是明确的运维动作（恢复出厂），
 * 见 factory_reset.c。
 *
 * 加密 NVS（配置固定在 sdkconfig.defaults，CMakeLists 有配置期硬断言）：首启 nvs_flash_init() 在 HMAC 方案下
 * 自动生成并烧写 eFuse HMAC key（BLOCK_KEY0，purpose HMAC_UP）派生 XTS 密钥并初始化
 * 加密 NVS；无需代码自造 key，也**绝不自动擦**（旧明文 NVS 启用加密后不可读，
 * 只能通过物理刷机/显式恢复出厂擦除迁移）。eFuse 烧写不可逆，失败按降级/fail-closed 处理。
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
 * wifi_cfg / phy / config 同样永远不在自动擦除范围内。 */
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
    /* 加密 NVS（HMAC 方案，配置固定在 sdkconfig.defaults）：
     * 首启且 eFuse BLOCK_KEY0 为空时，nvs_flash_init() 会自动生成并烧写 HMAC key
     * （purpose HMAC_UP）派生 XTS 密钥后初始化加密 NVS —— 不需要代码自造 key。
     * 失败（eFuse 已被占用 / 旧明文 NVS 与加密格式不匹配 / 新版本格式）不自动擦：
     * 旧明文 NVS 启用加密后不可读，只能物理刷机/显式恢复出厂迁移。 */
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        s_nvs_ready = false;
        ESP_LOGE(TAG, "NVS init FAILED: %s (0x%x); NOT erasing the partition — "
                      "wifi_cfg / phy / config are preserved. "
                      "If NVS encryption was just enabled: old plaintext NVS is "
                      "unreadable and BLOCK_KEY0 must be free for the HMAC scheme; "
                      "a physical reflash / explicit factory erase is required. "
                      "Continuing in DEGRADED mode: subsystems fall back to "
                      "compiled-in defaults / BLE provisioning and the device stays "
                      "reachable for " EHOME_NVS_RECOVERY_HINT ".",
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
#if defined(CONFIG_NVS_ENCRYPTION) && (CONFIG_NVS_ENCRYPTION == 1)
    ESP_LOGI(TAG, "NVS ready: encrypted (HMAC key protection, eFuse auto-provisioned if empty)");
#else
    ESP_LOGI(TAG, "NVS ready: PLAINTEXT (CONFIG_NVS_ENCRYPTION not enabled)");
#endif
    nvs_reclaim_if_needed();
}

/* R4.4：device_link 回调注入（原 device_link_wiring.c 的胶水归 device_link 组件；
 * 组合根 main 只注入下行分发/Hello/身份/网络/时间/TLS I/O 与 READY 副作用）。 */
static void main_dl_on_message(void *ctx, const uint8_t *payload, size_t len)
{
    (void)ctx;
    (void)ehome_handle_downlink(payload, len);
}

static bool main_dl_arm_hello_nonce(void *ctx, uint32_t *nonce)
{
    (void)ctx;
    return hello_handshake_arm_link_nonce(nonce);
}

static void main_dl_clear_hello_nonce(void *ctx)
{
    (void)ctx;
    hello_handshake_clear_link_nonce();
}

static bool main_dl_hello_ack_accepted(void *ctx)
{
    (void)ctx;
    return msg_handler_is_hello_ack_received();
}

static const char *main_dl_node_id(void *ctx)
{
    (void)ctx;
    app_state_t *st = app_state_get();
    return (st != NULL) ? st->node_id : NULL;
}

static bool main_dl_network_up(void *ctx)
{
    (void)ctx;
    return wifi_mgr_get_state() == WIFI_MGR_CONNECTED;
}

static uint64_t main_dl_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static uint32_t main_dl_rand_permille(void)
{
    return (uint32_t)(esp_random() % 1001u);
}

static void main_dl_on_ready(void *ctx)
{
    (void)ctx;
    (void)crash_diag_report_pending();
}

/* 与 2.x 共用 hello_builder 的字段集；Hello 的字节由 main 注入的编码回调产出，
 * device_link 只负责状态机/发送时机（不直接依赖 app_state/config_mgr/msg_handler）。 */
static size_t main_dl_encode_hello(void *ctx, uint8_t *out, size_t cap, uint32_t nonce)
{
    (void)ctx;
    if (nonce == 0) return 0;
    const app_state_t *st = app_state_get();
    const char *node_id = (st != NULL && st->node_id[0] != '\0') ? st->node_id : "";
    if (node_id[0] == '\0') return 0;

    const char *mid = config_mgr_get_last_known_manifest_id();
    hello_identity_t ident;
    hello_identity_collect(&ident);
    if (ident.profile[0] == '\0') {
        ESP_LOGE(TAG, "Hello: empty compile hw_profile; refusing to send");
        return 0;
    }
    hello_fields_t fields;
    memset(&fields, 0, sizeof(fields));
    fields.node_id = node_id;
    fields.fw_version = get_firmware_version();
    fields.model = get_model_name();
    fields.channel_count = config_mgr_get_active_channel_count();
    fields.config_epoch = config_mgr_get_epoch();
    fields.has_manifest = config_mgr_has_manifest();
    fields.last_manifest_id = mid;
    fields.handshake_nonce = nonce;
    fields.hw_profile = ident.profile;
    fields.flash_mb = ident.flash_mb;
    fields.psram = ident.psram;
    fields.elf_sha256 = ident.elf_sha256;

    size_t len = 0;
    frame_err_t ferr = hello_encode_fields(out, cap, &fields, &len);
    if (ferr != FRAME_OK || len == 0) {
        ESP_LOGE(TAG, "Hello encode failed (%d) —— not sending partial frame", (int)ferr);
        return 0;
    }
    return len;
}

static void *main_tls_ctx_new(void *user, const device_link_tls_params_t *p)
{
    (void)user;
    if (p == NULL) return NULL;
    tls_esp_config_t c;
    memset(&c, 0, sizeof(c));
    c.host = p->host;
    c.port = p->port;
    c.timeout_ms = p->timeout_ms;
    c.psk = p->psk;
    c.psk_len = p->psk_len;
    c.psk_identity = p->psk_identity;
    c.now_epoch = p->now_epoch;
    return tls_esp_config_new(&c);
}

static void main_tls_ctx_free(void *user, void *tls_ctx)
{
    (void)user;
    tls_esp_config_free((tls_esp_config_t *)tls_ctx);
}

/* ── BLE 本地管理（仅 CONFIG_EHOME_BLE_ENABLED=y）──────────────────────
 *
 * 下面整段（ops、证书上传缓冲/回收定时器、OTA 桥接、启动函数）只在 BLE
 * 本地管理编入固件时存在。开关关闭时 main/CMakeLists.txt 也不再链接
 * ble_mgr/ble_ota（开启时经 idf_component_optional_requires 补上），两侧必须
 * 同步，否则会链接到未编译的符号。
 * BLE 鉴权密钥 / 链路 PSK 存于加密 NVS（由蓝牙配网写入）；不读证书分区。 */
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)

/* — BLE 本地管理 ops（ble_proto_ops_t）— */

static bool s_ble_inited;

/* 敏感缓冲清零（volatile 写，避免编译器在释放/返回前把 memset 优化掉）。 */
static void ble_secure_zero(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (v != NULL && n-- > 0) *v++ = 0;
}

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
    const char *st = device_link_state_name();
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

/* ── 蓝牙配网（未配置态 ECDH / 已配置态 HMAC + 加密 PROVISION）────────── */

/* 未配置态判定：加密 NVS 中无有效 ble_auth_key ⇒ 待蓝牙配网（与 auth provider 同一判据）。 */
static bool ble_provisioning_open(void *ctx)
{
    (void)ctx;
    uint8_t key[BLE_AUTH_KEY_LEN];
    esp_err_t err = ble_auth_key_load(key);
    ble_secure_zero(key, sizeof key);
    return err != ESP_OK;
}

/* 未配置态 ECDH 会话密钥（仅保存在 RAM；断开/超时/成功后被清）。 */
static uint8_t s_prov_ecdh_key[BLE_AUTH_SESSION_KEY_LEN];
static bool s_prov_ecdh_valid;

static void ble_prov_ecdh_clear(void)
{
    ble_secure_zero(s_prov_ecdh_key, sizeof s_prov_ecdh_key);
    s_prov_ecdh_valid = false;
}

static void ble_ops_prov_session_reset(void *ctx)
{
    (void)ctx;
    ble_prov_ecdh_clear();
}

static esp_err_t ble_ops_prov_key_exchange(void *ctx, const uint8_t *client_pub,
                                           size_t client_pub_len,
                                           uint8_t *server_pub, size_t *server_pub_len)
{
    (void)ctx;
    if (client_pub == NULL || client_pub_len != BLE_AUTH_PUBKEY_LEN ||
        server_pub == NULL || server_pub_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 清旧会话再生成新临时密钥对（单次会话，不沿用上一轮密钥）。 */
    ble_prov_ecdh_clear();
    if (*server_pub_len < BLE_AUTH_PUBKEY_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    app_state_t *s = app_state_get();
    if (s == NULL || s->node_id[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t k[BLE_AUTH_SESSION_KEY_LEN];
    esp_err_t err = ble_auth_esp_ecdh_session(client_pub, s->node_id, server_pub, k);
    if (err != ESP_OK) {
        ble_secure_zero(k, sizeof k);
        memset(server_pub, 0, BLE_AUTH_PUBKEY_LEN);
        return err;
    }
    memcpy(s_prov_ecdh_key, k, sizeof k);
    ble_secure_zero(k, sizeof k);
    s_prov_ecdh_valid = true;
    *server_pub_len = BLE_AUTH_PUBKEY_LEN;
    return ESP_OK;
}

/* device_provisioning 后端回调：绑定真实组件（顺序由 device_provisioning 保证）。 */
static esp_err_t ble_prov_wifi_save(void *ctx, const char *ssid, const char *password)
{
    (void)ctx;
    return wifi_mgr_save_credentials(ssid, password) ? ESP_OK : ESP_FAIL;
}

static esp_err_t ble_prov_link_cfg_save(void *ctx, const link_cfg_t *cfg)
{
    (void)ctx;
    return link_cfg_save(cfg);
}

static esp_err_t ble_prov_link_psk_store(void *ctx, const uint8_t key[32])
{
    (void)ctx;
    return link_psk_store(key);
}

static esp_err_t ble_prov_ble_auth_key_store(void *ctx, const uint8_t key[16])
{
    (void)ctx;
    return ble_auth_key_store(key);
}

/* ── §13 逐环节校验：候选 WiFi 回调 / 服务器 TLS-PSK 探针（安全栈任务）/ 热生效 ── */

/* 服务器探针在独立任务上跑 mbedTLS 握手（BLE worker 8192 栈不保证够）。 */
#define BLE_PROV_PROBE_STACK 8192
/* TLS 探针自身超时（8s）。 */
#define BLE_PROV_PROBE_TLS_TIMEOUT_MS 8000
/* 等待探针信号量上限：TLS 超时 8s + 1s 余量。
 * 总预算：候选 WiFi 20s + 探针 9s + 其余 12s = 41s < 前端 45s 超时。 */
#define BLE_PROV_PROBE_WAIT_MS (BLE_PROV_PROBE_TLS_TIMEOUT_MS + 1000)

typedef struct {
    char host[LINK_CFG_HOST_MAX];
    uint16_t port;
    uint8_t psk[DEVICE_PROVISIONING_PSK_LEN];
    char identity[65];
    tls_esp_probe_result_t result;
} ble_prov_probe_job_t;

static ble_prov_probe_job_t s_prov_probe_job;
static SemaphoreHandle_t s_prov_probe_done;
static volatile bool s_prov_probe_inflight;

static void ble_prov_probe_task(void *arg)
{
    ble_prov_probe_job_t *j = (ble_prov_probe_job_t *)arg;
    tls_esp_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.host = j->host;
    cfg.port = j->port;
    cfg.timeout_ms = BLE_PROV_PROBE_TLS_TIMEOUT_MS;
    cfg.psk = j->psk;
    cfg.psk_len = sizeof j->psk;
    cfg.psk_identity = j->identity;
    cfg.now_epoch = NULL;   /* TLS 1.3 PSK 握手不依赖墙上时间 */
    j->result = tls_esp_probe(&cfg);
    /* 探针返回后、通知等待方前清零 job 内的 PSK 与 identity（保留 result）。
     * 此任务之后不再访问 job；等待方随后清零整个 job 不会与任务冲突。 */
    ble_secure_zero(j->psk, sizeof j->psk);
    ble_secure_zero(j->identity, sizeof j->identity);
    s_prov_probe_inflight = false;
    if (s_prov_probe_done != NULL) {
        xSemaphoreGive(s_prov_probe_done);
    }
    vTaskDelete(NULL);
}

static device_prov_error_t ble_prov_wifi_validate(void *ctx, const char *ssid,
                                                  const char *password)
{
    (void)ctx;
    wifi_mgr_candidate_result_t r = wifi_mgr_candidate_connect(ssid, password);
    switch (r) {
    case WIFI_MGR_CAND_OK:              return DEVICE_PROV_OK;
    case WIFI_MGR_CAND_INVALID_PARAM:   return DEVICE_PROV_ERR_INVALID_PARAM;
    case WIFI_MGR_CAND_AUTH_FAILED:     return DEVICE_PROV_ERR_WIFI_AUTH_FAILED;
    case WIFI_MGR_CAND_CONNECT_TIMEOUT: return DEVICE_PROV_ERR_WIFI_CONNECT_TIMEOUT;
    case WIFI_MGR_CAND_NO_IP:           return DEVICE_PROV_ERR_WIFI_NO_IP;
    case WIFI_MGR_CAND_STORAGE_UNSAFE:  return DEVICE_PROV_ERR_APPLY_FAILED;
    default:                            return DEVICE_PROV_ERR_WIFI_CONNECT_TIMEOUT;
    }
}

static device_prov_error_t ble_prov_server_probe(
    void *ctx, const char *host, uint16_t port,
    const uint8_t psk[DEVICE_PROVISIONING_PSK_LEN], const char *node_id)
{
    (void)ctx;
    if (host == NULL || psk == NULL || node_id == NULL ||
        strlen(host) >= sizeof s_prov_probe_job.host ||
        strlen(node_id) >= sizeof s_prov_probe_job.identity) {
        return DEVICE_PROV_ERR_SERVER_TLS_FAILED;
    }
    if (s_prov_probe_done == NULL) {
        s_prov_probe_done = xSemaphoreCreateBinary();
    }
    if (s_prov_probe_done == NULL || s_prov_probe_inflight) {
        ESP_LOGW(TAG, "BLE PROVISION: server probe unavailable (sem=%p inflight=%d)",
                 (void *)s_prov_probe_done, (int)s_prov_probe_inflight);
        return DEVICE_PROV_ERR_SERVER_UNREACHABLE;
    }
    while (xSemaphoreTake(s_prov_probe_done, 0) == pdTRUE) { /* drain stale */ }

    memset(&s_prov_probe_job, 0, sizeof s_prov_probe_job);
    strlcpy(s_prov_probe_job.host, host, sizeof s_prov_probe_job.host);
    s_prov_probe_job.port = port;
    memcpy(s_prov_probe_job.psk, psk, sizeof s_prov_probe_job.psk);
    strlcpy(s_prov_probe_job.identity, node_id, sizeof s_prov_probe_job.identity);
    s_prov_probe_job.result = TLS_ESP_PROBE_OTHER;
    s_prov_probe_inflight = true;
    if (xTaskCreate(ble_prov_probe_task, "prov_probe", BLE_PROV_PROBE_STACK,
                    &s_prov_probe_job, 5, NULL) != pdPASS) {
        s_prov_probe_inflight = false;
        ble_secure_zero(&s_prov_probe_job, sizeof s_prov_probe_job);
        ESP_LOGE(TAG, "BLE PROVISION: probe task create failed");
        return DEVICE_PROV_ERR_SERVER_UNREACHABLE;
    }
    if (xSemaphoreTake(s_prov_probe_done, pdMS_TO_TICKS(BLE_PROV_PROBE_WAIT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "BLE PROVISION: server probe timed out");
        /* 任务仍可能持有 job，暂不清零/复用（inflight 未清，直到任务结束；
         * 任务在通知信号量前自行清零 psk/identity，结束前不再访问 job）。 */
        return DEVICE_PROV_ERR_SERVER_TLS_FAILED;
    }
    tls_esp_probe_result_t pr = s_prov_probe_job.result;
    ble_secure_zero(&s_prov_probe_job, sizeof s_prov_probe_job);
    switch (pr) {
    case TLS_ESP_PROBE_OK:
        return DEVICE_PROV_OK;
    case TLS_ESP_PROBE_UNREACHABLE:
        return DEVICE_PROV_ERR_SERVER_UNREACHABLE;
    case TLS_ESP_PROBE_TLS_FAILED:
    case TLS_ESP_PROBE_LOCAL_CONFIG:
    case TLS_ESP_PROBE_OTHER:
    default:
        return DEVICE_PROV_ERR_SERVER_TLS_FAILED;
    }
}

/* 应用阶段快照：用于 NVS 写入/热生效失败时恢复原配置（已配置设备尽量不变）。 */
typedef struct {
    bool has_wifi;
    char wifi_ssid[33];
    char wifi_password[65];
    link_cfg_t link_cfg;
    bool link_cfg_from_nvs;
    bool has_link_psk;
    uint8_t link_psk[DEVICE_PROVISIONING_PSK_LEN];
    bool has_ble_auth;
    uint8_t ble_auth_key[DEVICE_PROVISIONING_BLE_KEY_LEN];
} ble_prov_snapshot_t;

static void ble_prov_snapshot_take(ble_prov_snapshot_t *snap)
{
    memset(snap, 0, sizeof *snap);
    snap->has_wifi = wifi_mgr_load_credentials(snap->wifi_ssid,
                                               sizeof snap->wifi_ssid,
                                               snap->wifi_password,
                                               sizeof snap->wifi_password);
    if (link_cfg_load(&snap->link_cfg) == ESP_OK) {
        snap->link_cfg_from_nvs = (link_cfg_get_source() == LINK_CFG_SOURCE_NVS);
    }
    snap->has_link_psk = (link_psk_load(snap->link_psk) == ESP_OK);
    snap->has_ble_auth = (ble_auth_key_load(snap->ble_auth_key) == ESP_OK);
}

/* 回滚快照到 NVS：任一写入失败都记录（日志不得包含密钥）并返回 false。 */
static bool ble_prov_snapshot_restore(const ble_prov_snapshot_t *snap)
{
    bool ok = true;
    if (snap->has_wifi) {
        if (!wifi_mgr_save_credentials(snap->wifi_ssid, snap->wifi_password)) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback wifi credentials failed");
            ok = false;
        }
    } else {
        if (!wifi_mgr_clear_credentials()) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback wifi credentials clear failed");
            ok = false;
        }
    }
    if (snap->link_cfg_from_nvs) {
        esp_err_t err = link_cfg_save(&snap->link_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback link_cfg save failed: %s",
                     esp_err_to_name(err));
            ok = false;
        }
    } else {
        esp_err_t err = link_cfg_clear();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback link_cfg clear failed: %s",
                     esp_err_to_name(err));
            ok = false;
        }
    }
    if (snap->has_link_psk) {
        esp_err_t err = link_psk_store(snap->link_psk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback link_psk store failed: %s",
                     esp_err_to_name(err));
            ok = false;
        }
    } else {
        esp_err_t err = link_psk_clear();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback link_psk clear failed: %s",
                     esp_err_to_name(err));
            ok = false;
        }
    }
    if (snap->has_ble_auth) {
        esp_err_t err = ble_auth_key_store(snap->ble_auth_key);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback ble_auth key store failed: %s",
                     esp_err_to_name(err));
            ok = false;
        }
    } else {
        esp_err_t err = ble_auth_key_clear();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE PROVISION: rollback ble_auth key clear failed: %s",
                     esp_err_to_name(err));
            ok = false;
        }
    }
    return ok;
}

static bool s_prov_hot_apply_called;

/* 落盘后热生效：安全点重载链路（同步等 ack）→ 提交候选 WiFi（不重启）。 */
static esp_err_t ble_prov_hot_apply(void *ctx)
{
    (void)ctx;
    s_prov_hot_apply_called = true;
    esp_err_t lerr = device_link_reload_psk();
    if (lerr != ESP_OK) {
        ESP_LOGW(TAG, "BLE PROVISION: link hot reload failed: %s",
                 esp_err_to_name(lerr));
        return lerr;
    }
    wifi_mgr_candidate_commit();
    return ESP_OK;
}

/* PROVISION(0x16)：选 K_sess → AES-256-GCM 解密 → 解析内层 TLV → 格式校验 →
 * 候选 WiFi 校验 → 服务器 TLS-PSK 探针 → 全通过才按序写 NVS + 热生效（不重启）。
 * 任何校验失败不写 NVS、不重启、原配置保持、BLE 可原连接重试。 */
static esp_err_t ble_ops_provision(void *ctx, uint32_t request_id,
                                   const uint8_t iv[12],
                                   const uint8_t *ciphertext, size_t ciphertext_len,
                                   const uint8_t *hmac_session_key, bool authenticated,
                                   bool *applied, bool *reboot_required,
                                   const char **error_code)
{
    (void)ctx;
    if (error_code != NULL) *error_code = NULL;
    if (iv == NULL || ciphertext == NULL || applied == NULL ||
        reboot_required == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *applied = false;
    *reboot_required = false;
    if (ciphertext_len < BLE_AUTH_GCM_TAG_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 已认证态（已配置设备）：HMAC 会话密钥；未配置态：0x17 建立的 ECDH 会话密钥。 */
    uint8_t sess_key[BLE_AUTH_SESSION_KEY_LEN];
    memset(sess_key, 0, sizeof sess_key);
    if (authenticated) {
        if (hmac_session_key == NULL) {
            return ESP_ERR_INVALID_STATE;
        }
        memcpy(sess_key, hmac_session_key, sizeof sess_key);
    } else {
        if (!s_prov_ecdh_valid) {
            return ESP_ERR_INVALID_STATE;
        }
        memcpy(sess_key, s_prov_ecdh_key, sizeof sess_key);
    }

    uint8_t aad[BLE_AUTH_PROVISION_AAD_LEN];
    ble_auth_provision_aad(request_id, aad);

    const size_t pt_cap = ciphertext_len - BLE_AUTH_GCM_TAG_LEN;
    uint8_t *pt = (uint8_t *)malloc(pt_cap > 0 ? pt_cap : 1u);
    if (pt == NULL) {
        ble_secure_zero(sess_key, sizeof sess_key);
        return ESP_ERR_NO_MEM;
    }
    size_t pt_len = 0;
    esp_err_t err = ble_auth_esp_gcm_decrypt(sess_key, iv, aad, sizeof aad,
                                             ciphertext, ciphertext_len,
                                             pt, pt_cap, &pt_len);
    ble_secure_zero(sess_key, sizeof sess_key);
    if (err != ESP_OK) {
        ble_secure_zero(pt, pt_cap);
        free(pt);
        return err;
    }

    device_provisioning_request_t req;
    memset(&req, 0, sizeof req);
    err = device_provisioning_parse_tlv(pt, pt_len, &req);
    if (err == ESP_OK) {
        /* 环节 A：格式校验（未配置态 ble_auth_key 必填；已配置态可选）。 */
        err = device_provisioning_validate(&req, !authenticated);
    }
    if (err == ESP_OK) {
        app_state_t *st = app_state_get();
        const char *node_id = (st != NULL) ? st->node_id : NULL;
        const device_provisioning_probe_t probe = {
            .ctx = NULL,
            .wifi_validate = ble_prov_wifi_validate,
            .server_probe = ble_prov_server_probe,
        };
        /* 环节 B/C：候选 WiFi + 服务器 TLS-PSK 探针（只读，不写 NVS）。 */
        device_prov_error_t verr = device_provisioning_validate_candidate(
            &req, !authenticated, node_id, &probe);
        if (verr != DEVICE_PROV_OK) {
            /* 失败恢复旧 WiFi（候选若已切换）；未配置态回待配网空闲。 */
            wifi_mgr_candidate_abort();
            if (error_code != NULL) {
                *error_code = device_provisioning_error_code(verr);
            }
            err = (verr == DEVICE_PROV_ERR_INVALID_PARAM) ? ESP_ERR_INVALID_ARG
                                                          : ESP_FAIL;
        } else {
            ble_prov_snapshot_t snap;
            ble_prov_snapshot_take(&snap);
            s_prov_hot_apply_called = false;
            const device_provisioning_backend_t backend = {
                .ctx = NULL,
                .wifi_save = ble_prov_wifi_save,
                .link_cfg_save = ble_prov_link_cfg_save,
                .link_psk_store = ble_prov_link_psk_store,
                .ble_auth_key_store = ble_prov_ble_auth_key_store,
                .hot_apply = ble_prov_hot_apply,
            };
            /* 环节 D：按序落盘 + 热生效（不重启）。 */
            bool a = false, r = false;
            device_prov_error_t aerr = device_provisioning_apply_live(
                &req, &backend, !authenticated, &a, &r);
            if (aerr != DEVICE_PROV_OK) {
                ESP_LOGW(TAG, "BLE PROVISION: apply failed (%s) — rolling back",
                         device_provisioning_error_code(aerr));
                wifi_mgr_candidate_abort();
                if (!ble_prov_snapshot_restore(&snap)) {
                    ESP_LOGE(TAG, "BLE PROVISION: rollback restore incomplete; "
                                  "some NVS entries may not be restored");
                }
                if (s_prov_hot_apply_called) {
                    /* 链路由热生效可能已被改动：恢复旧 NVS 后再请求安全点重载旧配置。 */
                    esp_err_t rr = device_link_reload_psk();
                    if (rr != ESP_OK) {
                        ESP_LOGW(TAG, "BLE PROVISION: rollback link reload failed: %s",
                                 esp_err_to_name(rr));
                    }
                }
                if (error_code != NULL) {
                    *error_code = device_provisioning_error_code(aerr);
                }
                err = ESP_FAIL;
            } else {
                *applied = a;
                *reboot_required = r;   /* §13 热生效：false（保持 field11 兼容） */
                err = ESP_OK;
            }
            ble_secure_zero(&snap, sizeof snap);
        }
    }

    /* 明文缓冲含 WiFi 密码与密钥；无论成败都清零后再释放。 */
    ble_secure_zero(&req, sizeof req);
    ble_secure_zero(pt, pt_cap);
    free(pt);
    if (err == ESP_OK) {
        /* 成功后销毁 ECDH 会话，防同会话重放；失败保留会话供原连接重试。 */
        ble_prov_ecdh_clear();
    }
    return err;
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
    /* GET_INFO field 21 caps：bit0=支持加密 PROVISION（本固件恒支持）；
     * bit1=当前未配置/可蓝牙配网（与 device_unprovisioned 同一判据）。 */
    out->caps = 0x01u | (ble_provisioning_open(NULL) ? 0x02u : 0u);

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
    factory_reset_trigger();          /* 白名单 NVS 擦除 → 2 s → 重启 */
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
    ota_abort_source(OTA_SOURCE_BLE);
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

/* 连接建立/断开/复位回调：经统一 source-aware 入口中止当前 BLE OTA。 */
static void ble_link_state_bridge(void *ctx, bool connected)
{
    (void)ctx;
    (void)connected;
    ota_abort_source(OTA_SOURCE_BLE);
}

static const ble_proto_ops_t s_ble_ops = {
    .ctx = NULL,
    .wifi_scan = ble_ops_wifi_scan,
    .wifi_set = ble_ops_wifi_set,
    .link_cfg_get = ble_ops_link_cfg_get,
    .link_cfg_set = ble_ops_link_cfg_set,
    .info_get = ble_ops_info_get,
    .status_get = ble_ops_status_get,
    .ota_begin = ble_ops_ota_begin,
    .ota_status = ble_ops_ota_status,
    .ota_end = ble_ops_ota_end,
    .ota_abort = ble_ops_ota_abort,
    .ota_active = ble_ops_ota_active,
    .reboot = ble_ops_reboot,
    .factory_reset = ble_ops_factory_reset,
    .prov_key_exchange = ble_ops_prov_key_exchange,
    .provision = ble_ops_provision,
    .prov_session_reset = ble_ops_prov_session_reset,
};

/* BLE 鉴权密钥 provider：每次从加密 NVS（ble_auth_key_load）读取，不缓存。
 * 未配置/非法 ⇒ has_key=false ⇒ BLE 握手 fail-closed，同时设备处于蓝牙待配网态
 * （ble_provisioning_open 与这里使用同一判据）。密钥由蓝牙配网 PROVISION 写入。 */
static esp_err_t ble_auth_key_provider(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN],
                                       bool *has_key_out)
{
    (void)ctx;
    if (key_out == NULL || has_key_out == NULL) return ESP_ERR_INVALID_ARG;
    *has_key_out = false;
    uint8_t key[BLE_AUTH_KEY_LEN];
    esp_err_t err = ble_auth_key_load(key);
    if (err != ESP_OK) {
        ble_secure_zero(key, sizeof key);
        return ESP_OK;   /* 未配置 = fail-closed（has_key=false），不是错误 */
    }
    memcpy(key_out, key, BLE_AUTH_KEY_LEN);
    ble_secure_zero(key, sizeof key);
    *has_key_out = true;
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
    if (s_ble_scan_done == NULL) s_ble_scan_done = xSemaphoreCreateBinary();
    if (s_ble_scan_done == NULL) {
        ESP_LOGE(TAG, "BLE local management: failed to create mutexes");
        return;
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
    cfg.device_unprovisioned = ble_provisioning_open;
    cfg.device_unprovisioned_ctx = NULL;

    esp_err_t err = ble_mgr_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE local management init failed: %s (disabled/unsupported; device continues)",
                 esp_err_to_name(err));
        return;
    }
    /* BLE OTA 会话层（task-2 ota-unify）：不再常驻 8 KB 环形队列与 4 KB 写入
     * 任务栈，改为懒分配 + 共享 4 KB staging 缓冲并复用 OTA worker（首次
     * BLE OTA 前不占常驻内存）。失败非致命：BLE 本地管理继续可用，OTA 命令
     * 返回 busy/错误。 */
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

/* R4.1 管家 tick：由 periph_worker 以约 20 ms 绝对时间节拍在其上下文调用
 * （见 handler_periph_set_housekeeping_tick），必须非阻塞。now_ms 由 worker
 * 统一取自 esp_timer_get_time()/1000，rgb_led 与 factory_reset 共用同一基准。
 * 注册点在两者 init 之后（app_main 的 LED/恢复出厂初始化段），初始化完成前
 * 不会触发 tick。 */
static void housekeeping_tick(uint32_t now_ms, void *ctx)
{
    (void)ctx;
    rgb_led_tick(now_ms);
    factory_reset_tick(now_ms);
}

/* ================================================================== */
/*  app_main                                                          */
/* ================================================================== */

void app_main(void)
{
    ESP_LOGI(TAG, "EHomeSystem v%s unified bus DMA", get_firmware_version());

    /* ---- NVS ---- */
    /* 初始化失败不再 ESP_ERROR_CHECK（那会 abort 重启 → 无限重启循环），
     * 也不自动擦整片（会丢 wifi_cfg / phy）。见 nvs_boot_init()。 */
    nvs_boot_init();
    if (!s_nvs_ready) {
        ESP_LOGW(TAG, "NVS unavailable: starting in degraded mode "
                      "(wifi/OTA/config NVS reads will fail soft; partition preserved)");
    }

    /* ---- Board profile (方案 §3.4)：Flash/NVS 初始化完成后探测运行时 Flash/PSRAM ----
     * 必须在 Hello 启动前完成；编译档位来自构建期注入的身份块/CMake 事实。
     * 运行时与编译档位不一致时如实上报并在所有 OTA 入口拒绝升级（fail-closed）。 */
    board_profile_init();

    /* ---- OTA: boot validation ---- */
    /* 只**读**运行分区状态，不在这里确认（方案 §6.6）。
     * PENDING_VERIFY = 本次启动的镜像来自一次 OTA 且尚未被标 VALID ⇒ 置标志，
     * 交给独立的 ota_confirm 任务（ota_boot_validation_poll，200ms 周期；R4.1
     * 起仅在该标志为真的启动中创建）：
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
    /* task-4：调度器改由 bus_core 共享命令池提交采样。在 bus_worker_start()
     * 之前也安装一次，避免启动尾段若已有 ConfigManifest 到达时
     * scheduler_prepare() 因 app_state 不再创建每总线队列而误拒。 */
    scheduler_set_sample_submit(bus_core_submit_sample, bus_core_get_sample_free_slots);
    log_boot_heap("after ota+sched");


    /* ---- WiFi + callbacks ---- */
    wifi_mgr_register_state_cb(on_wifi_state_cb, s);

    rgb_led_init(BOARD_LED_GPIO);
    rgb_led_start();
    factory_reset_init();
    /* 管家回调注册放在 LED 与恢复出厂初始化之后：worker 不会在
     * factory_reset_init() 记录窗口起点前调用 factory_reset_tick()。 */
    handler_periph_set_housekeeping_tick(housekeeping_tick, NULL);

    /* ---- Server link cfg (task-7) ----
     * link_cfg 读取 NVS 覆盖值（无/坏则编译期默认）。设备链路认证为纯 TLS1.3 PSK
     * （PSK 由加密 NVS link_psk 提供，经蓝牙配网写入），不初始化/不读取任何证书分区。 */
    {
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
    }

    /* ---- OTA 回滚确认：独立执行体，必须早于 wifi_mgr_start() ----
     *
     * s_core_ready 的置位点与确认任务的创建点都在这里：此时本地关键初始化
     * 已完成（NVS/配置/消息/Hello/外设/OTA/调度/传输/LED/恢复出厂），而
     * wifi_mgr_init() 是本地操作、wifi_mgr_start() 可能阻塞满连接超时。
     * ⇒ 无论 WiFi 是否连通、是否正在超时等待，确认都在 uptime≈30s 发生。
     * R4.1：确认任务只在 s->ota_need_confirm 为真（PENDING_VERIFY 启动）时创建，
     * 正常启动不占 3,072 B 栈/TCB；确认判据与任务逻辑不变。
     * 详见 s_core_ready 与 ota_confirm_task 的注释。 */
    s_core_ready = true;
    /* R4.1：仅运行分区 PENDING_VERIFY（s->ota_need_confirm=true）时创建确认任务。
     * 该标志在 app_main 早期按运行分区状态一次性赋值，运行期只会 true→false
     * （确认成功），不会 false→true，因此非待确认启动不建任务也不会漏确认。 */
    if (s->ota_need_confirm) {
        if (xTaskCreate(ota_confirm_task, "ota_confirm", OTA_CONFIRM_TASK_STACK,
                        (void *)s, 3, &s_ota_confirm_task) != pdPASS) {
            /* 建任务失败 ⇒ 设备会永远停在 PENDING_VERIFY，下次复位被引导器回滚。
             * 这与 handler_periph_init 失败同级：当前镜像不可能被确认，直接处理。 */
            s_ota_confirm_task = NULL;
            ESP_LOGE(TAG, "failed to create ota_confirm task; boot validation cannot run");
            ota_mark_invalid_rollback(OTA_ROLLBACK_ON_BOOT_FAIL);
            esp_restart();
        }
    }

    log_boot_heap("before wifi");
    wifi_mgr_init();
#if defined(CONFIG_EHOME_BLE_ENABLED) && (CONFIG_EHOME_BLE_ENABLED == 1)
    /* BLE 本地管理：在 wifi_mgr_start() 之前启动（wifi_mgr_start 会阻塞等待连接
     * 最长 30 s；若放在其后，WiFi 不可用时本地恢复通道会被一起拖延）。
     * 依赖：NVS 已初始化、wifi 驱动初始化（scan 需要）。
     * 失败非致命：仅记录日志，设备继续正常运行。 */
    ble_local_init();
    log_boot_heap("after ble_init");
#endif
    wifi_mgr_start();
    log_boot_heap("after wifi_start");
    /* 未配置首启：wifi_mgr_start() 保持初始 DISCONNECTED（状态未变化，回调不触发）；
     * 补一次回调，让 LED 进入未配置等待配网的黄色快闪，而不是停在启动白灯。 */
    if (wifi_mgr_get_state() == WIFI_MGR_DISCONNECTED) {
        on_wifi_state_cb(WIFI_MGR_DISCONNECTED, s);
    }

#if defined(CONFIG_EHOME_DEVICE_LINK_ENABLED) && (CONFIG_EHOME_DEVICE_LINK_ENABLED == 1)
    main_sntp_init();
#endif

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

    /* R4.4：device_link 组合根注入 + 启动。
     * 先 init（不建任务）→ 注入 msg_handler 上行回调 → start 建 dev_link 任务；
     * 这样首个 READY 触发的 on_ready（crash_diag_report_pending）已能经上行发出。 */
    {
        device_link_config_t dlcfg;
        memset(&dlcfg, 0, sizeof(dlcfg));
        dlcfg.on_message = main_dl_on_message;
        dlcfg.arm_hello_nonce = main_dl_arm_hello_nonce;
        dlcfg.clear_hello_nonce = main_dl_clear_hello_nonce;
        dlcfg.hello_ack_accepted = main_dl_hello_ack_accepted;
        dlcfg.encode_hello = main_dl_encode_hello;
        dlcfg.get_node_id = main_dl_node_id;
        dlcfg.network_up = main_dl_network_up;
        dlcfg.now_epoch = main_now_epoch;
        dlcfg.now_ms = main_dl_now_ms;
        dlcfg.rand_permille = main_dl_rand_permille;
        dlcfg.on_ready = main_dl_on_ready;
        dlcfg.tls.io = tls_esp_io();
        dlcfg.tls.ctx_new = main_tls_ctx_new;
        dlcfg.tls.ctx_free = main_tls_ctx_free;

        esp_err_t dl_err = (esp_err_t)device_link_init(&dlcfg);
        msg_handler_set_uplink_send(device_link_send);
        if (dl_err == ESP_OK) {
            dl_err = (esp_err_t)device_link_start();
        }
        if (dl_err != ESP_OK) {
            ESP_LOGW(TAG, "device_link init/start failed: %s (uplink unavailable)",
                     esp_err_to_name(dl_err));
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


    ESP_LOGI(TAG, "Init done, node=%s internal free=%u largest=%u",
             s->node_id,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    /* ⚠ s_core_ready **不**在这里置位（2026-11-19 起）：它已前移到
     * wifi_mgr_start() 之前（见那里的注释）。本行以下若再增加关键初始化，
     * 需要重新评估“确认判据不含网络”这条约束，而不是把标志挪回最后。 */
}
