/*
 * ota_local_tests.c -- BLE 本地固件升级的镜像写入 API（ota_local）宿主测试
 *
 * 用 RAM 假后端替代 esp_ota_* / esp_partition_read，mbedtls SHA-256 桩包装本仓
 * 独立实现 ble_test_crypto.h。覆盖：大小/分区/互斥校验、顺序写与错误中止、
 * SHA 不匹配、镜像非法、未收满、设置启动分区失败、成功路径、abort/幂等/重开。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ota_local.h"
#include "ota.h"
#include "ota_internal.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "mbedtls/private/sha256.h"
#include "ble_test_crypto.h"
#include "esp_timer.h"

int64_t g_test_time_us;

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
/* mbedtls SHA-256 桩：包装测试侧独立实现                              */
/* ==================================================================== */
_Static_assert(sizeof(mbedtls_sha256_context) == sizeof(tests_sha256_ctx_t),
               "sha context layout must match test implementation");
void mbedtls_sha256_init(mbedtls_sha256_context *ctx) { memset(ctx, 0, sizeof *ctx); }
int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224)
{
    (void)is224;
    tests_sha256_init((tests_sha256_ctx_t *)(void *)ctx);
    return 0;
}
int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input,
                          size_t ilen)
{
    tests_sha256_update((tests_sha256_ctx_t *)(void *)ctx, input, ilen);
    return 0;
}
int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char output[32])
{
    tests_sha256_final((tests_sha256_ctx_t *)(void *)ctx, output);
    return 0;
}
void mbedtls_sha256_free(mbedtls_sha256_context *ctx) { memset(ctx, 0, sizeof *ctx); }

/* ==================================================================== */
/* RAM 假后端                                                           */
/* ==================================================================== */
#define FAKE_PART_SIZE 65536u

static esp_partition_t g_run = { 0x10000, 0x680000, "ota_0" };
static esp_partition_t g_upd = { 0x690000, FAKE_PART_SIZE, "ota_1" };
static uint8_t g_flash[FAKE_PART_SIZE];
static bool g_open;
static esp_ota_handle_t g_handle;
static size_t g_written;
static bool g_http_upgrading;
static bool g_boot_set;
static esp_partition_t g_boot_part;
static int g_begin_calls, g_end_calls, g_abort_calls, g_set_boot_calls;
static size_t g_last_begin_size;
static esp_err_t g_begin_err, g_write_err, g_end_err, g_set_boot_err;

static void reset_backend(void)
{
    ota_local_abort();
    memset(g_flash, 0xFF, sizeof g_flash);
    g_open = false;
    g_handle = 0;
    g_written = 0;
    g_http_upgrading = false;
    g_boot_set = false;
    memset(&g_boot_part, 0, sizeof g_boot_part);
    g_begin_calls = g_end_calls = g_abort_calls = g_set_boot_calls = 0;
    g_last_begin_size = 0;
    g_begin_err = g_write_err = g_end_err = g_set_boot_err = ESP_OK;
    g_test_time_us = 0;
}

const esp_partition_t *esp_ota_get_running_partition(void) { return &g_run; }
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *s)
{
    (void)s;
    return &g_upd;
}
esp_err_t esp_ota_begin(const esp_partition_t *partition, size_t image_size,
                        esp_ota_handle_t *out_handle)
{
    g_begin_calls++;
    g_last_begin_size = image_size;
    if (g_begin_err != ESP_OK) return g_begin_err;
    if (partition == NULL || out_handle == NULL) return ESP_ERR_INVALID_ARG;
    if (partition->address == g_run.address) return ESP_ERR_INVALID_STATE;
    if (g_open) return ESP_ERR_INVALID_STATE;
    g_open = true;
    g_handle = 0x1234u;
    *out_handle = g_handle;
    g_written = 0;
    memset(g_flash, 0xFF, sizeof g_flash);
    return ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t handle, const void *data, size_t size)
{
    if (!g_open || handle != g_handle) return ESP_ERR_INVALID_STATE;
    if (g_write_err != ESP_OK) return g_write_err;
    if (data == NULL || g_written + size > sizeof g_flash) return ESP_ERR_INVALID_SIZE;
    memcpy(g_flash + g_written, data, size);
    g_written += size;
    return ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t handle)
{
    g_end_calls++;
    if (!g_open || handle != g_handle) return ESP_ERR_INVALID_STATE;
    g_open = false;
    g_handle = 0;
    return g_end_err;
}
esp_err_t esp_ota_abort(esp_ota_handle_t handle)
{
    g_abort_calls++;
    (void)handle;
    g_open = false;
    g_handle = 0;
    return ESP_OK;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition)
{
    g_set_boot_calls++;
    if (g_set_boot_err != ESP_OK) return g_set_boot_err;
    if (partition == NULL) return ESP_ERR_INVALID_ARG;
    g_boot_part = *partition;
    g_boot_set = true;
    return ESP_OK;
}
esp_err_t esp_partition_read(const esp_partition_t *partition, size_t src_offset,
                             void *dst, size_t size)
{
    if (partition == NULL || dst == NULL) return ESP_ERR_INVALID_ARG;
    if (src_offset + size > sizeof g_flash) return ESP_ERR_INVALID_SIZE;
    memcpy(dst, g_flash + src_offset, size);
    return ESP_OK;
}
esp_err_t ota_write_chunk(esp_ota_handle_t handle, const uint8_t *data, size_t len)
{
    if (len > OTA_WRITE_CHUNK_MAX) return ESP_ERR_INVALID_ARG;
    return esp_ota_write(handle, data, len);
}
bool ota_http_is_upgrading(void) { return g_http_upgrading; }

/* 测试运行期由 ota_local 日志/断言引用。 */
int64_t g_test_time_us;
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
    case ESP_ERR_INVALID_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    default: return "ESP_ERR";
    }
}

static void sha_of(const uint8_t *data, size_t len, uint8_t out[32])
{
    tests_sha256_ctx_t c;
    tests_sha256_init(&c);
    tests_sha256_update(&c, data, len);
    tests_sha256_final(&c, out);
}

/* ==================================================================== */
/* 用例                                                                  */
/* ==================================================================== */
static void make_payload(uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
}

static void test_begin_validation(void)
{
    reset_backend();
    uint8_t sha[32] = {0};
    CHECK(ota_local_begin(0, sha, "1") == ESP_ERR_INVALID_ARG, "zero size rejected");
    CHECK(ota_local_begin(10, NULL, "1") == ESP_ERR_INVALID_ARG, "NULL sha rejected");
    char longv[OTA_LOCAL_VERSION_MAX + 4];
    memset(longv, 'v', sizeof longv - 1);
    longv[sizeof longv - 1] = '\0';
    CHECK(ota_local_begin(10, sha, longv) == ESP_ERR_INVALID_ARG, "long version rejected");
    CHECK(!ota_local_active(), "not active after rejected begins");
    CHECK(g_begin_calls == 0, "esp_ota_begin not called on validation errors");
    CHECK(ota_local_partition_size() == FAKE_PART_SIZE, "partition size exposed");

    g_http_upgrading = true;
    CHECK(ota_local_begin(10, sha, "1") == ESP_ERR_INVALID_STATE, "HTTP OTA blocks begin");
    CHECK(!ota_local_active(), "not active when HTTP busy");
    g_http_upgrading = false;

    CHECK(ota_local_begin(FAKE_PART_SIZE + 1u, sha, "1") == ESP_ERR_INVALID_SIZE,
          "size over partition rejected");
    CHECK(!ota_local_active(), "not active after too_large");
    CHECK(g_begin_calls == 0, "no esp_ota_begin for too_large");

    CHECK(ota_local_begin(100, sha, "1.2.3") == ESP_OK, "valid begin succeeds");
    CHECK(ota_local_active(), "active while receiving");
    CHECK(g_begin_calls == 1, "esp_ota_begin called once");
    CHECK(g_last_begin_size == OTA_WITH_SEQUENTIAL_WRITES,
          "begin must use OTA_WITH_SEQUENTIAL_WRITES (no full erase)");
    ota_local_state_t st; uint64_t rec = 99, wr = 99, tot = 0; uint32_t lerr = 99;
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_RECEIVING, "state receiving");
    CHECK(rec == 0 && wr == 0 && tot == 100 && lerr == OTA_LOCAL_ERR_NONE,
          "counters reset on begin");
    CHECK(strcmp(ota_local_version(), "1.2.3") == 0, "version stored");

    /* 本地 OTA 运行中再次 begin：invalid_state 且不破坏当前会话。 */
    CHECK(ota_local_begin(50, sha, "x") == ESP_ERR_INVALID_STATE, "second begin busy");
    CHECK(g_begin_calls == 1, "no second esp_ota_begin");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_RECEIVING && tot == 100, "active session intact");
    ota_local_abort();
}

static void test_write_and_success(void)
{
    reset_backend();
    uint8_t data[400];
    make_payload(data, sizeof data);
    uint8_t sha[32];
    sha_of(data, sizeof data, sha);
    CHECK(ota_local_begin(sizeof data, sha, "2.10.0") == ESP_OK, "begin");
    CHECK(ota_local_write(data, 150) == ESP_OK, "write 150");
    CHECK(ota_local_write(data + 150, 250) == ESP_OK, "write 250");
    ota_local_state_t st; uint64_t rec = 0, wr = 0, tot = 0; uint32_t lerr = 1;
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_RECEIVING && rec == 400 && wr == 400 && tot == 400,
          "counters after writes");
    CHECK(ota_local_finish() == ESP_OK, "finish succeeds");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_DONE && lerr == OTA_LOCAL_ERR_NONE, "state DONE");
    CHECK(g_end_calls == 1, "esp_ota_end called");
    CHECK(g_set_boot_calls == 1 && g_boot_set && g_boot_part.address == g_upd.address,
          "boot partition set to update partition");
    CHECK(!ota_local_active(), "not active after done");
    CHECK(g_abort_calls == 0, "no abort on success");
    /* finish 幂等/非接收态拒绝且不切启动分区 */
    g_boot_set = false;
    CHECK(ota_local_finish() == ESP_ERR_INVALID_STATE, "finish when done rejected");
    CHECK(!g_boot_set, "no boot switch on rejected finish");
    /* 失败后/完成后可重新 begin */
    CHECK(ota_local_begin(400, sha, "2.10.1") == ESP_OK, "begin again after DONE");
    ota_local_abort();
}

static void test_write_errors_abort_handle(void)
{
    reset_backend();
    uint8_t data[32];
    make_payload(data, sizeof data);
    uint8_t sha[32] = {0};
    CHECK(ota_local_begin(16, sha, "x") == ESP_OK, "begin");
    CHECK(ota_local_write(NULL, 4) == ESP_ERR_INVALID_ARG, "NULL data rejected");
    CHECK(ota_local_write(data, 0) == ESP_ERR_INVALID_ARG, "zero len rejected");
    CHECK(ota_local_write(data, 20) == ESP_ERR_INVALID_SIZE, "overflow total rejected");
    ota_local_state_t st; uint64_t rec = 0, wr = 0, tot = 0; uint32_t lerr = 0;
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_TOO_LARGE,
          "overflow sets ERROR/TOO_LARGE");
    CHECK(g_abort_calls == 1 && !ota_local_active(), "handle aborted and inactive");
    CHECK(ota_local_finish() == ESP_ERR_INVALID_STATE, "finish rejected after error");

    /* 单次写入超过 4096 分块上限 */
    reset_backend();
    CHECK(ota_local_begin(5000, sha, "x") == ESP_OK, "begin for chunk limit");
    static uint8_t big[OTA_WRITE_CHUNK_MAX + 1];
    memset(big, 0x5A, sizeof big);
    CHECK(ota_local_write(big, sizeof big) == ESP_ERR_INVALID_SIZE,
          "write > chunk max rejected");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_INVALID_PARAM,
          "chunk too large sets INVALID_PARAM");

    /* flash 写失败 */
    reset_backend();
    CHECK(ota_local_begin(100, sha, "x") == ESP_OK, "begin for write failure");
    g_write_err = ESP_FAIL;
    CHECK(ota_local_write(data, 16) == ESP_FAIL, "flash write error propagated");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_FLASH && rec == 0 && wr == 0,
          "write error -> ERROR/FLASH, counters unchanged");
    CHECK(g_abort_calls == 1 && !g_open, "handle aborted on write failure");
}

static void test_finish_failures(void)
{
    uint8_t data[128];
    make_payload(data, sizeof data);
    uint8_t sha[32];
    sha_of(data, sizeof data, sha);
    uint8_t bad_sha[32];
    memcpy(bad_sha, sha, sizeof bad_sha);
    bad_sha[0] ^= 0x01;
    ota_local_state_t st; uint32_t lerr = 0; uint64_t rec = 0, wr = 0, tot = 0;

    /* 未收满 */
    reset_backend();
    CHECK(ota_local_begin(128, sha, "x") == ESP_OK, "begin incomplete");
    CHECK(ota_local_write(data, 64) == ESP_OK, "write half");
    CHECK(ota_local_finish() == ESP_ERR_INVALID_SIZE, "incomplete finish rejected");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_INCOMPLETE,
          "incomplete sets ERROR/INCOMPLETE");
    CHECK(g_abort_calls == 1 && g_end_calls == 0 && !g_boot_set,
          "incomplete aborts without end/boot switch");

    /* SHA 不匹配 */
    reset_backend();
    CHECK(ota_local_begin(128, bad_sha, "x") == ESP_OK, "begin sha mismatch");
    CHECK(ota_local_write(data, 128) == ESP_OK, "write full");
    CHECK(ota_local_finish() == ESP_ERR_INVALID_CRC, "sha mismatch rejected");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_SHA_MISMATCH,
          "sha mismatch sets ERROR/SHA_MISMATCH");
    CHECK(g_abort_calls == 1 && g_end_calls == 0 && !g_boot_set,
          "sha mismatch aborts without end/boot switch");

    /* 镜像非法（esp_ota_end 失败） */
    reset_backend();
    g_end_err = ESP_ERR_OTA_VALIDATE_FAILED;
    CHECK(ota_local_begin(128, sha, "x") == ESP_OK, "begin image invalid");
    CHECK(ota_local_write(data, 128) == ESP_OK, "write full 2");
    CHECK(ota_local_finish() == ESP_ERR_INVALID_RESPONSE, "invalid image rejected");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_IMAGE_INVALID,
          "invalid image sets ERROR/IMAGE_INVALID");
    CHECK(g_end_calls == 1 && !g_boot_set, "no boot switch when image invalid");

    /* 设置启动分区失败 */
    reset_backend();
    g_set_boot_err = ESP_FAIL;
    CHECK(ota_local_begin(128, sha, "x") == ESP_OK, "begin set boot fail");
    CHECK(ota_local_write(data, 128) == ESP_OK, "write full 3");
    CHECK(ota_local_finish() == ESP_FAIL, "set_boot failure propagated");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_FLASH,
          "set_boot failure sets ERROR/FLASH");
    CHECK(!g_boot_set, "no boot switch on set_boot failure");
}

static void test_abort_and_idempotent(void)
{
    reset_backend();
    uint8_t sha[32] = {0};
    uint8_t data[16];
    make_payload(data, sizeof data);
    CHECK(ota_local_begin(64, sha, "x") == ESP_OK, "begin");
    CHECK(ota_local_write(data, 16) == ESP_OK, "write partial");
    ota_local_abort();
    ota_local_state_t st; uint64_t rec = 0, wr = 0, tot = 0; uint32_t lerr = 0;
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ABORTED, "aborted state");
    CHECK(!ota_local_active(), "inactive after abort");
    CHECK(g_abort_calls == 1 && !g_open && !g_boot_set, "handle freed, no boot switch");
    ota_local_abort();
    CHECK(g_abort_calls == 1, "abort is idempotent (no second esp_ota_abort)");
    CHECK(ota_local_finish() == ESP_ERR_INVALID_STATE, "finish after abort rejected");
    CHECK(ota_local_begin(64, sha, "y") == ESP_OK, "begin after abort allowed");
    ota_local_abort();
    /* IDLE/DONE 上 abort 不改状态 */
    reset_backend();
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ABORTED, "static state remains from prior test until begin");
    CHECK(ota_local_begin(32, sha, "z") == ESP_OK, "begin for done");
    uint8_t z[32] = {0};
    /* 用零数据 SHA 不匹配不能到 DONE；改测 abort 在 DONE：先构造成功 */
    uint8_t zsha[32];
    sha_of(z, sizeof z, zsha);
    ota_local_abort();
    reset_backend();
    CHECK(ota_local_begin(32, zsha, "done") == ESP_OK, "begin done case");
    CHECK(ota_local_write(z, sizeof z) == ESP_OK, "write zeros");
    CHECK(ota_local_finish() == ESP_OK, "done case finish");
    int before = g_abort_calls;
    ota_local_abort();
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_DONE, "abort leaves DONE unchanged");
    CHECK(g_abort_calls == before, "no abort call on DONE");
}

int main(void)
{
    test_begin_validation();
    test_write_and_success();
    test_write_errors_abort_handle();
    test_finish_failures();
    test_abort_and_idempotent();
    if (g_failures != 0) {
        printf("ota_local_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("ota_local_tests: ALL PASS\n");
    return 0;
}
