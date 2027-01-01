/*
 * link_psk_tests.c — 设备链路 PSK 加密 NVS 存储（40 B blob）与编解码
 *
 * 被测：components/link_psk/link_psk_codec.c + link_psk.c（NVS 桩仿 link_cfg_tests）。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "link_psk.h"
#include "nvs.h"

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
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    default: return "ESP_ERR";
    }
}

/* ── 宿主桩：NVS（link_psk 用到的子集，记录 namespace/key 以锁定契约） ── */
static bool g_ns_exists;
static bool g_has_blob;
static uint8_t g_blob[128];
static size_t g_blob_len;
static esp_err_t g_open_err;
static esp_err_t g_set_err;
static char g_last_ns[32];
static char g_last_key[32];

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle)
{
    snprintf(g_last_ns, sizeof g_last_ns, "%s", name ? name : "(null)");
    if (g_open_err != ESP_OK) return g_open_err;
    if (mode == NVS_READONLY && !g_ns_exists) return ESP_ERR_NVS_NOT_FOUND;
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length)
{
    (void)handle;
    snprintf(g_last_key, sizeof g_last_key, "%s", key ? key : "(null)");
    if (!g_has_blob) return ESP_ERR_NVS_NOT_FOUND;
    if (length == NULL) return ESP_ERR_INVALID_ARG;
    if (out_value != NULL) {
        if (*length < g_blob_len) return ESP_ERR_INVALID_SIZE;
        memcpy(out_value, g_blob, g_blob_len);
    }
    *length = g_blob_len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    (void)handle;
    snprintf(g_last_key, sizeof g_last_key, "%s", key ? key : "(null)");
    if (g_set_err != ESP_OK) return g_set_err;
    if (length > sizeof(g_blob)) return ESP_ERR_INVALID_SIZE;
    memcpy(g_blob, value, length);
    g_blob_len = length;
    g_has_blob = true;
    g_ns_exists = true;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    (void)handle;
    snprintf(g_last_key, sizeof g_last_key, "%s", key ? key : "(null)");
    if (!g_has_blob) return ESP_ERR_NVS_NOT_FOUND;
    g_has_blob = false;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) { (void)handle; return ESP_OK; }
void nvs_close(nvs_handle_t handle) { (void)handle; }

/* 其它 nvs 符号（桩头声明了，link_psk 不引用；给出定义以防链接需要） */
esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *v) { (void)h;(void)k;(void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v) { (void)h;(void)k;(void)v; return ESP_OK; }
esp_err_t nvs_get_i32(nvs_handle_t h, const char *k, int32_t *v) { (void)h;(void)k;(void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_i32(nvs_handle_t h, const char *k, int32_t v) { (void)h;(void)k;(void)v; return ESP_OK; }
esp_err_t nvs_get_u32(nvs_handle_t h, const char *k, uint32_t *v) { (void)h;(void)k;(void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v) { (void)h;(void)k;(void)v; return ESP_OK; }
esp_err_t nvs_get_u64(nvs_handle_t h, const char *k, uint64_t *v) { (void)h;(void)k;(void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u64(nvs_handle_t h, const char *k, uint64_t v) { (void)h;(void)k;(void)v; return ESP_OK; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *k, char *v, size_t *l) { (void)h;(void)k;(void)v;(void)l; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_str(nvs_handle_t h, const char *k, const char *v) { (void)h;(void)k;(void)v; return ESP_OK; }
esp_err_t nvs_erase_all(nvs_handle_t h) { (void)h; return ESP_OK; }
esp_err_t nvs_get_stats(const char *part_name, nvs_stats_t *s) { (void)part_name; if (s) memset(s, 0, sizeof(*s)); return ESP_OK; }

static void nvs_reset(void)
{
    g_ns_exists = false;
    g_has_blob = false;
    g_blob_len = 0;
    g_open_err = ESP_OK;
    g_set_err = ESP_OK;
    g_last_ns[0] = 0;
    g_last_key[0] = 0;
    memset(g_blob, 0, sizeof(g_blob));
}

static void fill_key(uint8_t key[LINK_PSK_KEY_LEN], uint8_t seed)
{
    for (size_t i = 0; i < LINK_PSK_KEY_LEN; i++) key[i] = (uint8_t)(seed + i);
}

/* ══════════════════════════ 1. blob 编解码 ══════════════════════════ */

static void test_codec(void)
{
    uint8_t key[LINK_PSK_KEY_LEN];
    fill_key(key, 0x10);
    uint8_t blob[LINK_PSK_BLOB_BYTES];
    link_psk_blob_encode(key, blob);

    CHECK(LINK_PSK_BLOB_BYTES == 40, "blob must be 40 bytes");
    CHECK(blob[0] == 0x4C && blob[1] == 0x50 && blob[2] == 0x53 && blob[3] == 0x4B,
          "magic bytes must be LPSK");
    CHECK(blob[4] == 1, "version=1");
    CHECK(blob[5] == 32, "len=32");
    CHECK(blob[6] == 0 && blob[7] == 0, "rsv=0");
    CHECK(memcmp(blob + 8, key, LINK_PSK_KEY_LEN) == 0, "key at offset 8");

    uint8_t out[LINK_PSK_KEY_LEN];
    memset(out, 0xAA, sizeof out);
    CHECK(link_psk_blob_decode(blob, sizeof blob, out) == ESP_OK, "decode ok");
    CHECK(memcmp(out, key, LINK_PSK_KEY_LEN) == 0, "round-trip key");

    uint8_t bad[LINK_PSK_BLOB_BYTES];
    memcpy(bad, blob, sizeof bad);
    bad[0] ^= 0xFF;
    memset(out, 0xAA, sizeof out);
    CHECK(link_psk_blob_decode(bad, sizeof bad, out) == ESP_ERR_INVALID_CRC,
          "wrong magic rejected");
    CHECK(out[0] == 0xAA, "failed decode must not modify out");

    memcpy(bad, blob, sizeof bad);
    bad[4] = 2;
    CHECK(link_psk_blob_decode(bad, sizeof bad, out) == ESP_ERR_INVALID_CRC,
          "wrong version rejected");

    memcpy(bad, blob, sizeof bad);
    bad[5] = 16;
    CHECK(link_psk_blob_decode(bad, sizeof bad, out) == ESP_ERR_INVALID_CRC,
          "wrong len field rejected");

    CHECK(link_psk_blob_decode(blob, sizeof blob - 1, out) == ESP_ERR_INVALID_SIZE,
          "short blob rejected");
    CHECK(link_psk_blob_decode(blob, sizeof blob + 1, out) == ESP_ERR_INVALID_SIZE,
          "long blob rejected");
    CHECK(link_psk_blob_decode(blob, sizeof blob, NULL) == ESP_ERR_INVALID_ARG,
          "NULL out rejected");
    CHECK(link_psk_blob_decode(NULL, sizeof blob, out) == ESP_ERR_INVALID_ARG,
          "NULL blob rejected");

    /* NULL key：写全零 blob（不产生半个密钥），但仍可编码出合法头 */
    uint8_t zero_blob[LINK_PSK_BLOB_BYTES];
    link_psk_blob_encode(NULL, zero_blob);
    for (size_t i = 8; i < sizeof zero_blob; i++) {
        if (zero_blob[i] != 0) { CHECK(false, "NULL key must zero key bytes"); break; }
    }
}

/* ══════════════════════════ 2. NVS 后端 ══════════════════════════ */

static void test_nvs_store(void)
{
    nvs_reset();
    uint8_t key[LINK_PSK_KEY_LEN];
    fill_key(key, 0x42);
    uint8_t out[LINK_PSK_KEY_LEN];

    /* 未配置：返回 NOT_FOUND 且输出清零 */
    memset(out, 0xAA, sizeof out);
    CHECK(link_psk_load(out) == ESP_ERR_NOT_FOUND, "missing NVS -> NOT_FOUND");
    for (size_t i = 0; i < sizeof out; i++) {
        if (out[i] != 0) { CHECK(false, "failed load must zero out"); break; }
    }
    CHECK(strcmp(g_last_ns, "link_psk") == 0, "namespace must be link_psk");

    /* NULL 参数 */
    CHECK(link_psk_store(NULL) == ESP_ERR_INVALID_ARG, "store(NULL) rejected");
    CHECK(link_psk_load(NULL) == ESP_ERR_INVALID_ARG, "load(NULL) rejected");

    /* 保存 -> 40B blob、namespace/key 契约、加载回读 */
    CHECK(link_psk_store(key) == ESP_OK, "store ok");
    CHECK(g_has_blob && g_blob_len == LINK_PSK_BLOB_BYTES,
          "store must write single 40B blob (len=%u)", (unsigned)g_blob_len);
    CHECK(strcmp(g_last_ns, "link_psk") == 0, "store namespace");
    CHECK(strcmp(g_last_key, "psk") == 0, "store key name must be psk");
    CHECK(link_psk_load(out) == ESP_OK, "load after store");
    CHECK(memcmp(out, key, sizeof key) == 0, "loaded key matches");

    /* 损坏 blob：报错且清零输出 */
    g_blob[0] ^= 0xFF;
    memset(out, 0xAA, sizeof out);
    CHECK(link_psk_load(out) == ESP_ERR_INVALID_CRC, "corrupt magic -> INVALID_CRC");
    for (size_t i = 0; i < sizeof out; i++) {
        if (out[i] != 0) { CHECK(false, "corrupt load must zero out"); break; }
    }

    /* 长度不符 */
    nvs_reset();
    CHECK(link_psk_store(key) == ESP_OK, "store before len corruption");
    g_blob_len = LINK_PSK_BLOB_BYTES - 1;
    CHECK(link_psk_load(out) == ESP_ERR_INVALID_SIZE, "short blob -> INVALID_SIZE");

    /* NVS open 失败透传 */
    nvs_reset();
    g_open_err = ESP_FAIL;
    CHECK(link_psk_load(out) == ESP_FAIL, "open failure propagated (load)");
    CHECK(link_psk_store(key) == ESP_FAIL, "open failure propagated (store)");

    /* 写入失败透传（不假装成功） */
    nvs_reset();
    g_set_err = ESP_FAIL;
    CHECK(link_psk_store(key) != ESP_OK, "set failure propagated");
    CHECK(!g_has_blob, "failed store must not claim written");

    /* clear：清除后 load 返回 NOT_FOUND；重复 clear 仍 OK */
    nvs_reset();
    CHECK(link_psk_store(key) == ESP_OK, "store before clear");
    CHECK(link_psk_clear() == ESP_OK, "clear ok");
    CHECK(link_psk_load(out) == ESP_ERR_NOT_FOUND, "load after clear -> NOT_FOUND");
    CHECK(link_psk_clear() == ESP_OK, "clear when absent is OK");

    /* 命名空间不存在时 clear 也 OK */
    nvs_reset();
    CHECK(link_psk_clear() == ESP_OK, "clear on empty NVS is OK");
}

int main(void)
{
    test_codec();
    test_nvs_store();
    if (g_failures != 0) {
        printf("link_psk_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("link_psk_tests: all passed\n");
    return 0;
}
