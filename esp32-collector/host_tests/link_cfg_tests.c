/*
 * link_cfg_tests.c — 服务器 host/port 运行期配置（link_cfg）
 *
 * 被测：
 *   - link_cfg_codec.c：校验（IPv4/域名<=63、port 1..65535）、单 blob 编解码；
 *   - link_cfg.c：NVS 覆盖值优先、无 NVS/损坏/写入失败时回退编译期默认。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "link_cfg.h"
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
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    default: return "ESP_ERR";
    }
}

/* ── 宿主桩：NVS（仅 link_cfg 用到的子集） ── */
static bool g_ns_exists;
static bool g_has_blob;
static uint8_t g_blob[256];
static size_t g_blob_len;
static esp_err_t g_open_err;
static esp_err_t g_set_err;

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle)
{
    (void)name;
    if (g_open_err != ESP_OK) return g_open_err;
    if (mode == NVS_READONLY && !g_ns_exists) return ESP_ERR_NVS_NOT_FOUND;
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length)
{
    (void)handle; (void)key;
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
    (void)handle; (void)key;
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
    (void)handle; (void)key;
    if (!g_has_blob) return ESP_ERR_NVS_NOT_FOUND;
    g_has_blob = false;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) { (void)handle; return ESP_OK; }
void nvs_close(nvs_handle_t handle) { (void)handle; }

/* 其它 nvs 符号（桩头声明了，link_cfg 不引用；给出定义以防链接需要） */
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
    memset(g_blob, 0, sizeof(g_blob));
}

/* ══════════════════════════ 1. 校验 ══════════════════════════ */

static bool valid(const char *host, uint16_t port)
{
    link_cfg_t c;
    memset(&c, 0, sizeof(c));
    strncpy(c.host, host, sizeof(c.host) - 1);
    c.port = port;
    return link_cfg_validate(&c);
}

static void test_validate(void)
{
    CHECK(valid("192.168.1.50", 8443), "valid IPv4");
    CHECK(valid("0.0.0.0", 1), "valid IPv4 all zeros");
    CHECK(valid("255.255.255.255", 65535), "valid IPv4 broadcast + max port");
    CHECK(valid("example.com", 443), "valid domain");
    CHECK(valid("a-b_c.example.com", 443), "valid domain with - and _");
    CHECK(valid("localhost", 8443), "single-label domain");

    CHECK(!valid("256.1.1.1", 8443), "octet > 255 rejected");
    CHECK(!valid("1.2.3", 8443), "short IPv4 rejected");
    CHECK(!valid("1.2.3.4.5", 8443), "long IPv4 rejected");
    CHECK(!valid("1.2.3.", 8443), "trailing dot numeric rejected");
    CHECK(!valid("", 8443), "empty host rejected");
    CHECK(!valid("-bad.example.com", 8443), "leading hyphen rejected");
    CHECK(!valid("bad-.example.com", 8443), "trailing hyphen rejected");
    CHECK(!valid("bad..example.com", 8443), "empty label rejected");
    CHECK(!valid("bad host", 8443), "space rejected");
    CHECK(!valid("example.com", 0), "port 0 rejected");

    char host63[64];
    memset(host63, 'a', 63);
    host63[63] = 0;
    CHECK(valid(host63, 8443), "host of exactly 63 bytes accepted");

    link_cfg_t c;
    memset(&c, 0, sizeof(c));
    memset(c.host, 'a', sizeof(c.host));   /* 64 字节全无 NUL */
    c.port = 8443;
    CHECK(!link_cfg_validate(&c), "unterminated host (64 non-NUL bytes) rejected");
}

/* ══════════════════════════ 2. blob 编解码 ══════════════════════════ */

static void test_blob_codec(void)
{
    link_cfg_t in, out;
    memset(&in, 0, sizeof(in));
    strcpy(in.host, "10.20.30.40");
    in.port = 9443;

    uint8_t blob[LINK_CFG_BLOB_BYTES];
    link_cfg_blob_encode(&in, blob);
    CHECK(link_cfg_blob_decode(blob, sizeof(blob), &out) == ESP_OK, "blob decode ok");
    CHECK(strcmp(out.host, in.host) == 0 && out.port == in.port,
          "blob round-trips host/port");

    uint8_t bad[LINK_CFG_BLOB_BYTES];
    memcpy(bad, blob, sizeof(bad));
    bad[0] ^= 0xFF;
    CHECK(link_cfg_blob_decode(bad, sizeof(bad), &out) == ESP_ERR_INVALID_CRC,
          "wrong magic rejected");

    memcpy(bad, blob, sizeof(bad));
    bad[4] ^= 0x01;
    CHECK(link_cfg_blob_decode(bad, sizeof(bad), &out) == ESP_ERR_INVALID_CRC,
          "wrong version rejected");

    memcpy(bad, blob, sizeof(bad));
    bad[10] ^= 0x01;
    CHECK(link_cfg_blob_decode(bad, sizeof(bad), &out) == ESP_ERR_INVALID_CRC,
          "corrupted host byte fails CRC");

    CHECK(link_cfg_blob_decode(blob, sizeof(blob) - 1, &out) == ESP_ERR_INVALID_SIZE,
          "short blob rejected");

    /* CRC 正确但 host 非法（手工构造） */
    link_cfg_t illegal;
    memset(&illegal, 0, sizeof(illegal));
    strcpy(illegal.host, "999.1.1.1");
    illegal.port = 8443;
    link_cfg_blob_encode(&illegal, blob);
    CHECK(link_cfg_blob_decode(blob, sizeof(blob), &out) == ESP_ERR_INVALID_ARG,
          "CRC-valid blob with illegal host rejected");
}

/* ══════════════════════════ 3. NVS 后端 ══════════════════════════ */

static void test_defaults_and_nvs(void)
{
    nvs_reset();

    link_cfg_t c;
    CHECK(link_cfg_load_defaults(&c) == ESP_OK, "defaults load ok");
    CHECK(strcmp(c.host, CONFIG_EHOME_DEVICE_LINK_HOST) == 0 &&
          c.port == (uint16_t)CONFIG_EHOME_DEVICE_LINK_PORT,
          "defaults come from CONFIG_* (got %s:%u)", c.host, (unsigned)c.port);

    /* 无 NVS 覆盖 => 默认值，来源 DEFAULT */
    CHECK(link_cfg_load(&c) == ESP_OK, "load with empty NVS ok");
    CHECK(strcmp(c.host, CONFIG_EHOME_DEVICE_LINK_HOST) == 0 &&
          c.port == (uint16_t)CONFIG_EHOME_DEVICE_LINK_PORT,
          "empty NVS -> compile defaults");
    CHECK(link_cfg_get_source() == LINK_CFG_SOURCE_DEFAULT,
          "source DEFAULT when no NVS override");

    /* save -> load 返回 NVS 值 */
    link_cfg_t custom;
    memset(&custom, 0, sizeof(custom));
    strcpy(custom.host, "api.example.com");
    custom.port = 7443;
    CHECK(link_cfg_save(&custom) == ESP_OK, "save valid config");
    CHECK(g_has_blob && g_blob_len == LINK_CFG_BLOB_BYTES, "save writes single 80B blob");
    CHECK(link_cfg_load(&c) == ESP_OK, "load after save");
    CHECK(strcmp(c.host, "api.example.com") == 0 && c.port == 7443,
          "NVS override wins (got %s:%u)", c.host, (unsigned)c.port);
    CHECK(link_cfg_get_source() == LINK_CFG_SOURCE_NVS, "source NVS after save");

    /* 非法配置不写 */
    link_cfg_t bad;
    memset(&bad, 0, sizeof(bad));
    strcpy(bad.host, "bad host");
    bad.port = 8443;
    size_t before = g_blob_len;
    CHECK(link_cfg_save(&bad) == ESP_ERR_INVALID_ARG, "save rejects invalid config");
    CHECK(g_blob_len == before, "invalid save does not touch NVS");

    /* 损坏 blob => 回退默认值（不是错误） */
    g_blob[0] ^= 0xFF;
    CHECK(link_cfg_load(&c) == ESP_OK, "corrupt NVS blob still returns OK");
    CHECK(strcmp(c.host, CONFIG_EHOME_DEVICE_LINK_HOST) == 0 &&
          c.port == (uint16_t)CONFIG_EHOME_DEVICE_LINK_PORT,
          "corrupt NVS blob falls back to defaults");
    CHECK(link_cfg_get_source() == LINK_CFG_SOURCE_DEFAULT,
          "corrupt blob source DEFAULT");

    /* NVS 不可用（open 失败）=> 回退默认值 */
    nvs_reset();
    g_open_err = ESP_ERR_NVS_NOT_FOUND;
    CHECK(link_cfg_load(&c) == ESP_OK, "NVS unavailable still returns OK");
    CHECK(strcmp(c.host, CONFIG_EHOME_DEVICE_LINK_HOST) == 0,
          "NVS unavailable falls back to defaults");
    CHECK(link_cfg_get_source() == LINK_CFG_SOURCE_DEFAULT,
          "NVS unavailable source DEFAULT");

    /* 写入失败 => 如实返回错误 */
    g_open_err = ESP_OK;
    g_set_err = ESP_FAIL;
    CHECK(link_cfg_save(&custom) != ESP_OK, "NVS set failure returns error");
    CHECK(link_cfg_get_source() == LINK_CFG_SOURCE_DEFAULT,
          "failed save does not claim NVS source");

    /* clear => 回到默认 */
    nvs_reset();
    CHECK(link_cfg_save(&custom) == ESP_OK, "save before clear");
    CHECK(link_cfg_load(&c) == ESP_OK && strcmp(c.host, "api.example.com") == 0,
          "saved value loads");
    CHECK(link_cfg_clear() == ESP_OK, "clear override");
    CHECK(link_cfg_load(&c) == ESP_OK &&
          strcmp(c.host, CONFIG_EHOME_DEVICE_LINK_HOST) == 0,
          "after clear, defaults load");
    CHECK(link_cfg_get_source() == LINK_CFG_SOURCE_DEFAULT, "after clear source DEFAULT");
    CHECK(link_cfg_clear() == ESP_OK, "clear when absent is OK");
}

int main(void)
{
    test_validate();
    test_blob_codec();
    test_defaults_and_nvs();

    if (g_failures != 0) {
        printf("link_cfg_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("link_cfg_tests: all passed\n");
    return 0;
}
