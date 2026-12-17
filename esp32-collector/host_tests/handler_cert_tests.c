/*
 * handler_cert_tests.c — MSG_CERT_PUSH (0x24) 处理链路宿主测试
 *
 * 被测：handler_cert.c（解析/ACK 编码/stage->verify->trial->activate 流程）
 * 依赖：cert_store（RAM 假后端）+ frame_codec（真实编解码）。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "handler_cert.h"
#include "cert_store.h"
#include "frame_codec.h"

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

/* ── 宿主桩：日志 / 错误名 ── */
void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ESP_OK";
    case ESP_FAIL: return "ESP_FAIL";
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    default: return "ESP_ERR";
    }
}

/* ── RAM 假后端（同 cert_store_tests） ── */
static uint8_t g_flash[CERT_SLOT_COUNT][CERT_STORE_SLOT_BYTES];
static bool g_fail_write[CERT_SLOT_COUNT];

/* ── 锁 mock（P1-4）：验证 handler 整段事务持锁且不成对漏解 ── */
static int g_lock_calls;
static int g_unlock_calls;
static int g_lock_depth;
static int g_max_lock_depth;
static bool g_require_lock;
static int g_unlocked_io_calls;

static void mock_lock(void *ctx)
{
    (void)ctx;
    g_lock_calls++;
    g_lock_depth++;
    if (g_lock_depth > g_max_lock_depth) g_max_lock_depth = g_lock_depth;
}

static void mock_unlock(void *ctx)
{
    (void)ctx;
    g_unlock_calls++;
    if (g_lock_depth > 0) g_lock_depth--;
}

static const cert_store_lock_ops_t s_lock_ops = {
    .lock = mock_lock,
    .unlock = mock_unlock,
    .ctx = NULL,
};

static void reset_lock_counters(void)
{
    g_lock_calls = 0;
    g_unlock_calls = 0;
    g_lock_depth = 0;
    g_max_lock_depth = 0;
    g_require_lock = false;
    g_unlocked_io_calls = 0;
}

static esp_err_t fake_read(void *ctx, cert_slot_t slot, size_t offset,
                           uint8_t *buf, size_t len)
{
    (void)ctx;
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    if (offset > CERT_STORE_SLOT_BYTES || len > CERT_STORE_SLOT_BYTES - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(buf, &g_flash[slot][offset], len);
    return ESP_OK;
}

static esp_err_t fake_write(void *ctx, cert_slot_t slot, size_t offset,
                            const uint8_t *buf, size_t len)
{
    (void)ctx;
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    if (offset > CERT_STORE_SLOT_BYTES || len > CERT_STORE_SLOT_BYTES - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_require_lock && g_lock_depth <= 0) g_unlocked_io_calls++;
    if (g_fail_write[slot]) return ESP_FAIL;
    memcpy(&g_flash[slot][offset], buf, len);
    return ESP_OK;
}

static esp_err_t fake_erase(void *ctx, cert_slot_t slot)
{
    (void)ctx;
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    if (g_require_lock && g_lock_depth <= 0) g_unlocked_io_calls++;
    memset(g_flash[slot], 0xFF, CERT_STORE_SLOT_BYTES);
    return ESP_OK;
}

static esp_err_t fake_write_header(void *ctx, cert_slot_t slot,
                                   const uint8_t header[CERT_SLOT_HEADER_BYTES])
{
    (void)ctx;
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    if (g_require_lock && g_lock_depth <= 0) g_unlocked_io_calls++;
    memcpy(&g_flash[slot][0], header, CERT_SLOT_HEADER_BYTES);
    return ESP_OK;
}

static const cert_store_io_t s_fake_io = {
    .read = fake_read,
    .write = fake_write,
    .erase = fake_erase,
    .write_header = fake_write_header,
    .ctx = NULL,
};

const cert_store_io_t *cert_store_default_io(void);
const cert_store_io_t *cert_store_default_io(void)
{
    return &s_fake_io;
}

/* ── 测试材料 ── */
static const char PEM_CA_A[] =
    "-----BEGIN CERTIFICATE-----\nFAKE-CA-A\n-----END CERTIFICATE-----\n";
static const char PEM_CERT_A[] =
    "-----BEGIN CERTIFICATE-----\nFAKE-CERT-A\n-----END CERTIFICATE-----\n";
static const char PEM_KEY_A[] =
    "-----BEGIN PRIVATE KEY-----\nFAKE-KEY-A\n-----END PRIVATE KEY-----\n";
static const char PEM_CA_B[] =
    "-----BEGIN CERTIFICATE-----\nFAKE-CA-B\n-----END CERTIFICATE-----\n";
static const char PEM_CERT_B[] =
    "-----BEGIN CERTIFICATE-----\nFAKE-CERT-B\n-----END CERTIFICATE-----\n";
static const char PEM_KEY_B[] =
    "-----BEGIN EC PRIVATE KEY-----\nFAKE-KEY-B\n-----END EC PRIVATE KEY-----\n";

static const uint8_t BLE_KEY_A[16] = { 0xA0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const uint8_t BLE_KEY_B[16] = { 0xB0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

static void flash_reset(void)
{
    memset(g_flash, 0xFF, sizeof(g_flash));
    memset(g_fail_write, 0, sizeof(g_fail_write));
    cert_store_set_legacy_loader(NULL, NULL);
    cert_store_set_lock_ops(NULL);
    reset_lock_counters();
    cert_store_init();
}

static void setup_active_a(uint32_t epoch)
{
    cert_bundle_t b;
    memset(&b, 0, sizeof(b));
    b.ca_pem = (const uint8_t *)PEM_CA_A;   b.ca_len = strlen(PEM_CA_A);
    b.cert_pem = (const uint8_t *)PEM_CERT_A; b.cert_len = strlen(PEM_CERT_A);
    b.key_pem = (const uint8_t *)PEM_KEY_A;  b.key_len = strlen(PEM_KEY_A);
    b.epoch = epoch;
    b.has_ble_auth_key = true;
    memcpy(b.ble_auth_key, BLE_KEY_A, 16);
    CHECK(cert_store_stage(CERT_SLOT_A, &b) == ESP_OK, "setup stage A");
    CHECK(cert_store_activate(CERT_SLOT_A) == ESP_OK, "setup activate A");
}

/* ── 钩子 ── */
static esp_err_t g_trial_result;
static int g_trial_calls;
static int g_apply_calls;
static bool g_trial_saw_lock;
static uint8_t g_ack[512];
static size_t g_ack_len;
static int g_ack_count;

static esp_err_t hook_trial(const cert_bundle_t *candidate)
{
    g_trial_calls++;
    g_trial_saw_lock = (g_lock_depth > 0);
    if (candidate == NULL) return ESP_ERR_INVALID_ARG;
    return g_trial_result;
}

static bool hook_send_ack(const uint8_t *payload, size_t len)
{
    if (len > sizeof(g_ack)) return false;
    memcpy(g_ack, payload, len);
    g_ack_len = len;
    g_ack_count++;
    return true;
}

static void hook_apply(void)
{
    g_apply_calls++;
}

static void setup_hooks(bool with_trial)
{
    handler_cert_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.trial_connect = with_trial ? hook_trial : NULL;
    hooks.send_ack = hook_send_ack;
    hooks.apply = hook_apply;
    handler_cert_set_hooks(&hooks);
    g_trial_result = ESP_OK;
    g_trial_calls = 0;
    g_apply_calls = 0;
    g_trial_saw_lock = false;
    g_ack_count = 0;
    g_ack_len = 0;
    memset(g_ack, 0, sizeof(g_ack));
}

/* ── 组帧 ── */
static size_t build_push(uint8_t *buf, size_t cap, uint32_t epoch,
                         const char *ca, const char *cert, const char *key,
                         const uint8_t *ble_key, bool has_ble,
                         int slot_hint, bool corrupt_sha, bool omit_sha,
                         bool omit_pems)
{
    frame_encoder_t enc;
    frame_encoder_init(&enc, buf, cap, MSG_CERT_PUSH);
    frame_encode_varint(&enc, 1, epoch);
    if (!omit_sha) {
        uint8_t digest[32];
        char hex[65];
        cert_store_sha256_parts((const uint8_t *)ca, strlen(ca),
                                (const uint8_t *)cert, strlen(cert),
                                (const uint8_t *)key, strlen(key), digest);
        cert_store_sha256_hex(digest, hex);
        if (corrupt_sha) hex[0] = (hex[0] == '0') ? '1' : '0';
        frame_encode_bytes(&enc, 2, (const uint8_t *)hex, 64);
    }
    if (!omit_pems) {
        frame_encode_bytes(&enc, 3, (const uint8_t *)ca, strlen(ca));
        frame_encode_bytes(&enc, 4, (const uint8_t *)cert, strlen(cert));
        frame_encode_bytes(&enc, 5, (const uint8_t *)key, strlen(key));
    }
    if (has_ble) frame_encode_bytes(&enc, 6, ble_key, CERT_BLE_AUTH_KEY_LEN);
    if (slot_hint >= 0) frame_encode_varint(&enc, 7, (uint64_t)slot_hint);
    return frame_encoder_size(&enc);
}

typedef struct {
    uint32_t epoch;
    uint32_t status;
    uint32_t active_slot;
    uint32_t active_epoch;
    bool has_reason;
    char reason[128];
} ack_t;

static bool parse_ack(const uint8_t *buf, size_t len, ack_t *out)
{
    memset(out, 0, sizeof(*out));
    if (len < 2 || buf[0] != MSG_CERT_PUSH_ACK) return false;
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, buf, len) != FRAME_OK) return false;
    frame_field_t f;
    frame_err_t err;
    while ((err = frame_decoder_next(&dec, &f)) == FRAME_OK) {
        switch (f.field_num) {
        case 1:
            if (f.wire_type == WIRE_VARINT) out->epoch = (uint32_t)f.value.varint;
            break;
        case 2:
            if (f.wire_type == WIRE_VARINT) out->status = (uint32_t)f.value.varint;
            break;
        case 3:
            if (f.wire_type == WIRE_LENGTH_DELIMITED) {
                size_t n = f.value.bytes.len;
                if (n >= sizeof(out->reason)) n = sizeof(out->reason) - 1;
                memcpy(out->reason, f.value.bytes.ptr, n);
                out->reason[n] = 0;
                out->has_reason = true;
            }
            break;
        case 4:
            if (f.wire_type == WIRE_VARINT) out->active_slot = (uint32_t)f.value.varint;
            break;
        case 5:
            if (f.wire_type == WIRE_VARINT) out->active_epoch = (uint32_t)f.value.varint;
            break;
        default:
            break;
        }
    }
    return err == FRAME_DONE;
}

static void run_process(const uint8_t *buf, size_t len)
{
    frame_decoder_t dec;
    CHECK(frame_decoder_init(&dec, buf, len) == FRAME_OK, "frame decoder init");
    handler_cert_process(&dec);
}

/* ══════════════════════════ 用例 ══════════════════════════ */

static void test_success_flow(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                          -1, false, false, false);
    run_process(frame, n);

    CHECK(g_ack_count == 1, "success: exactly one ACK");
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "success: ACK parses");
    CHECK(ack.epoch == 20, "success: ACK echoes epoch 20 (got %u)", (unsigned)ack.epoch);
    CHECK(ack.status == CERT_PUSH_STATUS_OK, "success: status OK (got %u)", (unsigned)ack.status);
    CHECK(ack.active_slot == CERT_SLOT_B, "success: active slot B (got %u)", (unsigned)ack.active_slot);
    CHECK(ack.active_epoch == 20, "success: active epoch 20 (got %u)", (unsigned)ack.active_epoch);
    CHECK(g_trial_calls == 1, "success: trial connect called once");
    CHECK(g_apply_calls == 1, "success: apply hook called once");

    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_B &&
          st.epoch == 20 && st.slot_state[CERT_SLOT_A] == CERT_SLOT_STANDBY,
          "success: store has B ACTIVE 20, A STANDBY");

    cert_bundle_t loaded;
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && loaded.epoch == 20,
          "success: load returns new bundle");
    CHECK(loaded.has_ble_auth_key &&
          memcmp(loaded.ble_auth_key, BLE_KEY_B, 16) == 0,
          "success: new ble_auth_key stored");
    cert_store_bundle_free(&loaded);
}

static void test_trial_failure_keeps_old(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);
    g_trial_result = ESP_FAIL;

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                          -1, false, false, false);
    run_process(frame, n);

    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "trial fail: ACK parses");
    CHECK(ack.status == CERT_PUSH_STATUS_TRIAL_FAILED,
          "trial fail: status TRIAL_FAILED (got %u)", (unsigned)ack.status);
    CHECK(ack.active_slot == CERT_SLOT_A && ack.active_epoch == 10,
          "trial fail: ACK reports old ACTIVE A/10");
    CHECK(g_apply_calls == 0, "trial fail: apply not called");

    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "trial fail: provisional B discarded, A stays ACTIVE");
    cert_bundle_t loaded;
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && loaded.epoch == 10,
          "trial fail: load still returns old A/10");
    cert_store_bundle_free(&loaded);
}

static void test_sha_mismatch_rejected(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                          -1, true, false, false);
    run_process(frame, n);

    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "sha mismatch: ACK parses");
    CHECK(ack.status == CERT_PUSH_STATUS_REJECT, "sha mismatch: REJECT");
    CHECK(g_trial_calls == 0, "sha mismatch: no trial connect");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "sha mismatch: no slot written");
}

static void test_epoch_not_newer(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 10,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                          -1, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "same epoch rejected");
    CHECK(ack.active_slot == CERT_SLOT_A && ack.active_epoch == 10,
          "same epoch: ACK reports A/10");

    setup_hooks(true);
    n = build_push(frame, sizeof(frame), 5,
                   PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "older epoch rejected");
}

static void test_slot_hint_active_rejected(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                          0, false, false, false);   /* hint = A = active */
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "slot hint == active rejected");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "slot hint active: nothing written");
}

static void test_stage_failure_rejected(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);
    g_fail_write[CERT_SLOT_B] = true;

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                          -1, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "stage write failure -> REJECT");
    CHECK(g_trial_calls == 0, "stage failure: no trial");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A,
          "stage failure: A still ACTIVE");
}

static void test_malformed_and_missing_fields(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[512];
    /* 只有 epoch：缺 sha256 / 三段 PEM */
    frame_encoder_t enc;
    frame_encoder_init(&enc, frame, sizeof(frame), MSG_CERT_PUSH);
    frame_encode_varint(&enc, 1, 20);
    size_t n = frame_encoder_size(&enc);
    run_process(frame, n);

    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "malformed: ACK parses");
    CHECK(ack.status == CERT_PUSH_STATUS_REJECT, "malformed: REJECT");
    CHECK(g_trial_calls == 0, "malformed: no trial");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A,
          "malformed: store untouched");
}

static void test_missing_trial_hook_rejects(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(false);   /* trial_connect = NULL */

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                          -1, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack) &&
          ack.status == CERT_PUSH_STATUS_REJECT,
          "no trial hook -> REJECT (never fake success)");
    CHECK(g_apply_calls == 0, "no trial hook: apply not called");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "no trial hook: provisional discarded, A ACTIVE");
}

static void test_ble_key_optional_keeps_existing(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, NULL, false,
                          -1, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_OK,
          "no ble key in push: still OK");

    cert_store_status_t st;
    cert_bundle_t loaded;
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && st.active == CERT_SLOT_B,
          "no ble key: B active");
    CHECK(loaded.has_ble_auth_key &&
          memcmp(loaded.ble_auth_key, BLE_KEY_A, 16) == 0,
          "no ble key in push: existing ble_auth_key preserved");
    cert_store_bundle_free(&loaded);
}

static void test_ack_encode_small_buffer(void)
{
    uint8_t small[4];
    size_t len = 123;
    CHECK(!handler_cert_encode_ack(small, sizeof(small), 20, CERT_PUSH_STATUS_OK,
                                   NULL, CERT_SLOT_A, 10, &len),
          "ACK encode fails when buffer too small");
    CHECK(!handler_cert_encode_ack(NULL, 10, 20, CERT_PUSH_STATUS_OK,
                                   NULL, CERT_SLOT_A, 10, &len),
          "ACK encode rejects NULL out");
    CHECK(!handler_cert_encode_ack(small, sizeof(small), 20, CERT_PUSH_STATUS_OK,
                                   NULL, CERT_SLOT_A, 10, NULL),
          "ACK encode rejects NULL out_len");
}

static void test_idempotent_same_epoch(void)
{
    flash_reset();
    setup_active_a(10);
    setup_hooks(true);

    uint8_t frame[2048];
    /* ACK 丢失后的同 epoch 重试：材料一致 => 幂等 OK，不重复试连/激活/apply */
    size_t n = build_push(frame, sizeof(frame), 10,
                          PEM_CA_A, PEM_CERT_A, PEM_KEY_A, BLE_KEY_A, true,
                          -1, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "idem: ACK parses");
    CHECK(ack.epoch == 10 && ack.status == CERT_PUSH_STATUS_OK,
          "idem: same epoch + same material -> OK (status=%u)", (unsigned)ack.status);
    CHECK(ack.active_slot == CERT_SLOT_A && ack.active_epoch == 10,
          "idem: ACK reports active A/10 (got slot=%u epoch=%u)",
          (unsigned)ack.active_slot, (unsigned)ack.active_epoch);
    CHECK(g_trial_calls == 0, "idem: no trial connect on replay");
    CHECK(g_apply_calls == 0, "idem: apply not called on replay");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.epoch == 10 && st.slot_state[CERT_SLOT_A] == CERT_SLOT_ACTIVE &&
          st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "idem: A stays ACTIVE, B untouched");

    /* 重试时省略可选 ble_auth_key：三段 PEM 一致仍算同一笔推送 */
    setup_hooks(true);
    n = build_push(frame, sizeof(frame), 10,
                   PEM_CA_A, PEM_CERT_A, PEM_KEY_A, NULL, false,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) &&
          ack.epoch == 10 && ack.status == CERT_PUSH_STATUS_OK &&
          ack.active_slot == CERT_SLOT_A && ack.active_epoch == 10,
          "idem: same PEMs without ble key -> OK A/10");
    CHECK(g_trial_calls == 0 && g_apply_calls == 0,
          "idem: no trial/apply without ble key replay");

    /* 同 epoch 但材料不同 => 必须 REJECT，且不动分区 */
    setup_hooks(true);
    n = build_push(frame, sizeof(frame), 10,
                   PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "idem: same epoch different PEMs -> REJECT");
    CHECK(ack.active_slot == CERT_SLOT_A && ack.active_epoch == 10,
          "idem mismatch: ACK still reports A/10");
    CHECK(g_trial_calls == 0 && g_apply_calls == 0,
          "idem mismatch: no trial/apply");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.epoch == 10 && st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "idem mismatch: store untouched");

    /* 同 epoch、同 PEM 但显式 BLE 密钥不同 => 也视为材料不一致 */
    setup_hooks(true);
    n = build_push(frame, sizeof(frame), 10,
                   PEM_CA_A, PEM_CERT_A, PEM_KEY_A, BLE_KEY_B, true,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "idem: same PEMs but different BLE key -> REJECT");
    CHECK(g_trial_calls == 0 && g_apply_calls == 0,
          "idem ble mismatch: no trial/apply");
}

static void test_empty_slots_slot_hint_a(void)
{
    flash_reset();
    setup_hooks(true);

    /* 两槽全空：status.active=A/epoch=0 只是占位，不是"A 是在役槽"。
     * slot_hint=0(A) 必须被接受，而不是误判 target==active 拒绝。 */
    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                          0, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "empty+hintA: ACK parses");
    CHECK(ack.status == CERT_PUSH_STATUS_OK,
          "empty+hintA: OK (status=%u)", (unsigned)ack.status);
    CHECK(ack.epoch == 20 && ack.active_slot == CERT_SLOT_A && ack.active_epoch == 20,
          "empty+hintA: ACK reports A/20");
    CHECK(g_trial_calls == 1 && g_apply_calls == 1,
          "empty+hintA: trial + apply once");
    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.epoch == 20 && st.slot_state[CERT_SLOT_A] == CERT_SLOT_ACTIVE &&
          st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "empty+hintA: A ACTIVE 20, B EMPTY");

    /* 两槽都损坏（无有效记录）同样不应误判 */
    flash_reset();
    memset(g_flash, 0x00, sizeof(g_flash));   /* 垃圾槽头 => CRC 不符 => 无有效记录 */
    setup_hooks(true);
    n = build_push(frame, sizeof(frame), 21,
                   PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                   0, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_OK &&
          ack.active_slot == CERT_SLOT_A && ack.active_epoch == 21,
          "corrupt slots+hintA: OK A/21");
}

static void test_malformed_ack_epoch(void)
{
    flash_reset();
    setup_hooks(true);

    uint8_t frame[512];
    frame_encoder_t enc;
    ack_t ack;

    /* 无 epoch 字段且 sha 畸形：空槽下回 epoch=1（后端拒绝 0） */
    frame_encoder_init(&enc, frame, sizeof(frame), MSG_CERT_PUSH);
    frame_encode_bytes(&enc, 2, (const uint8_t *)"x", 1);
    size_t n = frame_encoder_size(&enc);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "malformed no-epoch: ACK parses");
    CHECK(ack.status == CERT_PUSH_STATUS_REJECT, "malformed no-epoch: REJECT");
    CHECK(ack.epoch == 1, "malformed no-epoch empty store: fallback epoch 1 (got %u)",
          (unsigned)ack.epoch);

    /* 有生效槽但无 epoch：回当前生效 epoch，便于后端识别设备状态 */
    setup_active_a(10);
    setup_hooks(true);
    frame_encoder_init(&enc, frame, sizeof(frame), MSG_CERT_PUSH);
    frame_encode_bytes(&enc, 2, (const uint8_t *)"x", 1);
    n = frame_encoder_size(&enc);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "malformed no-epoch active: ACK parses");
    CHECK(ack.epoch == 10 && ack.status == CERT_PUSH_STATUS_REJECT,
          "malformed no-epoch active: epoch=10 reject (got %u)", (unsigned)ack.epoch);
    CHECK(ack.active_slot == CERT_SLOT_A && ack.active_epoch == 10,
          "malformed no-epoch active: reports A/10");

    /* 已解析出 epoch 但缺必填段：回显该 epoch */
    setup_hooks(true);
    frame_encoder_init(&enc, frame, sizeof(frame), MSG_CERT_PUSH);
    frame_encode_varint(&enc, 1, 20);
    n = frame_encoder_size(&enc);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack), "malformed partial epoch: ACK parses");
    CHECK(ack.epoch == 20 && ack.status == CERT_PUSH_STATUS_REJECT,
          "malformed partial epoch: echoes 20 (got %u)", (unsigned)ack.epoch);
}

static void test_lock_covers_transaction(void)
{
    flash_reset();
    setup_active_a(10);
    cert_store_set_lock_ops(&s_lock_ops);
    setup_hooks(true);
    reset_lock_counters();
    g_require_lock = true;

    uint8_t frame[2048];
    size_t n = build_push(frame, sizeof(frame), 20,
                          PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                          -1, false, false, false);
    run_process(frame, n);
    ack_t ack;
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_OK,
          "lock success: OK");
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1,
          "lock success: exactly one lock/unlock (got %d/%d)",
          g_lock_calls, g_unlock_calls);
    CHECK(g_max_lock_depth == 1, "lock success: not nested (max depth %d)",
          g_max_lock_depth);
    CHECK(g_lock_depth == 0, "lock success: released by return");
    CHECK(g_trial_saw_lock, "lock success: trial runs while holding lock");
    CHECK(g_unlocked_io_calls == 0,
          "lock success: no flash write/erase outside lock (%d)", g_unlocked_io_calls);

    /* 失败路径（试连失败）也必须解锁 */
    setup_hooks(true);
    reset_lock_counters();
    g_require_lock = true;
    g_trial_result = ESP_FAIL;
    n = build_push(frame, sizeof(frame), 21,
                   PEM_CA_A, PEM_CERT_A, PEM_KEY_A, BLE_KEY_A, true,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) &&
          ack.status == CERT_PUSH_STATUS_TRIAL_FAILED,
          "lock trial-fail: TRIAL_FAILED");
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1 && g_lock_depth == 0,
          "lock trial-fail: balanced lock/unlock");
    CHECK(g_trial_saw_lock, "lock trial-fail: trial under lock");
    CHECK(g_unlocked_io_calls == 0, "lock trial-fail: no io outside lock");

    /* 幂等重放路径也持锁，且不试连/不 apply */
    setup_hooks(true);
    reset_lock_counters();
    g_require_lock = true;
    n = build_push(frame, sizeof(frame), 20,
                   PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_OK,
          "lock idem: OK");
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1 && g_lock_depth == 0,
          "lock idem: balanced lock/unlock");
    CHECK(g_trial_calls == 0 && g_apply_calls == 0,
          "lock idem: no trial/apply");

    /* 畸形帧路径：状态读取也持锁且成对释放 */
    setup_hooks(true);
    reset_lock_counters();
    g_require_lock = true;
    frame_encoder_t enc;
    frame_encoder_init(&enc, frame, sizeof(frame), MSG_CERT_PUSH);
    frame_encode_bytes(&enc, 2, (const uint8_t *)"x", 1);
    n = frame_encoder_size(&enc);
    run_process(frame, n);
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1 && g_lock_depth == 0,
          "lock malformed: balanced lock/unlock (got %d/%d)",
          g_lock_calls, g_unlock_calls);

    /* 未注入锁: no-op 不崩 */
    cert_store_set_lock_ops(NULL);
    setup_hooks(false);
    n = build_push(frame, sizeof(frame), 30,
                   PEM_CA_B, PEM_CERT_B, PEM_KEY_B, BLE_KEY_B, true,
                   -1, false, false, false);
    run_process(frame, n);
    CHECK(parse_ack(g_ack, g_ack_len, &ack) && ack.status == CERT_PUSH_STATUS_REJECT,
          "no lock ops: still REJECT (no trial hook)");
}

int main(void)
{
    test_success_flow();
    test_trial_failure_keeps_old();
    test_sha_mismatch_rejected();
    test_epoch_not_newer();
    test_slot_hint_active_rejected();
    test_stage_failure_rejected();
    test_malformed_and_missing_fields();
    test_missing_trial_hook_rejects();
    test_ble_key_optional_keeps_existing();
    test_ack_encode_small_buffer();
    test_idempotent_same_epoch();
    test_empty_slots_slot_hint_a();
    test_malformed_ack_epoch();
    test_lock_covers_transaction();

    if (g_failures != 0) {
        printf("handler_cert_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("handler_cert_tests: all passed\n");
    return 0;
}
