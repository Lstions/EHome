/*
 * cert_store_tests.c — certs 分区双槽（codec + core）宿主测试
 *
 * 被测：
 *   - cert_store_codec.c：CRC32 / SHA-256 已知向量、槽头编解码、证书包
 *     编解码、BLE 上传字节流、选槽规则；
 *   - cert_store.c：stage -> verify -> activate -> rollback 生命周期，
 *     非激活槽写入失败/半写/损坏不破坏 ACTIVE，旧 NVS 回退，
 *     BLE 上传不带密钥时保留已有 ble_auth_key。
 *
 * 真实后端（esp_partition）在 cert_store_idf.c，宿主用下面的 RAM 假后端。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cert_store.h"
#include "cert_store_codec.h"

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

/* ══════════════════════════ RAM 假后端 ══════════════════════════ */

static uint8_t g_flash[CERT_SLOT_COUNT][CERT_STORE_SLOT_BYTES];
static int g_erase_count[CERT_SLOT_COUNT];
static int g_write_count[CERT_SLOT_COUNT];
static int g_header_write_count[CERT_SLOT_COUNT];
static bool g_fail_erase[CERT_SLOT_COUNT];
static bool g_fail_write[CERT_SLOT_COUNT];
static size_t g_partial_write_after;   /* >0：只写这么多字节后返回失败 */

static bool slot_ok(cert_slot_t slot)
{
    return slot == CERT_SLOT_A || slot == CERT_SLOT_B;
}

static esp_err_t fake_read(void *ctx, cert_slot_t slot, size_t offset,
                           uint8_t *buf, size_t len)
{
    (void)ctx;
    if (!slot_ok(slot) || buf == NULL) return ESP_ERR_INVALID_ARG;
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
    if (!slot_ok(slot) || buf == NULL) return ESP_ERR_INVALID_ARG;
    if (offset > CERT_STORE_SLOT_BYTES || len > CERT_STORE_SLOT_BYTES - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_fail_write[slot]) return ESP_FAIL;
    if (g_partial_write_after > 0) {
        size_t n = len < g_partial_write_after ? len : g_partial_write_after;
        memcpy(&g_flash[slot][offset], buf, n);
        g_partial_write_after = 0;
        return ESP_FAIL;
    }
    memcpy(&g_flash[slot][offset], buf, len);
    g_write_count[slot]++;
    return ESP_OK;
}

static esp_err_t fake_erase(void *ctx, cert_slot_t slot)
{
    (void)ctx;
    if (!slot_ok(slot)) return ESP_ERR_INVALID_ARG;
    if (g_fail_erase[slot]) return ESP_FAIL;
    memset(g_flash[slot], 0xFF, CERT_STORE_SLOT_BYTES);
    g_erase_count[slot]++;
    return ESP_OK;
}

static esp_err_t fake_write_header(void *ctx, cert_slot_t slot,
                                   const uint8_t header[CERT_SLOT_HEADER_BYTES])
{
    (void)ctx;
    if (!slot_ok(slot) || header == NULL) return ESP_ERR_INVALID_ARG;
    memcpy(&g_flash[slot][0], header, CERT_SLOT_HEADER_BYTES);
    g_header_write_count[slot]++;
    return ESP_OK;
}

static const cert_store_io_t s_fake_io = {
    .read = fake_read,
    .write = fake_write,
    .erase = fake_erase,
    .write_header = fake_write_header,
    .ctx = NULL,
};

/* ── 锁 mock（P1-4）：验证 set_lock_ops / lock / unlock 语义 ── */
static int g_lock_calls;
static int g_unlock_calls;
static int g_lock_depth;
static int g_max_lock_depth;
static void *g_lock_ctx_seen;

static void mock_lock(void *ctx)
{
    g_lock_calls++;
    g_lock_ctx_seen = ctx;
    g_lock_depth++;
    if (g_lock_depth > g_max_lock_depth) g_max_lock_depth = g_lock_depth;
}

static void mock_unlock(void *ctx)
{
    (void)ctx;
    g_unlock_calls++;
    if (g_lock_depth > 0) g_lock_depth--;
}

/* cert_store.c 需要这个符号（真实实现只在 IDF 构建里）；宿主直接给假后端。 */
const cert_store_io_t *cert_store_default_io(void);
const cert_store_io_t *cert_store_default_io(void)
{
    return &s_fake_io;
}

static void flash_reset(void)
{
    memset(g_flash, 0xFF, sizeof(g_flash));
    memset(g_erase_count, 0, sizeof(g_erase_count));
    memset(g_write_count, 0, sizeof(g_write_count));
    memset(g_header_write_count, 0, sizeof(g_header_write_count));
    memset(g_fail_erase, 0, sizeof(g_fail_erase));
    memset(g_fail_write, 0, sizeof(g_fail_write));
    g_partial_write_after = 0;
    cert_store_set_legacy_loader(NULL, NULL);
    cert_store_set_lock_ops(NULL);
    g_lock_calls = 0;
    g_unlock_calls = 0;
    g_lock_depth = 0;
    g_max_lock_depth = 0;
    g_lock_ctx_seen = NULL;
    cert_store_init();
}

/* ══════════════════════════ 测试材料 ══════════════════════════ */

static const char PEM_CA_A[] =
    "-----BEGIN CERTIFICATE-----\n"
    "FAKE-CA-A-BODY\n"
    "-----END CERTIFICATE-----\n";
static const char PEM_CERT_A[] =
    "-----BEGIN CERTIFICATE-----\n"
    "FAKE-CERT-A-BODY\n"
    "-----END CERTIFICATE-----\n";
static const char PEM_KEY_A[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "FAKE-KEY-A-BODY\n"
    "-----END PRIVATE KEY-----\n";

static const char PEM_CA_B[] =
    "-----BEGIN CERTIFICATE-----\n"
    "FAKE-CA-B-BODY\n"
    "-----END CERTIFICATE-----\n";
static const char PEM_CERT_B[] =
    "-----BEGIN CERTIFICATE-----\n"
    "FAKE-CERT-B-BODY\n"
    "-----END CERTIFICATE-----\n";
static const char PEM_KEY_B[] =
    "-----BEGIN EC PRIVATE KEY-----\n"
    "FAKE-KEY-B-BODY\n"
    "-----END EC PRIVATE KEY-----\n";

static void make_bundle(cert_bundle_t *b, int which, uint32_t epoch, bool with_key)
{
    memset(b, 0, sizeof(*b));
    if (which == 0) {
        b->ca_pem = (const uint8_t *)PEM_CA_A;   b->ca_len = strlen(PEM_CA_A);
        b->cert_pem = (const uint8_t *)PEM_CERT_A; b->cert_len = strlen(PEM_CERT_A);
        b->key_pem = (const uint8_t *)PEM_KEY_A;  b->key_len = strlen(PEM_KEY_A);
    } else {
        b->ca_pem = (const uint8_t *)PEM_CA_B;   b->ca_len = strlen(PEM_CA_B);
        b->cert_pem = (const uint8_t *)PEM_CERT_B; b->cert_len = strlen(PEM_CERT_B);
        b->key_pem = (const uint8_t *)PEM_KEY_B;  b->key_len = strlen(PEM_KEY_B);
    }
    b->epoch = epoch;
    b->has_ble_auth_key = with_key;
    if (with_key) {
        for (int i = 0; i < CERT_BLE_AUTH_KEY_LEN; i++) {
            b->ble_auth_key[i] = (uint8_t)(which ? 0xB0 + i : 0xA0 + i);
        }
    }
}

/* ══════════════════════════ 1. 校验和 ══════════════════════════ */

static void test_sha256_vectors(void)
{
    uint8_t d[32];
    char hex[65];

    cert_store_sha256((const uint8_t *)"", 0, d);
    cert_store_sha256_hex(d, hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
          "sha256(empty) got %s", hex);

    cert_store_sha256((const uint8_t *)"abc", 3, d);
    cert_store_sha256_hex(d, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
          "sha256(abc) got %s", hex);

    /* 64B / 55B / 56B 边界（padding 走不同分支） */
    uint8_t buf[200];
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)i;
    cert_store_sha256(buf, 64, d);
    cert_store_sha256_hex(d, hex);
    CHECK(strcmp(hex, "fdeab9acf3710362bd2658cdc9a29e8f9c757fcf9811603a8c447cd1d9151108") == 0,
          "sha256(0..63) got %s", hex);

    /* 分段与整段必须一致 */
    uint8_t p[32];
    cert_store_sha256_parts(buf, 10, buf + 10, 20, buf + 30, 34, p);
    cert_store_sha256(buf, 64, d);
    CHECK(memcmp(p, d, 32) == 0, "sha256_parts(ca||cert||key) must match contiguous");

    uint8_t parsed[32];
    CHECK(cert_store_sha256_hex_parse(hex, parsed), "hex_parse accepts lowercase");
    CHECK(memcmp(parsed, d, 32) == 0, "hex_parse round-trips");
    CHECK(!cert_store_sha256_hex_parse("zz", parsed), "hex_parse rejects short");
    CHECK(!cert_store_sha256_hex_parse(
              "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz", parsed),
          "hex_parse rejects non-hex");
}

static void test_crc32_vector(void)
{
    CHECK(cert_store_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u,
          "crc32(123456789) = 0x%08X", (unsigned)cert_store_crc32((const uint8_t *)"123456789", 9));
}

/* ══════════════════════════ 2. 槽头 / 证书包 codec ══════════════════════════ */

static void test_slot_header_codec(void)
{
    cert_slot_header_t h, out;
    uint8_t raw[CERT_SLOT_HEADER_BYTES];

    memset(&h, 0, sizeof(h));
    h.magic = CERT_SLOT_MAGIC;
    h.format_version = CERT_SLOT_FORMAT_VERSION;
    h.state = CERT_SLOT_PROVISIONAL;
    h.epoch = 0x12345678u;
    h.bundle_len = 300;
    for (int i = 0; i < 32; i++) h.sha256[i] = (uint8_t)i;
    cert_store_slot_header_encode(&h, raw);

    CHECK(cert_store_slot_header_decode(raw, sizeof(raw), &out) == ESP_OK,
          "fresh header decodes");
    CHECK(out.magic == h.magic && out.epoch == h.epoch && out.bundle_len == 300 &&
          out.state == CERT_SLOT_PROVISIONAL, "header fields round-trip");
    CHECK(memcmp(out.sha256, h.sha256, 32) == 0, "sha256 round-trips");

    raw[0] ^= 0x01;
    CHECK(cert_store_slot_header_decode(raw, sizeof(raw), &out) == ESP_ERR_INVALID_CRC,
          "magic bit flip rejected");
    cert_store_slot_header_encode(&h, raw);
    raw[48] ^= 0x01;
    CHECK(cert_store_slot_header_decode(raw, sizeof(raw), &out) == ESP_ERR_INVALID_CRC,
          "crc bit flip rejected");
    cert_store_slot_header_encode(&h, raw);
    CHECK(cert_store_slot_header_decode(raw, 63, &out) == ESP_ERR_INVALID_SIZE,
          "short header rejected");
}

static void test_bundle_codec(void)
{
    cert_bundle_t b, out;
    uint8_t buf[CERT_BUNDLE_MAX_BYTES];
    size_t len = 0;
    char sha[65];

    make_bundle(&b, 0, 7, true);
    CHECK(cert_store_bundle_encode(&b, buf, sizeof(buf), &len, sha) == ESP_OK,
          "bundle encode ok");
    CHECK(len == CERT_BUNDLE_HEADER_BYTES + b.ca_len + b.cert_len + b.key_len,
          "bundle len = header + parts");
    CHECK(cert_store_bundle_decode(buf, len, &out) == ESP_OK, "bundle decode ok");
    CHECK(out.ca_len == b.ca_len && out.cert_len == b.cert_len && out.key_len == b.key_len,
          "part lengths round-trip");
    CHECK(out.has_ble_auth_key && memcmp(out.ble_auth_key, b.ble_auth_key, 16) == 0,
          "ble_auth_key round-trips");
    CHECK(memcmp(out.ca_pem, b.ca_pem, b.ca_len) == 0, "ca bytes round-trip");

    /* 截断 / 多字节 / 篡改长度 */
    CHECK(cert_store_bundle_decode(buf, len - 1, &out) == ESP_ERR_INVALID_SIZE,
          "truncated bundle rejected");
    CHECK(cert_store_bundle_decode(buf, CERT_BUNDLE_HEADER_BYTES - 1, &out) == ESP_ERR_INVALID_SIZE,
          "short bundle header rejected");
    buf[0] = 0;   /* ca_len = 0 */
    CHECK(cert_store_bundle_decode(buf, len, &out) == ESP_ERR_INVALID_SIZE,
          "zero ca_len rejected");

    /* 形状校验 */
    make_bundle(&b, 0, 0, false);
    b.key_pem = (const uint8_t *)PEM_CERT_A;   /* 把证书当私钥 */
    b.key_len = strlen(PEM_CERT_A);
    CHECK(cert_store_bundle_validate(&b) == ESP_ERR_INVALID_ARG,
          "certificate in key slot rejected");
    make_bundle(&b, 0, 0, false);
    b.ca_pem = (const uint8_t *)"not a pem";
    b.ca_len = 9;
    CHECK(cert_store_bundle_validate(&b) == ESP_ERR_INVALID_ARG,
          "non-PEM ca rejected");
    make_bundle(&b, 0, 0, false);
    b.key_len = CERT_PEM_MAX_BYTES + 1;
    CHECK(cert_store_bundle_validate(&b) == ESP_ERR_INVALID_SIZE,
          "oversized key rejected");
}

static void test_ble_stream_parse(void)
{
    const char *ca = PEM_CA_A, *cert = PEM_CERT_A, *key = PEM_KEY_A;
    uint8_t stream[1024];
    size_t pos = 0;
    const char *parts[3] = { ca, cert, key };
    for (int i = 0; i < 3; i++) {
        uint16_t n = (uint16_t)strlen(parts[i]);
        stream[pos++] = (uint8_t)(n & 0xFF);
        stream[pos++] = (uint8_t)(n >> 8);
        memcpy(&stream[pos], parts[i], n);
        pos += n;
    }
    cert_bundle_t out;
    CHECK(cert_store_ble_stream_parse(stream, pos, &out) == ESP_OK,
          "BLE stream parses");
    CHECK(out.ca_len == strlen(ca) && out.key_len == strlen(key),
          "BLE stream lengths match");
    CHECK(!out.has_ble_auth_key, "BLE stream never carries ble_auth_key");

    CHECK(cert_store_ble_stream_parse(stream, pos - 1, &out) == ESP_ERR_INVALID_SIZE,
          "truncated BLE stream rejected");
    stream[pos - 1] = 0;   /* 尾部多一个字节 */
    uint8_t extra[1025];
    memcpy(extra, stream, pos);
    extra[pos] = 0xAA;
    CHECK(cert_store_ble_stream_parse(extra, pos + 1, &out) == ESP_ERR_INVALID_SIZE,
          "trailing bytes in BLE stream rejected");
}

static void test_select_slot_rules(void)
{
    cert_store_slot_info_t s[CERT_SLOT_COUNT];
    memset(s, 0, sizeof(s));

    CHECK((int)cert_store_select_slot(s) < 0, "both invalid -> none");

    s[0].valid = true; s[0].hdr.state = CERT_SLOT_STANDBY; s[0].hdr.epoch = 10;
    s[1].valid = true; s[1].hdr.state = CERT_SLOT_PROVISIONAL; s[1].hdr.epoch = 11;
    CHECK(cert_store_select_slot(s) == CERT_SLOT_B, "no ACTIVE -> max epoch (B)");

    s[0].hdr.state = CERT_SLOT_ACTIVE;
    CHECK(cert_store_select_slot(s) == CERT_SLOT_A, "ACTIVE wins over higher epoch");

    s[1].hdr.state = CERT_SLOT_ACTIVE; s[1].hdr.epoch = 12;
    CHECK(cert_store_select_slot(s) == CERT_SLOT_B, "two ACTIVE -> higher epoch");

    s[1].hdr.state = CERT_SLOT_STANDBY;
    s[0].hdr.state = CERT_SLOT_PROVISIONAL; s[0].hdr.epoch = 5;
    s[1].hdr.epoch = 5;
    CHECK(cert_store_select_slot(s) == CERT_SLOT_A, "tie -> A");

    s[0].valid = false;
    CHECK(cert_store_select_slot(s) == CERT_SLOT_B, "invalid A ignored");
}

/* ══════════════════════════ 3. 核心生命周期 ══════════════════════════ */

static void test_stage_verify_activate_rollback(void)
{
    flash_reset();

    cert_store_status_t st;
    CHECK(cert_store_status_get(&st) == ESP_OK, "status_get on empty flash");
    CHECK(st.partition_ready && !st.legacy_nvs && st.epoch == 0,
          "empty flash: partition ready, no legacy, epoch 0");
    CHECK(st.slot_state[0] == CERT_SLOT_EMPTY && st.slot_state[1] == CERT_SLOT_EMPTY,
          "empty flash: both slots EMPTY");

    cert_bundle_t a, b, loaded;
    make_bundle(&a, 0, 10, true);
    make_bundle(&b, 1, 11, true);

    /* A：stage -> verify -> activate */
    CHECK(cert_store_stage(CERT_SLOT_A, &a) == ESP_OK, "stage A epoch 10");
    CHECK(g_erase_count[CERT_SLOT_A] == 1, "stage erases target slot before write");
    CHECK(cert_store_status_get(&st) == ESP_OK, "status after stage A");
    CHECK(st.slot_state[CERT_SLOT_A] == CERT_SLOT_PROVISIONAL, "A is PROVISIONAL");
    CHECK(cert_store_verify(CERT_SLOT_A) == ESP_OK, "verify A ok");
    CHECK(cert_store_activate(CERT_SLOT_A) == ESP_OK, "activate A");
    CHECK(g_header_write_count[CERT_SLOT_A] >= 1, "activate uses header-only write");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.epoch == 10 && st.slot_state[CERT_SLOT_A] == CERT_SLOT_ACTIVE,
          "A ACTIVE epoch 10");

    CHECK(cert_store_load(&loaded, &st) == ESP_OK, "load A");
    CHECK(!st.legacy_nvs && st.active == CERT_SLOT_A && st.epoch == 10,
          "load status reports A/10");
    CHECK(loaded.ca_len == a.ca_len && memcmp(loaded.ca_pem, a.ca_pem, a.ca_len) == 0,
          "loaded CA matches A");
    CHECK(loaded.has_ble_auth_key && memcmp(loaded.ble_auth_key, a.ble_auth_key, 16) == 0,
          "loaded ble key matches A");
    CHECK(loaded.epoch == 10, "loaded epoch = 10");
    cert_store_bundle_free(&loaded);

    /* 不能在 ACTIVE 槽上 stage */
    CHECK(cert_store_stage(CERT_SLOT_A, &b) == ESP_ERR_INVALID_STATE,
          "stage into ACTIVE slot rejected");

    /* B：epoch 必须大于当前最大值 */
    make_bundle(&b, 1, 10, true);
    CHECK(cert_store_stage(CERT_SLOT_B, &b) == ESP_ERR_INVALID_STATE,
          "stage with epoch <= current rejected");
    make_bundle(&b, 1, 11, true);
    CHECK(cert_store_stage(CERT_SLOT_B, &b) == ESP_OK, "stage B epoch 11");
    CHECK(cert_store_verify(CERT_SLOT_B) == ESP_OK, "verify B ok");
    CHECK(cert_store_activate(CERT_SLOT_B) == ESP_OK, "activate B");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_B &&
          st.epoch == 11 && st.slot_state[CERT_SLOT_A] == CERT_SLOT_STANDBY,
          "B ACTIVE 11, A STANDBY");
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && loaded.epoch == 11,
          "load switches to B");
    cert_store_bundle_free(&loaded);

    /* 回滚到 A（STANDBY） */
    CHECK(cert_store_rollback(CERT_SLOT_A) == ESP_OK, "rollback to A");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.epoch == 10 && st.slot_state[CERT_SLOT_B] == CERT_SLOT_STANDBY,
          "rollback: A ACTIVE, B STANDBY");
    CHECK(cert_store_rollback(CERT_SLOT_A) == ESP_ERR_INVALID_STATE,
          "rollback of ACTIVE slot rejected");

    /* discard：ACTIVE 拒绝；PROVISIONAL 擦除 */
    CHECK(cert_store_discard(CERT_SLOT_A) == ESP_ERR_INVALID_STATE,
          "discard ACTIVE rejected");
    make_bundle(&b, 1, 12, false);
    CHECK(cert_store_stage(CERT_SLOT_B, &b) == ESP_OK, "stage B epoch 12");
    CHECK(cert_store_discard(CERT_SLOT_B) == ESP_OK, "discard PROVISIONAL B");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.slot_state[CERT_SLOT_B] == CERT_SLOT_EMPTY,
          "discarded B is EMPTY");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A,
          "ACTIVE A untouched by discard of B");
}

static void test_failure_keeps_active(void)
{
    flash_reset();
    cert_bundle_t a, b, loaded;
    cert_store_status_t st;

    make_bundle(&a, 0, 10, true);
    CHECK(cert_store_stage(CERT_SLOT_A, &a) == ESP_OK, "setup stage A");
    CHECK(cert_store_activate(CERT_SLOT_A) == ESP_OK, "setup activate A");

    /* 写 B 失败：A 必须完好 */
    make_bundle(&b, 1, 11, true);
    g_fail_write[CERT_SLOT_B] = true;
    CHECK(cert_store_stage(CERT_SLOT_B, &b) != ESP_OK, "stage B write failure returns error");
    g_fail_write[CERT_SLOT_B] = false;
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && loaded.epoch == 10,
          "after failed stage, load still returns A/10");
    cert_store_bundle_free(&loaded);

    /* 半写（掉电模拟）：只写前 100 字节后失败 */
    g_partial_write_after = 100;
    CHECK(cert_store_stage(CERT_SLOT_B, &b) != ESP_OK, "partial stage returns error");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A &&
          st.slot_state[CERT_SLOT_B] != CERT_SLOT_ACTIVE,
          "partial write leaves B unusable, A ACTIVE");
    CHECK(cert_store_verify(CERT_SLOT_B) != ESP_OK, "partial write fails verify");
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && loaded.epoch == 10,
          "load still returns A after partial write");
    cert_store_bundle_free(&loaded);

    /* 完整写入后破坏 B 的槽头 CRC：verify/activate 必须失败且 A 仍 ACTIVE */
    CHECK(cert_store_stage(CERT_SLOT_B, &b) == ESP_OK, "stage B ok");
    g_flash[CERT_SLOT_B][20] ^= 0xFF;   /* 改 sha256 字段 => 槽头 CRC 不符 */
    CHECK(cert_store_verify(CERT_SLOT_B) != ESP_OK, "corrupted header verify fails");
    CHECK(cert_store_activate(CERT_SLOT_B) != ESP_OK, "corrupted header activate fails");
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A,
          "A still ACTIVE after failed activate");
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && loaded.epoch == 10,
          "load still returns A");
    cert_store_bundle_free(&loaded);

    /* 破坏 B 的证书包字节（槽头 CRC 仍合法，但 SHA-256 不符） */
    CHECK(cert_store_stage(CERT_SLOT_B, &b) == ESP_OK, "stage B again");
    g_flash[CERT_SLOT_B][CERT_SLOT_HEADER_BYTES + CERT_BUNDLE_HEADER_BYTES + 2] ^= 0xFF;
    CHECK(cert_store_verify(CERT_SLOT_B) == ESP_ERR_INVALID_CRC,
          "payload corruption fails SHA-256 verify");
    CHECK(cert_store_load_slot(CERT_SLOT_B, &loaded) == ESP_ERR_INVALID_CRC,
          "load_slot rejects payload corruption");

    /* 擦除失败：stage 不得写入半成品 */
    g_fail_erase[CERT_SLOT_B] = true;
    CHECK(cert_store_stage(CERT_SLOT_B, &b) != ESP_OK, "stage fails when erase fails");
    g_fail_erase[CERT_SLOT_B] = false;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_A,
          "A still ACTIVE after erase failure");
}

static void test_ble_stream_keeps_key(void)
{
    flash_reset();
    cert_bundle_t a, loaded;
    cert_store_status_t st;

    make_bundle(&a, 0, 5, true);
    CHECK(cert_store_stage(CERT_SLOT_A, &a) == ESP_OK, "stage A with ble key");
    CHECK(cert_store_activate(CERT_SLOT_A) == ESP_OK, "activate A");

    const char *ca = PEM_CA_B, *cert = PEM_CERT_B, *key = PEM_KEY_B;
    uint8_t stream[1024];
    size_t pos = 0;
    const char *parts[3] = { ca, cert, key };
    for (int i = 0; i < 3; i++) {
        uint16_t n = (uint16_t)strlen(parts[i]);
        stream[pos++] = (uint8_t)(n & 0xFF);
        stream[pos++] = (uint8_t)(n >> 8);
        memcpy(&stream[pos], parts[i], n);
        pos += n;
    }

    CHECK(cert_store_stage_ble_stream(CERT_SLOT_B, stream, pos) == ESP_OK,
          "BLE stream stages into non-active slot");
    CHECK(cert_store_load_slot(CERT_SLOT_B, &loaded) == ESP_OK, "load B");
    CHECK(loaded.has_ble_auth_key &&
          memcmp(loaded.ble_auth_key, a.ble_auth_key, 16) == 0,
          "BLE stage preserves existing ble_auth_key");
    CHECK(loaded.epoch == 6, "BLE stage auto-increments epoch (5 -> 6), got %u",
          (unsigned)loaded.epoch);
    cert_store_bundle_free(&loaded);

    CHECK(cert_store_activate(CERT_SLOT_B) == ESP_OK, "activate B");
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && st.active == CERT_SLOT_B,
          "load B active");
    cert_store_bundle_free(&loaded);
}

static void test_load_falls_back_to_valid_slot(void)
{
    flash_reset();
    cert_bundle_t a, b, loaded;
    cert_store_status_t st;

    make_bundle(&a, 0, 10, true);
    make_bundle(&b, 1, 11, true);
    CHECK(cert_store_stage(CERT_SLOT_A, &a) == ESP_OK, "stage A 10");
    CHECK(cert_store_activate(CERT_SLOT_A) == ESP_OK, "activate A");
    CHECK(cert_store_stage(CERT_SLOT_B, &b) == ESP_OK, "stage B 11");
    CHECK(cert_store_activate(CERT_SLOT_B) == ESP_OK, "activate B");
    CHECK(cert_store_rollback(CERT_SLOT_A) == ESP_OK, "rollback A");
    /* 现在 A ACTIVE 10, B STANDBY 11。破坏 A 槽头 => 启动选槽应取 B。 */
    g_flash[CERT_SLOT_A][0] ^= 0xFF;
    CHECK(cert_store_status_get(&st) == ESP_OK && st.active == CERT_SLOT_B,
          "corrupt ACTIVE A -> status picks valid B");
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && st.active == CERT_SLOT_B &&
          loaded.epoch == 11, "load picks valid B when A corrupt");
    cert_store_bundle_free(&loaded);
}

/* ══════════════════════════ 4. 旧 NVS 回退 ══════════════════════════ */

static int g_legacy_calls;
static esp_err_t g_legacy_err;
static const char *g_legacy_ca = "LEGACY-CA";
static const char *g_legacy_cert = "LEGACY-CERT";
static const char *g_legacy_key = "LEGACY-KEY";

static esp_err_t fake_legacy_loader(void *ctx, cert_bundle_t *out)
{
    (void)ctx;
    g_legacy_calls++;
    if (g_legacy_err != ESP_OK) return g_legacy_err;
    memset(out, 0, sizeof(*out));
    out->ca_pem = (const uint8_t *)g_legacy_ca;
    out->ca_len = strlen(g_legacy_ca) + 1;
    out->cert_pem = (const uint8_t *)g_legacy_cert;
    out->cert_len = strlen(g_legacy_cert) + 1;
    out->key_pem = (const uint8_t *)g_legacy_key;
    out->key_len = strlen(g_legacy_key) + 1;
    return ESP_OK;
}

static void test_legacy_nvs_fallback(void)
{
    flash_reset();
    cert_bundle_t loaded;
    cert_store_status_t st;

    /* 无 loader、无槽 => NOT_FOUND */
    cert_store_set_legacy_loader(NULL, NULL);
    CHECK(cert_store_load(&loaded, &st) == ESP_ERR_NOT_FOUND,
          "empty flash + no legacy loader -> NOT_FOUND");

    /* 有 loader、无槽 => 回退旧 NVS，status.legacy_nvs=true */
    g_legacy_calls = 0;
    g_legacy_err = ESP_OK;
    cert_store_set_legacy_loader(fake_legacy_loader, NULL);
    CHECK(cert_store_load(&loaded, &st) == ESP_OK, "legacy fallback loads");
    CHECK(st.legacy_nvs && st.partition_ready && st.epoch == 0,
          "legacy status: legacy_nvs=true, partition_ready=true");
    CHECK(loaded.ca_len == strlen(g_legacy_ca) + 1, "legacy ca passed through");
    CHECK(loaded.owned_arena == NULL, "legacy buffers are not owned by cert_store");
    cert_store_bundle_free(&loaded);
    CHECK(g_legacy_calls == 1, "legacy loader called once");

    /* P2#5：回退后 cert_store_status_get 也必须如实报告 legacy_nvs=true */
    memset(&st, 0, sizeof(st));
    CHECK(cert_store_status_get(&st) == ESP_OK && st.legacy_nvs &&
          st.partition_ready && st.epoch == 0 && st.active == CERT_SLOT_A &&
          st.slot_state[0] == CERT_SLOT_EMPTY && st.slot_state[1] == CERT_SLOT_EMPTY,
          "status_get after legacy fallback: legacy_nvs=true, slots empty");

    /* loader 失败 => 错误原样上抛 */
    g_legacy_err = ESP_ERR_NVS_NOT_FOUND;
    CHECK(cert_store_load(&loaded, &st) == ESP_ERR_NVS_NOT_FOUND,
          "legacy loader error propagated");
    /* 失败的回退不算材料来自旧 NVS */
    memset(&st, 0, sizeof(st));
    CHECK(cert_store_status_get(&st) == ESP_OK && !st.legacy_nvs,
          "status_get after failed legacy load: legacy_nvs=false");

    /* 有合法槽时不应调用 loader */
    g_legacy_err = ESP_OK;
    g_legacy_calls = 0;
    cert_bundle_t a;
    make_bundle(&a, 0, 3, false);
    CHECK(cert_store_stage(CERT_SLOT_A, &a) == ESP_OK, "stage A while legacy configured");
    CHECK(cert_store_status_get(&st) == ESP_OK && !st.legacy_nvs,
          "status_get with valid slot: legacy_nvs=false");
    CHECK(cert_store_load(&loaded, &st) == ESP_OK && !st.legacy_nvs,
          "valid slot wins over legacy loader");
    CHECK(g_legacy_calls == 0, "legacy loader not called when slot is valid");
    cert_store_bundle_free(&loaded);
}

/* ══════════════════════════ 5. 事务锁（P1-4） ══════════════════════════ */

static void test_lock_ops(void)
{
    flash_reset();

    /* 未注入锁：no-op，不崩 */
    cert_store_lock();
    cert_store_unlock();
    CHECK(g_lock_calls == 0 && g_unlock_calls == 0, "no lock ops -> no-op");

    int marker = 0;
    cert_store_lock_ops_t ops = {
        .lock = mock_lock,
        .unlock = mock_unlock,
        .ctx = &marker,
    };
    cert_store_set_lock_ops(&ops);
    cert_store_lock();
    CHECK(g_lock_calls == 1 && g_unlock_calls == 0 && g_lock_depth == 1 &&
          g_max_lock_depth == 1, "lock forwards to injected ops");
    CHECK(g_lock_ctx_seen == &marker, "lock forwards ctx");
    cert_store_unlock();
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1 && g_lock_depth == 0,
          "unlock forwards to injected ops");

    /* 清除后恢复 no-op */
    cert_store_set_lock_ops(NULL);
    cert_store_lock();
    cert_store_unlock();
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1, "cleared lock ops -> no-op");

    /* 回调为 NULL 也按清除处理，避免半注入导致空指针 */
    cert_store_lock_ops_t half = { .lock = mock_lock, .unlock = NULL, .ctx = NULL };
    cert_store_set_lock_ops(&half);
    cert_store_lock();
    cert_store_unlock();
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1,
          "malformed lock ops (missing unlock) -> no-op");

    /* init 不清除已注入的锁（main 可在 init 前注入） */
    cert_store_set_lock_ops(&ops);
    cert_store_init();
    g_lock_calls = 0;
    g_unlock_calls = 0;
    g_lock_depth = 0;
    g_max_lock_depth = 0;
    cert_store_lock();
    cert_store_unlock();
    CHECK(g_lock_calls == 1 && g_unlock_calls == 1 && g_lock_depth == 0,
          "cert_store_init keeps injected lock ops");
    cert_store_set_lock_ops(NULL);
}

/* ══════════════════════════ main ══════════════════════════ */

int main(void)
{
    test_sha256_vectors();
    test_crc32_vector();
    test_slot_header_codec();
    test_bundle_codec();
    test_ble_stream_parse();
    test_select_slot_rules();
    test_stage_verify_activate_rollback();
    test_failure_keeps_active();
    test_ble_stream_keeps_key();
    test_load_falls_back_to_valid_slot();
    test_legacy_nvs_fallback();
    test_lock_ops();

    if (g_failures != 0) {
        printf("cert_store_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("cert_store_tests: all passed\n");
    return 0;
}
