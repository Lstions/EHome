/*
 * device_provisioning_tests.c — 蓝牙配网内层 TLV 解析 / 校验 / 顺序落盘
 *
 * 被测：components/device_provisioning/device_provisioning.c（+ 真实 link_cfg_codec /
 * frame_codec）。验证字段边界、缺/重复/未知字段拒绝、ble_auth_key 必填规则、
 * 落盘顺序 wifi→link_cfg→link_psk→ble_auth、失败不重启且可重试。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "device_provisioning.h"
#include "frame_codec.h"
#include "link_cfg.h"

static int g_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* ── TLV 构造（frame_encoder_init_sub，无类型字节）── */
typedef struct {
    bool with_ssid, with_pwd, with_host, with_port, with_psk, with_key;
    const char *ssid, *pwd, *host;
    uint16_t port;
    uint8_t psk[32];
    uint8_t key[16];
    bool pad_ssid_33;   /* 超长 SSID 用例 */
    bool bad_psk_len;
    bool wrong_wire_ssid;
    bool duplicate_port;
    bool unknown_field;
} tlv_spec_t;

static void spec_default(tlv_spec_t *s)
{
    memset(s, 0, sizeof *s);
    s->with_ssid = s->with_pwd = s->with_host = s->with_port = s->with_psk = true;
    s->with_key = true;
    s->ssid = "HomeWiFi";
    s->pwd = "password123";
    s->host = "collector.example.com";
    s->port = 8443;
    for (size_t i = 0; i < 32; i++) s->psk[i] = (uint8_t)(0x10 + i);
    for (size_t i = 0; i < 16; i++) s->key[i] = (uint8_t)(0x80 + i);
}

static size_t build_tlv(const tlv_spec_t *s, uint8_t *buf, size_t cap)
{
    frame_encoder_t enc;
    frame_encoder_init_sub(&enc, buf, cap);
    if (s->with_ssid) {
        if (s->wrong_wire_ssid) {
            (void)frame_encode_varint(&enc, DEVICE_PROV_FIELD_WIFI_SSID, 5);
        } else if (s->pad_ssid_33) {
            char ssid33[34];
            memset(ssid33, 'a', 33);
            ssid33[33] = '\0';
            (void)frame_encode_string(&enc, DEVICE_PROV_FIELD_WIFI_SSID, ssid33);
        } else {
            (void)frame_encode_string(&enc, DEVICE_PROV_FIELD_WIFI_SSID, s->ssid);
        }
    }
    if (s->with_pwd) {
        (void)frame_encode_string(&enc, DEVICE_PROV_FIELD_WIFI_PASSWORD, s->pwd);
    }
    if (s->with_host) {
        (void)frame_encode_string(&enc, DEVICE_PROV_FIELD_LINK_HOST, s->host);
    }
    if (s->with_port) {
        (void)frame_encode_varint(&enc, DEVICE_PROV_FIELD_LINK_PORT, s->port);
        if (s->duplicate_port) {
            (void)frame_encode_varint(&enc, DEVICE_PROV_FIELD_LINK_PORT, s->port);
        }
    }
    if (s->with_psk) {
        size_t len = s->bad_psk_len ? 31 : 32;
        (void)frame_encode_bytes(&enc, DEVICE_PROV_FIELD_LINK_PSK, s->psk, len);
    }
    if (s->with_key) {
        (void)frame_encode_bytes(&enc, DEVICE_PROV_FIELD_BLE_AUTH_KEY, s->key, 16);
    }
    if (s->unknown_field) {
        (void)frame_encode_varint(&enc, 16, 1);
    }
    return frame_encoder_size(&enc);
}

static void test_parse_tlv(void)
{
    uint8_t buf[256];
    tlv_spec_t spec;
    device_provisioning_request_t req;

    spec_default(&spec);
    size_t len = build_tlv(&spec, buf, sizeof buf);
    memset(&req, 0xAA, sizeof req);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_OK, "valid TLV parse");
    CHECK(strcmp(req.wifi_ssid, spec.ssid) == 0, "ssid parsed");
    CHECK(strcmp(req.wifi_password, spec.pwd) == 0, "password parsed");
    CHECK(strcmp(req.link_host, spec.host) == 0, "host parsed");
    CHECK(req.link_port == spec.port, "port parsed");
    CHECK(memcmp(req.link_psk, spec.psk, 32) == 0, "psk parsed");
    CHECK(req.has_ble_auth_key && memcmp(req.ble_auth_key, spec.key, 16) == 0,
          "ble_auth_key parsed + has flag");
    CHECK(device_provisioning_validate(&req, true) == ESP_OK, "valid unprovisioned request");

    /* 空密码（开放网络）+ 省略 field15（已配置态可选） */
    spec_default(&spec);
    spec.pwd = "";
    spec.with_key = false;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_OK, "parse without key/pwd");
    CHECK(req.wifi_password[0] == '\0', "empty password parsed");
    CHECK(!req.has_ble_auth_key, "has_ble_auth_key=false when field15 absent");
    CHECK(device_provisioning_validate(&req, false) == ESP_OK, "configured request valid");
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "unprovisioned requires ble_auth_key");

    /* 缺必需字段 */
    spec_default(&spec);
    spec.with_ssid = false;
    len = build_tlv(&spec, buf, sizeof buf);
    memset(&req, 0xAA, sizeof req);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "missing ssid rejected");
    CHECK(req.wifi_ssid[0] == '\0' && req.has_ble_auth_key == false,
          "failed parse clears out");

    spec_default(&spec); spec.with_pwd = false;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "missing password rejected");
    spec_default(&spec); spec.with_host = false;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "missing host rejected");
    spec_default(&spec); spec.with_port = false;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "missing port rejected");
    spec_default(&spec); spec.with_psk = false;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "missing psk rejected");

    /* 长度/范围边界 */
    spec_default(&spec); spec.pad_ssid_33 = true;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "33B ssid rejected");
    spec_default(&spec); spec.ssid = "";
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "empty ssid rejected");
    spec_default(&spec); spec.port = 0;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "port 0 rejected");
    spec_default(&spec); spec.port = 65535;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_OK &&
          req.link_port == 65535, "port 65535 accepted");
    spec_default(&spec); spec.bad_psk_len = true;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "31B psk rejected");

    /* 重复字段 / 未知字段 / 错 wire type */
    spec_default(&spec); spec.duplicate_port = true;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "duplicate field rejected");
    spec_default(&spec); spec.unknown_field = true;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "unknown field rejected");
    spec_default(&spec); spec.wrong_wire_ssid = true;
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len, &req) == ESP_ERR_INVALID_ARG,
          "wrong wire type rejected");

    /* 入参非法 / 截断 */
    CHECK(device_provisioning_parse_tlv(NULL, 10, &req) == ESP_ERR_INVALID_ARG,
          "NULL tlv rejected");
    CHECK(device_provisioning_parse_tlv(buf, 0, &req) == ESP_ERR_INVALID_ARG,
          "empty tlv rejected");
    CHECK(device_provisioning_parse_tlv(buf, 1, NULL) == ESP_ERR_INVALID_ARG,
          "NULL out rejected");
    spec_default(&spec);
    len = build_tlv(&spec, buf, sizeof buf);
    CHECK(device_provisioning_parse_tlv(buf, len - 1, &req) == ESP_ERR_INVALID_ARG,
          "truncated TLV rejected");
}

static void test_validate(void)
{
    device_provisioning_request_t req;
    memset(&req, 0, sizeof req);
    strcpy(req.wifi_ssid, "HomeWiFi");
    strcpy(req.wifi_password, "password123");
    strcpy(req.link_host, "192.168.1.50");
    req.link_port = 8443;
    req.has_ble_auth_key = true;
    CHECK(device_provisioning_validate(&req, true) == ESP_OK, "base valid");

    /* SSID 边界：32 合法（满长无 NUL 预留，必须 NUL 结尾）；15 合法；33 超长 */
    char ssid32[33];
    memset(ssid32, 's', 32);
    ssid32[32] = '\0';
    strcpy(req.wifi_ssid, ssid32);
    CHECK(device_provisioning_validate(&req, true) == ESP_OK, "32B ssid valid");

    char ssid33[34];
    memset(ssid33, 's', 33);
    ssid33[33] = '\0';
    strcpy(req.wifi_ssid, ssid33);
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "33B ssid invalid");
    strcpy(req.wifi_ssid, "");

    /* 未 NUL 结尾的 ssid 必须拒绝 */
    memset(req.wifi_ssid, 'x', sizeof req.wifi_ssid);
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "ssid without NUL invalid");
    strcpy(req.wifi_ssid, "HomeWiFi");

    /* 密码：64 合法、65 超长、未 NUL 结尾拒绝 */
    char pwd64[65];
    memset(pwd64, 'p', 64);
    pwd64[64] = '\0';
    strcpy(req.wifi_password, pwd64);
    CHECK(device_provisioning_validate(&req, true) == ESP_OK, "64B password valid");
    char pwd65[66];
    memset(pwd65, 'p', 65);
    pwd65[65] = '\0';
    strcpy(req.wifi_password, pwd65);
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "65B password invalid");
    memset(req.wifi_password, 'p', sizeof req.wifi_password);
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "password without NUL invalid");
    req.wifi_password[0] = '\0';

    /* host/port 复用 link_cfg_validate */
    strcpy(req.link_host, "bad host");
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "invalid host rejected");
    strcpy(req.link_host, "256.1.1.1");
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "invalid IPv4 rejected");
    strcpy(req.link_host, "collector.example.com");
    req.link_port = 0;
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "port 0 rejected");
    req.link_port = 65535;
    CHECK(device_provisioning_validate(&req, true) == ESP_OK, "max port valid");
    memset(req.link_host, 'h', sizeof req.link_host);
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "host without NUL invalid");
    strcpy(req.link_host, "collector.example.com");

    /* ble_auth_key 必填规则 */
    req.has_ble_auth_key = false;
    CHECK(device_provisioning_validate(&req, false) == ESP_OK, "configured optional key");
    CHECK(device_provisioning_validate(&req, true) == ESP_ERR_INVALID_ARG,
          "unprovisioned requires key");
    CHECK(device_provisioning_validate(NULL, false) == ESP_ERR_INVALID_ARG,
          "NULL request rejected");
}

/* ── 候选校验回调桩（wifi/server 探针）── */
typedef struct {
    char seq[8];
    int seq_len;
    device_prov_error_t wifi_err;
    device_prov_error_t server_err;
    char ssid[33];
    char pwd[65];
    char host[64];
    uint16_t port;
    uint8_t psk[32];
    char node_id[41];
    int wifi_calls;
    int server_calls;
} probe_mock_t;

static probe_mock_t g_pr;

static device_prov_error_t pr_wifi(void *ctx, const char *ssid, const char *password)
{
    (void)ctx;
    g_pr.wifi_calls++;
    if (g_pr.seq_len < (int)sizeof g_pr.seq) g_pr.seq[g_pr.seq_len++] = 'W';
    snprintf(g_pr.ssid, sizeof g_pr.ssid, "%s", ssid);
    snprintf(g_pr.pwd, sizeof g_pr.pwd, "%s", password);
    return g_pr.wifi_err;
}

static device_prov_error_t pr_server(void *ctx, const char *host, uint16_t port,
                                     const uint8_t psk[DEVICE_PROVISIONING_PSK_LEN],
                                     const char *node_id)
{
    (void)ctx;
    g_pr.server_calls++;
    if (g_pr.seq_len < (int)sizeof g_pr.seq) g_pr.seq[g_pr.seq_len++] = 'S';
    snprintf(g_pr.host, sizeof g_pr.host, "%s", host);
    g_pr.port = port;
    memcpy(g_pr.psk, psk, 32);
    snprintf(g_pr.node_id, sizeof g_pr.node_id, "%s", node_id);
    return g_pr.server_err;
}

static device_provisioning_probe_t make_probe(void)
{
    device_provisioning_probe_t p = {
        .ctx = NULL,
        .wifi_validate = pr_wifi,
        .server_probe = pr_server,
    };
    return p;
}

static void make_req(device_provisioning_request_t *req)
{
    memset(req, 0, sizeof *req);
    strcpy(req->wifi_ssid, "HomeWiFi");
    strcpy(req->wifi_password, "password123");
    strcpy(req->link_host, "collector.example.com");
    req->link_port = 8443;
    for (size_t i = 0; i < 32; i++) req->link_psk[i] = (uint8_t)(0x10 + i);
    for (size_t i = 0; i < 16; i++) req->ble_auth_key[i] = (uint8_t)(0x80 + i);
    req->has_ble_auth_key = true;
}

static void test_error_code_strings(void)
{
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_OK), "ok") == 0, "ok string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_INVALID_PARAM),
                 "invalid_param") == 0, "invalid_param string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_WIFI_AUTH_FAILED),
                 "wifi_auth_failed") == 0, "wifi_auth_failed string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_WIFI_CONNECT_TIMEOUT),
                 "wifi_connect_timeout") == 0, "wifi_connect_timeout string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_WIFI_NO_IP),
                 "wifi_no_ip") == 0, "wifi_no_ip string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_SERVER_UNREACHABLE),
                 "server_unreachable") == 0, "server_unreachable string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_SERVER_TLS_FAILED),
                 "server_tls_failed") == 0, "server_tls_failed string");
    CHECK(strcmp(device_provisioning_error_code(DEVICE_PROV_ERR_APPLY_FAILED),
                 "apply_failed") == 0, "apply_failed string");
}

static void test_candidate_validation(void)
{
    device_provisioning_request_t req;
    make_req(&req);
    device_provisioning_probe_t probe = make_probe();

    /* 格式非法：invalid_param 且不调用任何候选回调 */
    strcpy(req.link_host, "bad host");
    memset(&g_pr, 0, sizeof g_pr);
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", &probe) ==
              DEVICE_PROV_ERR_INVALID_PARAM,
          "invalid host -> INVALID_PARAM");
    CHECK(g_pr.wifi_calls == 0 && g_pr.server_calls == 0,
          "format failure must not call wifi/server probes");

    make_req(&req);
    req.has_ble_auth_key = false;
    memset(&g_pr, 0, sizeof g_pr);
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", &probe) ==
              DEVICE_PROV_ERR_INVALID_PARAM,
          "unprovisioned missing ble_auth_key -> INVALID_PARAM");
    CHECK(g_pr.wifi_calls == 0 && g_pr.server_calls == 0,
          "key missing must not call probes");
    req.has_ble_auth_key = true;

    /* WiFi 各类失败：返回对应错误码，且不进入服务器探针 */
    const device_prov_error_t wifi_errs[] = {
        DEVICE_PROV_ERR_WIFI_AUTH_FAILED,
        DEVICE_PROV_ERR_WIFI_CONNECT_TIMEOUT,
        DEVICE_PROV_ERR_WIFI_NO_IP,
    };
    for (size_t i = 0; i < sizeof wifi_errs / sizeof wifi_errs[0]; i++) {
        memset(&g_pr, 0, sizeof g_pr);
        g_pr.wifi_err = wifi_errs[i];
        device_prov_error_t r = device_provisioning_validate_candidate(
            &req, true, "NODE1", &probe);
        CHECK(r == wifi_errs[i], "wifi error %d propagated (got %d)",
              (int)wifi_errs[i], (int)r);
        CHECK(g_pr.seq_len == 1 && g_pr.seq[0] == 'W', "wifi failure stops before server");
        CHECK(g_pr.server_calls == 0, "server probe must not run after wifi failure");
        CHECK(strcmp(g_pr.ssid, req.wifi_ssid) == 0 &&
              strcmp(g_pr.pwd, req.wifi_password) == 0, "wifi callback args");
    }

    /* WiFi 成功 + 服务器失败：顺序 W→S，返回 server_* */
    memset(&g_pr, 0, sizeof g_pr);
    g_pr.server_err = DEVICE_PROV_ERR_SERVER_UNREACHABLE;
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", &probe) ==
              DEVICE_PROV_ERR_SERVER_UNREACHABLE,
          "server unreachable propagated");
    CHECK(g_pr.seq_len == 2 && memcmp(g_pr.seq, "WS", 2) == 0 &&
          g_pr.wifi_calls == 1 && g_pr.server_calls == 1,
          "candidate order wifi -> server");
    CHECK(strcmp(g_pr.host, req.link_host) == 0 && g_pr.port == req.link_port &&
          memcmp(g_pr.psk, req.link_psk, 32) == 0 &&
          strcmp(g_pr.node_id, "NODE1") == 0,
          "server probe args (host/port/psk/node_id)");

    memset(&g_pr, 0, sizeof g_pr);
    g_pr.server_err = DEVICE_PROV_ERR_SERVER_TLS_FAILED;
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", &probe) ==
              DEVICE_PROV_ERR_SERVER_TLS_FAILED,
          "server tls failed propagated");

    /* 全通过 */
    memset(&g_pr, 0, sizeof g_pr);
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", &probe) ==
              DEVICE_PROV_OK,
          "candidate validation success");
    CHECK(g_pr.seq_len == 2 && memcmp(g_pr.seq, "WS", 2) == 0,
          "success order wifi -> server");

    /* 缺 probe / node_id / 回调 */
    memset(&g_pr, 0, sizeof g_pr);
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", NULL) !=
              DEVICE_PROV_OK,
          "NULL probe rejected");
    CHECK(device_provisioning_validate_candidate(&req, true, NULL, &probe) !=
              DEVICE_PROV_OK,
          "NULL node_id rejected");
    device_provisioning_probe_t bad = probe;
    bad.server_probe = NULL;
    CHECK(device_provisioning_validate_candidate(&req, true, "NODE1", &bad) !=
              DEVICE_PROV_OK,
          "missing server_probe rejected");
    CHECK(device_provisioning_validate_candidate(NULL, true, "NODE1", &probe) ==
              DEVICE_PROV_ERR_INVALID_PARAM,
          "NULL request -> INVALID_PARAM");
}

/* ── 落盘回调桩：记录顺序/参数/失败注入 ── */
#define SEQ_MAX 8
typedef struct {
    char seq[SEQ_MAX];
    int seq_len;
    int fail_at;            /* 第几次调用失败（0=不失败；1=wifi,2=link,3=psk,4=ble,5=hot） */
    esp_err_t fail_err;
    char ssid[33];
    char pwd[65];
    char host[64];
    uint16_t port;
    uint8_t psk[32];
    uint8_t key[16];
    int wifi_calls, link_calls, psk_calls, key_calls, hot_calls;
} backend_mock_t;

static backend_mock_t g_be;

static bool be_fail(int idx)
{
    return g_be.fail_at == idx;
}

static esp_err_t be_wifi(void *ctx, const char *ssid, const char *password)
{
    (void)ctx;
    g_be.wifi_calls++;
    if (g_be.seq_len < SEQ_MAX) g_be.seq[g_be.seq_len++] = 'W';
    snprintf(g_be.ssid, sizeof g_be.ssid, "%s", ssid);
    snprintf(g_be.pwd, sizeof g_be.pwd, "%s", password);
    return be_fail(1) ? g_be.fail_err : ESP_OK;
}

static esp_err_t be_link(void *ctx, const link_cfg_t *cfg)
{
    (void)ctx;
    g_be.link_calls++;
    if (g_be.seq_len < SEQ_MAX) g_be.seq[g_be.seq_len++] = 'L';
    snprintf(g_be.host, sizeof g_be.host, "%s", cfg->host);
    g_be.port = cfg->port;
    return be_fail(2) ? g_be.fail_err : ESP_OK;
}

static esp_err_t be_psk(void *ctx, const uint8_t key[32])
{
    (void)ctx;
    g_be.psk_calls++;
    if (g_be.seq_len < SEQ_MAX) g_be.seq[g_be.seq_len++] = 'P';
    memcpy(g_be.psk, key, 32);
    return be_fail(3) ? g_be.fail_err : ESP_OK;
}

static esp_err_t be_key(void *ctx, const uint8_t key[16])
{
    (void)ctx;
    g_be.key_calls++;
    if (g_be.seq_len < SEQ_MAX) g_be.seq[g_be.seq_len++] = 'B';
    memcpy(g_be.key, key, 16);
    return be_fail(4) ? g_be.fail_err : ESP_OK;
}

static esp_err_t be_hot(void *ctx)
{
    (void)ctx;
    g_be.hot_calls++;
    if (g_be.seq_len < SEQ_MAX) g_be.seq[g_be.seq_len++] = 'H';
    return be_fail(5) ? g_be.fail_err : ESP_OK;
}

static device_provisioning_backend_t make_backend(void)
{
    device_provisioning_backend_t b = {
        .ctx = NULL,
        .wifi_save = be_wifi,
        .link_cfg_save = be_link,
        .link_psk_store = be_psk,
        .ble_auth_key_store = be_key,
        .hot_apply = be_hot,
    };
    return b;
}

static void test_apply_live_order_and_failures(void)
{
    device_provisioning_request_t req;
    make_req(&req);
    device_provisioning_backend_t be = make_backend();
    bool applied = true, reboot = true;

    memset(&g_be, 0, sizeof g_be);
    CHECK(device_provisioning_apply_live(&req, &be, true, &applied, &reboot) ==
              DEVICE_PROV_OK,
          "apply_live success");
    CHECK(applied && !reboot, "success sets applied=1, reboot_required=0 (hot apply)");
    CHECK(g_be.seq_len == 5 && memcmp(g_be.seq, "WLPBH", 5) == 0,
          "order must be wifi->link_cfg->link_psk->ble_auth->hot (got %.*s)",
          g_be.seq_len, g_be.seq);
    CHECK(g_be.hot_calls == 1, "hot_apply callback called");
    CHECK(strcmp(g_be.ssid, req.wifi_ssid) == 0 && strcmp(g_be.pwd, req.wifi_password) == 0,
          "wifi callback params");
    CHECK(strcmp(g_be.host, req.link_host) == 0 && g_be.port == req.link_port,
          "link_cfg callback params");
    CHECK(memcmp(g_be.psk, req.link_psk, 32) == 0, "psk callback key");
    CHECK(memcmp(g_be.key, req.ble_auth_key, 16) == 0, "ble key callback key");

    /* 已配置态省略 ble_auth_key：跳过最后一次写，热生效仍执行 */
    req.has_ble_auth_key = false;
    memset(&g_be, 0, sizeof g_be);
    applied = false; reboot = true;
    CHECK(device_provisioning_apply_live(&req, &be, false, &applied, &reboot) ==
              DEVICE_PROV_OK,
          "apply configured without key");
    CHECK(applied && !reboot, "configured apply_live sets applied=1/reboot=0");
    CHECK(g_be.seq_len == 4 && memcmp(g_be.seq, "WLPH", 4) == 0,
          "no ble_auth write when field15 absent (got %.*s)", g_be.seq_len, g_be.seq);
    CHECK(g_be.key_calls == 0, "ble_auth callback must not run");
    req.has_ble_auth_key = true;

    /* 任一阶段失败（含 hot_apply）：返回 APPLY_FAILED、不置 applied/reboot、后续阶段不执行 */
    for (int fail_at = 1; fail_at <= 5; fail_at++) {
        memset(&g_be, 0, sizeof g_be);
        g_be.fail_at = fail_at;
        g_be.fail_err = (fail_at == 2) ? ESP_ERR_INVALID_ARG : ESP_FAIL;
        applied = true; reboot = true;
        device_prov_error_t err = device_provisioning_apply_live(
            &req, &be, true, &applied, &reboot);
        CHECK(err == DEVICE_PROV_ERR_APPLY_FAILED,
              "fail_at=%d maps to apply_failed (got %d)", fail_at, (int)err);
        CHECK(!applied && !reboot, "fail_at=%d must not set applied/reboot", fail_at);
        CHECK(g_be.seq_len == fail_at,
              "fail_at=%d stops at failing stage (len=%d)", fail_at, g_be.seq_len);
        CHECK(g_be.hot_calls == (fail_at == 5 ? 1 : 0),
              "hot_apply only called when reached");

        /* 重试：清除故障后可成功 */
        g_be.fail_at = 0;
        memset(g_be.seq, 0, sizeof g_be.seq);
        g_be.seq_len = 0;
        g_be.hot_calls = 0;
        applied = false; reboot = true;
        CHECK(device_provisioning_apply_live(&req, &be, true, &applied, &reboot) ==
                  DEVICE_PROV_OK,
              "retry after fail_at=%d succeeds", fail_at);
        CHECK(applied && !reboot && g_be.seq_len == 5,
              "retry runs full sequence with reboot=0");
    }

    /* 格式校验失败：INVALID_PARAM，不调用任何回调 */
    make_req(&req);
    strcpy(req.link_host, "bad host");
    memset(&g_be, 0, sizeof g_be);
    applied = true; reboot = true;
    CHECK(device_provisioning_apply_live(&req, &be, true, &applied, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM,
          "invalid host rejected before writes");
    CHECK(!applied && !reboot && g_be.seq_len == 0, "no callbacks on invalid request");

    /* 未配置态缺 ble_auth_key：INVALID_PARAM 且不落盘 */
    make_req(&req);
    req.has_ble_auth_key = false;
    memset(&g_be, 0, sizeof g_be);
    CHECK(device_provisioning_apply_live(&req, &be, true, &applied, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM,
          "unprovisioned without key rejected");
    CHECK(g_be.seq_len == 0, "no writes when require key missing");

    /* 参数非法 */
    make_req(&req);
    CHECK(device_provisioning_apply_live(NULL, &be, true, &applied, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM, "NULL req rejected");
    CHECK(device_provisioning_apply_live(&req, NULL, true, &applied, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM, "NULL backend rejected");
    CHECK(device_provisioning_apply_live(&req, &be, true, NULL, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM, "NULL applied rejected");
    CHECK(device_provisioning_apply_live(&req, &be, true, &applied, NULL) ==
              DEVICE_PROV_ERR_INVALID_PARAM, "NULL reboot rejected");
    device_provisioning_backend_t partial = be;
    partial.hot_apply = NULL;
    CHECK(device_provisioning_apply_live(&req, &partial, true, &applied, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM, "missing hot_apply callback rejected");
    partial = be;
    partial.ble_auth_key_store = NULL;
    CHECK(device_provisioning_apply_live(&req, &partial, true, &applied, &reboot) ==
              DEVICE_PROV_ERR_INVALID_PARAM, "missing backend callback rejected");
}

int main(void)
{
    test_parse_tlv();
    test_validate();
    test_error_code_strings();
    test_candidate_validation();
    test_apply_live_order_and_failures();
    if (g_failures != 0) {
        printf("device_provisioning_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("device_provisioning_tests: all passed\n");
    return 0;
}
