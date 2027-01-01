/**
 * @file wifi_mgr.c
 * @brief WiFi Manager - STA mode with auto-reconnect and NVS persistence.
 *
 * 仅 STA：无编译期 WiFi 凭据回退、无 SoftAP/配网页。首次配网由蓝牙 PROVISION
 * 写入 wifi_cfg 并热生效后建立/保持连接；无凭据时只启动 STA 射频（供 BLE WIFI_SCAN 使用），
 * 不发起连接。
 */

#include "wifi_mgr.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include <string.h>

#define TAG "WIFI_MGR"

#define NVS_NAMESPACE "wifi_cfg"
#define KEY_SSID      "ssid"
#define KEY_PASSWORD  "password"

#define WIFI_CONNECT_TIMEOUT_MS  30000
#define WIFI_RECONNECT_DELAY_MS  5000

/* IEEE 802.11 / WPA2-PSK 上限（原 wifi_provisioning.h 常量；配网现走 BLE）。 */
#define WIFI_SSID_MAX_LEN     32
#define WIFI_PASSWORD_MAX_LEN 64

/* 快速重试阶段：连续失败这么多次后转入"永久慢速重试"。
 *
 * 2026-10-05 实机事故（比 TWDT 那个更严重）：原实现是
 *
 *     if (s_auto_reconnect && s_retry_count < s_max_retry) { ...esp_wifi_connect(); }
 *     else { set_state(WIFI_MGR_FAILED); }   // <- 永久放弃，再没有任何重试
 *
 * 即 10 次 x 5s = **50 秒**后设备**永久放弃 WiFi**。而 WIFI_MGR_FAILED 的处理
 * 只做两件事：点红灯、唤醒 MQTT supervisor（main/app_callbacks.c:548）——
 * 没有任何地方会再调用 esp_wifi_connect()。
 *
 * 实测后果：设备固件仍在运行（串口 uptime 一路涨到 1600s+，UART/SPI/I2C 采样
 * 全部正常），但**彻底脱离网络**：
 *   - 服务端 ping 100% 丢包；
 *   - ARP 表里连一条表项都没有（L2 都不在）；
 *   - EMQX 从来看不到连接尝试（TCP 根本没发起）；
 *   - MQTT 侧只表现为反复的 esp-tls select() timeout + 重连，极具误导性。
 *
 * 这是"设备看起来还活着、其实已经不可达"的典型静默失联：只能靠人工断电恢复。
 * 对远程部署的节点来说，这比崩溃重启更糟 —— 崩溃至少会重启并重新入网。
 *
 * 修复：**永不永久放弃**。快速重试用完后退到慢速无限重试，让设备在网络恢复
 * 或 AP 重启后能自行回来。 */
#define WIFI_FAST_RETRY_LIMIT    10
#define WIFI_SLOW_RETRY_DELAY_MS 30000

/* Event bits */
#define WIFI_CONNECTED_BIT    BIT0
#define WIFI_FAIL_BIT         BIT1

/* State */
static wifi_mgr_state_t s_state = WIFI_MGR_DISCONNECTED;
static EventGroupHandle_t s_wifi_event_group = NULL;
static wifi_mgr_state_cb_t s_state_cb = NULL;
static void *s_state_cb_ctx = NULL;
static int s_retry_count = 0;
static bool s_auto_reconnect = true;
/* STA_START 时是否自动 connect：仅当 wifi_cfg 有凭据时为 true。
 * 无凭据时保持 false ⇒ 启动 STA 射频但不连接（BLE WIFI_SCAN 需要射频已启动）。 */
static bool s_sta_connect_enabled = false;
/* 当前无任何有效 NVS WiFi 凭据（待蓝牙配网）：断开事件不自动重连。 */
static bool s_no_credentials = false;
/* STA 当前是否已关联（用于决定本地 disconnect 是否真的会产生 ASSOC_LEAVE）。 */
static bool s_associated = false;
/* 自动重连一次性定时器：把重试从事件回调移出，避免阻塞事件循环。 */
static esp_timer_handle_t s_reconnect_timer = NULL;
static volatile bool s_reconnect_armed = false;
static portMUX_TYPE s_reconnect_lock = portMUX_INITIALIZER_UNLOCKED;
/* WiFi 配置是否成功切到 RAM-only；失败时候选校验 fail-closed。 */
static bool s_storage_ram_ok = false;

/* 候选 WiFi 校验状态（§13：不先写 NVS，校验失败恢复旧凭据）。 */
#define WIFI_CAND_IP_BIT   BIT2
#define WIFI_CAND_FAIL_BIT BIT3
static bool s_cand_active;       /* 候选会话进行中（连接成功待 commit 或失败待 abort） */
static bool s_cand_associated;   /* 本轮候选已收到 STA_CONNECTED（用于区分 no_ip） */
static bool s_cand_fail_auth;    /* 候选失败原因是认证/握手失败 */
static bool s_cand_has_old;      /* 候选开始时存在旧 NVS 凭据（用于恢复） */
static bool s_cand_same_as_old;  /* 候选与旧 NVS 凭据完全相同（失败时无需改动连接） */
static bool s_ignore_leave_event; /* 本地 disconnect 产生的 ASSOC_LEAVE 事件忽略一次 */
static char s_cand_old_ssid[33];
static char s_cand_old_pwd[65];

/* Forward declarations */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data);
static void set_state(wifi_mgr_state_t state);
static void wifi_candidate_restore_old(void);
static void cancel_reconnect_timer(void);

/* === 自动重连定时器 === */

/** 取消挂起的一次性重连（候选开始/恢复/提交/启停/清凭据/连接成功时调用）。 */
static void cancel_reconnect_timer(void)
{
    taskENTER_CRITICAL(&s_reconnect_lock);
    s_reconnect_armed = false;
    taskEXIT_CRITICAL(&s_reconnect_lock);
    if (s_reconnect_timer != NULL) {
        (void)esp_timer_stop(s_reconnect_timer);
    }
}

/** 定时器到期：复核当前状态后才发起连接（候选/无凭据/自动重连关闭时不动）。 */
static void wifi_reconnect_timer_cb(void *arg)
{
    (void)arg;
    bool do_connect = false;
    taskENTER_CRITICAL(&s_reconnect_lock);
    if (s_reconnect_armed) {
        s_reconnect_armed = false;
        do_connect = s_auto_reconnect && !s_no_credentials && !s_cand_active &&
                     s_sta_connect_enabled;
    }
    taskEXIT_CRITICAL(&s_reconnect_lock);
    if (!do_connect) {
        return;
    }
    ESP_LOGI(TAG, "Reconnect timer fired; retrying association");
    (void)esp_wifi_connect();
}

/** 调度一次重连；仅在定时器不可用时才允许阻塞退避（正常路径不阻塞事件循环）。 */
static void schedule_reconnect_timer(uint32_t delay_ms)
{
    if (s_reconnect_timer == NULL) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
        if (s_auto_reconnect && !s_no_credentials && !s_cand_active &&
            s_sta_connect_enabled) {
            (void)esp_wifi_connect();
        }
        return;
    }
    cancel_reconnect_timer();
    taskENTER_CRITICAL(&s_reconnect_lock);
    s_reconnect_armed = true;
    taskEXIT_CRITICAL(&s_reconnect_lock);
    esp_err_t err = esp_timer_start_once(s_reconnect_timer,
                                         (uint64_t)delay_ms * 1000u);
    if (err != ESP_OK) {
        taskENTER_CRITICAL(&s_reconnect_lock);
        s_reconnect_armed = false;
        taskEXIT_CRITICAL(&s_reconnect_lock);
        ESP_LOGE(TAG, "Reconnect timer start failed: %s — fallback to blocking backoff",
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
        if (s_auto_reconnect && !s_no_credentials && !s_cand_active &&
            s_sta_connect_enabled) {
            (void)esp_wifi_connect();
        }
    }
}

/* === Public API === */

void wifi_mgr_init(void)
{
    ESP_LOGI(TAG, "Initializing WiFi manager...");

    s_wifi_event_group = xEventGroupCreate();

    s_reconnect_timer = NULL;
    s_reconnect_armed = false;
    esp_timer_create_args_t reconnect_timer_args = {
        .callback = wifi_reconnect_timer_cb,
        .arg = NULL,
        .name = "wifi_reconnect",
    };
    esp_err_t timer_err = esp_timer_create(&reconnect_timer_args, &s_reconnect_timer);
    if (timer_err != ESP_OK) {
        s_reconnect_timer = NULL;
        ESP_LOGE(TAG, "esp_timer_create(reconnect) failed: %s — 降级为事件回调阻塞退避"
                      "（仅定时器不可用时允许，正常路径不阻塞事件循环）",
                 esp_err_to_name(timer_err));
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* §13：候选 WiFi 校验只允许写 RAM。ESP-IDF 默认 WIFI_STORAGE_FLASH 会把
     * esp_wifi_set_config() 的候选 SSID/密码持久化到 nvs.net80211；失败恢复旧配置
     * 时还会再写一次，违反"逐环节校验失败不落盘"。切到 RAM 后所有 set_config
     * 只改驱动内存（不写 nvs.net80211）；WiFi 凭据的唯一持久化路径是
     * wifi_mgr_save_credentials() 写加密 NVS wifi_cfg（配网 apply 阶段才调用）。 */
    esp_err_t storage_err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (storage_err != ESP_OK) {
        s_storage_ram_ok = false;
        ESP_LOGE(TAG, "esp_wifi_set_storage(WIFI_STORAGE_RAM) failed: %s — "
                      "候选校验可能写入 nvs.net80211（校验失败不落盘无法保证）",
                 esp_err_to_name(storage_err));
    } else {
        s_storage_ram_ok = true;
        ESP_LOGI(TAG, "WiFi config storage: RAM only (credentials persist only via encrypted NVS wifi_cfg)");
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_LOGI(TAG, "WiFi manager initialized");
}

void wifi_mgr_start(void)
{
    /* 33/65：NVS 字符串包含结尾 NUL。32 字节 SSID / 64 字节 PSK 在 32/64 缓冲里
     * 会被 nvs_get_str 判 INVALID_LENGTH（评审 P2 #11）。 */
    char ssid[33] = {0};
    char password[65] = {0};

    if (!wifi_mgr_load_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
        /* 无 WiFi 凭据：启动 STA 射频（BLE WIFI_SCAN 需要驱动已启动）但不连接，
         * 不启动 SoftAP、不回退编译期默认凭据；等待蓝牙配网热生效后连接。 */
        ESP_LOGW(TAG, "No WiFi credentials (wifi_cfg empty); STA started without "
                      "connecting, waiting for BLE provisioning");
        s_sta_connect_enabled = false;
        s_no_credentials = true;
        cancel_reconnect_timer();
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_start());
        set_state(WIFI_MGR_DISCONNECTED);
        return;
    }

    ESP_LOGI(TAG, "Connecting to SSID: %s", ssid);

    wifi_config_t wifi_config = {0};
    /* wifi_config_t 的 ssid/password 是 32/64 字节定长数组，没有 NUL 预留；
     * strlcpy 会截掉满长 SSID 的最后一字节 / 64 字节 PSK 的最后一字节。
     * 用真实长度 memcpy，其余字节由零初始化保持 NUL 填充。 */
    const size_t ssid_len = strnlen(ssid, sizeof(ssid));
    const size_t password_len = strnlen(password, sizeof(password));
    if (ssid_len > 0) {
        memcpy(wifi_config.sta.ssid, ssid,
               ssid_len < sizeof(wifi_config.sta.ssid) ? ssid_len
                                                         : sizeof(wifi_config.sta.ssid));
    }
    if (password_len > 0) {
        memcpy(wifi_config.sta.password, password,
               password_len < sizeof(wifi_config.sta.password)
                   ? password_len
                   : sizeof(wifi_config.sta.password));
    }
    /* 开放网络（空密码）必须把门限设为 OPEN，否则 WPA2_PSK 门限会过滤掉开放 AP，
     * 与 BLE WIFI_SET / 前端的"开放网络可留空"不一致。 */
    wifi_config.sta.threshold.authmode =
        (password[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    /* 有凭据：允许 STA_START 事件自动发起连接（与原逻辑一致）。 */
    s_no_credentials = false;
    s_sta_connect_enabled = true;
    cancel_reconnect_timer();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    set_state(WIFI_MGR_CONNECTING);

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to AP");
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGW(TAG, "Failed to connect to AP");
        set_state(WIFI_MGR_FAILED);
    } else {
        ESP_LOGW(TAG, "Connection timeout");
        set_state(WIFI_MGR_FAILED);
    }
}

void wifi_mgr_stop(void)
{
    cancel_reconnect_timer();
    esp_wifi_stop();
    set_state(WIFI_MGR_DISCONNECTED);
}

wifi_mgr_state_t wifi_mgr_get_state(void)
{
    return s_state;
}

bool wifi_mgr_is_connected(void)
{
    return s_state == WIFI_MGR_CONNECTED;
}

int wifi_mgr_get_rssi_dbm(void)
{
    if (s_state != WIFI_MGR_CONNECTED) {
        return 0;
    }

    wifi_ap_record_t ap_info = {0};
    if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) {
        return 0;
    }
    return ap_info.rssi;
}

/* 主动链路探针（2026-10-05 第二版）。
 *
 * 第一版用 `esp_wifi_sta_get_ap_info()` 是否成功作为判据 —— **那是错的**，
 * 因为它读的是**驱动自己缓存的 AP 记录**，而驱动状态正是失效时不可信的那个东西：
 * 驱动认为"还连着"，于是 get_ap_info() 照常成功返回陈旧数据，探针什么也发现不了。
 * 实测印证：加了第一版探针后设备仍然静默失联，串口里 0 条探针日志。
 *
 * 正确判据必须来自**链路之外**的、应用层可观测的证据。这里用两个信号：
 *
 *   (a) `esp_wifi_sta_get_ap_info()` —— 仍保留，用于捕捉驱动层掉线；
 *   (b) `app_network_ok` —— 调用方传入"应用层网络是否真的通"
 *       （main.c 传 mqtt_client_is_connected_impl()）。
 *
 * (b) 才是本次事故的克星：WiFi 自述 CONNECTED、MQTT 却连不上、
 * 服务端 ping 100% 丢包 —— 这个组合只有"链路实际已断"能解释。
 * 只要 (a) 或 (b) 任一持续失败超过阈值，就强制重新关联。
 *
 * 取舍：服务端长时间宕机时本探针也会周期性触发重新关联。这是可接受的 ——
 * 重新关联是无害的重连尝试且有 60s 冷却；而"链路静默死掉后永不恢复、
 * 只能人工断电"是不可接受的。
 */
#define WIFI_LIVENESS_PROBE_INTERVAL_MS 5000
/* 持续失败多久才动手。取 60s：必须显著大于正常启动时 MQTT 建连时间（约 20s），
 * 否则每次启动都会误触发一次重新关联。 */
#define WIFI_LIVENESS_FAIL_AFTER_MS     60000
#define WIFI_LIVENESS_RECOVER_COOLDOWN_MS 60000
/* 诊断日志间隔：让"探针到底看到了什么"在串口可见，便于现场定性。 */
#define WIFI_LIVENESS_DIAG_INTERVAL_MS  30000

static int64_t s_liveness_first_fail_us = 0;
static int64_t s_last_liveness_probe_us = 0;
static int64_t s_last_liveness_recover_us = 0;
/* 恢复动作的退避间隔（毫秒）。每次强制重新关联后翻倍，上限 15 分钟；
 * 链路恢复正常时重置回 60s。
 *
 * 为什么需要它：若网络/AP 长时间真的不可达，固定 60s 的强制断连会变成
 * 持续的 churn —— 2026-10-05 实测过这个自持故障（探针每 60s 拆一次正常 WiFi，
 * 导致 MQTT 永远建不起来）。退避让"持续不可达"时的重试代价可接受，
 * 同时保留"短暂抖动后自愈"的能力。 */
static int64_t s_liveness_backoff_ms = 60000;
#define WIFI_LIVENESS_BACKOFF_MAX_MS (15 * 60 * 1000)
static int64_t s_last_liveness_diag_us = 0;

bool wifi_mgr_check_liveness(bool app_network_ok)
{
    if (!s_auto_reconnect) return true;

    /* 只在"自述已连接"时才做这个检查。
     * 若状态不是 CONNECTED，说明事件路径已经在处理（重试阶梯），无需叠加。 */
    if (s_state != WIFI_MGR_CONNECTED) {
        s_liveness_first_fail_us = 0;
        return true;
    }

    const int64_t now = esp_timer_get_time();
    if (now - s_last_liveness_probe_us <
        (int64_t)WIFI_LIVENESS_PROBE_INTERVAL_MS * 1000) {
        return true;
    }
    s_last_liveness_probe_us = now;

    /* 信号 (a)：驱动层是否还能给出 AP 信息。 */
    wifi_ap_record_t ap_info = {0};
    const bool driver_ok = (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK);

    /* ⚠⚠ 下面这一段（到"而不是复用上层协议状态。"为止）描述的是**第二版**，
     *   **已被第三版取代** —— 保留原文以便追溯推理错在哪，但**不要**据它写代码：
     *   现行判据见下面"触发判据：驱动层与**应用层**任一不健康即计入失败"
     *   （即 driver_ok && app_network_ok，实现于本函数末段的 if）。
     *
     * 【以下为第二版（已废）的原文】**触发条件只看驱动层信号 `driver_ok`，
     * 不看 `app_network_ok`。**
     *
     * 这是 2026-10-05 实测踩到的一个自伤缺陷，记录下来：
     *
     * 第一版把 MQTT 连接状态（app_ok）也当成 WiFi 存活的判据，于是在"MQTT 因
     * 与 WiFi 无关的原因连不上"时（broker 侧问题、鉴权、MQTT 客户端自身故障），
     * 探针会误判成"WiFi 链路静默失效"，**每 60s 把一条完全正常的 WiFi 拆掉重连**。
     *
     * 现场证据（当时 ping 设备 1/4 通、59ms、broker 1883 正常、无鉴权失败，
     * 即网络本身是好的）：
     *
     *     WIFI_MGR: Liveness degraded for 42001 ms: wifi_state=CONNECTED driver_ok=1 app_ok=0 rssi=-48
     *     WIFI_MGR: Got IP: 192.168.110.250
     *     WIFI_MGR: Liveness suspect: driver_ok=1 app_ok=0 (starting 60000 ms window)
     *
     * 危害是自持的：断连 churn 会让 MQTT 永远无法稳定建立连接，于是 app_ok 永远为 0，
     * 探针就一直拆 —— **探针本身成了故障源**。
     *
     * 教训：一个**恢复动作**的触发判据必须是"它要修的那个东西确实坏了"。
     * MQTT 连不上 ≠ WiFi 坏了；用前者触发后者，就是在用一个观测去修另一个系统。
     *
     * 因此 app_ok 现在**只用于日志**（区分"驱动也不认"还是"只有应用层不通"），
     * 不参与触发。若将来要覆盖"驱动自述正常但 L3 确实不通"的情形，
     * 正确的判据是**独立的 L3 探测**（如 ping 网关），而不是复用上层协议状态。 */
    /* 触发判据：驱动层与**应用层**任一不健康即计入失败。
     *
     * 这里改过两版，两版的错误都记下来：
     *
     * 第一版：`driver_ok && app_ok` 才算健康 —— **过于激进**。MQTT 因与 WiFi 无关的
     *   原因连不上时，探针会把一条完全正常的 WiFi 每 60s 拆一次；churn 又让 MQTT
     *   永远建不起来，形成自持故障（现场：ping 通、broker 正常、无鉴权失败）。
     *
     * 第二版：只看 `driver_ok` —— **过于被动，等于没修**。`esp_wifi_sta_get_ap_info()`
     *   读的是驱动缓存的 AP 记录；链路静默死掉时驱动仍返回成功，于是探针每次都在
     *   第一行 return true，**永远不触发**。实机证据：设备离线（ping 100% 丢包）
     *   而 150 秒抓包里 0 条 WIFI_MGR 日志。这正是本次要修的盲区本身。
     *
     * 现在的判据：两者任一为假即视为"可疑"，持续 BOOT 窗口后强制重新关联。
     * 为了不重蹈第一版的 churn，恢复动作带**指数退避**（见下面的 cooldown），
     * 使"网络真的不通"时重试间隔从 60s 逐步拉长到 15 分钟，而不是死循环。
     *
     * 注意 app_ok 在**启动初期**必然为假（MQTT 还没建连）。所以窗口取 60s，
     * 显著大于正常建连时间（约 20s），避免每次启动都误触发一次重新关联。 */
    if (driver_ok && app_network_ok) {
        if (s_liveness_first_fail_us != 0) {
            ESP_LOGI(TAG, "Liveness recovered (driver_ok=%d app_ok=%d)",
                     (int)driver_ok, (int)app_network_ok);
        }
        s_liveness_first_fail_us = 0;
        /* 链路恢复 -> 把退避重置回初始值，下一次故障重新从 60s 起算。 */
        s_liveness_backoff_ms = WIFI_LIVENESS_RECOVER_COOLDOWN_MS;
        return true;
    }

    if (s_liveness_first_fail_us == 0) {
        s_liveness_first_fail_us = now;
        ESP_LOGW(TAG, "Liveness suspect: driver_ok=%d app_ok=%d (starting %d ms window)",
                 (int)driver_ok, (int)app_network_ok, WIFI_LIVENESS_FAIL_AFTER_MS);
    }

    const int64_t failing_ms = (now - s_liveness_first_fail_us) / 1000;

    /* 周期性诊断：把"WiFi 自述已连接、但实际不通"暴露到串口。 */
    if (now - s_last_liveness_diag_us >=
        (int64_t)WIFI_LIVENESS_DIAG_INTERVAL_MS * 1000) {
        s_last_liveness_diag_us = now;
        ESP_LOGW(TAG, "Liveness degraded for %lld ms: wifi_state=CONNECTED driver_ok=%d "
                      "app_ok=%d rssi=%d",
                 (long long)failing_ms, (int)driver_ok, (int)app_network_ok,
                 driver_ok ? ap_info.rssi : 0);
    }

    if (failing_ms < (int64_t)WIFI_LIVENESS_FAIL_AFTER_MS) return true;

    if (now - s_last_liveness_recover_us < s_liveness_backoff_ms * 1000) {
        return true;
    }
    s_last_liveness_recover_us = now;
    s_liveness_first_fail_us = 0;
    /* 指数退避：下一次若仍不恢复，等待时间翻倍（上限 15 分钟）。 */
    s_liveness_backoff_ms *= 2;
    if (s_liveness_backoff_ms > WIFI_LIVENESS_BACKOFF_MAX_MS) {
        s_liveness_backoff_ms = WIFI_LIVENESS_BACKOFF_MAX_MS;
    }

    /* 静默失联：驱动以为连着，实际 L2 已经不在。强制断开再关联。
     *
     * esp_wifi_disconnect() 会触发 WIFI_EVENT_STA_DISCONNECTED，
     * 从而走上事件路径的重连阶梯；这里再显式 connect 一次，
     * 保证即使事件没有立刻到达也能发起关联。 */
    ESP_LOGE(TAG, "WiFi link is silently dead (wifi_state=CONNECTED driver_ok=%d app_ok=%d "
                  "for %lld ms); forcing re-association",
             (int)driver_ok, (int)app_network_ok, (long long)failing_ms);
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    esp_wifi_disconnect();
    s_retry_count = 0;
    set_state(WIFI_MGR_CONNECTING);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_wifi_connect();
    return false;
}
bool wifi_mgr_save_credentials(const char *ssid, const char *password)
{
    if (!ssid) return false;

    /* Reject oversize inputs before touching NVS. */
    if (strlen(ssid) > WIFI_SSID_MAX_LEN) return false;
    if (password && strlen(password) > WIFI_PASSWORD_MAX_LEN) return false;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
        return false;
    }

    err = nvs_set_str(handle, KEY_SSID, ssid);
    if (err != ESP_OK) {
        nvs_close(handle);
        return false;
    }

    err = nvs_set_str(handle, KEY_PASSWORD, password ? password : "");
    if (err != ESP_OK) {
        nvs_close(handle);
        return false;
    }

    err = nvs_commit(handle);
    nvs_close(handle);

    ESP_LOGI(TAG, "WiFi credentials saved");
    return err == ESP_OK;
}

bool wifi_mgr_load_credentials(char *ssid, size_t ssid_len, char *password, size_t pwd_len)
{
    if (!ssid || !password || ssid_len == 0 || pwd_len == 0) return false;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return false;
    }

    size_t len = ssid_len;
    err = nvs_get_str(handle, KEY_SSID, ssid, &len);
    if (err != ESP_OK) {
        nvs_close(handle);
        return false;
    }

    len = pwd_len;
    err = nvs_get_str(handle, KEY_PASSWORD, password, &len);
    nvs_close(handle);

    return err == ESP_OK;
}

bool wifi_mgr_clear_credentials(void)
{
    cancel_reconnect_timer();
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi credentials clear failed: nvs_open: %s",
                 esp_err_to_name(err));
        return false;
    }
    esp_err_t erase_err = nvs_erase_all(handle);
    esp_err_t commit_err = nvs_commit(handle);
    nvs_close(handle);
    if (erase_err != ESP_OK || commit_err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi credentials clear failed (erase=%s commit=%s)",
                 esp_err_to_name(erase_err), esp_err_to_name(commit_err));
        return false;
    }
    ESP_LOGI(TAG, "WiFi credentials cleared");
    return true;
}

bool wifi_mgr_has_credentials(void)
{
    char ssid[33], password[65];
    return wifi_mgr_load_credentials(ssid, sizeof(ssid), password, sizeof(password));
}

/* === 候选 WiFi 校验（§13，不写 NVS） === */

/** 构造 STA 配置（SSID 1..32、password 0..64；空密码 => OPEN 门限）。 */
static bool build_sta_config(wifi_config_t *cfg, const char *ssid, const char *password)
{
    if (cfg == NULL || ssid == NULL) return false;
    const char *pwd = (password != NULL) ? password : "";
    size_t ssid_len = strlen(ssid);
    size_t pwd_len = strlen(pwd);
    if (ssid_len == 0 || ssid_len > WIFI_SSID_MAX_LEN ||
        pwd_len > WIFI_PASSWORD_MAX_LEN) {
        return false;
    }
    memset(cfg, 0, sizeof *cfg);
    memcpy(cfg->sta.ssid, ssid, ssid_len);
    if (pwd_len > 0) {
        memcpy(cfg->sta.password, pwd, pwd_len);
    }
    cfg->sta.threshold.authmode =
        (pwd_len == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    return true;
}

bool wifi_mgr_reason_is_auth_failure(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_LEAVE:
    case WIFI_REASON_ASSOC_NOT_AUTHED:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
    case WIFI_REASON_IE_IN_4WAY_DIFFERS:
    case WIFI_REASON_802_1X_AUTH_FAILED:
    case WIFI_REASON_CIPHER_SUITE_REJECTED:
    case WIFI_REASON_BAD_CIPHER_OR_AKM:
    case WIFI_REASON_NOT_AUTHORIZED_THIS_LOCATION:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return true;
    default:
        return false;
    }
}

/** 恢复候选开始前保存的旧 NVS 凭据并重连；无旧凭据则断开回待配网态。 */
static void wifi_candidate_restore_old(void)
{
    cancel_reconnect_timer();
    /* 只有当前确实已关联时，本地 disconnect 才会产生 ASSOC_LEAVE；
     * 未关联时显式清零，避免残留标志吞掉后续一次合法 ASSOC_LEAVE。 */
    s_ignore_leave_event = s_associated;
    bool had_old = s_cand_has_old;
    char old_ssid[33];
    char old_pwd[65];
    memcpy(old_ssid, s_cand_old_ssid, sizeof old_ssid);
    memcpy(old_pwd, s_cand_old_pwd, sizeof old_pwd);
    memset(s_cand_old_ssid, 0, sizeof s_cand_old_ssid);
    memset(s_cand_old_pwd, 0, sizeof s_cand_old_pwd);
    s_cand_has_old = false;
    s_cand_same_as_old = false;
    s_cand_active = false;
    s_cand_associated = false;
    s_cand_fail_auth = false;
    xEventGroupClearBits(s_wifi_event_group,
                         WIFI_CAND_IP_BIT | WIFI_CAND_FAIL_BIT);

    if (had_old) {
        wifi_config_t old_cfg;
        if (build_sta_config(&old_cfg, old_ssid, old_pwd)) {
            ESP_LOGI(TAG, "Restoring previous WiFi credentials (%s)", old_ssid);
            s_no_credentials = false;
            s_sta_connect_enabled = true;
            s_retry_count = 0;
            (void)esp_wifi_disconnect();
            (void)esp_wifi_set_config(WIFI_IF_STA, &old_cfg);
            set_state(WIFI_MGR_CONNECTING);
            (void)esp_wifi_connect();
        }
    } else {
        ESP_LOGW(TAG, "No previous WiFi credentials; leaving STA idle（待配网）");
        s_no_credentials = true;
        s_sta_connect_enabled = false;
        (void)esp_wifi_disconnect();
        set_state(WIFI_MGR_DISCONNECTED);
    }
    memset(old_pwd, 0, sizeof old_pwd);
}

wifi_mgr_candidate_result_t wifi_mgr_candidate_connect(const char *ssid, const char *password)
{
    const char *pwd = (password != NULL) ? password : "";
    wifi_config_t cfg;
    if (!build_sta_config(&cfg, ssid, pwd)) {
        return WIFI_MGR_CAND_INVALID_PARAM;
    }
    if (!s_storage_ram_ok) {
        /* fail-closed：存储未锁定 RAM 时写配置可能落盘，候选校验不得继续。 */
        ESP_LOGE(TAG, "Candidate WiFi rejected: WiFi storage is not RAM-only (fail-closed)");
        return WIFI_MGR_CAND_STORAGE_UNSAFE;
    }
    cancel_reconnect_timer();
    if (s_cand_active) {
        wifi_mgr_candidate_abort();
    }

    char old_ssid[33] = {0};
    char old_pwd[65] = {0};
    bool has_old = wifi_mgr_load_credentials(old_ssid, sizeof old_ssid,
                                              old_pwd, sizeof old_pwd);
    memset(s_cand_old_ssid, 0, sizeof s_cand_old_ssid);
    memset(s_cand_old_pwd, 0, sizeof s_cand_old_pwd);
    if (has_old) {
        memcpy(s_cand_old_ssid, old_ssid, sizeof s_cand_old_ssid);
        memcpy(s_cand_old_pwd, old_pwd, sizeof s_cand_old_pwd);
    }
    s_cand_has_old = has_old;
    s_cand_same_as_old = has_old && strcmp(old_ssid, ssid) == 0 &&
                         strcmp(old_pwd, pwd) == 0;
    memset(old_pwd, 0, sizeof old_pwd);

    /* 候选与当前 NVS 凭据相同且已连接：直接复用当前连接/IP。 */
    if (s_cand_same_as_old && s_state == WIFI_MGR_CONNECTED) {
        s_cand_active = true;
        s_cand_associated = true;
        s_cand_fail_auth = false;
        return WIFI_MGR_CAND_OK;
    }

    s_cand_active = true;
    s_cand_associated = false;
    s_cand_fail_auth = false;
    s_ignore_leave_event = false;
    s_no_credentials = false;
    s_sta_connect_enabled = true;
    xEventGroupClearBits(s_wifi_event_group,
                         WIFI_CONNECTED_BIT | WIFI_FAIL_BIT | WIFI_CAND_IP_BIT |
                             WIFI_CAND_FAIL_BIT);

    (void)esp_wifi_set_mode(WIFI_MODE_STA);
    if (s_state == WIFI_MGR_CONNECTED || s_state == WIFI_MGR_CONNECTING) {
        /* 旧连接断开事件（ASSOC_LEAVE）在候选态被忽略，不作为候选失败。 */
        (void)esp_wifi_disconnect();
    }
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Candidate WiFi (%s): setup/connect failed: %s",
                 ssid, esp_err_to_name(err));
        wifi_candidate_restore_old();
        return WIFI_MGR_CAND_CONNECT_TIMEOUT;
    }
    set_state(WIFI_MGR_CONNECTING);

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group, WIFI_CAND_IP_BIT | WIFI_CAND_FAIL_BIT,
        pdTRUE, pdFALSE, pdMS_TO_TICKS(WIFI_MGR_CANDIDATE_TIMEOUT_MS));

    wifi_mgr_candidate_result_t res;
    if (bits & WIFI_CAND_IP_BIT) {
        res = WIFI_MGR_CAND_OK;
    } else if (bits & WIFI_CAND_FAIL_BIT) {
        if (s_cand_fail_auth) {
            res = WIFI_MGR_CAND_AUTH_FAILED;
        } else {
            res = s_cand_associated ? WIFI_MGR_CAND_NO_IP
                                    : WIFI_MGR_CAND_CONNECT_TIMEOUT;
        }
    } else {
        res = s_cand_associated ? WIFI_MGR_CAND_NO_IP
                                : WIFI_MGR_CAND_CONNECT_TIMEOUT;
    }

    if (res != WIFI_MGR_CAND_OK) {
        ESP_LOGW(TAG, "Candidate WiFi (%s) validation failed (result=%d)",
                 ssid, (int)res);
        wifi_candidate_restore_old();
        return res;
    }
    ESP_LOGI(TAG, "Candidate WiFi (%s) connected with IP", ssid);
    return WIFI_MGR_CAND_OK;
}

void wifi_mgr_candidate_commit(void)
{
    cancel_reconnect_timer();
    s_ignore_leave_event = false;
    memset(s_cand_old_ssid, 0, sizeof s_cand_old_ssid);
    memset(s_cand_old_pwd, 0, sizeof s_cand_old_pwd);
    s_cand_has_old = false;
    s_cand_same_as_old = false;
    s_cand_active = false;
    s_cand_associated = false;
    s_cand_fail_auth = false;
    xEventGroupClearBits(s_wifi_event_group,
                         WIFI_CAND_IP_BIT | WIFI_CAND_FAIL_BIT);
    /* 候选连接已建立且 NVS 已由 apply 写入：后续掉线按普通自动重连重连候选配置。 */
    s_no_credentials = false;
    s_sta_connect_enabled = true;
    ESP_LOGI(TAG, "Candidate WiFi committed");
}

void wifi_mgr_candidate_abort(void)
{
    if (!s_cand_active) return;
    if (s_cand_same_as_old) {
        /* 候选即当前凭据：失败时无需改动现有连接。 */
        memset(s_cand_old_ssid, 0, sizeof s_cand_old_ssid);
        memset(s_cand_old_pwd, 0, sizeof s_cand_old_pwd);
        s_cand_has_old = false;
        s_cand_same_as_old = false;
        s_cand_active = false;
        s_cand_associated = false;
        s_cand_fail_auth = false;
        xEventGroupClearBits(s_wifi_event_group,
                             WIFI_CAND_IP_BIT | WIFI_CAND_FAIL_BIT);
        return;
    }
    ESP_LOGI(TAG, "Aborting candidate WiFi and restoring previous state");
    wifi_candidate_restore_old();
}

void wifi_mgr_register_state_cb(wifi_mgr_state_cb_t cb, void *ctx)
{
    s_state_cb = cb;
    s_state_cb_ctx = ctx;
}

/* === Internal === */

static void set_state(wifi_mgr_state_t state)
{
    wifi_mgr_state_t old_state = s_state;
    if (old_state != state) {
        s_state = state;
        ESP_LOGD(TAG, "State change: %d -> %d", old_state, state);
        if (s_state_cb) {
            s_state_cb(state, s_state_cb_ctx);
        }
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "WiFi STA started");
            s_associated = false;
            if (s_sta_connect_enabled) {
                esp_wifi_connect();
            } else {
                ESP_LOGI(TAG, "No WiFi credentials; STA idle awaiting BLE provisioning");
                set_state(WIFI_MGR_DISCONNECTED);
            }
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *event =
                (wifi_event_sta_disconnected_t *)event_data;
            ESP_LOGW(TAG, "Disconnected from AP, reason=%d", event->reason);

            xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
            s_associated = false;
            /* 任何断开事件都先撤销可能挂起的旧重试，再按当前状态决定后续。 */
            cancel_reconnect_timer();

            /* 本地 esp_wifi_disconnect() 切换凭据会触发 reason=ASSOC_LEAVE：
             * 候选态（切换旧连接）或恢复旧连接（s_ignore_leave_event）下忽略一次，
             * 避免把主动切换误判成候选失败/进入 5s 阻塞重试。 */
            if (event->reason == WIFI_REASON_ASSOC_LEAVE &&
                (s_cand_active || s_ignore_leave_event)) {
                s_ignore_leave_event = false;
                break;
            }

            /* 候选 WiFi 校验态：记录失败原因，不进入普通自动重连（由候选函数统一恢复）。 */
            if (s_cand_active) {
                s_cand_fail_auth = wifi_mgr_reason_is_auth_failure(event->reason);
                xEventGroupSetBits(s_wifi_event_group, WIFI_CAND_FAIL_BIT);
                set_state(WIFI_MGR_FAILED);
                break;
            }

            /* 无任何 WiFi 凭据（待配网）：断开后保持 STA 空闲，不自动重连。 */
            if (s_no_credentials) {
                xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
                set_state(WIFI_MGR_DISCONNECTED);
                break;
            }

            /* 永不永久放弃重连。
             *
             * 原实现在 s_retry_count 达到 10 次后进入 WIFI_MGR_FAILED 并**停止
             * 一切重试**，而该状态无人恢复 —— 设备从此永久脱网，只能人工断电。
             * 实测：固件继续运行（uptime 涨到 1600s+），但 ping 100% 丢包、
             * ARP 无表项，即 L2 都不在。详见 WIFI_FAST_RETRY_LIMIT 处的说明。
             *
             * 现在：快速阶段（5s 间隔）用完后转入慢速阶段（30s 间隔）**无限**重试。
             * 这样网络或 AP 恢复后设备能自行回来，代价只是 30s 的探测间隔。
             *
             * 注意：这里仍然会置一次 WIFI_FAIL_BIT / 上报 WIFI_MGR_FAILED ——
             * 那是给上层"当前不可用"的信号（红灯、唤醒 MQTT supervisor），
             * 但**不再意味着放弃**。状态机会在下次重试时回到 CONNECTING。 */
            if (!s_auto_reconnect) {
                ESP_LOGE(TAG, "Auto reconnect disabled; not retrying");
                xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
                set_state(WIFI_MGR_FAILED);
                break;
            }

            s_retry_count++;
            bool slow_phase = (s_retry_count > WIFI_FAST_RETRY_LIMIT);
            uint32_t delay_ms = slow_phase ? WIFI_SLOW_RETRY_DELAY_MS
                                           : WIFI_RECONNECT_DELAY_MS;
            if (slow_phase && s_retry_count == WIFI_FAST_RETRY_LIMIT + 1) {
                ESP_LOGW(TAG, "Fast retries exhausted (%d); switching to slow retry every %d ms",
                         WIFI_FAST_RETRY_LIMIT, WIFI_SLOW_RETRY_DELAY_MS);
            }
            ESP_LOGI(TAG, "Reconnecting... attempt %d (%s, next in %u ms)",
                     s_retry_count, slow_phase ? "slow" : "fast",
                     (unsigned)delay_ms);
            set_state(WIFI_MGR_CONNECTING);
            schedule_reconnect_timer(delay_ms);
            break;
        }

        case WIFI_EVENT_STA_CONNECTED:
            ESP_LOGI(TAG, "WiFi STA connected to AP");
            s_associated = true;
            cancel_reconnect_timer();
            if (s_cand_active) s_cand_associated = true;
            s_ignore_leave_event = false;
            s_retry_count = 0;
            break;

        default:
            break;
        }
    } else if (event_base == IP_EVENT) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
            ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
            s_associated = true;
            cancel_reconnect_timer();
            xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
            if (s_cand_active) {
                xEventGroupSetBits(s_wifi_event_group, WIFI_CAND_IP_BIT);
            }
            set_state(WIFI_MGR_CONNECTED);
            s_ignore_leave_event = false;
            s_retry_count = 0;
        }
    }
}
