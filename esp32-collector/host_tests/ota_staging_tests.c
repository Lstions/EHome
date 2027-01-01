/*
 * ota_staging_tests.c -- OTA 共享暂存（staging API + HTTP/HTTPS 下载复用 + 校验 owner）宿主测试
 *
 * 直接编译 ota.c（包含其实现以观察 static s_ota_io_buf / 下载路径）；
 * esp_ota_* / esp_http_client_* / fw_validate_image / ota_replay_* / board_profile_*
 * 均用可控假实现替代。验证：staging owner 互斥与参数检查、HTTP/HTTPS 下载
 * 改用共享缓冲并在所有成功/失败/提前返回路径释放、校验阶段 VERIFY owner 复用
 * 同一缓冲并释放、ota_write_chunk 4KB 上限。
 */
#define CONFIG_COLLECTOR_OTA_ALLOW_HTTP 1

#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../components/ota/ota.c"

#include "ble_test_crypto.h"

static int g_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* ==================================================================== */
/* 基础运行期桩                                                        */
/* ==================================================================== */
static unsigned g_stack_log_count;
static char g_last_stack_log[192];

void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag;
    char line[192];
    va_list args;
    va_start(args, format);
    (void)vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (strstr(line, "ota_task stack high_water") != NULL) {
        g_stack_log_count++;
        snprintf(g_last_stack_log, sizeof g_last_stack_log, "%s", line);
    }
}

const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ESP_OK";
    case ESP_FAIL: return "ESP_FAIL";
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
    case ESP_ERR_INVALID_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    default: return "ESP_ERR";
    }
}

size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 65536u; }
size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return 32768u; }
size_t heap_caps_get_minimum_free_size(unsigned caps) { (void)caps; return 32768u; }

static int g_restart_calls;
void esp_restart(void) { g_restart_calls++; }

/* mbedtls SHA-256 桩：复用测试侧独立实现（同一结构布局）。 */
_Static_assert(sizeof(tests_sha256_ctx_t) == sizeof(mbedtls_sha256_context),
               "sha256 ctx layout");
void mbedtls_sha256_init(mbedtls_sha256_context *ctx)
{
    memset(ctx, 0, sizeof *ctx);
}
int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224)
{
    (void)is224;
    tests_sha256_ctx_t c;
    tests_sha256_init(&c);
    memcpy(ctx, &c, sizeof c);
    return 0;
}
int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input,
                          size_t ilen)
{
    tests_sha256_ctx_t c;
    memcpy(&c, ctx, sizeof c);
    tests_sha256_update(&c, input, ilen);
    memcpy(ctx, &c, sizeof c);
    return 0;
}
int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char output[32])
{
    tests_sha256_ctx_t c;
    memcpy(&c, ctx, sizeof c);
    tests_sha256_final(&c, output);
    return 0;
}
void mbedtls_sha256_free(mbedtls_sha256_context *ctx) { (void)ctx; }

/* ==================================================================== */
/* ota_replay / board_profile / ota_local 桩                             */
/* ==================================================================== */
static uint8_t g_replay_state;
void ota_replay_init(void) {}
ota_cmd_class_t ota_replay_classify(const ota_cmd_t *cmd,
                                    const uint8_t digest[OTA_NVS_META_DIGEST_LEN],
                                    bool upgrading, ota_reject_reason_t *reason_out)
{
    (void)cmd; (void)digest; (void)upgrading;
    if (reason_out != NULL) *reason_out = OTA_REJECT_NONE;
    return OTA_CMD_NEW;
}
void ota_replay_set_state(uint8_t state) { g_replay_state = state; }
void ota_replay_report_progress(uint8_t status, uint8_t pct, const char *error)
{
    (void)status; (void)pct; (void)error;
}
bool ota_replay_get_progress(const char *ota_id, uint8_t *status, uint8_t *pct,
                             char *error, size_t error_cap)
{
    (void)ota_id; (void)status; (void)pct; (void)error; (void)error_cap;
    return false;
}
bool ota_replay_identity_is(const char *ota_id) { (void)ota_id; return false; }
uint8_t ota_replay_state(void) { return g_replay_state; }
void ota_replay_forget(const char *ota_id) { (void)ota_id; }
bool ota_replay_has_identity(void) { return false; }
bool ota_replay_persist_disabled(void) { return false; }
esp_err_t ota_replay_last_error(void) { return ESP_OK; }

void board_profile_device(fw_device_profile_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    strcpy(out->profile, "s3p-n16");
    out->chip_id = 9;
    out->flash_mb = 16;
    out->psram = true;
    out->ota_slot_bytes = 0x100000u;
}
uint16_t board_profile_runtime_flash_mb(void) { return 16; }
bool board_profile_runtime_psram(void) { return true; }

static bool g_local_active;
bool ota_local_active(void) { return g_local_active; }

/* ==================================================================== */
/* 假 esp_ota / esp_partition 后端                                       */
/* ==================================================================== */
#define FAKE_FLASH_SIZE 16384u
static esp_partition_t g_running = { 0x10000u, 0x100000u, "ota_0" };
static esp_partition_t g_update = { 0x410000u, 0x100000u, "ota_1" };
static bool g_update_exists = true;
static bool g_ota_open;
static esp_ota_handle_t g_ota_handle;
static esp_err_t g_ota_begin_err;
static esp_err_t g_ota_write_err;
static esp_err_t g_ota_end_err;
static int g_ota_begin_calls, g_ota_write_calls, g_ota_end_calls, g_ota_abort_calls;
static int g_set_boot_calls;
static size_t g_ota_written;
static uint8_t g_flash[FAKE_FLASH_SIZE];
static bool g_boot_set;
static bool g_ota_end_holds_ble;
static esp_err_t g_ota_end_hold_result;

const esp_partition_t *esp_ota_get_running_partition(void) { return &g_running; }
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *s)
{
    (void)s;
    return g_update_exists ? &g_update : NULL;
}
esp_err_t esp_ota_begin(const esp_partition_t *partition, size_t image_size,
                        esp_ota_handle_t *out_handle)
{
    g_ota_begin_calls++;
    (void)image_size;
    if (g_ota_begin_err != ESP_OK) return g_ota_begin_err;
    if (partition == NULL || out_handle == NULL) return ESP_ERR_INVALID_ARG;
    if (g_ota_open) return ESP_ERR_INVALID_STATE;
    g_ota_open = true;
    g_ota_handle = 0x2222u;
    *out_handle = g_ota_handle;
    g_ota_written = 0;
    return ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t handle, const void *data, size_t size)
{
    g_ota_write_calls++;
    if (!g_ota_open || handle != g_ota_handle) return ESP_ERR_INVALID_STATE;
    if (g_ota_write_err != ESP_OK) return g_ota_write_err;
    if (data == NULL && size != 0) return ESP_ERR_INVALID_ARG;
    if (g_ota_written + size > sizeof g_flash) return ESP_ERR_INVALID_SIZE;
    if (size > 0) memcpy(g_flash + g_ota_written, data, size);
    g_ota_written += size;
    return ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t handle)
{
    g_ota_end_calls++;
    if (!g_ota_open || handle != g_ota_handle) return ESP_ERR_INVALID_STATE;
    g_ota_open = false;
    g_ota_handle = 0;
    if (g_ota_end_holds_ble) {
        uint8_t *b = NULL;
        size_t c = 0;
        g_ota_end_hold_result = ota_staging_acquire(OTA_STAGING_OWNER_BLE, &b, &c);
    }
    return g_ota_end_err;
}
esp_err_t esp_ota_abort(esp_ota_handle_t handle)
{
    g_ota_abort_calls++;
    (void)handle;
    g_ota_open = false;
    g_ota_handle = 0;
    return ESP_OK;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition)
{
    g_set_boot_calls++;
    if (partition == NULL) return ESP_ERR_INVALID_ARG;
    g_boot_set = true;
    return ESP_OK;
}
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition,
                                      esp_ota_img_states_t *ota_state)
{
    (void)partition; (void)ota_state;
    return ESP_ERR_INVALID_STATE;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) { return ESP_OK; }
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot(void) { return ESP_FAIL; }
esp_err_t esp_partition_read(const esp_partition_t *partition, size_t src_offset,
                             void *dst, size_t size)
{
    (void)partition; (void)src_offset; (void)dst; (void)size;
    return ESP_FAIL;
}

/* 假统一流式校验：记录 workspace 缓冲，便于断言校验阶段复用共享缓冲。 */
static fw_validate_result_t g_fw_validate_result;
static const uint8_t *g_fw_validate_buf;
static size_t g_fw_validate_buf_len;
static int g_fw_validate_calls;
fw_validate_result_t fw_validate_image(fw_image_read_fn read, void *ctx,
                                       uint64_t total_len,
                                       const fw_expected_t *expected,
                                       fw_validate_workspace_t *ws,
                                       fw_image_identity_t *out)
{
    (void)read; (void)ctx; (void)total_len; (void)expected;
    g_fw_validate_calls++;
    g_fw_validate_buf = ws != NULL ? ws->buf : NULL;
    g_fw_validate_buf_len = ws != NULL ? ws->buf_len : 0;
    if (out != NULL) memset(out, 0, sizeof *out);
    return g_fw_validate_result;
}
const char *fw_validate_result_name(fw_validate_result_t result)
{
    (void)result;
    return "fake-validation";
}

/* ==================================================================== */
/* 假 esp_http_client                                                   */
/* ==================================================================== */
struct esp_http_client { int dummy; };
static struct esp_http_client g_http_client;
static const uint8_t *g_http_data;
static size_t g_http_data_len;
static size_t g_http_pos;
static int g_http_status;
static int g_http_content_length;
static int g_http_read_chunk;
static size_t g_http_fail_after;
static esp_err_t g_http_open_err;
static bool g_http_init_fail;
static int g_http_open_calls, g_http_close_calls, g_http_cleanup_calls;
static int g_http_read_calls, g_http_fetch_calls;
static int g_http_bad_read_buf;
static const char *g_http_last_read_buf;
static int g_http_last_read_len;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config)
{
    (void)config;
    if (g_http_init_fail) return NULL;
    return &g_http_client;
}
esp_err_t esp_http_client_open(esp_http_client_handle_t client, int write_len)
{
    (void)client; (void)write_len;
    g_http_open_calls++;
    return g_http_open_err;
}
int esp_http_client_fetch_headers(esp_http_client_handle_t client)
{
    (void)client;
    g_http_fetch_calls++;
    return g_http_content_length;
}
int esp_http_client_get_status_code(esp_http_client_handle_t client)
{
    (void)client;
    return g_http_status;
}
int esp_http_client_read(esp_http_client_handle_t client, char *buffer, int buffer_size)
{
    (void)client;
    g_http_read_calls++;
    g_http_last_read_buf = buffer;
    g_http_last_read_len = buffer_size;
    if (buffer != (char *)s_ota_io_buf) {
        g_http_bad_read_buf++;
    }
    if (buffer == NULL || buffer_size <= 0) return -1;
    if (g_http_fail_after > 0 && g_http_pos >= g_http_fail_after) return -1;
    if (g_http_pos >= g_http_data_len) return 0;
    size_t n = g_http_data_len - g_http_pos;
    if (g_http_read_chunk > 0 && n > (size_t)g_http_read_chunk) {
        n = (size_t)g_http_read_chunk;
    }
    if (n > (size_t)buffer_size) n = (size_t)buffer_size;
    if (g_http_fail_after > 0 && g_http_pos + n > g_http_fail_after) {
        n = g_http_fail_after - g_http_pos;
    }
    memcpy(buffer, g_http_data + g_http_pos, n);
    g_http_pos += n;
    return (int)n;
}
esp_err_t esp_http_client_close(esp_http_client_handle_t client)
{
    (void)client;
    g_http_close_calls++;
    return ESP_OK;
}
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client)
{
    (void)client;
    g_http_cleanup_calls++;
    return ESP_OK;
}

/* ==================================================================== */
/* 测试辅助                                                              */
/* ==================================================================== */
static uint8_t g_fw[9000];
static int g_fake_poll_calls;
static bool g_fake_poll_result;
static int g_fake_abort_calls;

static bool fake_ble_poll(void)
{
    g_fake_poll_calls++;
    return g_fake_poll_result;
}

static void fake_ble_abort(void)
{
    g_fake_abort_calls++;
}

static void fill_fw(size_t n)
{
    for (size_t i = 0; i < n; i++) {
        g_fw[i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    }
}

static void reset_env(void)
{
    s_staging_owner = OTA_STAGING_OWNER_NONE;
    s_ota_task = NULL;
    atomic_store(&s_pending_cmd, NULL);
    s_ble_worker_ops.poll = NULL;
    s_ble_worker_ops.abort = NULL;
    s_ble_poll_active = false;
    s_ble_poll_period_ms = OTA_BLE_POLL_DEFAULT_MS;
    s_upgrading = false;
    s_abort_requested = false;
    host_task_create_static_calls = 0;
    host_task_notify_give_calls = 0;
    g_fake_poll_calls = 0;
    g_fake_poll_result = false;
    g_fake_abort_calls = 0;
    g_stack_log_count = 0;
    g_last_stack_log[0] = '\0';
    memset(g_flash, 0xFF, sizeof g_flash);
    g_update_exists = true;
    g_ota_open = false;
    g_ota_handle = 0;
    g_ota_begin_err = ESP_OK;
    g_ota_write_err = ESP_OK;
    g_ota_end_err = ESP_OK;
    g_ota_begin_calls = g_ota_write_calls = g_ota_end_calls = g_ota_abort_calls = 0;
    g_set_boot_calls = 0;
    g_ota_written = 0;
    g_boot_set = false;
    g_ota_end_holds_ble = false;
    g_ota_end_hold_result = ESP_OK;
    g_fw_validate_result = FW_VALIDATE_OK;
    g_fw_validate_calls = 0;
    g_fw_validate_buf = NULL;
    g_fw_validate_buf_len = 0;
    g_local_active = false;
    g_restart_calls = 0;
    g_replay_state = 0;
    g_http_data = NULL;
    g_http_data_len = 0;
    g_http_pos = 0;
    g_http_status = 200;
    g_http_content_length = -1;
    g_http_read_chunk = 0;
    g_http_fail_after = 0;
    g_http_open_err = ESP_OK;
    g_http_init_fail = false;
    g_http_open_calls = g_http_close_calls = g_http_cleanup_calls = 0;
    g_http_read_calls = g_http_fetch_calls = 0;
    g_http_bad_read_buf = 0;
    g_http_last_read_buf = NULL;
    g_http_last_read_len = 0;
}

static void fill_cmd(ota_cmd_t *cmd, uint64_t size)
{
    memset(cmd, 0, sizeof *cmd);
    snprintf(cmd->ota_id, sizeof cmd->ota_id, "ota-1");
    snprintf(cmd->firmware_url, sizeof cmd->firmware_url, "http://example.test/fw.bin");
    snprintf(cmd->version, sizeof cmd->version, "3.1.0");
    cmd->size_bytes = size;
}

/* ==================================================================== */
/* 用例：staging API 互斥/参数检查                                        */
/* ==================================================================== */
static void test_staging_api(void)
{
    reset_env();
    uint8_t *buf = (uint8_t *)0x1;
    size_t cap = 123;
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_NONE, &buf, &cap) == ESP_ERR_INVALID_ARG,
          "NONE owner rejected");
    CHECK(buf == NULL && cap == 0, "failed acquire clears outputs");
    CHECK(ota_staging_acquire((ota_staging_owner_t)99, &buf, &cap) == ESP_ERR_INVALID_ARG,
          "unknown owner rejected");
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_HTTP, NULL, &cap) == ESP_ERR_INVALID_ARG,
          "NULL buf rejected");
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_HTTP, &buf, NULL) == ESP_ERR_INVALID_ARG,
          "NULL cap rejected");

    buf = NULL;
    cap = 0;
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_HTTP, &buf, &cap) == ESP_OK,
          "HTTP acquire ok");
    CHECK(buf == s_ota_io_buf && cap == OTA_IO_CHUNK_BYTES && cap == 4096,
          "returns shared static 4KB buffer");

    uint8_t *buf2 = (uint8_t *)0x1;
    size_t cap2 = 123;
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_BLE, &buf2, &cap2) == ESP_ERR_INVALID_STATE,
          "BLE rejected while HTTP owns staging");
    CHECK(buf2 == NULL && cap2 == 0, "busy acquire clears outputs");
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_VERIFY, &buf2, &cap2) == ESP_ERR_INVALID_STATE,
          "VERIFY rejected while HTTP owns staging");
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_HTTP, &buf2, &cap2) == ESP_ERR_INVALID_STATE,
          "double HTTP acquire rejected");

    ota_staging_release(OTA_STAGING_OWNER_BLE);
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_VERIFY, &buf2, &cap2) == ESP_ERR_INVALID_STATE,
          "wrong-owner release does not free staging");
    ota_staging_release(OTA_STAGING_OWNER_NONE);
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_BLE, &buf2, &cap2) == ESP_ERR_INVALID_STATE,
          "NONE release ignored");
    ota_staging_release(OTA_STAGING_OWNER_HTTP);
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_VERIFY, &buf2, &cap2) == ESP_OK &&
          buf2 == s_ota_io_buf && cap2 == 4096,
          "VERIFY acquire after HTTP release");
    ota_staging_release(OTA_STAGING_OWNER_VERIFY);
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_BLE, &buf, &cap) == ESP_OK,
          "BLE acquire after VERIFY release");
    ota_staging_release(OTA_STAGING_OWNER_BLE);
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "owner cleared after release");
}

static void test_write_chunk_api(void)
{
    reset_env();
    static uint8_t data[OTA_WRITE_CHUNK_MAX + 1];
    memset(data, 0xA5, sizeof data);
    esp_ota_handle_t handle = 0;
    CHECK(esp_ota_begin(&g_update, OTA_WITH_SEQUENTIAL_WRITES, &handle) == ESP_OK,
          "fake esp_ota_begin for write_chunk");
    CHECK(ota_write_chunk(0, data, 1) == ESP_ERR_INVALID_ARG, "handle 0 rejected");
    CHECK(ota_write_chunk(handle, NULL, 1) == ESP_ERR_INVALID_ARG, "NULL data rejected");
    CHECK(ota_write_chunk(handle, data, OTA_WRITE_CHUNK_MAX + 1) == ESP_ERR_INVALID_ARG,
          "len > 4096 rejected");
    CHECK(g_ota_write_calls == 0, "invalid chunks never reach esp_ota_write");
    CHECK(ota_write_chunk(handle, data, 1) == ESP_OK, "1-byte chunk accepted");
    CHECK(ota_write_chunk(handle, data, OTA_WRITE_CHUNK_MAX) == ESP_OK,
          "4096-byte chunk accepted");
    CHECK(g_ota_written == 4097, "4KB chunk limit preserved");
}

/* ==================================================================== */
/* 用例：HTTP 下载使用共享缓冲并在成功/失败路径释放 staging               */
/* ==================================================================== */
static void test_http_download_staging(void)
{
    uint32_t total = 0;
    esp_ota_handle_t handle = 0;
    esp_err_t err;

    /* 成功：多次 read 均使用 s_ota_io_buf，完成后 owner 释放。 */
    reset_env();
    fill_fw(9000);
    g_http_data = g_fw;
    g_http_data_len = 9000;
    g_http_content_length = 9000;
    g_http_read_chunk = 1000;
    total = 0; handle = 0;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_OK, "HTTP download ok");
    CHECK(total == 9000 && handle != 0, "HTTP total/handle");
    CHECK(g_ota_written == 9000 && memcmp(g_flash, g_fw, 9000) == 0,
          "HTTP bytes written to flash backend");
    CHECK(g_http_bad_read_buf == 0 &&
          g_http_last_read_buf == (const char *)s_ota_io_buf &&
          g_http_last_read_len == (int)sizeof(s_ota_io_buf),
          "HTTP read uses shared 4KB staging buffer (no malloc(4096))");
    CHECK(g_http_read_calls == 10, "HTTP read loop iterations");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTP success releases staging");
    CHECK(g_http_close_calls == 1 && g_http_cleanup_calls == 1,
          "HTTP client closed on success");
    CHECK(g_ota_abort_calls == 0, "no abort on success");

    /* 写 Flash 失败：释放 staging 并中止句柄。 */
    reset_env();
    fill_fw(5000);
    g_http_data = g_fw;
    g_http_data_len = 5000;
    g_http_content_length = 5000;
    g_ota_write_err = ESP_FAIL;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP write failure propagated");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTP write failure releases staging");
    CHECK(g_ota_abort_calls == 1 && !g_ota_open, "handle aborted on write failure");
    CHECK(g_http_close_calls == 1 && g_http_cleanup_calls == 1,
          "client cleaned on write failure");
    CHECK(g_http_bad_read_buf == 0, "write failure still used shared staging buffer");

    /* 读错误：释放 staging 并中止句柄。 */
    reset_env();
    fill_fw(5000);
    g_http_data = g_fw;
    g_http_data_len = 5000;
    g_http_content_length = 5000;
    g_http_fail_after = 1000;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP read failure propagated");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTP read failure releases staging");
    CHECK(g_ota_abort_calls == 1 && !g_ota_open, "handle aborted on read failure");
    CHECK(g_http_read_calls >= 2, "read failure after partial reads");

    /* content-length 未收满：释放 staging。 */
    reset_env();
    fill_fw(5000);
    g_http_data = g_fw;
    g_http_data_len = 5000;
    g_http_content_length = 6000;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP incomplete download rejected");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTP incomplete releases staging");
    CHECK(g_ota_written == 5000 && g_ota_abort_calls == 1, "partial bytes then abort");

    /* 0 字节：释放 staging 并返回失败。 */
    reset_env();
    g_http_data = g_fw;
    g_http_data_len = 0;
    g_http_content_length = 0;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP zero bytes rejected");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTP zero bytes releases staging");
    CHECK(g_ota_abort_calls == 1 && g_ota_write_calls == 0, "zero bytes aborted before write");

    /* 非 200 状态：从未 acquire staging。 */
    reset_env();
    fill_fw(100);
    g_http_data = g_fw;
    g_http_data_len = 100;
    g_http_content_length = 100;
    g_http_status = 500;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP non-200 rejected");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTP non-200 leaves staging free");
    CHECK(g_ota_begin_calls == 0 && g_http_read_calls == 0 &&
          g_http_close_calls == 1 && g_http_cleanup_calls == 1,
          "non-200 cleans client without staging/begin");

    /* esp_ota_begin 失败：不 acquire staging。 */
    reset_env();
    fill_fw(100);
    g_http_data = g_fw;
    g_http_data_len = 100;
    g_http_content_length = 100;
    g_ota_begin_err = ESP_ERR_NO_MEM;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_ERR_NO_MEM, "HTTP esp_ota_begin failure propagated");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE && g_http_read_calls == 0,
          "begin failure never touches staging");
    CHECK(g_http_close_calls == 1 && g_http_cleanup_calls == 1,
          "begin failure cleans client");

    /* staging 被其他 owner 占用：begin 后 acquire 失败，清理句柄/客户端、不泄 owner。 */
    reset_env();
    fill_fw(100);
    g_http_data = g_fw;
    g_http_data_len = 100;
    g_http_content_length = 100;
    uint8_t *held = NULL;
    size_t held_cap = 0;
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_VERIFY, &held, &held_cap) == ESP_OK,
          "pre-hold VERIFY staging");
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_ERR_INVALID_STATE, "HTTP staging busy rejected");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_VERIFY,
          "busy staging owner preserved");
    CHECK(g_ota_begin_calls == 1 && g_ota_abort_calls == 1 &&
          g_http_read_calls == 0 && g_http_close_calls == 1 &&
          g_http_cleanup_calls == 1,
          "busy staging cleans handle/client without reads");
    ota_staging_release(OTA_STAGING_OWNER_VERIFY);
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "pre-held staging released");

    /* HTTP client init 失败：不泄漏 owner。 */
    reset_env();
    g_http_init_fail = true;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP client init failure");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE && g_http_read_calls == 0,
          "client init failure leaves staging free");

    /* HTTP open 失败：清理客户端、不占 staging。 */
    reset_env();
    g_http_open_err = ESP_FAIL;
    err = ota_download_http("http://example.test/fw.bin", &total, &handle);
    CHECK(err == ESP_FAIL, "HTTP open failure");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE && g_http_cleanup_calls == 1,
          "open failure cleans client and leaves staging free");
}

/* ==================================================================== */
/* 用例：HTTPS 下载路径同样复用共享暂存并释放                             */
/* ==================================================================== */
static void test_https_download_staging(void)
{
    uint32_t total = 0;
    esp_ota_handle_t handle = 0;
    reset_env();
    fill_fw(4096);
    g_http_data = g_fw;
    g_http_data_len = 4096;
    g_http_content_length = 4096;
    g_http_read_chunk = 1024;
    esp_err_t err = ota_download("https://example.test/fw.bin", 0, &total, &handle);
    CHECK(err == ESP_OK, "HTTPS download ok");
    CHECK(total == 4096 && handle != 0, "HTTPS total/handle");
    CHECK(g_ota_written == 4096 && memcmp(g_flash, g_fw, 4096) == 0,
          "HTTPS bytes written");
    CHECK(g_http_bad_read_buf == 0, "HTTPS read uses shared staging buffer");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTPS success releases staging");

    reset_env();
    fill_fw(4096);
    g_http_data = g_fw;
    g_http_data_len = 4096;
    g_http_content_length = 4096;
    g_ota_write_err = ESP_FAIL;
    err = ota_download("https://example.test/fw.bin", 0, &total, &handle);
    CHECK(err == ESP_FAIL, "HTTPS write failure propagated");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "HTTPS write failure releases staging");
    CHECK(g_ota_abort_calls == 1 && !g_ota_open,
          "HTTPS write failure aborts handle");
}

/* ==================================================================== */
/* 用例：校验阶段 VERIFY owner 复用共享缓冲并释放                          */
/* ==================================================================== */
static void test_try_download_verify_staging(void)
{
    ota_cmd_t cmd;
    uint8_t expected[32] = {0};
    ota_attempt_result_t res;

    reset_env();
    fill_fw(2000);
    g_http_data = g_fw;
    g_http_data_len = 2000;
    g_http_content_length = 2000;
    fill_cmd(&cmd, 2000);
    res = ota_try_download(&cmd, expected);
    CHECK(res.err == ESP_OK, "ota_try_download success");
    CHECK(g_ota_end_calls == 1, "esp_ota_end called once");
    CHECK(g_fw_validate_calls == 1 && g_fw_validate_buf == s_ota_io_buf &&
          g_fw_validate_buf_len == sizeof(s_ota_io_buf),
          "verify phase reuses shared staging buffer via VERIFY owner");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "verify releases staging");
    CHECK(g_http_bad_read_buf == 0, "download phase used shared staging buffer");

    /* 校验失败：VERIFY staging 必须释放，确定性失败不重试。 */
    reset_env();
    fill_fw(2000);
    g_http_data = g_fw;
    g_http_data_len = 2000;
    g_http_content_length = 2000;
    g_fw_validate_result = FW_VALIDATE_SHA_MISMATCH;
    fill_cmd(&cmd, 2000);
    res = ota_try_download(&cmd, expected);
    CHECK(res.err == ESP_ERR_INVALID_RESPONSE && !res.retryable,
          "validation failure deterministic");
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "failed verify releases staging");
    CHECK(g_fw_validate_buf == s_ota_io_buf &&
          g_fw_validate_buf_len == sizeof(s_ota_io_buf),
          "failed verify still used shared staging buffer");

    /* 校验阶段 staging 被占用：clean fail 且不调用校验、不破坏外部 owner。 */
    reset_env();
    fill_fw(2000);
    g_http_data = g_fw;
    g_http_data_len = 2000;
    g_http_content_length = 2000;
    g_ota_end_holds_ble = true;
    fill_cmd(&cmd, 2000);
    res = ota_try_download(&cmd, expected);
    CHECK(g_ota_end_hold_result == ESP_OK &&
          s_staging_owner == OTA_STAGING_OWNER_BLE,
          "simulated concurrent BLE staging holder");
    CHECK(res.err == ESP_ERR_INVALID_STATE && !res.retryable,
          "verify staging busy fails cleanly");
    CHECK(g_fw_validate_calls == 0, "validation skipped when verify staging busy");
    ota_staging_release(OTA_STAGING_OWNER_BLE);
    CHECK(s_staging_owner == OTA_STAGING_OWNER_NONE, "busy verify staging released");
}

/* Shared OTA worker: single static-stack ota_task, BLE poll hook and wake. */
static void test_shared_worker_lifecycle(void)
{
    reset_env();
    CHECK(s_ota_task == NULL, "worker absent before first ensure");
    ota_worker_wake();
    CHECK(host_task_notify_give_calls == 0, "wake before worker exists is a no-op");
    CHECK(ota_worker_ensure_started() == ESP_OK, "worker ensure ok");
    CHECK(s_ota_task != NULL && host_task_create_static_calls == 1,
          "worker created once via static xTaskCreateStatic");
    CHECK(ota_worker_ensure_started() == ESP_OK, "worker ensure idempotent");
    CHECK(host_task_create_static_calls == 1,
          "second ensure reuses the single static worker");
    ota_worker_wake();
    CHECK(host_task_notify_give_calls == 1, "worker wake notifies ota_task");

    ota_ble_worker_ops_t ops = { .poll = fake_ble_poll, .abort = fake_ble_abort };
    ota_worker_set_ble_ops(&ops, 0);
    CHECK(s_ble_worker_ops.poll == fake_ble_poll &&
          s_ble_worker_ops.abort == fake_ble_abort,
          "BLE poll/abort hooks registered on shared worker");
    CHECK(s_ble_poll_period_ms == OTA_BLE_POLL_DEFAULT_MS,
          "default BLE poll period is 250 ms");
    g_fake_poll_result = true;
    ota_worker_step();
    CHECK(g_fake_poll_calls == 1 && s_ble_poll_active,
          "worker step invokes BLE poll hook and records active state");
    g_fake_poll_result = false;
    ota_worker_step();
    CHECK(g_fake_poll_calls == 2 && !s_ble_poll_active,
          "worker step clears active state when BLE poll finishes");

    ota_worker_set_ble_ops(NULL, 0);
    CHECK(s_ble_worker_ops.poll == NULL && s_ble_worker_ops.abort == NULL &&
          !s_ble_poll_active,
          "clearing BLE hooks resets poll state");
    ota_worker_step();
    CHECK(g_fake_poll_calls == 2, "no BLE poll after hooks cleared");
}

/* Source-aware abort: BLE abort never touches HTTP and vice versa. */
static void test_source_aware_abort(void)
{
    reset_env();
    ota_ble_worker_ops_t ops = { .poll = fake_ble_poll, .abort = fake_ble_abort };
    ota_worker_set_ble_ops(&ops, 250);

    s_upgrading = true;
    s_abort_requested = false;
    ota_abort_source(OTA_SOURCE_BLE);
    CHECK(g_fake_abort_calls == 1 && !s_abort_requested,
          "BLE abort does not set HTTP abort flag");
    CHECK(s_upgrading, "BLE abort does not clear HTTP upgrading guard");

    ota_abort_source(OTA_SOURCE_HTTP);
    CHECK(s_abort_requested, "HTTP abort sets HTTP abort flag while active");
    CHECK(g_fake_abort_calls == 1, "HTTP abort does not call BLE abort hook");

    s_abort_requested = false;
    s_upgrading = false;
    ota_abort_source(OTA_SOURCE_HTTP);
    CHECK(!s_abort_requested, "HTTP abort ignored when no HTTP OTA is active");
    ota_abort_source(OTA_SOURCE_BLE);
    CHECK(g_fake_abort_calls == 2, "BLE abort still routes to BLE hook only");

    ota_worker_set_ble_ops(NULL, 0);
    ota_abort_source(OTA_SOURCE_BLE);
    CHECK(g_fake_abort_calls == 2, "BLE abort without registered hook is a no-op");
}

/* HTTP/BLE mutual exclusion preserved through the shared worker guards. */
static void test_http_ble_mutex(void)
{
    reset_env();
    ota_cmd_t *cmd = (ota_cmd_t *)calloc(1, sizeof *cmd);
    CHECK(cmd != NULL, "allocate OtaCmd fixture");
    fill_cmd(cmd, 1024);
    g_local_active = true;
    CHECK(ota_start(cmd) == ESP_ERR_INVALID_STATE,
          "HTTP OTA rejected while BLE OTA active");
    CHECK(!s_upgrading, "failed HTTP start clears the HTTP guard");
    CHECK(g_local_active, "BLE active state preserved after HTTP rejection");
    CHECK(ota_is_upgrading(), "ota_is_upgrading reflects active BLE OTA");
    g_local_active = false;
    CHECK(!ota_is_upgrading(), "no OTA active after BLE clears");
}

/* Shared worker stack high-water logging for BLE end and HTTP failure paths. */
static void test_worker_stack_watermark_logging(void)
{
    reset_env();
    ota_ble_worker_ops_t ops = { .poll = fake_ble_poll, .abort = fake_ble_abort };
    ota_worker_set_ble_ops(&ops, 250);
    CHECK(ota_worker_ensure_started() == ESP_OK, "worker for stack log");
    g_fake_poll_result = true;
    ota_worker_step();
    CHECK(g_stack_log_count == 0, "no end log while BLE poll remains active");
    g_fake_poll_result = false;
    ota_worker_step();
    CHECK(g_stack_log_count == 1 &&
          strstr(g_last_stack_log, "ota_task stack high_water=") != NULL &&
          strstr(g_last_stack_log, "bytes remaining") != NULL &&
          strstr(g_last_stack_log, "phase=ble_done") != NULL,
          "BLE session end logs ota_task high-water with remaining bytes");
    ota_worker_set_ble_ops(NULL, 0);

    /* Deterministic HTTP pre-download failure must still log after the worker
     * returns from command processing. */
    reset_env();
    CHECK(ota_worker_ensure_started() == ESP_OK, "worker for HTTP log");
    ota_cmd_t *cmd = (ota_cmd_t *)calloc(1, sizeof *cmd);
    CHECK(cmd != NULL, "allocate failing HTTP command");
    snprintf(cmd->ota_id, sizeof cmd->ota_id, "ota-fail");
    snprintf(cmd->firmware_url, sizeof cmd->firmware_url, "http://example.test/fw.bin");
    cmd->size_bytes = 1024; /* empty checksum -> deterministic pre-download reject */
    ota_cmd_mailbox_put(&s_pending_cmd, cmd);
    ota_worker_step();
    CHECK(g_stack_log_count == 1 &&
          strstr(g_last_stack_log, "phase=http_done") != NULL,
          "HTTP failure path logs ota_task high-water after processing");
}

int main(void)
{
    test_staging_api();
    test_write_chunk_api();
    test_http_download_staging();
    test_https_download_staging();
    test_try_download_verify_staging();
    test_shared_worker_lifecycle();
    test_source_aware_abort();
    test_http_ble_mutex();
    test_worker_stack_watermark_logging();
    if (g_failures != 0) {
        printf("ota_staging_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("ota_staging_tests: ALL PASS\n");
    return 0;
}
