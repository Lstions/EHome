/*
 * wifi_mgr_rssi_tests.c
 *
 * Host tests for wifi_mgr_get_rssi_dbm() in wifi_mgr.c.
 *
 * Compiles the real wifi_mgr.c against host stubs (wifi_stubs/) and drives
 * the registered WIFI/IP event handler directly to flip the module into
 * CONNECTED / FAILED states, then exercises the RSSI query contract:
 *
 *   1. Disconnected (initial state)                 -> returns 0
 *   2. Connected, esp_wifi reports -55 dBm          -> returns -55
 *   3. Connected, esp_wifi reports -92 dBm          -> returns -92
 *   4. Connected, esp_wifi_sta_get_ap_info() fails  -> returns 0
 *   5. After STA_DISCONNECTED (retries exhausted)   -> returns 0
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

/* ---- Stub headers (wifi_stubs/ first so it wins over stubs/) ---- */
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "wifi_mgr.h"

/* =====================================================================
 * Test infrastructure
 * ===================================================================== */
static int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

/* =====================================================================
 * Controllable esp_wifi stub
 * ===================================================================== */
static int g_stub_ap_rssi = -55;
static esp_err_t g_stub_ap_err = ESP_OK;
static int g_connect_calls = 0;
static int g_disconnect_calls = 0;

/* stubs/esp_timer.h 声明为 extern，这里给出唯一一份定义（可控假时钟）。 */
int64_t g_test_time_us = 0;

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info) {
    if (g_stub_ap_err != ESP_OK) return g_stub_ap_err;
    memset(ap_info, 0, sizeof(*ap_info));
    ap_info->rssi = (int8_t)g_stub_ap_rssi;
    return ESP_OK;
}

/* =====================================================================
 * Minimal stubs for the rest of wifi_mgr.c's dependencies
 * ===================================================================== */
void host_test_log_record(char level, const char *tag, const char *format, ...) {
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err) { (void)err; return "ESP_ERR"; }

/* --- event groups --- */
typedef struct { EventBits_t bits; } stub_eg_t;
static stub_eg_t g_eg;
/* 候选 WiFi 测试钩子：等待事件组前模拟事件（GOT_IP / 断连等）。 */
static void (*g_wait_bits_hook)(void) = NULL;
EventGroupHandle_t xEventGroupCreate(void) { g_eg.bits = 0; return &g_eg; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t eg, EventBits_t bits,
                                int clear, int waitall, uint32_t ticks) {
    (void)waitall; (void)ticks;
    if (g_wait_bits_hook != NULL) g_wait_bits_hook();
    stub_eg_t *g = eg;
    EventBits_t got = g->bits & bits;
    if (clear) g->bits &= ~bits;
    return got;
}
EventBits_t xEventGroupClearBits(EventGroupHandle_t eg, EventBits_t bits) {
    stub_eg_t *g = eg; g->bits &= ~bits; return g->bits;
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t eg, EventBits_t bits) {
    stub_eg_t *g = eg; g->bits |= bits; return g->bits;
}
void vTaskDelay(uint32_t ticks) { (void)ticks; }

/* --- esp_netif --- */
esp_err_t esp_netif_init(void) { return ESP_OK; }
esp_netif_t *esp_netif_create_default_wifi_sta(void) { return (esp_netif_t *)&g_eg; }
esp_netif_t *esp_netif_create_default_wifi_ap(void) { return (esp_netif_t *)&g_eg; }

/* --- esp_event: capture the WIFI/IP handler so tests can fire events --- */
#define WIFI_EVENT ((esp_event_base_t)"WIFI_EVENT")
#define IP_EVENT   ((esp_event_base_t)"IP_EVENT")
enum {
    WIFI_EVENT_STA_START = 0,
    WIFI_EVENT_STA_DISCONNECTED = 5,
    WIFI_EVENT_STA_CONNECTED = 4,
    IP_EVENT_STA_GOT_IP = 0,
};
typedef struct {
    uint8_t reason;
} wifi_event_sta_disconnected_t;
typedef struct {
    esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;

static void (*g_wifi_handler)(void *, esp_event_base_t, int32_t, void *) = NULL;
static void *g_wifi_handler_arg = NULL;

esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                              void *handler, void *arg, void *inst) {
    (void)id; (void)inst;
    if (base == WIFI_EVENT) {
        g_wifi_handler = handler;
        g_wifi_handler_arg = arg;
    }
    return ESP_OK;
}

/* --- esp_wifi init/config (capture last STA config for restore checks) --- */
static int g_wifi_init_calls = 0;
static int g_set_storage_calls = 0;
static int g_set_storage_after_init = 0;
static esp_err_t g_set_storage_err = ESP_OK;
/* IDF 默认值；wifi_mgr_init() 必须切到 RAM，否则 set_config 会写 nvs.net80211。 */
static wifi_storage_t g_wifi_storage = WIFI_STORAGE_FLASH;
static int g_set_config_calls = 0;
static int g_set_config_under_flash = 0;
static char g_last_cfg_ssid[33];
static char g_last_cfg_pwd[65];
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; g_wifi_init_calls++; return ESP_OK; }
esp_err_t esp_wifi_set_storage(wifi_storage_t storage) {
    g_set_storage_calls++;
    if (g_wifi_init_calls > 0) g_set_storage_after_init++;
    if (g_set_storage_err != ESP_OK) return g_set_storage_err;
    g_wifi_storage = storage;
    return ESP_OK;
}
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) { (void)mode; return ESP_OK; }
esp_err_t esp_wifi_set_config(wifi_interface_t ifx, wifi_config_t *conf) {
    (void)ifx;
    if (g_wifi_storage != WIFI_STORAGE_RAM) g_set_config_under_flash++;
    g_set_config_calls++;
    memset(g_last_cfg_ssid, 0, sizeof g_last_cfg_ssid);
    memset(g_last_cfg_pwd, 0, sizeof g_last_cfg_pwd);
    if (conf != NULL) {
        size_t sl = strnlen((const char *)conf->sta.ssid, sizeof conf->sta.ssid);
        if (sl > sizeof g_last_cfg_ssid - 1) sl = sizeof g_last_cfg_ssid - 1;
        memcpy(g_last_cfg_ssid, conf->sta.ssid, sl);
        size_t pl = strnlen((const char *)conf->sta.password, sizeof conf->sta.password);
        if (pl > sizeof g_last_cfg_pwd - 1) pl = sizeof g_last_cfg_pwd - 1;
        memcpy(g_last_cfg_pwd, conf->sta.password, pl);
    }
    return ESP_OK;
}
esp_err_t esp_wifi_start(void) { return ESP_OK; }
esp_err_t esp_wifi_stop(void) { return ESP_OK; }
esp_err_t esp_wifi_connect(void) { g_connect_calls++; return ESP_OK; }
/* esp_wifi_disconnect 由 2026-10-05 的静默失联修复引入（主动链路探针）。 */
esp_err_t esp_wifi_disconnect(void) { g_disconnect_calls++; return ESP_OK; }

/* 探针用 esp_timer 做节流。时钟由 stubs/esp_timer.h 提供（g_fake_now_us），
 * 测试通过推进 g_test_time_us 来跨越 5s 节流窗口。 */

/* === 可控一次性定时器桩：捕获自动重连定时器的回调/延时并手动触发 === */
struct esp_timer {
    esp_timer_cb_t callback;
    void *arg;
    bool running;
    uint64_t delay_us;
};
static struct esp_timer g_timer_stub;
static bool g_timer_create_fail = false;
static esp_err_t g_timer_start_err = ESP_OK;
static int g_timer_create_calls = 0;
static int g_timer_start_calls = 0;
static int g_timer_stop_calls = 0;
static uint64_t g_timer_last_delay_us = 0;
static bool g_timer_running = false;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    g_timer_create_calls++;
    if (g_timer_create_fail || args == NULL || out == NULL) return ESP_FAIL;
    memset(&g_timer_stub, 0, sizeof g_timer_stub);
    g_timer_stub.callback = args->callback;
    g_timer_stub.arg = args->arg;
    g_timer_running = false;
    *out = &g_timer_stub;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)
{
    g_timer_start_calls++;
    if (t == NULL) return ESP_ERR_INVALID_ARG;
    if (g_timer_start_err != ESP_OK) return g_timer_start_err;
    t->running = true;
    t->delay_us = us;
    g_timer_last_delay_us = us;
    g_timer_running = true;
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    g_timer_stop_calls++;
    if (t == NULL) return ESP_ERR_INVALID_ARG;
    t->running = false;
    g_timer_running = false;
    return ESP_OK;
}
/* 手动触发最近一次注册的定时器回调（即使已被 stop 也调用，用于验证 armed 守卫）。 */
static void test_fire_reconnect_timer(void)
{
    g_timer_running = false;
    if (g_timer_stub.callback != NULL) g_timer_stub.callback(g_timer_stub.arg);
}

/* --- nvs_flash（可控旧凭据存储：候选校验不得写 NVS） --- */
static bool g_nvs_has_creds = false;
static char g_nvs_ssid[33];
static char g_nvs_pwd[65];
static int g_nvs_write_calls = 0;

static void test_nvs_set_old_creds(const char *ssid, const char *pwd)
{
    g_nvs_has_creds = true;
    snprintf(g_nvs_ssid, sizeof g_nvs_ssid, "%s", ssid);
    snprintf(g_nvs_pwd, sizeof g_nvs_pwd, "%s", pwd);
}
static void test_nvs_clear(void)
{
    g_nvs_has_creds = false;
    g_nvs_ssid[0] = '\0';
    g_nvs_pwd[0] = '\0';
    g_nvs_write_calls = 0;
}
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *out) {
    (void)ns;
    if (mode == NVS_READONLY && !g_nvs_has_creds) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *out = 1; return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *k, const char *v) {
    (void)h;
    g_nvs_write_calls++;
    if (strcmp(k, "ssid") == 0) {
        snprintf(g_nvs_ssid, sizeof g_nvs_ssid, "%s", v ? v : "");
        g_nvs_has_creds = true;
    } else if (strcmp(k, "password") == 0) {
        snprintf(g_nvs_pwd, sizeof g_nvs_pwd, "%s", v ? v : "");
    }
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *k, char *v, size_t *len) {
    (void)h;
    if (!g_nvs_has_creds) return ESP_ERR_NVS_NOT_FOUND;
    const char *src = (strcmp(k, "ssid") == 0) ? g_nvs_ssid : g_nvs_pwd;
    size_t need = strlen(src) + 1;
    if (v == NULL || len == NULL || *len < need) return ESP_ERR_INVALID_SIZE;
    memcpy(v, src, need);
    *len = need;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_erase_all(nvs_handle_t h) { (void)h; g_nvs_has_creds = false; return ESP_OK; }

/* =====================================================================
 * Include the real implementation under test
 * ===================================================================== */
#include "../components/wifi_mgr/wifi_mgr.c"

/* =====================================================================
 * Event simulation helpers
 * ===================================================================== */
static void simulate_got_ip(void) {
    ip_event_got_ip_t ev;
    memset(&ev, 0, sizeof(ev));
    g_wifi_handler(g_wifi_handler_arg, IP_EVENT, IP_EVENT_STA_GOT_IP, &ev);
}

static void simulate_disconnect_reason(int reason) {
    wifi_event_sta_disconnected_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.reason = (uint8_t)reason;
    g_wifi_handler(g_wifi_handler_arg, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &ev);
}

static void simulate_sta_connected(void) {
    g_wifi_handler(g_wifi_handler_arg, WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, NULL);
}

/* ── 候选 WiFi 校验测试（§13）：事件模拟钩子 ── */
static int g_cand_wait_mode = 0; /* 0=无事件/超时 1=关联+IP 2=认证失败 3=关联无IP */

static void candidate_wait_hook(void)
{
    switch (g_cand_wait_mode) {
    case 1:
        simulate_sta_connected();
        simulate_got_ip();
        break;
    case 2:
        simulate_disconnect_reason(WIFI_REASON_AUTH_FAIL);
        break;
    case 3:
        simulate_sta_connected();
        break;
    default:
        break;
    }
}

static void test_candidate_wifi_validation(void)
{
    g_wait_bits_hook = candidate_wait_hook;

    /* 已配置设备旧凭据；候选成功：不写 NVS，保留候选连接供 commit。 */
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    simulate_got_ip();
    CHECK(wifi_mgr_is_connected(), "precondition connected");

    int connect_before = g_connect_calls;
    int setcfg_before = g_set_config_calls;
    int disconnect_before = g_disconnect_calls;
    g_cand_wait_mode = 1;
    wifi_mgr_candidate_result_t r =
        wifi_mgr_candidate_connect("NewSSID", "newpass");
    CHECK(r == WIFI_MGR_CAND_OK, "candidate connect success");
    CHECK(g_set_config_calls == setcfg_before + 1, "candidate set config once");
    CHECK(strcmp(g_last_cfg_ssid, "NewSSID") == 0 &&
          strcmp(g_last_cfg_pwd, "newpass") == 0,
          "candidate config applied to STA");
    CHECK(g_connect_calls >= connect_before + 1, "candidate connect issued");
    CHECK(strcmp(g_nvs_ssid, "OldSSID") == 0 && g_nvs_write_calls == 0,
          "candidate validation must NOT write NVS");
    CHECK(wifi_mgr_is_connected(), "candidate remains connected for apply");
    wifi_mgr_candidate_commit();
    CHECK(!s_cand_active, "commit clears candidate state");

    /* 候选认证失败：返回 AUTH_FAILED，自动恢复旧凭据并重连，NVS 不变。 */
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    simulate_got_ip();
    connect_before = g_connect_calls;
    setcfg_before = g_set_config_calls;
    g_cand_wait_mode = 2;
    r = wifi_mgr_candidate_connect("BadSSID", "wrongpass");
    CHECK(r == WIFI_MGR_CAND_AUTH_FAILED, "auth failure mapped to WIFI_AUTH_FAILED");
    CHECK(g_set_config_calls == setcfg_before + 2,
          "auth failure: candidate config + old config restore");
    CHECK(strcmp(g_last_cfg_ssid, "OldSSID") == 0 &&
          strcmp(g_last_cfg_pwd, "oldpass") == 0,
          "old WiFi credentials restored after auth failure");
    CHECK(g_connect_calls >= connect_before + 2,
          "old WiFi reconnect issued after failure");
    CHECK(strcmp(g_nvs_ssid, "OldSSID") == 0 && g_nvs_write_calls == 0,
          "failure must not write NVS");
    CHECK(!s_cand_active, "failure clears candidate state");
    simulate_got_ip();

    /* 候选连接超时（无事件）：返回 CONNECT_TIMEOUT，恢复旧凭据。 */
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    simulate_got_ip();
    g_cand_wait_mode = 0;
    r = wifi_mgr_candidate_connect("SilentSSID", "pass");
    CHECK(r == WIFI_MGR_CAND_CONNECT_TIMEOUT, "no event -> connect timeout");
    CHECK(strcmp(g_last_cfg_ssid, "OldSSID") == 0, "old config restored after timeout");
    CHECK(!s_cand_active, "timeout clears candidate state");
    simulate_got_ip();

    /* 已关联但未获得 IP：返回 NO_IP，恢复旧凭据。 */
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    simulate_got_ip();
    g_cand_wait_mode = 3;
    r = wifi_mgr_candidate_connect("NoIpSSID", "pass");
    CHECK(r == WIFI_MGR_CAND_NO_IP, "associated without IP -> WIFI_NO_IP");
    CHECK(strcmp(g_last_cfg_ssid, "OldSSID") == 0, "old config restored after no-IP");
    CHECK(!s_cand_active, "no-IP clears candidate state");
    simulate_got_ip();

    /* 候选 == 当前 NVS 凭据且已连接：直接复用当前连接，不切换不重连。 */
    test_nvs_clear();
    test_nvs_set_old_creds("SameSSID", "samepass");
    simulate_got_ip();
    disconnect_before = g_disconnect_calls;
    setcfg_before = g_set_config_calls;
    g_cand_wait_mode = 0;
    r = wifi_mgr_candidate_connect("SameSSID", "samepass");
    CHECK(r == WIFI_MGR_CAND_OK, "same-as-old uses current connection");
    CHECK(g_set_config_calls == setcfg_before &&
          g_disconnect_calls == disconnect_before,
          "same-as-old must not touch connection");
    CHECK(s_cand_same_as_old, "same-as-old flag set");
    wifi_mgr_candidate_abort();
    CHECK(g_disconnect_calls == disconnect_before &&
          wifi_mgr_is_connected(), "abort on same-as-old keeps connection");
    CHECK(!s_cand_active, "abort clears candidate state");

    /* 未配置设备（无旧 NVS）：候选失败后回到待配网空闲，不重连。 */
    test_nvs_clear();
    connect_before = g_connect_calls;
    g_cand_wait_mode = 1;
    r = wifi_mgr_candidate_connect("OnlySSID", "pass");
    CHECK(r == WIFI_MGR_CAND_OK, "unprovisioned candidate connect ok");
    wifi_mgr_candidate_abort();
    CHECK(!wifi_mgr_is_connected(), "abort without old creds leaves STA idle");
    CHECK(g_connect_calls == connect_before + 1,
          "abort without old creds must not reconnect (only candidate attempt)");
    CHECK(!s_cand_active, "unprovisioned abort clears candidate state");

    /* 未配置设备候选认证失败：回到 DISCONNECTED 待配网，不自动重连（LED 回调据此转黄灯）。 */
    test_nvs_clear();
    connect_before = g_connect_calls;
    g_cand_wait_mode = 2;
    r = wifi_mgr_candidate_connect("BadOnlySSID", "wrongpass");
    CHECK(r == WIFI_MGR_CAND_AUTH_FAILED, "unprovisioned auth failure mapped");
    CHECK(wifi_mgr_get_state() == WIFI_MGR_DISCONNECTED,
          "unprovisioned failure must return to DISCONNECTED (waiting provisioning)");
    CHECK(g_connect_calls == connect_before + 1,
          "unprovisioned failure must not reconnect (only candidate attempt)");
    CHECK(!s_cand_active, "unprovisioned auth failure clears candidate state");

    /* 参数非法 */
    g_cand_wait_mode = 0;
    CHECK(wifi_mgr_candidate_connect("", "pass") == WIFI_MGR_CAND_INVALID_PARAM,
          "empty ssid rejected");
    CHECK(wifi_mgr_candidate_connect(NULL, "pass") == WIFI_MGR_CAND_INVALID_PARAM,
          "NULL ssid rejected");

    /* 断开原因分类（纯函数） */
    CHECK(wifi_mgr_reason_is_auth_failure(WIFI_REASON_AUTH_FAIL), "AUTH_FAIL is auth failure");
    CHECK(wifi_mgr_reason_is_auth_failure(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT),
          "4WAY timeout is auth failure");
    CHECK(!wifi_mgr_reason_is_auth_failure(WIFI_REASON_NO_AP_FOUND),
          "NO_AP_FOUND is not auth failure");
    CHECK(!wifi_mgr_reason_is_auth_failure(WIFI_REASON_BEACON_TIMEOUT),
          "BEACON_TIMEOUT is not auth failure");

    /* 候选切换/恢复期间所有 set_config 都必须在 WIFI_STORAGE_RAM 下执行。 */
    CHECK(g_set_config_calls > 0 && g_set_config_under_flash == 0,
          "all esp_wifi_set_config calls must run under WIFI_STORAGE_RAM "
          "(candidate validation must not write nvs.net80211)");

    g_wait_bits_hook = NULL;
}

/* 准备一个已连接、无挂起重连定时器的干净状态。 */
static void prepare_connected_idle(void)
{
    cancel_reconnect_timer();
    s_retry_count = 0;
    s_cand_active = false;
    s_cand_associated = false;
    s_no_credentials = false;
    s_sta_connect_enabled = true;
    s_ignore_leave_event = false;
    simulate_sta_connected();
    simulate_got_ip();
}

/* 断连后事件回调只登记定时器，不立即 connect；5s 快速 / 30s 慢速到期才重连。 */
static void test_disconnect_reconnect_is_timer_driven(void)
{
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    prepare_connected_idle();
    CHECK(s_associated, "precondition: associated after GOT_IP");

    int connect_before = g_connect_calls;
    g_timer_running = false;
    g_timer_last_delay_us = 0;
    simulate_disconnect_reason(WIFI_REASON_NO_AP_FOUND);
    CHECK(g_connect_calls == connect_before,
          "disconnect must NOT call esp_wifi_connect synchronously in event callback");
    CHECK(g_timer_running, "disconnect must arm one-shot reconnect timer");
    CHECK(g_timer_last_delay_us == 5ull * 1000ull * 1000ull,
          "fast retry delay must be 5s");
    CHECK(wifi_mgr_get_state() == WIFI_MGR_CONNECTING,
          "state must be CONNECTING while waiting for timer");
    CHECK(s_retry_count == 1, "retry counter incremented once");

    test_fire_reconnect_timer();
    CHECK(g_connect_calls == connect_before + 1,
          "timer expiry must call esp_wifi_connect once");
    CHECK(!g_timer_running, "consumed one-shot timer no longer running");

    /* 第 11 次重试进入慢速阶段：延时 30s。 */
    s_retry_count = WIFI_FAST_RETRY_LIMIT;
    connect_before = g_connect_calls;
    g_timer_running = false;
    g_timer_last_delay_us = 0;
    simulate_disconnect_reason(WIFI_REASON_NO_AP_FOUND);
    CHECK(g_connect_calls == connect_before,
          "slow retry must not connect synchronously either");
    CHECK(g_timer_last_delay_us == 30ull * 1000ull * 1000ull,
          "slow retry delay must be 30s");
    CHECK(s_retry_count == WIFI_FAST_RETRY_LIMIT + 1, "slow retry counter incremented");
    test_fire_reconnect_timer();
    CHECK(g_connect_calls == connect_before + 1,
          "slow timer expiry must call esp_wifi_connect");
}

/* 候选连接开始必须取消已挂起的自动重连定时器。 */
static void test_candidate_start_cancels_pending_reconnect(void)
{
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    prepare_connected_idle();
    simulate_disconnect_reason(WIFI_REASON_NO_AP_FOUND);
    CHECK(g_timer_running && s_reconnect_armed, "precondition: reconnect timer armed");

    int stop_before = g_timer_stop_calls;
    g_wait_bits_hook = candidate_wait_hook;
    g_cand_wait_mode = 1;
    wifi_mgr_candidate_result_t r = wifi_mgr_candidate_connect("NewSSID", "newpass");
    CHECK(r == WIFI_MGR_CAND_OK, "candidate connect succeeds");
    CHECK(!g_timer_running && !s_reconnect_armed,
          "candidate start must cancel pending reconnect timer");
    CHECK(g_timer_stop_calls > stop_before, "candidate start stopped timer");

    wifi_mgr_candidate_commit();
    CHECK(!g_timer_running && !s_reconnect_armed,
          "commit must leave no pending reconnect timer");
    int connect_after = g_connect_calls;
    test_fire_reconnect_timer();
    CHECK(g_connect_calls == connect_after,
          "cancelled timer callback must not issue esp_wifi_connect");

    g_wait_bits_hook = NULL;
    g_cand_wait_mode = 0;
}

/* ignore_leave 只在确实已关联时置位：未关联不得吞掉下一次 ASSOC_LEAVE。 */
static void test_ignore_leave_only_when_associated(void)
{
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    prepare_connected_idle();
    CHECK(s_associated, "precondition: associated");

    /* 已关联：restore_old 置 ignore_leave=true，下一次 ASSOC_LEAVE 被忽略。 */
    s_cand_active = true;
    s_cand_has_old = true;
    s_cand_same_as_old = false;
    s_cand_associated = false;
    s_cand_fail_auth = false;
    snprintf(s_cand_old_ssid, sizeof s_cand_old_ssid, "%s", "OldSSID");
    snprintf(s_cand_old_pwd, sizeof s_cand_old_pwd, "%s", "oldpass");
    s_ignore_leave_event = false;
    s_retry_count = 0;
    int connect_before = g_connect_calls;
    wifi_candidate_restore_old();
    CHECK(s_ignore_leave_event, "associated restore_old must arm ignore_leave");
    CHECK(g_connect_calls == connect_before + 1, "restore_old reconnects old config");
    simulate_disconnect_reason(WIFI_REASON_ASSOC_LEAVE);
    CHECK(!s_ignore_leave_event, "ignore_leave consumed by next ASSOC_LEAVE");
    CHECK(s_retry_count == 0, "ignored ASSOC_LEAVE must not enter retry ladder");
    CHECK(!g_timer_running, "ignored ASSOC_LEAVE must not arm reconnect timer");

    /* 未关联（有旧凭据）：restore_old 不得置 ignore_leave，ASSOC_LEAVE 走普通重连。 */
    s_associated = false;
    cancel_reconnect_timer();
    s_cand_active = true;
    s_cand_has_old = true;
    s_cand_same_as_old = false;
    s_ignore_leave_event = false;
    s_retry_count = 0;
    snprintf(s_cand_old_ssid, sizeof s_cand_old_ssid, "%s", "OldSSID");
    snprintf(s_cand_old_pwd, sizeof s_cand_old_pwd, "%s", "oldpass");
    wifi_candidate_restore_old();
    CHECK(!s_ignore_leave_event, "unassociated restore_old must NOT arm ignore_leave");
    simulate_disconnect_reason(WIFI_REASON_ASSOC_LEAVE);
    CHECK(s_retry_count == 1, "unassociated ASSOC_LEAVE must be handled as normal disconnect");
    CHECK(g_timer_running, "normal disconnect arms reconnect timer");

    /* 未关联且无旧凭据：restore_old 不置 ignore_leave，回待配网空闲不重连。 */
    s_associated = false;
    cancel_reconnect_timer();
    s_cand_active = true;
    s_cand_has_old = false;
    s_cand_same_as_old = false;
    s_ignore_leave_event = false;
    s_retry_count = 0;
    s_no_credentials = false;
    s_sta_connect_enabled = true;
    connect_before = g_connect_calls;
    wifi_candidate_restore_old();
    CHECK(!s_ignore_leave_event, "no-old restore_old must not arm ignore_leave");
    CHECK(s_no_credentials && !s_sta_connect_enabled,
          "no-old restore_old enters STA idle state");
    simulate_disconnect_reason(WIFI_REASON_ASSOC_LEAVE);
    CHECK(wifi_mgr_get_state() == WIFI_MGR_DISCONNECTED,
          "unprovisioned leave must stay DISCONNECTED");
    CHECK(!g_timer_running, "unprovisioned leave must not arm reconnect timer");
    CHECK(g_connect_calls == connect_before, "unprovisioned leave must not reconnect");
}

/* 未配置设备候选 abort 后 STA 保持空闲：不挂定时器、不因断开事件或残留回调重连。 */
static void test_unprovisioned_abort_stays_idle(void)
{
    test_nvs_clear();
    cancel_reconnect_timer();
    s_retry_count = 0;
    s_cand_active = false;
    s_no_credentials = false;
    s_sta_connect_enabled = true;
    s_associated = false;
    s_ignore_leave_event = false;

    int connect_before = g_connect_calls;
    g_wait_bits_hook = candidate_wait_hook;
    g_cand_wait_mode = 1;
    wifi_mgr_candidate_result_t r = wifi_mgr_candidate_connect("OnlySSID", "pass");
    CHECK(r == WIFI_MGR_CAND_OK, "unprovisioned candidate connect ok");
    wifi_mgr_candidate_abort();
    CHECK(!wifi_mgr_is_connected(), "abort without old creds leaves STA idle");
    CHECK(!g_timer_running && !s_reconnect_armed,
          "abort without old creds must not arm reconnect timer");
    CHECK(g_connect_calls == connect_before + 1,
          "only the candidate attempt may call esp_wifi_connect");

    /* 之后任何断开事件（非 ASSOC_LEAVE）都不得触发自动重连。 */
    simulate_disconnect_reason(WIFI_REASON_BEACON_TIMEOUT);
    CHECK(wifi_mgr_get_state() == WIFI_MGR_DISCONNECTED,
          "unprovisioned disconnect stays DISCONNECTED");
    CHECK(!g_timer_running && !s_reconnect_armed,
          "unprovisioned STA must not arm reconnect timer");
    test_fire_reconnect_timer();
    CHECK(g_connect_calls == connect_before + 1,
          "unprovisioned STA must not reconnect on stale timer callback");

    g_wait_bits_hook = NULL;
    g_cand_wait_mode = 0;
}

/* 存储 RAM 切换失败：候选连接 fail-closed 返回 STORAGE_UNSAFE 且不调用 set_config。 */
static void test_candidate_storage_unsafe_fail_closed(void)
{
    test_nvs_clear();
    test_nvs_set_old_creds("OldSSID", "oldpass");
    g_set_storage_err = ESP_FAIL;
    g_wifi_storage = WIFI_STORAGE_FLASH;
    int storage_calls_before = g_set_storage_calls;
    wifi_mgr_init();
    CHECK(g_set_storage_calls == storage_calls_before + 1,
          "re-init attempts storage switch once");
    CHECK(g_wifi_storage == WIFI_STORAGE_FLASH,
          "storage remains FLASH when set_storage fails");
    CHECK(!s_storage_ram_ok, "storage RAM failure must be recorded");

    int setcfg_before = g_set_config_calls;
    int connect_before = g_connect_calls;
    wifi_mgr_candidate_result_t r = wifi_mgr_candidate_connect("NewSSID", "newpass");
    CHECK(r == WIFI_MGR_CAND_STORAGE_UNSAFE,
          "candidate must fail closed with STORAGE_UNSAFE when storage is not RAM");
    CHECK(g_set_config_calls == setcfg_before,
          "STORAGE_UNSAFE must not call esp_wifi_set_config");
    CHECK(g_connect_calls == connect_before,
          "STORAGE_UNSAFE must not call esp_wifi_connect");
    CHECK(wifi_mgr_candidate_connect("", "pass") == WIFI_MGR_CAND_INVALID_PARAM,
          "param validation still happens before storage check");
    CHECK(wifi_mgr_candidate_connect(NULL, "pass") == WIFI_MGR_CAND_INVALID_PARAM,
          "NULL ssid still INVALID_PARAM");
    g_set_storage_err = ESP_OK;
}

/* =====================================================================
 * Tests
 * ===================================================================== */
static void test_rssi_when_disconnected_initially(void) {
    CHECK(wifi_mgr_get_state() == WIFI_MGR_DISCONNECTED,
          "initial state should be DISCONNECTED");
    CHECK(wifi_mgr_get_rssi_dbm() == 0,
          "disconnected: rssi must be 0 (no WiFi data)");
}

static void test_rssi_when_connected(void) {
    simulate_got_ip();
    CHECK(wifi_mgr_get_state() == WIFI_MGR_CONNECTED,
          "state should be CONNECTED after GOT_IP");

    g_stub_ap_err = ESP_OK;
    g_stub_ap_rssi = -55;
    CHECK(wifi_mgr_get_rssi_dbm() == -55, "connected: rssi -55 dBm");

    g_stub_ap_rssi = -92;
    CHECK(wifi_mgr_get_rssi_dbm() == -92, "connected: rssi -92 dBm");
}

static void test_rssi_when_ap_info_fails(void) {
    g_stub_ap_err = ESP_FAIL;
    CHECK(wifi_mgr_get_rssi_dbm() == 0,
          "esp_wifi_sta_get_ap_info failure: rssi must be 0");
    g_stub_ap_err = ESP_OK;
}

/* 断连后的状态与 RSSI。
 *
 * 2026-10-05 修正：原用例断言"重试耗尽后进入 WIFI_MGR_FAILED"，
 * **它把缺陷当成了契约**。
 *
 * 实际缺陷：wifi_mgr 在 10 次快速重试（10x5s=50s）后永久放弃，
 * WIFI_MGR_FAILED 无人恢复，设备从此彻底脱网 —— 实测固件仍运行
 * （uptime 涨到 1600s+）但 ping 100% 丢包、ARP 无表项（L2 都不在），
 * 只能人工断电。对远程节点来说这比崩溃重启更糟（崩溃至少会重新入网）。
 *
 * 修复后：快速阶段用完转慢速（30s）**无限**重试，永不永久放弃。
 * 因此本用例现在断言的是"仍然在重试"，而不是"放弃了"。 */
static void test_rssi_after_disconnect(void) {
    /* 打满快速重试阶段（WIFI_FAST_RETRY_LIMIT = 10）并越过它。 */
    for (int i = 0; i < 12; i++) simulate_disconnect_reason(8);

    /* 关键断言：越过快速阶段后**不得**停在 WIFI_MGR_FAILED。
     * 修复前这里是 FAILED（永久放弃）；修复后应停在 CONNECTING（仍在重试）。 */
    CHECK(wifi_mgr_get_state() != WIFI_MGR_FAILED,
          "must NOT permanently give up after fast retries are exhausted "
          "(device became unreachable for 26 min on 2026-10-05: ping 100% loss, "
          "no ARP entry, firmware still running)");
    CHECK(wifi_mgr_get_state() == WIFI_MGR_CONNECTING,
          "state should be CONNECTING while slow retries continue");

    CHECK(wifi_mgr_get_rssi_dbm() == 0,
          "after disconnect: rssi must be 0");
}

/* 静默失联探针（2026-10-05）。
 *
 * 现场：设备 uptime 525s 正常运行，但服务端 ping 100% 丢包、ARP 无表项，
 * 串口里**0 条 WiFi 事件**（WIFI_EVENT_STA_DISCONNECTED 从未触发）。
 * 没有事件就没有重试，所以事件驱动的重连阶梯永远不会启动。
 *
 * 本用例构造"驱动自述 CONNECTED，但 esp_wifi_sta_get_ap_info() 持续失败"的
 * 静默失联场景，断言探针最终会强制重新关联。
 *
 * 关键点：修复前这个场景下什么都不会发生（没有事件可等），
 * 所以这条用例在修复前必然红。 */
static void test_liveness_detects_silent_link_loss(void) {
    /* 先进入"已连接"状态（复用既有的 GOT_IP 事件模拟）。 */
    simulate_got_ip();
    CHECK(wifi_mgr_is_connected(), "precondition: must be CONNECTED");

    const int connects_before = g_connect_calls;
    const int disconnects_before = g_disconnect_calls;

    /* 制造静默失联：驱动仍报 CONNECTED，但拿不到 AP 信息。 */
    g_stub_ap_err = ESP_FAIL;

    /* 推进假时钟，逐次调用探针。
     * 探针节流 5s、持续失败阈值 60s，所以需要推进 >60s 才会动手。
     * 这里推 15 次 x 6s = 90s，稳稳越过阈值。 */
    for (int i = 0; i < 15; i++) {
        g_test_time_us += 6 * 1000 * 1000; /* 每次推进 6s，越过 5s 节流 */
        /* app_network_ok=false 模拟"WiFi 自述已连接但应用层不通"。 */
        (void)wifi_mgr_check_liveness(false);
    }

    /* 断言：必须已经强制断连并重新关联。 */
    CHECK(g_disconnect_calls > disconnects_before,
          "silent link loss must trigger a forced esp_wifi_disconnect() "
          "(driver reported CONNECTED but AP info was unavailable; on 2026-10-05 this "
          "left the device unreachable for 26 min with zero WiFi events)");
    CHECK(g_connect_calls > connects_before,
          "silent link loss must trigger re-association (esp_wifi_connect())");

    g_stub_ap_err = ESP_OK;
}

/* 反向对照：链路正常时探针**不得**动它。
 * 防"把正确行为当缺陷修" —— 探针误判会打断正常连接。 */
static void test_liveness_does_not_disturb_healthy_link(void) {
    simulate_got_ip();
    const int disconnects_before = g_disconnect_calls;

    g_stub_ap_err = ESP_OK; /* AP 信息可得 => 链路正常 */
    for (int i = 0; i < 10; i++) {
        g_test_time_us += 6 * 1000 * 1000;
        (void)wifi_mgr_check_liveness(true); /* 应用层也健康 */
    }

    CHECK(g_disconnect_calls == disconnects_before,
          "healthy link must NOT be disturbed by the liveness probe");
    CHECK(wifi_mgr_is_connected(), "healthy link must stay CONNECTED");
}

int main(void) {
    wifi_mgr_init();
    CHECK(g_wifi_handler != NULL, "wifi event handler must be registered");
    CHECK(g_set_storage_calls == 1,
          "wifi_mgr_init must call esp_wifi_set_storage exactly once");
    CHECK(g_set_storage_after_init == 1,
          "esp_wifi_set_storage must be called after esp_wifi_init");
    CHECK(g_wifi_storage == WIFI_STORAGE_RAM,
          "WiFi storage must be WIFI_STORAGE_RAM (candidate validation must not persist)");
    CHECK(g_timer_create_calls == 1 && s_reconnect_timer != NULL,
          "wifi_mgr_init must create the one-shot reconnect timer");

    test_rssi_when_disconnected_initially();
    test_rssi_when_connected();
    test_rssi_when_ap_info_fails();
    test_rssi_after_disconnect();
    test_liveness_detects_silent_link_loss();
    test_liveness_does_not_disturb_healthy_link();
    test_disconnect_reconnect_is_timer_driven();
    test_candidate_start_cancels_pending_reconnect();
    test_ignore_leave_only_when_associated();
    test_unprovisioned_abort_stays_idle();
    test_candidate_wifi_validation();
    /* 破坏性用例放最后：重新 init 且让 set_storage 失败，s_storage_ram_ok 保持 false。 */
    test_candidate_storage_unsafe_fail_closed();

    if (g_failures > 0) {
        fprintf(stderr, "\nwifi_mgr_rssi_tests: %d FAILURES\n", g_failures);
        return 1;
    }
    puts("wifi_mgr_rssi_tests: all tests passed");
    return 0;
}
