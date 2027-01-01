/* ble_proto_tests.c —— BLE 本地管理命令协议（方案 v0.2 §6.3 / §9.3）
 *
 * 被测对象：components/ble_service/ble_proto.c（+ ble_auth.c / ble_auth_simple.c
 * 做真实握手，+ frame_codec.c 做真实 TLV 编解码）。
 *
 * 覆盖：
 *   1. 鉴权门控：未认证时除 AUTH_HELLO/PROOF 外所有命令一律 unauthorized，
 *      且 **任何 ops 都不被调用**（用调用计数锁定，防止"先执行再鉴权"）；
 *   2. 握手：HELLO/PROOF 成功、错误密钥、无密钥、重放/重复 PROOF；
 *   3. 分片重组：20 B MTU（9 B 数据区）多片、乱序/偏移/版本/长度错误、
 *      新 FIRST 丢弃半条、超时、断开复位；
 *   4. 命令分发：GET_INFO/GET_STATUS/WIFI_SCAN/WIFI_SET/GET_LINK_CFG/
 *      SET_LINK_CFG/REBOOT/FACTORY_RESET 的字段号、状态码、错误码、
 *      参数校验与 ops 调用；
 *   5. 响应分片工具 ble_proto_frag_iter_*：FIRST/LAST/offset/seq/total 不变式。
 *   6. TX 固定槽池（R4.3 tx_pool.c）：取还/池满丢弃计数/非法与重复释放/
 *      断开 flush/重试期间持有/并发 acquire-release（pthread）。
 *
 * 所有"期望值"都从线上字节反解（frame_decoder），不信任实现内部结构。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#include "ble_proto.h"
#include "ble_auth.h"
#include "ble_test_crypto.h"
#include "esp_err.h"
#include "frame_codec.h"
#include "tx_pool.h"

static int s_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            s_failures++;                                                    \
        }                                                                    \
    } while (0)

/* ==================================================================== */
/* 测试用鉴权 provider（独立 HMAC 实现，见 ble_test_crypto.h）            */
/* ==================================================================== */

static const char *kNodeId = "TESTNODE01";
static const uint8_t kKey[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
static const uint8_t kClientNonce[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                          0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
static const uint8_t kDeviceNonce[16] = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
                                          0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f};

static uint8_t g_key[16];
static bool g_has_key = true;
static uint8_t g_random[16];
static int g_key_calls = 0;

static esp_err_t test_key_provider(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN],
                                   bool *has_key_out)
{
    (void)ctx;
    g_key_calls++;
    memcpy(key_out, g_key, BLE_AUTH_KEY_LEN);
    *has_key_out = g_has_key;
    return ESP_OK;
}

static esp_err_t test_hmac(void *ctx, const uint8_t *key, size_t key_len,
                           const uint8_t *msg, size_t msg_len,
                           uint8_t out[BLE_AUTH_HMAC_FULL_LEN])
{
    (void)ctx;
    tests_hmac_sha256(key, key_len, msg, msg_len, out);
    return ESP_OK;
}

static void test_random(void *ctx, uint8_t *buf, size_t len)
{
    (void)ctx;
    if (len <= sizeof g_random) {
        memcpy(buf, g_random, len);
    }
}

/* ==================================================================== */
/* mock ops                                                              */
/* ==================================================================== */

typedef struct {
    int total_calls;
    int info_calls, status_calls, scan_calls, wifi_set_calls;
    int link_get_calls, link_set_calls;
    int reboot_calls, factory_calls;
    int ota_begin_calls, ota_status_calls, ota_end_calls, ota_abort_calls;
    int ota_active_calls;
    int emit_count_at_reboot;
    int calls_at_emit; /* 最近一次 emit 时已发生的 ops 调用数（防先执行后鉴权） */

    esp_err_t info_err, status_err, scan_err, wifi_err, link_get_err, link_set_err;
    esp_err_t factory_err;
    esp_err_t ota_begin_err, ota_status_err, ota_end_err, ota_abort_err;

    char last_ssid[33];
    char last_password[65];
    char last_host[64];
    uint16_t last_port;
    bool applied;

    int scan_count;
    int status_link;
    int status_rssi;
    bool reboot_should_restart;

    bool     ota_active;
    uint64_t ota_total;
    uint8_t  ota_sha[32];
    bool     ota_version_present;
    char     ota_version[32];
    bool     ota_end_sha_present;
    uint8_t  ota_end_sha[32];
    char     ota_end_version[32];
    uint32_t ota_status_last_error;

    /* —— 蓝牙配网 0x16/0x17 —— */
    int      prov_key_exchange_calls, provision_calls, prov_reset_calls;
    esp_err_t prov_key_exchange_err, provision_err;
    uint8_t  server_pub[BLE_AUTH_PUBKEY_LEN];
    uint8_t  last_client_pub[BLE_AUTH_PUBKEY_LEN];
    size_t   last_client_pub_len;
    bool     provision_applied, provision_reboot;
    uint32_t prov_request_id;
    uint8_t  prov_iv[BLE_AUTH_GCM_IV_LEN];
    uint8_t  prov_ct[1024];
    size_t   prov_ct_len;
    bool     prov_authenticated;
    bool     prov_hmac_key_present;
    uint8_t  prov_hmac_key[BLE_AUTH_SESSION_KEY_LEN];
    const char *provision_error_code;
    uint32_t info_caps;
} mock_ops_t;

static mock_ops_t g_mock;

/* 前向声明：emit 回调在下方定义，mock 需要读取其计数。 */
static int s_emit_count;

/* 未配置态判定开关（回调始终非 NULL，默认 false 等价于旧 fail-closed）。 */
static bool g_unprovisioned;
static bool mock_device_unprovisioned(void *ctx)
{
    (void)ctx;
    return g_unprovisioned;
}

static void mock_reset(void)
{
    memset(&g_mock, 0, sizeof g_mock);
    g_mock.scan_count = 2;
    g_mock.status_link = 1;
    g_mock.status_rssi = -55;
    g_mock.ota_status_last_error = 4;
    g_mock.info_caps = 3;
    g_mock.provision_applied = true;
    g_mock.provision_reboot = true;
    for (size_t i = 0; i < BLE_AUTH_PUBKEY_LEN; i++) {
        g_mock.server_pub[i] = (uint8_t)(i == 0 ? 0x04 : i);
    }
}

static esp_err_t mock_info(void *ctx, ble_info_t *out)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->info_calls++;
    if (m->info_err != ESP_OK) {
        return m->info_err;
    }
    memset(out, 0, sizeof *out);
    snprintf(out->node_id, sizeof out->node_id, "%s", "NODE-INFO");
    snprintf(out->hw_model, sizeof out->hw_model, "%s", "S3P-N16");
    snprintf(out->fw_version, sizeof out->fw_version, "%s", "9.9.9");
    snprintf(out->hw_profile, sizeof out->hw_profile, "%s", "s3p-n16");
    snprintf(out->fw_elf_sha256, sizeof out->fw_elf_sha256, "%s",
             "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    out->uptime_sec = 12345;
    out->wifi_state = 2;
    out->link_state = 1;
    out->nvs_free_entries = 42;
    out->caps = m->info_caps;
    return ESP_OK;
}

static esp_err_t mock_status(void *ctx, ble_status_t *out)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->status_calls++;
    if (m->status_err != ESP_OK) {
        return m->status_err;
    }
    memset(out, 0, sizeof *out);
    out->free_heap = 1000;
    out->min_heap = 500;
    out->last_error = 3;
    out->wifi_rssi = m->status_rssi;
    out->link_connected = (uint8_t)m->status_link;
    return ESP_OK;
}

static esp_err_t mock_scan(void *ctx, ble_wifi_ap_t *out, size_t max_aps, size_t *count)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->scan_calls++;
    if (m->scan_err != ESP_OK) {
        return m->scan_err;
    }
    size_t n = (size_t)m->scan_count;
    if (n > max_aps) {
        n = max_aps;
    }
    for (size_t i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof out[i]);
        snprintf(out[i].ssid, sizeof out[i].ssid, "AP%u", (unsigned)i);
        out[i].rssi = -40 - (int32_t)i;
        out[i].authmode = (uint8_t)(i + 1);
    }
    *count = n;
    return ESP_OK;
}

static esp_err_t mock_wifi_set(void *ctx, const char *ssid, const char *password)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->wifi_set_calls++;
    snprintf(m->last_ssid, sizeof m->last_ssid, "%s", ssid);
    snprintf(m->last_password, sizeof m->last_password, "%s", password);
    return m->wifi_err;
}

static esp_err_t mock_link_get(void *ctx, ble_link_cfg_t *out)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->link_get_calls++;
    if (m->link_get_err != ESP_OK) {
        return m->link_get_err;
    }
    memset(out, 0, sizeof *out);
    snprintf(out->host, sizeof out->host, "%s", "collector.example.com");
    out->port = 8443;
    out->source = 1;
    return ESP_OK;
}

static esp_err_t mock_link_set(void *ctx, const char *host, uint16_t port, bool *applied)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->link_set_calls++;
    snprintf(m->last_host, sizeof m->last_host, "%s", host);
    m->last_port = port;
    *applied = m->applied;
    return m->link_set_err;
}

static void mock_reboot(void *ctx)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->reboot_calls++;
    m->emit_count_at_reboot = s_emit_count; /* 必须是 1：先回响应再重启 */
    m->reboot_should_restart = true;
}

static esp_err_t mock_factory_reset(void *ctx)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->factory_calls++;
    return m->factory_err;
}

static esp_err_t mock_ota_begin(void *ctx, uint64_t total_size,
                                const uint8_t sha256[32], const char *version,
                                ble_ota_begin_info_t *out)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->ota_begin_calls++;
    m->ota_total = total_size;
    memcpy(m->ota_sha, sha256, 32);
    m->ota_version_present = (version != NULL);
    if (version != NULL) {
        snprintf(m->ota_version, sizeof m->ota_version, "%s", version);
    } else {
        m->ota_version[0] = '\0';
    }
    if (m->ota_begin_err != ESP_OK) {
        return m->ota_begin_err;
    }
    if (out != NULL) {
        out->chunk_max = 249;
        out->window_bytes = 4096;
        out->max_image_size = 0x680000;
        out->partition_size = 0x680000;
    }
    return ESP_OK;
}

static esp_err_t mock_ota_status(void *ctx, ble_ota_status_info_t *out)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->ota_status_calls++;
    if (m->ota_status_err != ESP_OK) {
        return m->ota_status_err;
    }
    if (out != NULL) {
        out->state = 1;
        out->bytes_received = 1234;
        out->bytes_written = 1000;
        out->total_size = 5000;
        out->last_error = m->ota_status_last_error;
    }
    return ESP_OK;
}

static esp_err_t mock_ota_end(void *ctx, const uint8_t *sha256_opt,
                              ble_ota_end_info_t *out)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->ota_end_calls++;
    m->ota_end_sha_present = (sha256_opt != NULL);
    if (sha256_opt != NULL) {
        memcpy(m->ota_end_sha, sha256_opt, 32);
    }
    if (m->ota_end_err != ESP_OK) {
        return m->ota_end_err;
    }
    if (out != NULL) {
        memset(out, 0, sizeof *out);
        out->verified = 1;
        out->bytes = 5000;
        snprintf(out->version, sizeof out->version, "%s",
                 m->ota_end_version[0] ? m->ota_end_version : "2.10.0");
    }
    return ESP_OK;
}

static esp_err_t mock_ota_abort(void *ctx, bool *aborted)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->ota_abort_calls++;
    if (m->ota_abort_err != ESP_OK) {
        return m->ota_abort_err;
    }
    if (aborted != NULL) {
        *aborted = true;
    }
    return ESP_OK;
}

static bool mock_ota_active(void *ctx)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->ota_active_calls++;
    return m->ota_active;
}

static esp_err_t mock_prov_key_exchange(void *ctx, const uint8_t *client_pub,
                                        size_t client_pub_len,
                                        uint8_t *server_pub, size_t *server_pub_len)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->prov_key_exchange_calls++;
    m->last_client_pub_len = client_pub_len;
    if (client_pub != NULL && client_pub_len <= sizeof m->last_client_pub) {
        memcpy(m->last_client_pub, client_pub, client_pub_len);
    }
    if (m->prov_key_exchange_err != ESP_OK) {
        return m->prov_key_exchange_err;
    }
    if (server_pub == NULL || server_pub_len == NULL || *server_pub_len < BLE_AUTH_PUBKEY_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(server_pub, m->server_pub, BLE_AUTH_PUBKEY_LEN);
    *server_pub_len = BLE_AUTH_PUBKEY_LEN;
    return ESP_OK;
}

static esp_err_t mock_provision(void *ctx, uint32_t request_id,
                                const uint8_t iv[12],
                                const uint8_t *ciphertext, size_t ciphertext_len,
                                const uint8_t *hmac_session_key, bool authenticated,
                                bool *applied, bool *reboot_required,
                                const char **error_code)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->provision_calls++;
    m->prov_request_id = request_id;
    memcpy(m->prov_iv, iv, BLE_AUTH_GCM_IV_LEN);
    m->prov_ct_len = ciphertext_len;
    if (ciphertext_len <= sizeof m->prov_ct) {
        memcpy(m->prov_ct, ciphertext, ciphertext_len);
    }
    m->prov_authenticated = authenticated;
    m->prov_hmac_key_present = (hmac_session_key != NULL);
    if (hmac_session_key != NULL) {
        memcpy(m->prov_hmac_key, hmac_session_key, BLE_AUTH_SESSION_KEY_LEN);
    }
    if (error_code != NULL) {
        *error_code = m->provision_error_code;
    }
    if (m->provision_err != ESP_OK) {
        return m->provision_err;
    }
    if (applied != NULL) *applied = m->provision_applied;
    if (reboot_required != NULL) *reboot_required = m->provision_reboot;
    return ESP_OK;
}

static void mock_prov_session_reset(void *ctx)
{
    mock_ops_t *m = (mock_ops_t *)ctx;
    m->total_calls++;
    m->prov_reset_calls++;
}

static ble_proto_ops_t make_ops(void)
{
    ble_proto_ops_t ops;
    memset(&ops, 0, sizeof ops);
    ops.ctx = &g_mock;
    ops.wifi_scan = mock_scan;
    ops.wifi_set = mock_wifi_set;
    ops.link_cfg_get = mock_link_get;
    ops.link_cfg_set = mock_link_set;
    ops.info_get = mock_info;
    ops.status_get = mock_status;
    ops.reboot = mock_reboot;
    ops.factory_reset = mock_factory_reset;
    ops.ota_begin = mock_ota_begin;
    ops.ota_status = mock_ota_status;
    ops.ota_end = mock_ota_end;
    ops.ota_abort = mock_ota_abort;
    ops.ota_active = mock_ota_active;
    ops.prov_key_exchange = mock_prov_key_exchange;
    ops.provision = mock_provision;
    ops.prov_session_reset = mock_prov_session_reset;
    return ops;
}

/* ==================================================================== */
/* 全局 proto / 响应捕获                                                  */
/* ==================================================================== */

static ble_proto_t *g_proto;
static ble_auth_t *g_auth;
static uint32_t g_now = 1000;

static uint8_t s_rsp[4096];
static size_t s_rsp_len;
static int s_emit_count;
static int s_emit_calls_at_emit;

static void test_emit(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    s_emit_calls_at_emit = g_mock.total_calls;
    if (len > sizeof s_rsp) {
        CHECK(false, "response too large: %u", (unsigned)len);
        return;
    }
    memcpy(s_rsp, frame, len);
    s_rsp_len = len;
    s_emit_count++;
}

static ble_proto_t *make_proto(ble_auth_t *auth, const ble_proto_ops_t *ops,
                               uint32_t auth_timeout_ms, uint32_t reassembly_timeout_ms)
{
    ble_proto_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    if (ops != NULL) {
        cfg.ops = *ops;
    }
    cfg.auth = auth;
    cfg.emit = test_emit;
    cfg.emit_ctx = NULL;
    cfg.auth_timeout_ms = auth_timeout_ms;
    cfg.reassembly_timeout_ms = reassembly_timeout_ms;
    cfg.device_unprovisioned = mock_device_unprovisioned;
    cfg.device_unprovisioned_ctx = NULL;
    return ble_proto_create(&cfg);
}

static ble_auth_t *make_auth(const char *node_id)
{
    ble_auth_simple_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.node_id = node_id;
    cfg.key_provider = test_key_provider;
    cfg.hmac = test_hmac;
    cfg.random = test_random;
    return ble_auth_simple_create(&cfg);
}

static void setup_default(void)
{
    memcpy(g_key, kKey, sizeof g_key);
    g_has_key = true;
    memcpy(g_random, kDeviceNonce, sizeof g_random);
    g_key_calls = 0;
    g_now = 1000;
    g_unprovisioned = false;
    mock_reset();
    s_emit_count = 0;
    s_rsp_len = 0;
    s_emit_calls_at_emit = 0;

    g_auth = make_auth(kNodeId);
    ble_proto_ops_t ops = make_ops();
    g_proto = make_proto(g_auth, &ops, 0, 0);
    CHECK(g_auth != NULL, "auth create failed");
    CHECK(g_proto != NULL, "proto create failed");
}

static void teardown_default(void)
{
    ble_proto_destroy(g_proto);
    g_proto = NULL;
    ble_auth_simple_destroy(g_auth);
    g_auth = NULL;
}

/* ==================================================================== */
/* 请求编码 / 发送 / 响应解析                                             */
/* ==================================================================== */

static frame_encoder_t s_enc;
static uint8_t s_req[4096];

static void req_begin(uint8_t op, uint32_t req_id)
{
    memset(s_req, 0, sizeof s_req);
    frame_encoder_init(&s_enc, s_req, sizeof s_req, op);
    CHECK(frame_encode_varint(&s_enc, BLE_F_REQ_ID, req_id) == FRAME_OK,
          "encode req_id failed");
}

static void req_varint(uint8_t field, uint32_t v)
{
    CHECK(frame_encode_varint(&s_enc, field, v) == FRAME_OK, "encode varint %u", field);
}

static void req_bytes(uint8_t field, const void *data, size_t len)
{
    CHECK(frame_encode_bytes(&s_enc, field, (const uint8_t *)data, len) == FRAME_OK,
          "encode bytes %u len=%u", field, (unsigned)len);
}

static void req_string(uint8_t field, const char *s)
{
    CHECK(frame_encode_string(&s_enc, field, s) == FRAME_OK, "encode string %u", field);
}

static size_t req_len(void)
{
    return frame_encoder_size(&s_enc);
}

static void reset_rsp(void)
{
    s_emit_count = 0;
    s_rsp_len = 0;
    s_emit_calls_at_emit = 0;
}

/** 按 att_payload 分片发送当前 s_req；每次调用前清空响应捕获。 */
static void send_req_frag(uint16_t att_payload)
{
    size_t len = req_len();
    ble_proto_frag_iter_t it;
    ble_proto_frag_iter_init(&it, s_req, len, att_payload);
    uint8_t frag[600];
    size_t n;
    reset_rsp();
    while ((n = ble_proto_frag_iter_next(&it, frag, sizeof frag)) > 0) {
        ble_proto_tick(g_proto, g_now);
        CHECK(ble_proto_on_write(g_proto, frag, n) == ESP_OK,
              "on_write failed (frag len=%u)", (unsigned)n);
    }
}

static void send_req(void)
{
    send_req_frag(512); /* 单片：max_frag=504，覆盖绝大多数请求 */
}

static bool resp_varint(uint8_t field, uint32_t *out)
{
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, s_rsp, s_rsp_len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    while (frame_decoder_next(&dec, &f) == FRAME_OK) {
        if (f.field_num == field) {
            if (f.wire_type != WIRE_VARINT) {
                return false;
            }
            *out = (uint32_t)f.value.varint;
            return true;
        }
    }
    return false;
}

static bool resp_bytes(uint8_t field, const uint8_t **data, size_t *len)
{
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, s_rsp, s_rsp_len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    while (frame_decoder_next(&dec, &f) == FRAME_OK) {
        if (f.field_num == field) {
            if (f.wire_type != WIRE_LENGTH_DELIMITED) {
                return false;
            }
            *data = f.value.bytes.ptr;
            *len = f.value.bytes.len;
            return true;
        }
    }
    return false;
}

static const char *resp_error_str(uint8_t req_op)
{
    uint8_t field = (req_op == BLE_OP_AUTH_HELLO || req_op == BLE_OP_AUTH_PROOF)
                        ? BLE_F_AUTH_ERROR
                        : BLE_F_ERROR;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!resp_bytes(field, &data, &len)) {
        return "";
    }
    static char buf[64];
    size_t n = len < sizeof buf - 1 ? len : sizeof buf - 1;
    if (n > 0 && data != NULL) {
        memcpy(buf, data, n);
    }
    buf[n] = '\0';
    return buf;
}

static bool resp_is_ok(uint8_t req_op, uint32_t req_id)
{
    if (s_emit_count != 1 || s_rsp_len < 2) {
        CHECK(false, "expected exactly 1 response, got %d len=%u", s_emit_count,
              (unsigned)s_rsp_len);
        return false;
    }
    CHECK(s_rsp[0] == BLE_RSP_OP(req_op), "rsp op=0x%02x expected 0x%02x", s_rsp[0],
          BLE_RSP_OP(req_op));
    uint32_t rid = 0xFFFFFFFFu, st = 0xFFFFFFFFu;
    CHECK(resp_varint(BLE_F_REQ_ID, &rid) && rid == req_id, "rsp req_id=%u expected %u",
          (unsigned)rid, (unsigned)req_id);
    CHECK(resp_varint(BLE_F_STATUS, &st) && st == BLE_PROTO_STATUS_OK,
          "rsp status=%u expected OK", (unsigned)st);
    return s_rsp[0] == BLE_RSP_OP(req_op) && rid == req_id &&
           st == BLE_PROTO_STATUS_OK;
}

static void expect_ok(uint8_t req_op, uint32_t req_id)
{
    (void)resp_is_ok(req_op, req_id);
}

static void expect_err(uint8_t req_op, uint32_t req_id, const char *err)
{
    if (s_emit_count != 1 || s_rsp_len < 2) {
        CHECK(false, "expected exactly 1 error response, got %d len=%u", s_emit_count,
              (unsigned)s_rsp_len);
        return;
    }
    CHECK(s_rsp[0] == BLE_RSP_OP(req_op), "err rsp op=0x%02x expected 0x%02x", s_rsp[0],
          BLE_RSP_OP(req_op));
    uint32_t rid = 0xFFFFFFFFu, st = 0xFFFFFFFFu;
    CHECK(resp_varint(BLE_F_REQ_ID, &rid) && rid == req_id, "err rsp req_id=%u expected %u",
          (unsigned)rid, (unsigned)req_id);
    CHECK(resp_varint(BLE_F_STATUS, &st) && st == BLE_PROTO_STATUS_ERROR,
          "err rsp status=%u expected ERROR", (unsigned)st);
    const char *got = resp_error_str(req_op);
    CHECK(strcmp(got, err) == 0, "err rsp=%s expected %s", got, err);
}

/* ==================================================================== */
/* 握手 helper                                                           */
/* ==================================================================== */

static void compute_client_proof(const uint8_t *server_nonce, uint8_t out[16])
{
    uint8_t msg[128];
    size_t pos = 0;
    const char *tag = BLE_AUTH_DOMAIN_TAG;
    size_t tag_len = strlen(tag);
    memcpy(&msg[pos], tag, tag_len);
    pos += tag_len;
    size_t nid_len = strlen(kNodeId);
    memcpy(&msg[pos], kNodeId, nid_len);
    pos += nid_len;
    memcpy(&msg[pos], kClientNonce, 16);
    pos += 16;
    memcpy(&msg[pos], server_nonce, 16);
    pos += 16;
    uint8_t mac[32];
    tests_hmac_sha256(g_key, sizeof g_key, msg, pos, mac);
    memcpy(out, mac, 16);
}

static void compute_server_proof(const uint8_t *server_nonce, uint8_t out[16])
{
    uint8_t msg[128];
    size_t pos = 0;
    const char *tag = BLE_AUTH_DOMAIN_TAG;
    size_t tag_len = strlen(tag);
    memcpy(&msg[pos], tag, tag_len);
    pos += tag_len;
    size_t nid_len = strlen(kNodeId);
    memcpy(&msg[pos], kNodeId, nid_len);
    pos += nid_len;
    memcpy(&msg[pos], server_nonce, 16);
    pos += 16;
    memcpy(&msg[pos], kClientNonce, 16);
    pos += 16;
    uint8_t mac[32];
    tests_hmac_sha256(g_key, sizeof g_key, msg, pos, mac);
    memcpy(out, mac, 16);
}

/** 完成一次完整握手；成功返回 true。 */
static bool do_handshake(void)
{
    req_begin(BLE_OP_AUTH_HELLO, 1);
    req_bytes(2, kClientNonce, sizeof kClientNonce);
    send_req();
    if (!resp_is_ok(BLE_OP_AUTH_HELLO, 1)) {
        return false;
    }
    const uint8_t *server_nonce = NULL;
    size_t sn_len = 0;
    CHECK(resp_bytes(BLE_F_AUTH_DATA, &server_nonce, &sn_len) && sn_len == 16,
          "HELLO server nonce len=%u", (unsigned)sn_len);
    if (server_nonce == NULL || sn_len != 16) {
        return false;
    }
    uint8_t saved_nonce[16];
    memcpy(saved_nonce, server_nonce, 16);

    uint8_t proof[16];
    compute_client_proof(saved_nonce, proof);
    req_begin(BLE_OP_AUTH_PROOF, 2);
    req_bytes(2, proof, sizeof proof);
    send_req();
    if (!resp_is_ok(BLE_OP_AUTH_PROOF, 2)) {
        return false;
    }
    const uint8_t *server_proof = NULL;
    size_t sp_len = 0;
    CHECK(resp_bytes(BLE_F_AUTH_DATA, &server_proof, &sp_len) && sp_len == 16,
          "PROOF server proof len=%u", (unsigned)sp_len);
    uint8_t expect[16];
    compute_server_proof(saved_nonce, expect);
    if (server_proof != NULL && sp_len == 16) {
        CHECK(memcmp(server_proof, expect, 16) == 0, "server_proof mismatch");
    }
    CHECK(ble_proto_is_authenticated(g_proto), "not authenticated after handshake");
    return true;
}

/* ==================================================================== */
/* 测试：生命周期/入参                                                    */
/* ==================================================================== */

static void test_lifecycle(void)
{
    CHECK(ble_proto_create(NULL) == NULL, "create(NULL) must return NULL");
    ble_proto_destroy(NULL); /* 必须安全 */
    ble_proto_on_disconnect(NULL);
    ble_proto_tick(NULL, 1);
    CHECK(!ble_proto_is_authenticated(NULL), "NULL proto must not be authenticated");

    /* auth == NULL：所有命令都未认证（fail closed） */
    ble_proto_ops_t ops = make_ops();
    ble_proto_t *p = make_proto(NULL, &ops, 0, 0);
    CHECK(p != NULL, "proto with NULL auth should still create");
    CHECK(!ble_proto_is_authenticated(p), "NULL auth must not be authenticated");

    /* 直接 on_write 非法入参 */
    uint8_t small[4] = {1, 2, 3, 4};
    CHECK(ble_proto_on_write(p, small, sizeof small) == ESP_ERR_INVALID_ARG,
          "short fragment must be invalid arg");
    CHECK(ble_proto_on_write(p, NULL, 8) == ESP_ERR_INVALID_ARG,
          "NULL data must be invalid arg");
    CHECK(ble_proto_on_write(NULL, small, sizeof small) == ESP_ERR_INVALID_ARG,
          "NULL proto must be invalid arg");

    /* 无 auth 时 HELLO 回 no_key，而不是崩溃/放行 */
    reset_rsp();
    s_emit_count = 0;
    uint8_t hello[64];
    frame_encoder_t e;
    frame_encoder_init(&e, hello, sizeof hello, BLE_OP_AUTH_HELLO);
    (void)frame_encode_varint(&e, BLE_F_REQ_ID, 9);
    (void)frame_encode_bytes(&e, 2, kClientNonce, 16);
    ble_proto_frag_iter_t it;
    ble_proto_frag_iter_init(&it, hello, frame_encoder_size(&e), 512);
    uint8_t frag[600];
    size_t n;
    while ((n = ble_proto_frag_iter_next(&it, frag, sizeof frag)) > 0) {
        CHECK(ble_proto_on_write(p, frag, n) == ESP_OK, "hello write failed");
    }
    expect_err(BLE_OP_AUTH_HELLO, 9, "no_key");
    ble_proto_destroy(p);
}

/* ==================================================================== */
/* 测试：未认证门控                                                       */
/* ==================================================================== */

static void test_unauthorized_gate(void)
{
    setup_default();
    static const uint8_t ops[] = {
        BLE_OP_GET_INFO, BLE_OP_GET_STATUS, BLE_OP_WIFI_SCAN, BLE_OP_WIFI_SET,
        BLE_OP_GET_LINK_CFG, BLE_OP_SET_LINK_CFG, BLE_OP_REBOOT,
        BLE_OP_FACTORY_RESET, BLE_OP_PROVISION, BLE_OP_PROV_KEY_EXCHANGE,
        0x40, 0x41, 0x42, 0x43, 0x7F,
    };
    for (size_t i = 0; i < sizeof ops; i++) {
        mock_reset();
        req_begin(ops[i], 100u + (uint32_t)i);
        /* 故意不带任何业务字段：鉴权门控必须在字段解析之前 */
        send_req();
        expect_err(ops[i], 100u + (uint32_t)i, "unauthorized");
        CHECK(g_mock.total_calls == 0,
              "op 0x%02x called %d ops while unauthenticated", ops[i],
              g_mock.total_calls);
        CHECK(s_emit_calls_at_emit == 0,
              "op 0x%02x emitted after executing ops", ops[i]);
    }

    /* 未认证的未知 opcode 也必须回 unauthorized（不泄露命令是否存在） */
    mock_reset();
    req_begin(0xEE, 777);
    send_req();
    expect_err(0xEE, 777, "unauthorized");
    CHECK(g_mock.total_calls == 0, "unknown op called ops while unauthenticated");

    teardown_default();
}

/* ==================================================================== */
/* 测试：未配置态白名单与 0x16/0x17 配网命令                              */
/* ==================================================================== */

static void compute_hmac_session_key(uint8_t out[BLE_AUTH_SESSION_KEY_LEN])
{
    uint8_t msg[22 + 40 + 1 + 2 * 16];
    size_t pos = 0;
    const char *info = BLE_AUTH_PROVISION_INFO;
    size_t info_len = strlen(info);
    memcpy(msg + pos, info, info_len);
    pos += info_len;
    memcpy(msg + pos, kNodeId, strlen(kNodeId));
    pos += strlen(kNodeId);
    msg[pos++] = 0x00;
    memcpy(msg + pos, kClientNonce, 16);
    pos += 16;
    memcpy(msg + pos, kDeviceNonce, 16);
    pos += 16;
    tests_hmac_sha256(g_key, sizeof g_key, msg, pos, out);
}

static void send_provision_req(uint32_t req_id, const uint8_t *iv, size_t iv_len,
                               const uint8_t *ct, size_t ct_len,
                               bool with_iv, bool with_ct)
{
    req_begin(BLE_OP_PROVISION, req_id);
    if (with_iv) req_bytes(2, iv, iv_len);
    if (with_ct) req_bytes(3, ct, ct_len);
    send_req();
}

static void test_unprovisioned_whitelist(void)
{
    setup_default();
    g_unprovisioned = true;

    /* 白名单：GET_INFO / WIFI_SCAN 未认证可用 */
    mock_reset();
    req_begin(BLE_OP_GET_INFO, 200);
    send_req();
    expect_ok(BLE_OP_GET_INFO, 200);
    CHECK(g_mock.info_calls == 1, "unprovisioned GET_INFO must call info op");
    {
        uint32_t v = 0;
        CHECK(resp_varint(21, &v) && v == 3, "unprovisioned caps field 21=%u",
              (unsigned)v);
    }

    mock_reset();
    req_begin(BLE_OP_WIFI_SCAN, 201);
    send_req();
    expect_ok(BLE_OP_WIFI_SCAN, 201);
    CHECK(g_mock.scan_calls == 1, "unprovisioned WIFI_SCAN must call scan op");

    /* 其余命令未配置态仍 unauthorized 且不调用任何 ops */
    static const uint8_t blocked[] = {
        BLE_OP_GET_STATUS, BLE_OP_WIFI_SET, BLE_OP_GET_LINK_CFG,
        BLE_OP_SET_LINK_CFG, BLE_OP_REBOOT, BLE_OP_FACTORY_RESET,
        BLE_OP_OTA_BEGIN, 0x7F,
    };
    for (size_t i = 0; i < sizeof blocked; i++) {
        mock_reset();
        req_begin(blocked[i], 220u + (uint32_t)i);
        send_req();
        expect_err(blocked[i], 220u + (uint32_t)i, "unauthorized");
        CHECK(g_mock.total_calls == 0,
              "unprovisioned op 0x%02x must not call ops", blocked[i]);
    }

    /* 0x17 参数非法：缺字段 / 公钥长度 != 65 */
    uint8_t cpub[BLE_AUTH_PUBKEY_LEN];
    for (size_t i = 0; i < sizeof cpub; i++) cpub[i] = (uint8_t)(0x30 + i);
    uint8_t iv[BLE_AUTH_GCM_IV_LEN];
    for (size_t i = 0; i < sizeof iv; i++) iv[i] = (uint8_t)(0x01 + i);
    uint8_t ct[48];
    for (size_t i = 0; i < sizeof ct; i++) ct[i] = (uint8_t)(0x90 + i);

    mock_reset();
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 230);
    send_req();
    expect_err(BLE_OP_PROV_KEY_EXCHANGE, 230, "invalid_param");
    CHECK(g_mock.prov_key_exchange_calls == 0, "no op call on missing client_pub");

    mock_reset();
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 231);
    req_bytes(2, cpub, sizeof cpub - 1);
    send_req();
    expect_err(BLE_OP_PROV_KEY_EXCHANGE, 231, "invalid_param");
    CHECK(g_mock.prov_key_exchange_calls == 0, "no op call on 64B client_pub");

    /* 0x17 成功：field3 返回 server_pub(65B) */
    mock_reset();
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 232);
    req_bytes(2, cpub, sizeof cpub);
    send_req();
    expect_ok(BLE_OP_PROV_KEY_EXCHANGE, 232);
    {
        const uint8_t *p = NULL;
        size_t n = 0;
        CHECK(resp_bytes(3, &p, &n) && n == BLE_AUTH_PUBKEY_LEN &&
              memcmp(p, g_mock.server_pub, BLE_AUTH_PUBKEY_LEN) == 0,
              "0x17 success field3=server_pub(65B)");
    }
    CHECK(g_mock.prov_key_exchange_calls == 1, "key exchange op called once");
    CHECK(g_mock.last_client_pub_len == BLE_AUTH_PUBKEY_LEN &&
          memcmp(g_mock.last_client_pub, cpub, sizeof cpub) == 0,
          "client_pub passed through");

    /* 断开连接：清 ECDH/配网会话状态（每会话一次性） */
    uint32_t resets_before = (uint32_t)g_mock.prov_reset_calls;
    ble_proto_on_disconnect(g_proto);
    CHECK(g_mock.prov_reset_calls == (int)resets_before + 1,
          "disconnect must reset ECDH session (got %d)", g_mock.prov_reset_calls);
    CHECK(!ble_proto_is_authenticated(g_proto), "disconnect clears auth");

    /* 重新 KEY_EXCHANGE；重组超时也必须清会话 */
    mock_reset();
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 233);
    req_bytes(2, cpub, sizeof cpub);
    send_req();
    expect_ok(BLE_OP_PROV_KEY_EXCHANGE, 233);
    {
        req_begin(BLE_OP_GET_INFO, 0);
        uint8_t pad[20];
        memset(pad, 0x5A, sizeof pad);
        req_bytes(15, pad, sizeof pad);
        size_t len = req_len();
        uint8_t frame_copy[64];
        memcpy(frame_copy, s_req, len);
        ble_proto_frag_iter_t it;
        ble_proto_frag_iter_init(&it, frame_copy, len, 20);
        uint8_t frag[600];
        size_t n1 = ble_proto_frag_iter_next(&it, frag, sizeof frag);
        reset_rsp();
        ble_proto_tick(g_proto, g_now);
        CHECK(ble_proto_on_write(g_proto, frag, n1) == ESP_OK, "first frag write");
        uint32_t rb = (uint32_t)g_mock.prov_reset_calls;
        g_now += BLE_PROTO_DEFAULT_REASSEMBLY_TIMEOUT_MS + 1u;
        ble_proto_tick(g_proto, g_now);
        CHECK(g_mock.prov_reset_calls == (int)rb + 1,
              "reassembly timeout must reset ECDH session");
    }

    /* 0x16 参数非法（在成功之前测，避免 once-only 干扰） */
    mock_reset();
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 234);
    req_bytes(2, cpub, sizeof cpub);
    send_req();
    expect_ok(BLE_OP_PROV_KEY_EXCHANGE, 234);

    mock_reset();
    send_provision_req(240, iv, BLE_AUTH_GCM_IV_LEN - 1, ct, sizeof ct, true, true);
    expect_err(BLE_OP_PROVISION, 240, "invalid_param");
    CHECK(g_mock.provision_calls == 0, "no provision call on 11B iv");

    mock_reset();
    req_begin(BLE_OP_PROVISION, 241);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 241, "invalid_param");
    CHECK(g_mock.provision_calls == 0, "no provision call on missing iv");

    mock_reset();
    send_provision_req(242, iv, BLE_AUTH_GCM_IV_LEN, ct, BLE_AUTH_GCM_TAG_LEN - 1,
                       true, true);
    expect_err(BLE_OP_PROVISION, 242, "invalid_param");
    CHECK(g_mock.provision_calls == 0, "no provision call on short ciphertext");

    /* 0x16 未认证（未配置态）成功：未认证态传 authenticated=false / 无 HMAC key */
    mock_reset();
    req_begin(BLE_OP_PROVISION, 243);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_ok(BLE_OP_PROVISION, 243);
    CHECK(g_mock.provision_calls == 1, "provision op called once");
    CHECK(!g_mock.prov_authenticated && !g_mock.prov_hmac_key_present,
          "unprovisioned provision must not pass HMAC session key");
    CHECK(g_mock.prov_request_id == 243, "request_id passed through");
    CHECK(g_mock.prov_ct_len == sizeof ct && memcmp(g_mock.prov_ct, ct, sizeof ct) == 0 &&
          memcmp(g_mock.prov_iv, iv, sizeof iv) == 0,
          "iv/ciphertext passed through");
    {
        uint32_t v = 0;
        CHECK(resp_varint(10, &v) && v == 1, "applied field10=1");
        CHECK(resp_varint(11, &v) && v == 1, "reboot_required field11=1");
    }
    CHECK(g_mock.reboot_calls == 1, "reboot triggered after PROVISION success");
    CHECK(g_mock.emit_count_at_reboot == 1,
          "reboot must run AFTER response emit");

    /* 同会话第二次 PROVISION 必须被拒绝（每会话仅成功一次） */
    mock_reset();
    req_begin(BLE_OP_PROVISION, 244);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 244, "already_configured");
    CHECK(g_mock.provision_calls == 0, "second PROVISION must not call ops");

    teardown_default();

    /* 0x16/0x17 ops 未接线 ⇒ unsupported（未配置态白名单内） */
    setup_default();
    g_unprovisioned = true;
    {
        ble_proto_ops_t ops = make_ops();
        ops.prov_key_exchange = NULL;
        ops.provision = NULL;
        ble_auth_t *a2 = make_auth(kNodeId);
        ble_proto_t *p = make_proto(a2, &ops, 0, 0);
        CHECK(p != NULL, "proto create (no prov ops)");
        ble_proto_t *saved = g_proto;
        g_proto = p;
        mock_reset();
        req_begin(BLE_OP_PROV_KEY_EXCHANGE, 250);
        req_bytes(2, cpub, sizeof cpub);
        send_req();
        expect_err(BLE_OP_PROV_KEY_EXCHANGE, 250, "unsupported");
        mock_reset();
        req_begin(BLE_OP_PROVISION, 251);
        req_bytes(2, iv, sizeof iv);
        req_bytes(3, ct, sizeof ct);
        send_req();
        expect_err(BLE_OP_PROVISION, 251, "unsupported");
        g_proto = saved;
        ble_proto_destroy(p);
        ble_auth_simple_destroy(a2);
    }
    teardown_default();
}

static void test_provisioning_configured(void)
{
    const uint8_t cpub[BLE_AUTH_PUBKEY_LEN] = {0x04};
    uint8_t iv[BLE_AUTH_GCM_IV_LEN];
    for (size_t i = 0; i < sizeof iv; i++) iv[i] = (uint8_t)(0x11 + i);
    uint8_t ct[64];
    for (size_t i = 0; i < sizeof ct; i++) ct[i] = (uint8_t)(0x40 + i);

    setup_default();          /* g_unprovisioned=false（已配置态） */
    CHECK(do_handshake(), "handshake failed");

    /* 0x17 仅在未配置态可用：已配置态（认证后）回 already_configured，不调用 ops */
    mock_reset();
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 300);
    req_bytes(2, cpub, sizeof cpub);
    send_req();
    expect_err(BLE_OP_PROV_KEY_EXCHANGE, 300, "already_configured");
    CHECK(g_mock.prov_key_exchange_calls == 0, "configured 0x17 must not call ops");

    /* 0x16 参数非法 */
    mock_reset();
    send_provision_req(310, iv, BLE_AUTH_GCM_IV_LEN - 1, ct, sizeof ct, true, true);
    expect_err(BLE_OP_PROVISION, 310, "invalid_param");
    mock_reset();
    req_begin(BLE_OP_PROVISION, 311);
    req_bytes(2, iv, sizeof iv);
    send_req();
    expect_err(BLE_OP_PROVISION, 311, "invalid_param");
    mock_reset();
    send_provision_req(312, iv, sizeof iv, ct, BLE_AUTH_GCM_TAG_LEN - 1, true, true);
    expect_err(BLE_OP_PROVISION, 312, "invalid_param");
    CHECK(g_mock.provision_calls == 0, "invalid params never call provision op");

    /* 0x16 已认证成功：ops 收到 authenticated=true 与 HMAC 会话密钥 */
    mock_reset();
    req_begin(BLE_OP_PROVISION, 320);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_ok(BLE_OP_PROVISION, 320);
    CHECK(g_mock.provision_calls == 1, "authenticated provision called");
    CHECK(g_mock.prov_authenticated, "authenticated flag must be true");
    CHECK(g_mock.prov_hmac_key_present, "HMAC session key must be provided");
    uint8_t expect_key[BLE_AUTH_SESSION_KEY_LEN];
    compute_hmac_session_key(expect_key);
    CHECK(memcmp(g_mock.prov_hmac_key, expect_key, sizeof expect_key) == 0,
          "HMAC session key passed to provision op");
    {
        uint32_t v = 0;
        CHECK(resp_varint(10, &v) && v == 1, "applied field10=1");
        CHECK(resp_varint(11, &v) && v == 1, "reboot_required field11=1");
    }
    CHECK(g_mock.reboot_calls == 1 && g_mock.emit_count_at_reboot == 1,
          "reboot after response emit");
    CHECK(ble_proto_is_authenticated(g_proto), "auth remains until reboot/disconnect");

    /* 同会话第二次成功 PROVISION 拒绝 */
    mock_reset();
    req_begin(BLE_OP_PROVISION, 321);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 321, "already_configured");
    CHECK(g_mock.provision_calls == 0, "second success PROVISION blocked");

    teardown_default();

    /* 失败映射 + 失败后可重试（不置 once-only） */
    setup_default();
    CHECK(do_handshake(), "handshake failed");
    struct { esp_err_t err; const char *code; } cases[] = {
        { ESP_ERR_INVALID_ARG,   "invalid_param" },
        { ESP_ERR_INVALID_CRC,   "bad_tag" },
        { ESP_ERR_INVALID_MAC,   "crypto_fail" },
        { ESP_ERR_INVALID_STATE, "invalid_state" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        mock_reset();
        g_mock.provision_err = cases[i].err;
        req_begin(BLE_OP_PROVISION, 330u + (uint32_t)i);
        req_bytes(2, iv, sizeof iv);
        req_bytes(3, ct, sizeof ct);
        send_req();
        expect_err(BLE_OP_PROVISION, 330u + (uint32_t)i, cases[i].code);
        CHECK(g_mock.reboot_calls == 0, "failed provision must not reboot (%s)",
              cases[i].code);
    }
    /* 失败后可重试成功 */
    mock_reset();
    g_mock.provision_err = ESP_OK;
    req_begin(BLE_OP_PROVISION, 335);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_ok(BLE_OP_PROVISION, 335);
    CHECK(g_mock.reboot_calls == 1, "retry success triggers reboot");
    teardown_default();
}

/* §13：新错误短码由 ops 经 error_code 输出参数精确透传到 field3；
 * 成功且 reboot_required=false 时 field11=0 且不触发 reboot 回调（热生效）。 */
static void test_provisioning_error_codes_and_hot_apply(void)
{
    const uint8_t iv[BLE_AUTH_GCM_IV_LEN] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    uint8_t ct[32];
    for (size_t i = 0; i < sizeof ct; i++) ct[i] = (uint8_t)(0x60 + i);

    setup_default();
    CHECK(do_handshake(), "handshake failed");

    static const char *const codes[] = {
        "wifi_auth_failed",
        "wifi_connect_timeout",
        "wifi_no_ip",
        "server_unreachable",
        "server_tls_failed",
        "apply_failed",
    };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        mock_reset();
        g_mock.provision_err = ESP_FAIL;
        g_mock.provision_error_code = codes[i];
        req_begin(BLE_OP_PROVISION, 350u + (uint32_t)i);
        req_bytes(2, iv, sizeof iv);
        req_bytes(3, ct, sizeof ct);
        send_req();
        expect_err(BLE_OP_PROVISION, 350u + (uint32_t)i, codes[i]);
        CHECK(g_mock.provision_calls == 1, "provision op called for %s", codes[i]);
        CHECK(g_mock.reboot_calls == 0, "failure (%s) must not reboot", codes[i]);
        CHECK(ble_proto_is_authenticated(g_proto), "auth remains after failure (%s)",
              codes[i]);
    }

    /* 失败后可重试；成功返回 applied=1、reboot_required=0（热生效）且不调用 reboot */
    mock_reset();
    g_mock.provision_err = ESP_OK;
    g_mock.provision_applied = true;
    g_mock.provision_reboot = false;
    req_begin(BLE_OP_PROVISION, 360);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_ok(BLE_OP_PROVISION, 360);
    {
        uint32_t v = 0;
        CHECK(resp_varint(10, &v) && v == 1, "applied field10=1");
        CHECK(resp_varint(11, &v) && v == 0, "reboot_required field11=0 (hot apply)");
    }
    CHECK(g_mock.reboot_calls == 0, "reboot_required=0 must not trigger reboot");
    CHECK(g_mock.emit_count_at_reboot == 0, "no reboot callback at all");

    /* 同会话再次成功 PROVISION 仍被拒绝（每会话仅成功一次） */
    mock_reset();
    req_begin(BLE_OP_PROVISION, 361);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 361, "already_configured");
    CHECK(g_mock.provision_calls == 0, "second PROVISION after success blocked");

    teardown_default();
}

/* 每连接 PROVISION 仅一次：超时只清 ECDH/重组状态，不清 provision_succeeded；
 * 断开/新连接才把 provision_succeeded 一并清掉。 */
static void test_provision_timeout_keeps_already_configured(void)
{
    const uint8_t iv[BLE_AUTH_GCM_IV_LEN] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    uint8_t ct[32];
    for (size_t i = 0; i < sizeof ct; i++) ct[i] = (uint8_t)(0x70 + i);

    setup_default();
    CHECK(do_handshake(), "handshake failed");

    mock_reset();
    g_mock.provision_applied = true;
    g_mock.provision_reboot = false;   /* 热生效，不触发 reboot 干扰 */
    req_begin(BLE_OP_PROVISION, 370);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_ok(BLE_OP_PROVISION, 370);
    CHECK(g_mock.provision_calls == 1, "first PROVISION succeeds");

    /* 触发分片重组超时：必须清 ECDH，但保留 provision_succeeded。 */
    uint32_t resets_before = (uint32_t)g_mock.prov_reset_calls;
    req_begin(BLE_OP_GET_INFO, 0);
    {
        uint8_t pad[20];
        memset(pad, 0x5A, sizeof pad);
        req_bytes(15, pad, sizeof pad);
    }
    size_t len = req_len();
    uint8_t frame_copy[64];
    memcpy(frame_copy, s_req, len);
    ble_proto_frag_iter_t it;
    ble_proto_frag_iter_init(&it, frame_copy, len, 20);
    uint8_t frag[600];
    size_t n1 = ble_proto_frag_iter_next(&it, frag, sizeof frag);
    CHECK(n1 > 0, "first frag");
    reset_rsp();
    ble_proto_tick(g_proto, g_now);
    CHECK(ble_proto_on_write(g_proto, frag, n1) == ESP_OK, "first frag write");
    g_now += BLE_PROTO_DEFAULT_REASSEMBLY_TIMEOUT_MS + 1u;
    ble_proto_tick(g_proto, g_now);
    CHECK(g_mock.prov_reset_calls == (int)resets_before + 1,
          "reassembly timeout must clear ECDH session");
    CHECK(ble_proto_is_authenticated(g_proto), "auth remains after reassembly timeout");

    /* 同连接（仍已认证）再次 PROVISION 必须仍被 already_configured 拒绝。 */
    mock_reset();
    req_begin(BLE_OP_PROVISION, 371);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 371, "already_configured");
    CHECK(g_mock.provision_calls == 0,
          "timeout must not clear per-connection provision_succeeded");

    /* 断开连接才全清：重新握手后 PROVISION 可再次成功。 */
    ble_proto_on_disconnect(g_proto);
    CHECK(!ble_proto_is_authenticated(g_proto), "disconnect clears auth");
    CHECK(do_handshake(), "re-handshake failed");
    mock_reset();
    g_mock.provision_applied = true;
    g_mock.provision_reboot = false;
    req_begin(BLE_OP_PROVISION, 372);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_ok(BLE_OP_PROVISION, 372);
    CHECK(g_mock.provision_calls == 1, "disconnect must clear provision_succeeded");

    teardown_default();
}

static void test_provisioning_ota_busy(void)
{
    const uint8_t cpub[BLE_AUTH_PUBKEY_LEN] = {0x04};
    const uint8_t iv[BLE_AUTH_GCM_IV_LEN] = {0};
    uint8_t ct[32];
    memset(ct, 0x5A, sizeof ct);

    setup_default();
    g_unprovisioned = true;

    /* 未配置态：OTA 进行中 0x16/0x17 返回 busy 且不调用 ops */
    mock_reset();
    g_mock.ota_active = true;
    req_begin(BLE_OP_PROV_KEY_EXCHANGE, 400);
    req_bytes(2, cpub, sizeof cpub);
    send_req();
    expect_err(BLE_OP_PROV_KEY_EXCHANGE, 400, "busy");
    CHECK(g_mock.prov_key_exchange_calls == 0, "busy 0x17 must not call ops");

    mock_reset();
    g_mock.ota_active = true;
    req_begin(BLE_OP_PROVISION, 401);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 401, "busy");
    CHECK(g_mock.provision_calls == 0, "busy 0x16 must not call ops");

    teardown_default();

    /* 已配置态认证后同样受 OTA busy 门控 */
    setup_default();
    CHECK(do_handshake(), "handshake failed");
    mock_reset();
    g_mock.ota_active = true;
    req_begin(BLE_OP_PROVISION, 402);
    req_bytes(2, iv, sizeof iv);
    req_bytes(3, ct, sizeof ct);
    send_req();
    expect_err(BLE_OP_PROVISION, 402, "busy");
    CHECK(g_mock.provision_calls == 0, "authenticated busy 0x16 must not call ops");
    teardown_default();
}

/* ==================================================================== */
/* 测试：握手与鉴权                                                       */
/* ==================================================================== */

static void test_handshake(void)
{
    setup_default();

    /* 1) 正常握手 */
    CHECK(do_handshake(), "handshake failed");

    /* 2) 认证后 GET_INFO 可用 */
    mock_reset();
    req_begin(BLE_OP_GET_INFO, 10);
    send_req();
    expect_ok(BLE_OP_GET_INFO, 10);
    CHECK(g_mock.info_calls == 1, "info not called");

    /* 3) 断开后必须重新握手 */
    ble_proto_on_disconnect(g_proto);
    CHECK(!ble_proto_is_authenticated(g_proto), "disconnect must clear auth");
    mock_reset();
    req_begin(BLE_OP_GET_INFO, 11);
    send_req();
    expect_err(BLE_OP_GET_INFO, 11, "unauthorized");
    CHECK(g_mock.info_calls == 0, "info called after disconnect");

    /* 4) 重复 PROOF（nonce 已消费）⇒ auth_required */
    mock_reset();
    req_begin(BLE_OP_AUTH_PROOF, 12);
    uint8_t fake_proof[16] = {0};
    req_bytes(2, fake_proof, sizeof fake_proof);
    send_req();
    expect_err(BLE_OP_AUTH_PROOF, 12, "auth_required");

    /* 5) 错误密钥：HELLO 成功，PROOF 失败 ⇒ auth_failed + 状态关闭 */
    uint8_t wrong_key[16];
    memset(wrong_key, 0xAA, sizeof wrong_key);
    req_begin(BLE_OP_AUTH_HELLO, 13);
    req_bytes(2, kClientNonce, sizeof kClientNonce);
    send_req();
    CHECK(resp_is_ok(BLE_OP_AUTH_HELLO, 13), "HELLO should succeed");
    const uint8_t *sn = NULL;
    size_t sn_len = 0;
    CHECK(resp_bytes(BLE_F_AUTH_DATA, &sn, &sn_len) && sn_len == 16, "bad nonce len");
    uint8_t bad_proof[16];
    {
        uint8_t msg[128];
        size_t pos = 0;
        const char *tag = BLE_AUTH_DOMAIN_TAG;
        memcpy(&msg[pos], tag, strlen(tag));
        pos += strlen(tag);
        memcpy(&msg[pos], kNodeId, strlen(kNodeId));
        pos += strlen(kNodeId);
        memcpy(&msg[pos], kClientNonce, 16);
        pos += 16;
        if (sn != NULL) {
            memcpy(&msg[pos], sn, 16);
        }
        pos += 16;
        uint8_t mac[32];
        tests_hmac_sha256(wrong_key, sizeof wrong_key, msg, pos, mac);
        memcpy(bad_proof, mac, 16);
    }
    req_begin(BLE_OP_AUTH_PROOF, 14);
    req_bytes(2, bad_proof, sizeof bad_proof);
    send_req();
    expect_err(BLE_OP_AUTH_PROOF, 14, "auth_failed");
    CHECK(!ble_proto_is_authenticated(g_proto), "wrong key must not authenticate");

    /* 失败后同一 nonce 不可再用（必须重新 HELLO） */
    req_begin(BLE_OP_AUTH_PROOF, 15);
    req_bytes(2, bad_proof, sizeof bad_proof);
    send_req();
    expect_err(BLE_OP_AUTH_PROOF, 15, "auth_required");

    /* 6) HELLO 参数非法：nonce 长度 != 16 */
    req_begin(BLE_OP_AUTH_HELLO, 16);
    req_bytes(2, kClientNonce, 15);
    send_req();
    expect_err(BLE_OP_AUTH_HELLO, 16, "invalid_param");

    /* 7) 设备无密钥 ⇒ HELLO 回 no_key */
    g_has_key = false;
    req_begin(BLE_OP_AUTH_HELLO, 17);
    req_bytes(2, kClientNonce, sizeof kClientNonce);
    send_req();
    expect_err(BLE_OP_AUTH_HELLO, 17, "no_key");
    CHECK(!ble_proto_is_authenticated(g_proto), "no-key device must not authenticate");
    g_has_key = true;

    /* 8) 成功握手后，重复 PROOF（nonce 已消费）⇒ auth_required */
    CHECK(do_handshake(), "re-handshake failed");
    req_begin(BLE_OP_AUTH_PROOF, 18);
    req_bytes(2, bad_proof, sizeof bad_proof);
    send_req();
    expect_err(BLE_OP_AUTH_PROOF, 18, "auth_required");

    teardown_default();
}

/* ==================================================================== */
/* 测试：握手/重组超时                                                    */
/* ==================================================================== */

static void test_timeouts(void)
{
    setup_default();

    /* 握手超时：HELLO 后超过 30s 再 PROOF */
    req_begin(BLE_OP_AUTH_HELLO, 20);
    req_bytes(2, kClientNonce, sizeof kClientNonce);
    send_req();
    CHECK(resp_is_ok(BLE_OP_AUTH_HELLO, 20), "HELLO should succeed");
    const uint8_t *sn = NULL;
    size_t sn_len = 0;
    CHECK(resp_bytes(BLE_F_AUTH_DATA, &sn, &sn_len) && sn_len == 16, "bad nonce");
    uint8_t saved[16];
    if (sn != NULL) {
        memcpy(saved, sn, 16);
    }
    uint8_t proof[16];
    compute_client_proof(saved, proof);

    g_now += BLE_PROTO_DEFAULT_AUTH_TIMEOUT_MS + 1u;
    req_begin(BLE_OP_AUTH_PROOF, 21);
    req_bytes(2, proof, sizeof proof);
    send_req();
    /* ble_mgr 在 on_write 前先 tick：过期握手已被 tick 清掉，因此回 auth_required
     * （App 必须重新 HELLO；协议层同样拒绝过期的 PROOF）。 */
    expect_err(BLE_OP_AUTH_PROOF, 21, "auth_required");
    CHECK(!ble_proto_is_authenticated(g_proto), "timed-out handshake must not auth");

    /* tick 也会清掉过期握手：再 PROOF 得到 auth_required */
    req_begin(BLE_OP_AUTH_HELLO, 22);
    req_bytes(2, kClientNonce, sizeof kClientNonce);
    send_req();
    CHECK(resp_is_ok(BLE_OP_AUTH_HELLO, 22), "HELLO should succeed");
    g_now += BLE_PROTO_DEFAULT_AUTH_TIMEOUT_MS + 1u;
    ble_proto_tick(g_proto, g_now);
    req_begin(BLE_OP_AUTH_PROOF, 23);
    req_bytes(2, proof, sizeof proof);
    send_req();
    expect_err(BLE_OP_AUTH_PROOF, 23, "auth_required");

    /* 分片重组超时：第一片后超过 15s，第二片被判 frag（用带填充的长帧强制分片） */
    req_begin(BLE_OP_GET_INFO, 24);
    {
        uint8_t pad[20];
        memset(pad, 0x5A, sizeof pad);
        req_bytes(15, pad, sizeof pad);
    }
    size_t len = req_len();
    uint8_t frame_copy[64];
    memcpy(frame_copy, s_req, len);
    ble_proto_frag_iter_t it;
    ble_proto_frag_iter_init(&it, frame_copy, len, 20);
    uint8_t frag[600];
    size_t n1 = ble_proto_frag_iter_next(&it, frag, sizeof frag);
    CHECK(n1 > 0, "first frag");
    reset_rsp();
    ble_proto_tick(g_proto, g_now);
    CHECK(ble_proto_on_write(g_proto, frag, n1) == ESP_OK, "first frag write");
    /* 中途不应有响应 */
    CHECK(s_emit_count == 0, "partial frame must not emit");

    g_now += BLE_PROTO_DEFAULT_REASSEMBLY_TIMEOUT_MS + 1u;
    size_t n2 = ble_proto_frag_iter_next(&it, frag, sizeof frag);
    CHECK(n2 > 0, "second frag");
    ble_proto_tick(g_proto, g_now); /* 超时 ⇒ rx_reset */
    reset_rsp();
    CHECK(ble_proto_on_write(g_proto, frag, n2) == ESP_OK, "second frag write");
    expect_err(BLE_OP_GET_INFO, 0, "frag");
    CHECK(g_mock.info_calls == 0, "timed-out frame must not dispatch");

    teardown_default();
}

/* ==================================================================== */
/* 测试：分片协议错误                                                     */
/* ==================================================================== */

static void send_one_frag(uint8_t *frag, size_t len)
{
    reset_rsp();
    ble_proto_tick(g_proto, g_now);
    CHECK(ble_proto_on_write(g_proto, frag, len) == ESP_OK, "on_write err");
}

static void test_fragment_errors(void)
{
    setup_default();

    uint8_t frag[600];
    /* 1) 版本错误 */
    uint8_t bad_ver[16] = {0};
    bad_ver[0] = 9; bad_ver[1] = BLE_OP_GET_INFO; bad_ver[2] = 3; bad_ver[7] = 10;
    send_one_frag(bad_ver, 16);
    expect_err(BLE_OP_GET_INFO, 0, "bad_ver");

    /* 2) total = 0 */
    uint8_t zero_total[16] = {0};
    zero_total[0] = BLE_PROTO_FRAG_VER; zero_total[1] = BLE_OP_GET_INFO;
    zero_total[2] = BLE_PROTO_FRAG_FLAG_FIRST | BLE_PROTO_FRAG_FLAG_LAST;
    send_one_frag(zero_total, 16);
    expect_err(BLE_OP_GET_INFO, 0, "msg_too_large");

    /* 3) total > MAX_MSG */
    uint8_t huge[16] = {0};
    huge[0] = BLE_PROTO_FRAG_VER; huge[1] = BLE_OP_GET_INFO;
    huge[2] = BLE_PROTO_FRAG_FLAG_FIRST | BLE_PROTO_FRAG_FLAG_LAST;
    huge[6] = 0x01; huge[7] = 0x10; /* 0x1001 = 4097 */
    send_one_frag(huge, 16);
    expect_err(BLE_OP_GET_INFO, 0, "msg_too_large");

    /* 4) offset + chunk > total */
    uint8_t bad_off[16] = {0};
    bad_off[0] = BLE_PROTO_FRAG_VER; bad_off[1] = BLE_OP_GET_INFO;
    bad_off[2] = BLE_PROTO_FRAG_FLAG_FIRST;
    bad_off[6] = 4; /* total=4，chunk=8 */
    send_one_frag(bad_off, 16);
    expect_err(BLE_OP_GET_INFO, 0, "bad_offset");

    /* 5) FIRST 但 offset != 0 */
    uint8_t first_off[16] = {0};
    first_off[0] = BLE_PROTO_FRAG_VER; first_off[1] = BLE_OP_GET_INFO;
    first_off[2] = BLE_PROTO_FRAG_FLAG_FIRST;
    first_off[4] = 2; /* offset=2 */
    first_off[6] = 10;
    send_one_frag(first_off, 16);
    expect_err(BLE_OP_GET_INFO, 0, "bad_offset");

    /* 6) 非 FIRST 且无活动重组 */
    uint8_t nonfirst[16] = {0};
    nonfirst[0] = BLE_PROTO_FRAG_VER; nonfirst[1] = BLE_OP_GET_INFO;
    nonfirst[2] = BLE_PROTO_FRAG_FLAG_LAST;
    nonfirst[6] = 8;
    send_one_frag(nonfirst, 16);
    expect_err(BLE_OP_GET_INFO, 0, "frag");

    /* 7) 乱序 seq（带填充字段强制 >12 B 分片） */
    req_begin(BLE_OP_GET_INFO, 30);
    {
        uint8_t pad[20];
        memset(pad, 0x5A, sizeof pad);
        req_bytes(15, pad, sizeof pad);
    }
    size_t len = req_len();
    uint8_t frame_copy[64];
    memcpy(frame_copy, s_req, len);
    ble_proto_frag_iter_t it;
    ble_proto_frag_iter_init(&it, frame_copy, len, 20);
    size_t n1 = ble_proto_frag_iter_next(&it, frag, sizeof frag);
    send_one_frag(frag, n1);
    CHECK(s_emit_count == 0, "partial first must not emit");
    size_t n2 = ble_proto_frag_iter_next(&it, frag, sizeof frag);
    frag[3] = 5; /* 篡改 seq：期望 1 */
    send_one_frag(frag, n2);
    expect_err(BLE_OP_GET_INFO, 0, "frag");

    /* 8) LAST 但长度不足 total */
    uint8_t short_last[16] = {0};
    short_last[0] = BLE_PROTO_FRAG_VER; short_last[1] = BLE_OP_GET_INFO;
    short_last[2] = BLE_PROTO_FRAG_FLAG_FIRST | BLE_PROTO_FRAG_FLAG_LAST;
    short_last[6] = 20; /* total=20，实际 chunk=8 */
    send_one_frag(short_last, 16);
    expect_err(BLE_OP_GET_INFO, 0, "short_msg");

    /* 9) 重组后首字节与分片头 opcode 不一致 */
    uint8_t mismatch[16] = {0};
    mismatch[0] = BLE_PROTO_FRAG_VER; mismatch[1] = BLE_OP_GET_INFO;
    mismatch[2] = BLE_PROTO_FRAG_FLAG_FIRST | BLE_PROTO_FRAG_FLAG_LAST;
    mismatch[6] = 8; /* total=8，数据区 8 字节 */
    mismatch[8] = 0x77; /* frame 首字节不是 GET_INFO */
    send_one_frag(mismatch, 16);
    expect_err(BLE_OP_GET_INFO, 0, "opcode_mismatch");

    /* 10) 已收满但没有 LAST ⇒ frag */
    uint8_t no_last[16] = {0};
    no_last[0] = BLE_PROTO_FRAG_VER; no_last[1] = BLE_OP_GET_INFO;
    no_last[2] = BLE_PROTO_FRAG_FLAG_FIRST;
    no_last[6] = 8;
    send_one_frag(no_last, 16);
    expect_err(BLE_OP_GET_INFO, 0, "frag");

    /* 11) 新 FIRST 丢弃未完成的半条：先发 A 的半片，再完整发 B 应成功 */
    {
        /* A：一个长消息（GET_INFO 带填充字段），只发第一片 */
        uint8_t a[80];
        frame_encoder_t e;
        frame_encoder_init(&e, a, sizeof a, BLE_OP_GET_INFO);
        (void)frame_encode_varint(&e, BLE_F_REQ_ID, 31);
        uint8_t pad[40];
        memset(pad, 0x5A, sizeof pad);
        (void)frame_encode_bytes(&e, 15, pad, sizeof pad);
        size_t alen = frame_encoder_size(&e);
        ble_proto_frag_iter_t ita;
        ble_proto_frag_iter_init(&ita, a, alen, 20);
        size_t na = ble_proto_frag_iter_next(&ita, frag, sizeof frag);
        send_one_frag(frag, na);
        CHECK(s_emit_count == 0, "partial A must not emit");
    }
    /* B：完整 GET_INFO（未认证，但这里已经通过握手？没有 —— 先握手再测） */
    teardown_default();

    /* 重新 setup 并握手后，验证"新 FIRST 丢弃半条"不会破坏后续消息 */
    setup_default();
    CHECK(do_handshake(), "handshake failed");
    mock_reset();
    {
        uint8_t a[80];
        frame_encoder_t e;
        frame_encoder_init(&e, a, sizeof a, BLE_OP_GET_INFO);
        (void)frame_encode_varint(&e, BLE_F_REQ_ID, 32);
        uint8_t pad[40];
        memset(pad, 0x5A, sizeof pad);
        (void)frame_encode_bytes(&e, 15, pad, sizeof pad);
        size_t alen = frame_encoder_size(&e);
        ble_proto_frag_iter_t ita;
        ble_proto_frag_iter_init(&ita, a, alen, 20);
        size_t na = ble_proto_frag_iter_next(&ita, frag, sizeof frag);
        send_one_frag(frag, na);
        CHECK(s_emit_count == 0, "partial A must not emit");
    }
    req_begin(BLE_OP_GET_INFO, 33);
    send_req_frag(20);
    expect_ok(BLE_OP_GET_INFO, 33);
    CHECK(g_mock.info_calls == 1, "new FIRST should discard old partial and dispatch B");

    /* 12) 缺少 request_id：回 missing_request_id（req_id=0） */
    {
        uint8_t f[16];
        frame_encoder_t e;
        frame_encoder_init(&e, f, sizeof f, BLE_OP_GET_INFO);
        /* 不写 field 1 */
        (void)frame_encode_varint(&e, 10, 1);
        size_t flen = frame_encoder_size(&e);
        ble_proto_frag_iter_t itf;
        ble_proto_frag_iter_init(&itf, f, flen, 20);
        size_t nf = ble_proto_frag_iter_next(&itf, frag, sizeof frag);
        send_one_frag(frag, nf);
        expect_err(BLE_OP_GET_INFO, 0, "missing_request_id");
    }

    teardown_default();
}

/* ==================================================================== */
/* 测试：命令分发（已认证）                                               */
/* ==================================================================== */

static void test_get_info_status(void)
{
    setup_default();
    CHECK(do_handshake(), "handshake failed");

    /* GET_INFO */
    mock_reset();
    req_begin(BLE_OP_GET_INFO, 40);
    send_req();
    expect_ok(BLE_OP_GET_INFO, 40);
    CHECK(g_mock.info_calls == 1, "info calls");
    {
        const uint8_t *p = NULL;
        size_t n = 0;
        CHECK(resp_bytes(10, &p, &n) && n == 9 && memcmp(p, "NODE-INFO", 9) == 0,
              "node_id field");
        CHECK(resp_bytes(11, &p, &n) && n == 7 && memcmp(p, "S3P-N16", 7) == 0,
              "hw_model field");
        CHECK(resp_bytes(12, &p, &n) && n == 5 && memcmp(p, "9.9.9", 5) == 0,
              "fw_version field");
        uint32_t v = 0;
        CHECK(resp_varint(13, &v) && v == 12345, "uptime field=%u", (unsigned)v);
        CHECK(resp_varint(14, &v) && v == 2, "wifi_state field=%u", (unsigned)v);
        CHECK(resp_varint(15, &v) && v == 1, "link_state field=%u", (unsigned)v);
        CHECK(resp_varint(18, &v) && v == 42, "nvs_free field=%u", (unsigned)v);
        CHECK(resp_bytes(19, &p, &n) && n == 7 && memcmp(p, "s3p-n16", 7) == 0,
              "hw_profile field 19");
        CHECK(resp_bytes(20, &p, &n) && n == 64 &&
              memcmp(p, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 64) == 0,
              "fw_elf_sha256 field 20");
        CHECK(resp_varint(21, &v) && v == 3, "caps field 21=%u", (unsigned)v);
    }

    /* caps 值由 ops 提供（bit0 PROVISION 支持 / bit1 未配置可配网） */
    g_mock.info_caps = 1;
    req_begin(BLE_OP_GET_INFO, 49);
    send_req();
    expect_ok(BLE_OP_GET_INFO, 49);
    {
        uint32_t v = 0;
        CHECK(resp_varint(21, &v) && v == 1, "caps field 21 passes through (got %u)",
              (unsigned)v);
    }

    /* GET_STATUS */
    mock_reset();
    req_begin(BLE_OP_GET_STATUS, 41);
    send_req();
    expect_ok(BLE_OP_GET_STATUS, 41);
    CHECK(g_mock.status_calls == 1, "status calls");
    {
        uint32_t v = 0;
        CHECK(resp_varint(10, &v) && v == 1000, "free_heap");
        CHECK(resp_varint(11, &v) && v == 500, "min_heap");
        CHECK(resp_varint(12, &v) && v == 3, "last_error");
        CHECK(resp_varint(13, &v) && (int32_t)v == -55, "rssi=%d", (int)(int32_t)v);
        CHECK(resp_varint(14, &v) && v == 1, "link_connected");
    }

    /* ops 错误映射 */
    g_mock.info_err = ESP_ERR_INVALID_STATE;
    req_begin(BLE_OP_GET_INFO, 42);
    send_req();
    expect_err(BLE_OP_GET_INFO, 42, "invalid_state");
    g_mock.info_err = ESP_OK;

    /* ops 未接线（NULL）⇒ unsupported */
    {
        ble_proto_ops_t ops = make_ops();
        ops.info_get = NULL;
        ble_proto_t *p = make_proto(g_auth, &ops, 0, 0);
        /* 用同一个 g_auth 的当前状态（已认证）—— 重新握手更干净 */
        ble_proto_destroy(p);
        /* 直接用当前 proto 的 ops 无法置空；改测：未认证时已覆盖。这里用新实例握手。 */
        ble_auth_t *a2 = make_auth(kNodeId);
        p = make_proto(a2, &ops, 0, 0);
        CHECK(p != NULL, "proto create");
        /* 临时切到 p 握手：复用 g_proto 的发送/解析辅助 */
        ble_proto_t *saved = g_proto;
        g_proto = p;
        mock_reset();
        /* 重新执行握手（g_auth 换成 a2 后 p 用 a2） */
        CHECK(do_handshake(), "handshake for NULL ops");
        req_begin(BLE_OP_GET_INFO, 43);
        send_req();
        expect_err(BLE_OP_GET_INFO, 43, "unsupported");
        g_proto = saved;
        ble_proto_destroy(p);
        ble_auth_simple_destroy(a2);
    }

    teardown_default();
}

static void test_wifi_commands(void)
{
    setup_default();
    CHECK(do_handshake(), "handshake failed");

    /* WIFI_SCAN */
    mock_reset();
    req_begin(BLE_OP_WIFI_SCAN, 50);
    send_req();
    expect_ok(BLE_OP_WIFI_SCAN, 50);
    CHECK(g_mock.scan_calls == 1, "scan calls");
    {
        uint32_t count = 0;
        CHECK(resp_varint(10, &count) && count == 2, "scan count=%u", (unsigned)count);
        const uint8_t *sub = NULL;
        size_t sub_len = 0;
        CHECK(resp_bytes(11, &sub, &sub_len) && sub != NULL, "first AP missing");
        frame_decoder_t dec;
        CHECK(frame_decoder_init_sub(&dec, sub, sub_len) == FRAME_OK, "sub init");
        frame_field_t f;
        bool got_ssid = false, got_rssi = false, got_auth = false;
        while (frame_decoder_next(&dec, &f) == FRAME_OK) {
            if (f.field_num == 1 && f.wire_type == WIRE_LENGTH_DELIMITED) {
                CHECK(f.value.bytes.len == 3 && memcmp(f.value.bytes.ptr, "AP0", 3) == 0,
                      "AP ssid");
                got_ssid = true;
            } else if (f.field_num == 2 && f.wire_type == WIRE_VARINT) {
                CHECK((int32_t)f.value.varint == -40, "AP rssi=%d",
                      (int)(int32_t)f.value.varint);
                got_rssi = true;
            } else if (f.field_num == 3 && f.wire_type == WIRE_VARINT) {
                CHECK(f.value.varint == 1, "AP authmode");
                got_auth = true;
            }
        }
        CHECK(got_ssid && got_rssi && got_auth, "AP sub-message fields missing");
    }

    /* WIFI_SET 正常 */
    mock_reset();
    req_begin(BLE_OP_WIFI_SET, 51);
    req_string(2, "MyWiFi");
    req_string(3, "secret123");
    send_req();
    expect_ok(BLE_OP_WIFI_SET, 51);
    CHECK(g_mock.wifi_set_calls == 1, "wifi_set calls");
    CHECK(strcmp(g_mock.last_ssid, "MyWiFi") == 0, "ssid=%s", g_mock.last_ssid);
    CHECK(strcmp(g_mock.last_password, "secret123") == 0, "password=%s",
          g_mock.last_password);

    /* WIFI_SET 开放网络（空密码）允许 */
    mock_reset();
    req_begin(BLE_OP_WIFI_SET, 52);
    req_string(2, "OpenWiFi");
    req_string(3, "");
    send_req();
    expect_ok(BLE_OP_WIFI_SET, 52);
    CHECK(strcmp(g_mock.last_password, "") == 0, "empty password");

    /* WIFI_SET ssid 空 ⇒ invalid_param，ops 不调用 */
    mock_reset();
    req_begin(BLE_OP_WIFI_SET, 53);
    req_string(2, "");
    req_string(3, "x");
    send_req();
    expect_err(BLE_OP_WIFI_SET, 53, "invalid_param");
    CHECK(g_mock.wifi_set_calls == 0, "wifi_set called on invalid ssid");

    /* WIFI_SET 缺 password 字段 ⇒ invalid_param */
    mock_reset();
    req_begin(BLE_OP_WIFI_SET, 54);
    req_string(2, "ssid");
    send_req();
    expect_err(BLE_OP_WIFI_SET, 54, "invalid_param");
    CHECK(g_mock.wifi_set_calls == 0, "wifi_set called without password field");

    /* WIFI_SET ssid 超长（33 字节）⇒ invalid_param */
    mock_reset();
    req_begin(BLE_OP_WIFI_SET, 55);
    req_string(2, "012345678901234567890123456789012");
    req_string(3, "x");
    send_req();
    expect_err(BLE_OP_WIFI_SET, 55, "invalid_param");
    CHECK(g_mock.wifi_set_calls == 0, "wifi_set called with 33-byte ssid");

    /* WIFI_SET ops 失败映射 */
    g_mock.wifi_err = ESP_ERR_INVALID_ARG;
    req_begin(BLE_OP_WIFI_SET, 56);
    req_string(2, "ssid");
    req_string(3, "pw");
    send_req();
    expect_err(BLE_OP_WIFI_SET, 56, "invalid_param");
    g_mock.wifi_err = ESP_OK;

    teardown_default();
}

static void test_link_cfg_commands(void)
{
    setup_default();
    CHECK(do_handshake(), "handshake failed");

    /* GET_LINK_CFG */
    mock_reset();
    req_begin(BLE_OP_GET_LINK_CFG, 60);
    send_req();
    expect_ok(BLE_OP_GET_LINK_CFG, 60);
    {
        const uint8_t *host = NULL;
        size_t host_len = 0;
        uint32_t port = 0, source = 0;
        CHECK(resp_bytes(10, &host, &host_len) && host_len == 21 &&
                  memcmp(host, "collector.example.com", 21) == 0,
              "host field len=%u", (unsigned)host_len);
        CHECK(resp_varint(11, &port) && port == 8443, "port=%u", (unsigned)port);
        CHECK(resp_varint(12, &source) && source == 1, "source=%u", (unsigned)source);
    }

    /* SET_LINK_CFG 正常 */
    mock_reset();
    g_mock.applied = true;
    req_begin(BLE_OP_SET_LINK_CFG, 61);
    req_string(2, "192.168.1.10");
    req_varint(3, 9443);
    send_req();
    expect_ok(BLE_OP_SET_LINK_CFG, 61);
    CHECK(g_mock.link_set_calls == 1, "link_set calls");
    CHECK(strcmp(g_mock.last_host, "192.168.1.10") == 0, "host=%s", g_mock.last_host);
    CHECK(g_mock.last_port == 9443, "port=%u", g_mock.last_port);
    {
        uint32_t applied = 0;
        CHECK(resp_varint(4, &applied) && applied == 1, "applied field=%u",
              (unsigned)applied);
    }

    /* applied=false（保存成功但重连未成功）仍 OK + applied=0 */
    mock_reset();
    g_mock.applied = false;
    req_begin(BLE_OP_SET_LINK_CFG, 62);
    req_string(2, "example.org");
    req_varint(3, 443);
    send_req();
    expect_ok(BLE_OP_SET_LINK_CFG, 62);
    {
        uint32_t applied = 99;
        CHECK(resp_varint(4, &applied) && applied == 0, "applied=%u", (unsigned)applied);
    }

    /* 非法 host / port ⇒ invalid_param 且 ops 不调用 */
    static const struct {
        const char *host;
        uint32_t port;
    } bad[] = {
        {"", 8443},
        {"bad host", 8443},
        {"host_with_underscore", 8443},
        {"-leading", 8443},
        {"trailing-", 8443},
        {".leading", 8443},
        {"trailing.", 8443},
        {"a.b.c", 0},
        {"a.b.c", 65536},
        {"0123456789012345678901234567890123456789012345678901234567890123", 8443},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        mock_reset();
        req_begin(BLE_OP_SET_LINK_CFG, 70u + (uint32_t)i);
        req_string(2, bad[i].host);
        req_varint(3, bad[i].port);
        send_req();
        expect_err(BLE_OP_SET_LINK_CFG, 70u + (uint32_t)i, "invalid_param");
        CHECK(g_mock.link_set_calls == 0, "link_set called for bad host/port #%u",
              (unsigned)i);
    }

    /* ops 返回错误 */
    mock_reset();
    g_mock.link_set_err = ESP_ERR_INVALID_STATE;
    req_begin(BLE_OP_SET_LINK_CFG, 80);
    req_string(2, "good.example.com");
    req_varint(3, 8443);
    send_req();
    expect_err(BLE_OP_SET_LINK_CFG, 80, "invalid_state");
    g_mock.link_set_err = ESP_OK;

    teardown_default();
}

static void test_reboot_factory(void)
{
    setup_default();
    CHECK(do_handshake(), "handshake failed");

    /* REBOOT：必须先回响应再调用 reboot 回调 */
    mock_reset();
    req_begin(BLE_OP_REBOOT, 130);
    send_req();
    expect_ok(BLE_OP_REBOOT, 130);
    CHECK(g_mock.reboot_calls == 1, "reboot calls");
    CHECK(g_mock.emit_count_at_reboot == 1,
          "reboot must run AFTER response emit (emit count=%d)",
          g_mock.emit_count_at_reboot);
    CHECK(g_mock.reboot_should_restart, "reboot flag");

    /* FACTORY_RESET：缺 confirm ⇒ confirm_required，ops 不调用 */
    mock_reset();
    req_begin(BLE_OP_FACTORY_RESET, 131);
    send_req();
    expect_err(BLE_OP_FACTORY_RESET, 131, "confirm_required");
    CHECK(g_mock.factory_calls == 0, "factory called without confirm");

    /* confirm=0 ⇒ confirm_required */
    mock_reset();
    req_begin(BLE_OP_FACTORY_RESET, 132);
    req_varint(2, 0);
    send_req();
    expect_err(BLE_OP_FACTORY_RESET, 132, "confirm_required");
    CHECK(g_mock.factory_calls == 0, "factory called with confirm=0");

    /* confirm=1 ⇒ 调用 factory_reset */
    mock_reset();
    req_begin(BLE_OP_FACTORY_RESET, 133);
    req_varint(2, 1);
    send_req();
    expect_ok(BLE_OP_FACTORY_RESET, 133);
    CHECK(g_mock.factory_calls == 1, "factory calls");

    /* factory_reset 失败映射 */
    mock_reset();
    g_mock.factory_err = ESP_ERR_INVALID_STATE;
    req_begin(BLE_OP_FACTORY_RESET, 134);
    req_varint(2, 1);
    send_req();
    expect_err(BLE_OP_FACTORY_RESET, 134, "invalid_state");
    g_mock.factory_err = ESP_OK;

    /* 未实现命令（OTA 0x40~0x43 未接线）⇒ unsupported，不调用任何 ops */
    ble_proto_ops_t no_ota = make_ops();
    no_ota.ota_begin = NULL;
    no_ota.ota_status = NULL;
    no_ota.ota_end = NULL;
    no_ota.ota_abort = NULL;
    no_ota.ota_active = NULL;
    ble_proto_destroy(g_proto);
    g_proto = make_proto(g_auth, &no_ota, 0, 0);
    CHECK(g_proto != NULL, "proto create (no OTA ops) failed");
    static const uint8_t ota_ops[] = {BLE_OP_OTA_BEGIN, BLE_OP_OTA_STATUS,
                                       BLE_OP_OTA_END, BLE_OP_OTA_ABORT};
    for (size_t i = 0; i < sizeof ota_ops; i++) {
        mock_reset();
        req_begin(ota_ops[i], 140u + (uint32_t)i);
        send_req();
        expect_err(ota_ops[i], 140u + (uint32_t)i, "unsupported");
        CHECK(g_mock.total_calls == 0, "OTA op called ops");
    }

    teardown_default();
}

/* ==================================================================== */
/* 测试：BLE OTA 命令 0x40~0x43 与 busy 门控                             */
/* ==================================================================== */

static void sha_to_hex64(const uint8_t sha[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hex[(sha[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[sha[i] & 0x0F];
    }
    out[64] = '\0';
}

static void req_ota_begin_full(uint32_t req_id, uint64_t total,
                               const uint8_t sha[32], const char *version,
                               bool has_version, int confirm)
{
    req_begin(BLE_OP_OTA_BEGIN, req_id);
    CHECK(frame_encode_varint(&s_enc, 2, total) == FRAME_OK, "encode total_size");
    char hex[65];
    sha_to_hex64(sha, hex);
    req_string(3, hex);
    if (has_version) {
        req_string(4, version);
    }
    if (confirm >= 0) {
        req_varint(5, (uint32_t)confirm);
    }
}

static void resp_string_is(uint8_t field, const char *expect)
{
    const uint8_t *data = NULL;
    size_t len = 0;
    CHECK(resp_bytes(field, &data, &len), "response string field %u missing", field);
    CHECK(len == strlen(expect) && (len == 0 || memcmp(data, expect, len) == 0),
          "response field %u='%.*s' expected '%s'", field, (int)len,
          data ? (const char *)data : "", expect);
}

static void test_ota_commands(void)
{
    setup_default();
    CHECK(do_handshake(), "handshake failed");

    uint8_t sha[32], sha2[32];
    for (int i = 0; i < 32; i++) sha[i] = (uint8_t)(0xA0 + i);
    memcpy(sha2, sha, sizeof sha2);
    sha2[0] ^= 0xFF;
    char hex2[65];
    sha_to_hex64(sha2, hex2);

    /* --- OTA_BEGIN 参数校验 --- */
    mock_reset();
    req_ota_begin_full(200, 1024, sha, NULL, false, -1);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 200, "confirm_required");
    CHECK(g_mock.ota_begin_calls == 0, "begin ops not called without confirm");

    mock_reset();
    req_ota_begin_full(201, 1024, sha, NULL, false, 0);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 201, "confirm_required");
    CHECK(g_mock.ota_begin_calls == 0, "begin ops not called when confirm=0");

    mock_reset();
    req_ota_begin_full(202, 0, sha, NULL, false, 1);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 202, "invalid_param");
    CHECK(g_mock.ota_begin_calls == 0, "zero total_size rejected before ops");

    mock_reset();
    req_begin(BLE_OP_OTA_BEGIN, 203);
    req_varint(2, 1024);
    req_varint(5, 1);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 203, "invalid_param");
    CHECK(g_mock.ota_begin_calls == 0, "missing sha rejected");

    mock_reset();
    req_begin(BLE_OP_OTA_BEGIN, 204);
    req_varint(2, 1024);
    req_string(3, "abcd");
    req_varint(5, 1);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 204, "invalid_param");

    mock_reset();
    req_begin(BLE_OP_OTA_BEGIN, 205);
    req_varint(2, 1024);
    char bad_hex[65];
    memset(bad_hex, 'z', 64);
    bad_hex[64] = '\0';
    req_string(3, bad_hex);
    req_varint(5, 1);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 205, "invalid_param");
    CHECK(g_mock.ota_begin_calls == 0, "non-hex sha rejected");

    mock_reset();
    char longv[33];
    memset(longv, 'v', 32);
    longv[32] = '\0';
    req_ota_begin_full(206, 1024, sha, longv, true, 1);
    send_req();
    expect_err(BLE_OP_OTA_BEGIN, 206, "invalid_param");
    CHECK(g_mock.ota_begin_calls == 0, "oversized version rejected");

    /* --- OTA_BEGIN 成功（无版本 / 带版本 / 64 位 total_size） --- */
    mock_reset();
    req_ota_begin_full(210, 1024, sha, NULL, false, 1);
    send_req();
    expect_ok(BLE_OP_OTA_BEGIN, 210);
    CHECK(g_mock.ota_begin_calls == 1 && g_mock.ota_total == 1024 &&
          memcmp(g_mock.ota_sha, sha, 32) == 0 && !g_mock.ota_version_present,
          "ota_begin ops args (no version)");
    uint32_t v = 0;
    CHECK(resp_varint(10, &v) && v == 249, "begin field10 chunk_max=%u", (unsigned)v);
    CHECK(resp_varint(11, &v) && v == 4096, "begin field11 window=%u", (unsigned)v);
    CHECK(resp_varint(12, &v) && v == 0x680000, "begin field12 max_image_size=%u", (unsigned)v);
    CHECK(resp_varint(13, &v) && v == 0x680000, "begin field13 partition_size=%u", (unsigned)v);

    mock_reset();
    req_ota_begin_full(211, 2048, sha, "2.10.0", true, 1);
    send_req();
    expect_ok(BLE_OP_OTA_BEGIN, 211);
    CHECK(g_mock.ota_version_present && strcmp(g_mock.ota_version, "2.10.0") == 0,
          "ota_begin version passed");

    mock_reset();
    req_ota_begin_full(212, (uint64_t)1 << 32, sha, NULL, false, 1);
    send_req();
    expect_ok(BLE_OP_OTA_BEGIN, 212);
    CHECK(g_mock.ota_total == ((uint64_t)1 << 32), "64-bit total_size decoded");

    /* --- OTA_BEGIN 错误映射 --- */
    struct { esp_err_t err; const char *code; } begin_errs[] = {
        { ESP_ERR_INVALID_STATE, "busy" },
        { ESP_ERR_INVALID_SIZE,  "too_large" },
        { ESP_ERR_INVALID_ARG,   "invalid_param" },
        { ESP_ERR_NO_MEM,        "no_mem" },
        { ESP_FAIL,              "flash_error" },
    };
    for (size_t i = 0; i < sizeof begin_errs / sizeof begin_errs[0]; i++) {
        mock_reset();
        g_mock.ota_begin_err = begin_errs[i].err;
        req_ota_begin_full(220u + (uint32_t)i, 1024, sha, NULL, false, 1);
        send_req();
        expect_err(BLE_OP_OTA_BEGIN, 220u + (uint32_t)i, begin_errs[i].code);
        CHECK(g_mock.ota_begin_calls == 1, "begin ops called for error case %u",
              (unsigned)i);
    }

    /* --- OTA_STATUS --- */
    mock_reset();
    req_begin(BLE_OP_OTA_STATUS, 230);
    send_req();
    expect_ok(BLE_OP_OTA_STATUS, 230);
    CHECK(g_mock.ota_status_calls == 1, "ota_status ops called");
    CHECK(resp_varint(10, &v) && v == 1, "status field10 state=%u", (unsigned)v);
    CHECK(resp_varint(11, &v) && v == 1234, "status field11 received=%u", (unsigned)v);
    CHECK(resp_varint(12, &v) && v == 1000, "status field12 written=%u", (unsigned)v);
    CHECK(resp_varint(13, &v) && v == 5000, "status field13 total=%u", (unsigned)v);
    CHECK(resp_varint(14, &v) && v == 4, "status field14 last_error=%u", (unsigned)v);

    mock_reset();
    g_mock.ota_status_err = ESP_ERR_INVALID_ARG;
    req_begin(BLE_OP_OTA_STATUS, 231);
    send_req();
    expect_err(BLE_OP_OTA_STATUS, 231, "invalid_param");

    /* --- OTA_END（可选 sha 字段 + 错误映射） --- */
    mock_reset();
    req_begin(BLE_OP_OTA_END, 240);
    send_req();
    expect_ok(BLE_OP_OTA_END, 240);
    CHECK(g_mock.ota_end_calls == 1 && !g_mock.ota_end_sha_present,
          "END without sha passes NULL");
    CHECK(resp_varint(10, &v) && v == 1, "end field10 verified=%u", (unsigned)v);
    CHECK(resp_varint(11, &v) && v == 5000, "end field11 bytes=%u", (unsigned)v);
    resp_string_is(12, "2.10.0");

    mock_reset();
    snprintf(g_mock.ota_end_version, sizeof g_mock.ota_end_version, "%s", "9.9.9");
    req_begin(BLE_OP_OTA_END, 241);
    req_string(2, hex2);
    send_req();
    expect_ok(BLE_OP_OTA_END, 241);
    CHECK(g_mock.ota_end_sha_present && memcmp(g_mock.ota_end_sha, sha2, 32) == 0,
          "END sha parsed to 32 raw bytes");
    resp_string_is(12, "9.9.9");

    mock_reset();
    req_begin(BLE_OP_OTA_END, 242);
    req_string(2, "abcd");
    send_req();
    expect_err(BLE_OP_OTA_END, 242, "invalid_param");
    CHECK(g_mock.ota_end_calls == 0, "END bad sha rejected before ops");

    struct { esp_err_t err; const char *code; } end_errs[] = {
        { ESP_ERR_INVALID_STATE,  "not_running" },
        { ESP_ERR_INVALID_CRC,    "sha_mismatch" },
        { ESP_ERR_INVALID_RESPONSE, "image_invalid" },
        { ESP_ERR_INVALID_SIZE,   "incomplete" },
        { ESP_FAIL,               "flash_error" },
    };
    for (size_t i = 0; i < sizeof end_errs / sizeof end_errs[0]; i++) {
        mock_reset();
        g_mock.ota_end_err = end_errs[i].err;
        req_begin(BLE_OP_OTA_END, 250u + (uint32_t)i);
        send_req();
        expect_err(BLE_OP_OTA_END, 250u + (uint32_t)i, end_errs[i].code);
        CHECK(g_mock.ota_end_calls == 1, "end ops called for error case %u",
              (unsigned)i);
    }

    /* OTA_END 失败响应：优先按 OTA_STATUS.last_error 映射新错误码 12–18 */
    struct { uint32_t last_error; const char *code; } end_last_errors[] = {
        { 3, "too_large" }, { 6, "sha_mismatch" }, { 7, "image_invalid" },
        { 11, "incomplete" }, { 12, "identity_missing" },
        { 13, "identity_invalid" }, { 14, "identity_conflict" },
        { 15, "profile_mismatch" }, { 16, "hardware_mismatch" },
        { 17, "version_mismatch" }, { 18, "size_mismatch" },
    };
    for (size_t i = 0; i < sizeof end_last_errors / sizeof end_last_errors[0]; i++) {
        mock_reset();
        g_mock.ota_end_err = ESP_ERR_INVALID_RESPONSE;
        g_mock.ota_status_last_error = end_last_errors[i].last_error;
        req_begin(BLE_OP_OTA_END, 270u + (uint32_t)i);
        send_req();
        expect_err(BLE_OP_OTA_END, 270u + (uint32_t)i, end_last_errors[i].code);
        CHECK(g_mock.ota_status_calls == 1, "END failure reads OTA_STATUS once");
    }

    /* --- OTA_ABORT --- */
    mock_reset();
    req_begin(BLE_OP_OTA_ABORT, 260);
    send_req();
    expect_ok(BLE_OP_OTA_ABORT, 260);
    CHECK(g_mock.ota_abort_calls == 1, "ota_abort ops called");
    CHECK(resp_varint(10, &v) && v == 1, "abort field10 aborted=%u", (unsigned)v);

    mock_reset();
    g_mock.ota_abort_err = ESP_ERR_INVALID_STATE;
    req_begin(BLE_OP_OTA_ABORT, 261);
    send_req();
    expect_err(BLE_OP_OTA_ABORT, 261, "invalid_state");

    /* --- OTA 期间其它管理命令 busy --- */
    mock_reset();
    g_mock.ota_active = true;
    static const uint8_t blocked_ops[] = {
        BLE_OP_WIFI_SCAN, BLE_OP_WIFI_SET, BLE_OP_SET_LINK_CFG,
        BLE_OP_REBOOT, BLE_OP_FACTORY_RESET,
    };
    for (size_t i = 0; i < sizeof blocked_ops / sizeof blocked_ops[0]; i++) {
        req_begin(blocked_ops[i], 300u + (uint32_t)i);
        send_req();
        expect_err(blocked_ops[i], 300u + (uint32_t)i, "busy");
    }
    CHECK(g_mock.scan_calls == 0 && g_mock.wifi_set_calls == 0 &&
          g_mock.link_set_calls == 0 &&
          g_mock.reboot_calls == 0 && g_mock.factory_calls == 0,
          "blocked management ops must not execute while OTA active");
    CHECK(g_mock.ota_active_calls == (int)(sizeof blocked_ops / sizeof blocked_ops[0]),
          "ota_active checked for each blocked command");

    /* 只读查询在 OTA 期间仍允许 */
    mock_reset(); g_mock.ota_active = true;
    req_begin(BLE_OP_GET_INFO, 320); send_req();
    expect_ok(BLE_OP_GET_INFO, 320);
    CHECK(g_mock.info_calls == 1, "GET_INFO allowed during OTA");
    mock_reset(); g_mock.ota_active = true;
    req_begin(BLE_OP_GET_STATUS, 321); send_req();
    expect_ok(BLE_OP_GET_STATUS, 321);
    CHECK(g_mock.status_calls == 1, "GET_STATUS allowed during OTA");
    mock_reset(); g_mock.ota_active = true;
    req_begin(BLE_OP_GET_LINK_CFG, 322); send_req();
    expect_ok(BLE_OP_GET_LINK_CFG, 322);
    CHECK(g_mock.link_get_calls == 1, "GET_LINK_CFG allowed during OTA");
    /* OTA_STATUS/OTA_ABORT/OTA_END/OTA_BEGIN 不被 busy 门控拦截 */
    mock_reset(); g_mock.ota_active = true;
    req_begin(BLE_OP_OTA_STATUS, 330); send_req();
    expect_ok(BLE_OP_OTA_STATUS, 330);
    CHECK(g_mock.ota_status_calls == 1, "OTA_STATUS during OTA");
    mock_reset(); g_mock.ota_active = true;
    req_begin(BLE_OP_OTA_ABORT, 331); send_req();
    expect_ok(BLE_OP_OTA_ABORT, 331);
    CHECK(g_mock.ota_abort_calls == 1, "OTA_ABORT during OTA");
    mock_reset(); g_mock.ota_active = true;
    req_begin(BLE_OP_OTA_END, 332); send_req();
    expect_ok(BLE_OP_OTA_END, 332);
    CHECK(g_mock.ota_end_calls == 1, "OTA_END during OTA (ops decides)");
    mock_reset(); g_mock.ota_active = true;
    req_ota_begin_full(333, 1024, sha, NULL, false, 1); send_req();
    expect_ok(BLE_OP_OTA_BEGIN, 333);
    CHECK(g_mock.ota_begin_calls == 1, "OTA_BEGIN during OTA (ops returns busy)");

    /* 非 OTA 态恢复管理命令 */
    mock_reset();
    req_begin(BLE_OP_WIFI_SCAN, 340); send_req();
    expect_ok(BLE_OP_WIFI_SCAN, 340);
    CHECK(g_mock.scan_calls == 1, "WIFI_SCAN allowed when OTA inactive");

    teardown_default();
}

/* ==================================================================== */
/* 测试：20 B MTU 下的长命令分片重组                                       */
/* ==================================================================== */

static void test_small_mtu_reassembly(void)
{
    setup_default();
    CHECK(do_handshake(), "handshake failed");

    /* 约 300 B 的 SET_LINK_CFG（带一个未使用的大字段做填充）：
     * att_payload=20 ⇒ 每片数据 12 B ⇒ 多片重组。 */
    uint8_t data[300];
    for (size_t i = 0; i < sizeof data; i++) {
        data[i] = (uint8_t)(i * 7u + 3u);
    }
    mock_reset();
    req_begin(BLE_OP_SET_LINK_CFG, 150);
    req_string(2, "long.example.com");
    req_varint(3, 8443);
    req_bytes(9, data, sizeof data);
    CHECK(req_len() > 300, "request should be >300 B");
    send_req_frag(20);
    expect_ok(BLE_OP_SET_LINK_CFG, 150);
    CHECK(g_mock.link_set_calls == 1, "link_set calls");
    CHECK(strcmp(g_mock.last_host, "long.example.com") == 0, "reassembled host=%s",
          g_mock.last_host);
    CHECK(g_mock.last_port == 8443, "reassembled port");

    /* 同样的请求用 247 MTU（单片数据 239 B）也能重组 */
    mock_reset();
    req_begin(BLE_OP_SET_LINK_CFG, 151);
    req_string(2, "long.example.com");
    req_varint(3, 8443);
    req_bytes(9, data, sizeof data);
    send_req_frag(247);
    expect_ok(BLE_OP_SET_LINK_CFG, 151);
    CHECK(g_mock.link_set_calls == 1, "247 MTU link_set calls");

    teardown_default();
}

/* ==================================================================== */
/* 测试：响应分片工具                                                     */
/* ==================================================================== */

static void test_frag_iter(void)
{
    uint8_t frame[64];
    for (size_t i = 0; i < sizeof frame; i++) {
        frame[i] = (uint8_t)i;
    }
    ble_proto_frag_iter_t it;
    uint8_t out[64];

    /* 20 B 请求/响应帧，att_payload=20 ⇒ 数据区 12 B：2 片（12 + 8） */
    ble_proto_frag_iter_init(&it, frame, 20, 20);
    size_t n = ble_proto_frag_iter_next(&it, out, sizeof out);
    CHECK(n == 8 + 12, "first frag len=%u", (unsigned)n);
    CHECK(out[0] == BLE_PROTO_FRAG_VER && out[1] == frame[0], "first header");
    CHECK(out[2] == BLE_PROTO_FRAG_FLAG_FIRST, "first flags=0x%02x", out[2]);
    CHECK(out[3] == 0, "first seq");
    CHECK(out[4] == 0 && out[5] == 0, "first offset");
    CHECK(out[6] == 20 && out[7] == 0, "first total");
    CHECK(memcmp(&out[8], &frame[0], 12) == 0, "first payload");

    n = ble_proto_frag_iter_next(&it, out, sizeof out);
    CHECK(n == 8 + 8, "last frag len=%u", (unsigned)n);
    CHECK(out[2] == BLE_PROTO_FRAG_FLAG_LAST, "last flags=0x%02x", out[2]);
    CHECK(out[3] == 1, "last seq");
    CHECK(out[4] == 12 && out[5] == 0, "last offset");
    CHECK(out[6] == 20 && out[7] == 0, "last total");
    CHECK(memcmp(&out[8], &frame[12], 8) == 0, "last payload");

    CHECK(ble_proto_frag_iter_next(&it, out, sizeof out) == 0, "iterator exhausted");

    /* 单片消息也必须带分片头（FIRST|LAST） */
    ble_proto_frag_iter_init(&it, frame, 3, 20);
    n = ble_proto_frag_iter_next(&it, out, sizeof out);
    CHECK(n == 8 + 3, "single frag len=%u", (unsigned)n);
    CHECK(out[2] == (BLE_PROTO_FRAG_FLAG_FIRST | BLE_PROTO_FRAG_FLAG_LAST),
          "single frag flags=0x%02x", out[2]);
    CHECK(ble_proto_frag_iter_next(&it, out, sizeof out) == 0, "single exhausted");

    /* 极小 MTU：att_payload=8 ⇒ max_frag=1，逐字节推进且不死循环 */
    ble_proto_frag_iter_init(&it, frame, 5, 8);
    size_t total = 0;
    int count = 0;
    while ((n = ble_proto_frag_iter_next(&it, out, sizeof out)) > 0) {
        total += n - 8;
        count++;
        if (count > 10) {
            break;
        }
    }
    CHECK(total == 5 && count == 5, "max_frag=1 progress total=%u count=%d",
          (unsigned)total, count);

    /* cap <= 8 ⇒ 0；frame_len=0 ⇒ 0；frame=NULL ⇒ 0 */
    ble_proto_frag_iter_init(&it, frame, 5, 20);
    CHECK(ble_proto_frag_iter_next(&it, out, 8) == 0, "cap=8 must return 0");
    ble_proto_frag_iter_init(&it, frame, 0, 20);
    CHECK(ble_proto_frag_iter_next(&it, out, sizeof out) == 0, "empty frame must return 0");
    ble_proto_frag_iter_init(&it, NULL, 5, 20);
    CHECK(ble_proto_frag_iter_next(&it, out, sizeof out) == 0, "NULL frame must return 0");
    CHECK(ble_proto_frag_iter_next(NULL, out, sizeof out) == 0, "NULL it must return 0");
}

/* ==================================================================== */
/* main                                                                  */
/* ==================================================================== */

/* ==================================================================== */
/* TX 固定槽池（R4.3 tx_pool.c）                                          */
/* ==================================================================== */

static union {
    uint64_t align;
    uint8_t bytes[4096];
} s_tx_pool_storage;

static void test_pool_lock_fn(void *ctx)
{
    (void)pthread_mutex_lock((pthread_mutex_t *)ctx);
}

static void test_pool_unlock_fn(void *ctx)
{
    (void)pthread_mutex_unlock((pthread_mutex_t *)ctx);
}

static void test_tx_pool_basic(void)
{
    const size_t need = ble_tx_pool_bytes(3);
    CHECK(need > 0 && need <= sizeof(s_tx_pool_storage.bytes),
          "ble_tx_pool_bytes(3)=%u", (unsigned)need);
    ble_tx_pool_t *pool = ble_tx_pool_init(s_tx_pool_storage.bytes,
                                           sizeof(s_tx_pool_storage.bytes), 3, NULL);
    CHECK(pool != NULL, "tx pool init failed");
    if (pool == NULL) {
        return;
    }
    CHECK(ble_tx_pool_free_count(pool) == 3, "initial free count");
    uint8_t idx[3] = {0};
    ble_tx_slot_t *slot[3] = {NULL, NULL, NULL};
    for (int i = 0; i < 3; i++) {
        slot[i] = ble_tx_pool_acquire(pool, &idx[i]);
        CHECK(slot[i] != NULL, "acquire slot %d", i);
        if (slot[i] == NULL) {
            return;
        }
        CHECK(idx[i] < 3, "idx %u out of range", (unsigned)idx[i]);
        slot[i]->generation = (uint32_t)(0x100u + (uint32_t)i);
        slot[i]->conn_handle = (uint16_t)(i + 1);
        slot[i]->len = 2;
        slot[i]->data[0] = 0x80;
        slot[i]->data[1] = (uint8_t)i;
    }
    CHECK(ble_tx_pool_free_count(pool) == 0, "pool should be full");
    uint8_t extra = BLE_TX_POOL_INVALID_IDX;
    CHECK(ble_tx_pool_acquire(pool, &extra) == NULL, "full pool must return NULL");
    ble_tx_pool_stats_t st;
    ble_tx_pool_get_stats(pool, &st);
    CHECK(st.acquired == 3 && st.full_drops == 1 && st.max_used == 3,
          "stats acquired=%u full=%u max=%u", (unsigned)st.acquired,
          (unsigned)st.full_drops, (unsigned)st.max_used);
    CHECK(!ble_tx_pool_release(pool, 9), "invalid idx release must fail");
    CHECK(ble_tx_pool_release(pool, idx[0]), "release idx0 failed");
    CHECK(!ble_tx_pool_release(pool, idx[0]), "double release must fail");
    ble_tx_pool_get_stats(pool, &st);
    CHECK(st.released == 1 && st.double_releases == 1 && st.invalid_ops == 1,
          "stats released=%u double=%u invalid=%u", (unsigned)st.released,
          (unsigned)st.double_releases, (unsigned)st.invalid_ops);
    uint8_t ridx = BLE_TX_POOL_INVALID_IDX;
    ble_tx_slot_t *reused = ble_tx_pool_acquire(pool, &ridx);
    CHECK(reused != NULL && ridx == idx[0], "lowest free slot should be reused");
    CHECK(reused != NULL && reused->generation == 0 && reused->len == 0 &&
          reused->conn_handle == 0, "reused slot header must be cleared");
    CHECK(ble_tx_pool_slot(pool, 0) != NULL && ble_tx_pool_slot(pool, 3) == NULL,
          "slot helper bounds");
    CHECK(ble_tx_pool_release(pool, ridx), "release reused slot failed");
    CHECK(ble_tx_pool_release(pool, idx[1]), "release idx1 failed");
    CHECK(ble_tx_pool_release(pool, idx[2]), "release idx2 failed");
    CHECK(ble_tx_pool_free_count(pool) == 3, "pool should be free again");
    CHECK(ble_tx_pool_init(NULL, 4096, 3, NULL) == NULL, "NULL mem must fail");
    CHECK(ble_tx_pool_init(s_tx_pool_storage.bytes, 4096, 0, NULL) == NULL,
          "0 slots must fail");
    CHECK(ble_tx_pool_init(s_tx_pool_storage.bytes, 4096, 9, NULL) == NULL,
          ">8 slots must fail");
    CHECK(ble_tx_pool_init(s_tx_pool_storage.bytes, 16, 3, NULL) == NULL,
          "small buffer must fail");
    ble_tx_pool_lock_t bad_lock = {test_pool_lock_fn, NULL, NULL};
    CHECK(ble_tx_pool_init(s_tx_pool_storage.bytes, 4096, 3, &bad_lock) == NULL,
          "half lock callbacks must fail");
    CHECK(ble_tx_pool_bytes(0) == 0 && ble_tx_pool_bytes(9) == 0,
          "ble_tx_pool_bytes range");
    ble_tx_pool_stats_t zero;
    ble_tx_pool_get_stats(NULL, &zero);
    CHECK(zero.acquired == 0 && zero.released == 0, "NULL stats must be zero");
    CHECK(!ble_tx_pool_release(NULL, 0), "NULL pool release must fail");
}

static void test_tx_pool_disconnect_retry(void)
{
    ble_tx_pool_t *pool = ble_tx_pool_init(s_tx_pool_storage.bytes,
                                           sizeof(s_tx_pool_storage.bytes), 3, NULL);
    CHECK(pool != NULL, "tx pool re-init failed");
    if (pool == NULL) {
        return;
    }
    uint8_t idx[3] = {0};
    for (int i = 0; i < 3; i++) {
        CHECK(ble_tx_pool_acquire(pool, &idx[i]) != NULL, "acquire for drain %d", i);
    }
    /* Held active slot during notify retries: no release, no extra acquire must succeed. */
    ble_tx_pool_stats_t before;
    ble_tx_pool_get_stats(pool, &before);
    for (int retry = 0; retry < 5; retry++) {
        uint8_t tmp = BLE_TX_POOL_INVALID_IDX;
        CHECK(ble_tx_pool_acquire(pool, &tmp) == NULL, "retry %d pool still full", retry);
    }
    ble_tx_pool_stats_t after;
    ble_tx_pool_get_stats(pool, &after);
    CHECK(after.acquired == before.acquired && after.released == before.released,
          "retry loop must not change ownership");
    CHECK(after.full_drops == before.full_drops + 5, "full drops counted per retry");
    /* Disconnect flush: drop queued frames (idx1/idx2) then active slot idx0. */
    CHECK(ble_tx_pool_release(pool, idx[2]), "flush queued idx2");
    CHECK(ble_tx_pool_release(pool, idx[1]), "flush queued idx1");
    CHECK(ble_tx_pool_release(pool, idx[0]), "flush active idx0");
    CHECK(ble_tx_pool_free_count(pool) == 3, "all slots free after disconnect flush");
    CHECK(!ble_tx_pool_release(pool, idx[0]), "duplicate flush must be rejected");
    /* Reacquire after flush: all indices distinct, then release all. */
    uint32_t seen = 0;
    uint8_t nidx[3] = {0};
    for (int i = 0; i < 3; i++) {
        CHECK(ble_tx_pool_acquire(pool, &nidx[i]) != NULL, "reacquire %d", i);
        CHECK(nidx[i] < 3 && (seen & (1u << nidx[i])) == 0, "distinct idx after flush");
        seen |= 1u << nidx[i];
    }
    for (int i = 0; i < 3; i++) {
        CHECK(ble_tx_pool_release(pool, nidx[i]), "release reacquired %d", i);
    }
    CHECK(ble_tx_pool_free_count(pool) == 3, "free after flush/reacquire");
}

typedef struct {
    ble_tx_pool_t *pool;
    int tid;
    int loops;
    int acquired;
    int errors;
} tx_pool_thread_arg_t;

static void *tx_pool_thread_main(void *arg)
{
    tx_pool_thread_arg_t *a = (tx_pool_thread_arg_t *)arg;
    for (int i = 0; i < a->loops; i++) {
        uint8_t idx = BLE_TX_POOL_INVALID_IDX;
        ble_tx_slot_t *slot = ble_tx_pool_acquire(a->pool, &idx);
        if (slot == NULL) {
            continue;
        }
        const uint32_t mark = 0x1000u + (uint32_t)a->tid;
        slot->generation = mark;
        slot->len = 1;
        slot->data[0] = (uint8_t)(mark & 0x7fu);
        for (volatile int spin = 0; spin < 200; spin++) {
        }
        if (slot->generation != mark || slot->len != 1 ||
            slot->data[0] != (uint8_t)(mark & 0x7fu)) {
            a->errors++;
        }
        if (!ble_tx_pool_release(a->pool, idx)) {
            a->errors++;
        }
        a->acquired++;
    }
    return NULL;
}

static void test_tx_pool_concurrency(void)
{
    pthread_mutex_t mu;
    CHECK(pthread_mutex_init(&mu, NULL) == 0, "pthread_mutex_init");
    ble_tx_pool_lock_t lock = {test_pool_lock_fn, test_pool_unlock_fn, &mu};
    ble_tx_pool_t *pool = ble_tx_pool_init(s_tx_pool_storage.bytes,
                                           sizeof(s_tx_pool_storage.bytes), 3, &lock);
    CHECK(pool != NULL, "tx pool init with lock failed");
    if (pool == NULL) {
        (void)pthread_mutex_destroy(&mu);
        return;
    }
    enum { THREADS = 4, LOOPS = 400 };
    pthread_t th[THREADS];
    tx_pool_thread_arg_t args[THREADS];
    int created = 0;
    for (int i = 0; i < THREADS; i++) {
        args[i].pool = pool;
        args[i].tid = i;
        args[i].loops = LOOPS;
        args[i].acquired = 0;
        args[i].errors = 0;
        if (pthread_create(&th[i], NULL, tx_pool_thread_main, &args[i]) == 0) {
            created++;
        } else {
            CHECK(false, "pthread_create %d failed", i);
            args[i].loops = 0;
        }
    }
    for (int i = 0; i < THREADS; i++) {
        if (i < created) {
            (void)pthread_join(th[i], NULL);
        }
    }
    int total_acquired = 0;
    int total_errors = 0;
    for (int i = 0; i < THREADS; i++) {
        total_acquired += args[i].acquired;
        total_errors += args[i].errors;
    }
    ble_tx_pool_stats_t st;
    ble_tx_pool_get_stats(pool, &st);
    CHECK(total_errors == 0, "concurrent slot ownership errors=%d", total_errors);
    CHECK(total_acquired > 0, "no successful concurrent acquires");
    CHECK(st.acquired == (uint32_t)total_acquired &&
          st.released == (uint32_t)total_acquired,
          "stats acquired=%u released=%u thread_acquired=%d",
          (unsigned)st.acquired, (unsigned)st.released, total_acquired);
    CHECK(st.double_releases == 0 && st.invalid_ops == 0,
          "unexpected double/invalid releases");
    CHECK(st.max_used <= 3, "max_used=%u > slots", (unsigned)st.max_used);
    CHECK(ble_tx_pool_free_count(pool) == 3, "pool leaked slots after concurrency");
    (void)pthread_mutex_destroy(&mu);
}

int main(void)
{
    printf("ble_proto_tests: start\n");

    /* 先自检测试侧 HMAC 实现（RFC 4231 case 1），避免"两边一起错" */
    {
        uint8_t key[20];
        memset(key, 0x0b, sizeof key);
        const char *msg = "Hi There";
        uint8_t mac[32];
        tests_hmac_sha256(key, sizeof key, (const uint8_t *)msg, strlen(msg), mac);
        char hex[65];
        tests_to_hex(mac, 32, hex);
        CHECK(strcmp(hex, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7") == 0,
              "test HMAC self-check failed: %s", hex);
    }

    test_lifecycle();
    test_unauthorized_gate();
    test_unprovisioned_whitelist();
    test_provisioning_configured();
    test_provisioning_error_codes_and_hot_apply();
    test_provision_timeout_keeps_already_configured();
    test_provisioning_ota_busy();
    test_handshake();
    test_timeouts();
    test_fragment_errors();
    test_get_info_status();
    test_wifi_commands();
    test_link_cfg_commands();
    test_reboot_factory();
    test_ota_commands();
    test_small_mtu_reassembly();
    test_frag_iter();
    test_tx_pool_basic();
    test_tx_pool_disconnect_retry();
    test_tx_pool_concurrency();

    if (s_failures == 0) {
        printf("ble_proto_tests: all checks passed\n");
        return 0;
    }
    printf("ble_proto_tests: %d check(s) FAILED\n", s_failures);
    return 1;
}
