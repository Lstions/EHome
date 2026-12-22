/*
 * ota_local_tests.c -- BLE 本地固件升级写入/统一流式校验（ota_local）宿主测试
 *
 * 用 RAM 假后端替代 esp_ota_* / esp_partition_*；镜像为合成 ESP 镜像 + 生成的
 * 72B EHOMEID1 身份块（s3p-n16/3.1.0）。覆盖：大小/分区/互斥校验、顺序写与错误中止、
 * esp_ota_end 失败、统一校验错误码 12–18/3/5/6/7/11、OTA_BEGIN 版本可选与真实版本
 * getter、finish 不切启动分区、commit_boot/mark_aborted、abort 幂等。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ota_local.h"
#include "ota.h"
#include "ota_internal.h"
#include "fw_identity.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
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
/* RAM 假后端                                                           */
/* ==================================================================== */
#define FAKE_PART_SIZE 65536u
#define TEST_IMG_SIZE  640u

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
static esp_err_t g_part_read_err;

/* board_profile 桩：默认 s3p-n16 事实（与生成的测试身份块一致） */
static fw_device_profile_t g_dev;
static uint16_t g_runtime_flash;
static bool g_runtime_psram;

static void reset_dev(void)
{
    memset(&g_dev, 0, sizeof g_dev);
    strcpy(g_dev.profile, "s3p-n16");
    g_dev.chip_id = 0x0009;
    g_dev.flash_mb = 16;
    g_dev.psram = true;
    g_dev.ota_slot_bytes = FAKE_PART_SIZE;
    g_runtime_flash = 16;
    g_runtime_psram = true;
}

void board_profile_device(fw_device_profile_t *out)
{
    if (out != NULL) {
        *out = g_dev;
    }
}
uint16_t board_profile_runtime_flash_mb(void) { return g_runtime_flash; }
bool board_profile_runtime_psram(void) { return g_runtime_psram; }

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
    g_part_read_err = ESP_OK;
    g_test_time_us = 0;
    reset_dev();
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
    if (g_part_read_err != ESP_OK) return g_part_read_err;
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
/* 合成镜像：0xD0 ESP 头 + 偏移 256 的 72B 生成身份块（s3p-n16/3.1.0）    */
/* ==================================================================== */
static void fill_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)((i * 13u + seed) & 0xFFu);
    }
}

static void build_valid_image(uint8_t *img, size_t n)
{
    memset(img, 0, n);
    fill_pattern(img, n, 7);
    img[0] = 0xE9;
    img[3] = 0x40; /* spi_size 高半字节 4 => 16MB */
    img[0x0C] = 0x09; /* chip_id 0x0009 LE */
    img[0x0D] = 0x00;
    img[0x20] = 0x32; img[0x21] = 0x54; img[0x22] = 0xCD; img[0x23] = 0xAB;
    memset(img + 0x30, 0, 32);
    memcpy(img + 0x30, "3.1.0", 5);
    memset(img + 0x50, 0, 32);
    memcpy(img + 0x50, "ehome_collector", 15);
    for (size_t i = 0; i < 32; i++) img[0xB0 + i] = (uint8_t)(i + 1);
    const uint8_t *block = fw_identity_running_block();
    CHECK(block != NULL, "running identity block available");
    memcpy(img + 256, block, FW_IDENTITY_BLOCK_SIZE);
}

static void make_image_sha(const uint8_t *img, size_t n, uint8_t sha[32])
{
    sha_of(img, n, sha);
}

/* ==================================================================== */
/* 用例                                                                  */
/* ==================================================================== */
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
    CHECK(strcmp(ota_local_version(), "1.2.3") == 0, "begin version stored before finish");

    CHECK(ota_local_begin(50, sha, "x") == ESP_ERR_INVALID_STATE, "second begin busy");
    CHECK(g_begin_calls == 1, "no second esp_ota_begin");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_RECEIVING && tot == 100, "active session intact");
    ota_local_abort();
}

static void test_write_validate_commit_success(void)
{
    reset_backend();
    uint8_t img[TEST_IMG_SIZE];
    build_valid_image(img, sizeof img);
    uint8_t sha[32];
    make_image_sha(img, sizeof img, sha);

    CHECK(ota_local_begin(sizeof img, sha, "3.1.0") == ESP_OK, "begin");
    CHECK(ota_local_write(img, 150) == ESP_OK, "write 150");
    CHECK(ota_local_write(img + 150, sizeof img - 150) == ESP_OK, "write rest");
    ota_local_state_t st; uint64_t rec = 0, wr = 0, tot = 0; uint32_t lerr = 1;
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_RECEIVING && rec == sizeof img && wr == sizeof img &&
          tot == sizeof img, "counters after writes");

    fw_image_identity_t id;
    memset(&id, 0xAA, sizeof id);
    CHECK(ota_local_finish(&id) == FW_VALIDATE_OK, "finish validates OK");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_VERIFYING, "state VERIFYING (awaiting boot commit), got %d", (int)st);
    CHECK(lerr == OTA_LOCAL_ERR_NONE, "no last_error after validation");
    CHECK(g_end_calls == 1, "esp_ota_end called");
    CHECK(g_set_boot_calls == 0 && !g_boot_set,
          "ota_local_finish must NOT switch boot partition");
    CHECK(strcmp(id.profile, "s3p-n16") == 0 && strcmp(id.version, "3.1.0") == 0,
          "parsed identity output");
    CHECK(strcmp(ota_local_version(), "3.1.0") == 0, "real parsed version saved");
    fw_image_identity_t got;
    CHECK(ota_local_identity_get(&got) && strcmp(got.profile, "s3p-n16") == 0,
          "identity getter");
    /* 非接收态再次 finish 拒绝 */
    CHECK(ota_local_finish(NULL) == FW_VALIDATE_IMAGE_INVALID,
          "second finish rejected (not RECEIVING)");
    CHECK(g_end_calls == 1 && !g_boot_set, "no extra end/boot on rejected finish");

    CHECK(ota_local_commit_boot() == ESP_OK, "commit_boot sets partition");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_DONE && lerr == OTA_LOCAL_ERR_NONE, "state DONE after commit");
    CHECK(g_set_boot_calls == 1 && g_boot_set && g_boot_part.address == g_upd.address,
          "boot partition set to update partition");
    CHECK(!ota_local_active(), "not active after done");
    int before_abort = g_abort_calls;
    ota_local_abort();
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_DONE && g_abort_calls == before_abort,
          "abort leaves DONE unchanged");
    CHECK(ota_local_commit_boot() == ESP_ERR_INVALID_STATE, "commit after DONE rejected");
    CHECK(ota_local_begin(sizeof img, sha, "3.1.0") == ESP_OK, "begin again after DONE");
    ota_local_abort();

    /* OTA_BEGIN 版本可选：未提供时以镜像内版本为准并输出真实版本 */
    reset_backend();
    CHECK(ota_local_begin(sizeof img, sha, NULL) == ESP_OK, "begin without version");
    CHECK(ota_local_write(img, sizeof img) == ESP_OK, "write full");
    memset(&id, 0xAA, sizeof id);
    CHECK(ota_local_finish(&id) == FW_VALIDATE_OK, "finish OK without begin version");
    CHECK(strcmp(id.version, "3.1.0") == 0, "real version parsed");
    CHECK(strcmp(ota_local_version(), "3.1.0") == 0, "getter returns real parsed version");
    ota_local_mark_aborted();
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ABORTED && !g_boot_set, "mark_aborted before commit: ABORTED, no boot switch");
}

static void test_write_errors_abort_handle(void)
{
    reset_backend();
    uint8_t data[32];
    memset(data, 0x11, sizeof data);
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
    CHECK(ota_local_finish(NULL) == FW_VALIDATE_IMAGE_INVALID, "finish rejected after error");

    reset_backend();
    CHECK(ota_local_begin(5000, sha, "x") == ESP_OK, "begin for chunk limit");
    static uint8_t big[OTA_WRITE_CHUNK_MAX + 1];
    memset(big, 0x5A, sizeof big);
    CHECK(ota_local_write(big, sizeof big) == ESP_ERR_INVALID_SIZE,
          "write > chunk max rejected");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_INVALID_PARAM,
          "chunk too large sets INVALID_PARAM");

    reset_backend();
    CHECK(ota_local_begin(100, sha, "x") == ESP_OK, "begin for write failure");
    g_write_err = ESP_FAIL;
    CHECK(ota_local_write(data, 16) == ESP_FAIL, "flash write error propagated");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_FLASH && rec == 0 && wr == 0,
          "write error -> ERROR/FLASH, counters unchanged");
    CHECK(g_abort_calls == 1 && !g_open, "handle aborted on write failure");
}

static void expect_finish_failure(uint8_t *img, size_t n, const char *begin_version,
                                  uint8_t sha_override[32], bool use_sha_override,
                                  fw_validate_result_t want_vr, uint32_t want_last_error,
                                  const char *what)
{
    uint8_t sha[32];
    if (use_sha_override) {
        memcpy(sha, sha_override, 32);
    } else {
        make_image_sha(img, n, sha);
    }
    CHECK(ota_local_begin(n, sha, begin_version) == ESP_OK, "%s: begin", what);
    CHECK(ota_local_write(img, n) == ESP_OK, "%s: write", what);
    fw_image_identity_t id;
    fw_validate_result_t vr = ota_local_finish(&id);
    CHECK(vr == want_vr, "%s: want %s got %s", what, fw_validate_result_name(want_vr),
          fw_validate_result_name(vr));
    ota_local_state_t st; uint64_t rec = 0, wr = 0, tot = 0; uint32_t lerr = 0;
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR, "%s: state ERROR", what);
    CHECK(lerr == want_last_error, "%s: last_error %u want %u", what,
          (unsigned)lerr, (unsigned)want_last_error);
    CHECK(g_set_boot_calls == 0 && !g_boot_set, "%s: no boot switch", what);
    CHECK(ota_local_commit_boot() == ESP_ERR_INVALID_STATE,
          "%s: commit rejected after failure", what);
}

static void test_finish_failures(void)
{
    uint8_t img[TEST_IMG_SIZE];
    uint8_t bad_sha[32];
    ota_local_state_t st; uint32_t lerr = 0; uint64_t rec = 0, wr = 0, tot = 0;

    /* 未收满 */
    reset_backend();
    build_valid_image(img, sizeof img);
    make_image_sha(img, sizeof img, bad_sha);
    CHECK(ota_local_begin(sizeof img, bad_sha, "3.1.0") == ESP_OK, "begin incomplete");
    CHECK(ota_local_write(img, 64) == ESP_OK, "write half");
    CHECK(ota_local_finish(NULL) == FW_VALIDATE_IMAGE_INVALID, "incomplete finish rejected");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_INCOMPLETE,
          "incomplete sets ERROR/INCOMPLETE");
    CHECK(g_abort_calls == 1 && g_end_calls == 0 && !g_boot_set,
          "incomplete aborts without end/boot switch");

    /* SHA 不匹配（整镜像 SHA-256） */
    reset_backend();
    build_valid_image(img, sizeof img);
    make_image_sha(img, sizeof img, bad_sha);
    bad_sha[0] ^= 0x01;
    expect_finish_failure(img, sizeof img, "3.1.0", bad_sha, true,
                          FW_VALIDATE_SHA_MISMATCH, OTA_LOCAL_ERR_SHA_MISMATCH, "sha mismatch");

    /* esp_ota_end 失败 => IMAGE_INVALID/7 */
    reset_backend();
    build_valid_image(img, sizeof img);
    g_end_err = ESP_ERR_OTA_VALIDATE_FAILED;
    {
        uint8_t sha[32];
        make_image_sha(img, sizeof img, sha);
        CHECK(ota_local_begin(sizeof img, sha, "3.1.0") == ESP_OK, "begin image invalid");
        CHECK(ota_local_write(img, sizeof img) == ESP_OK, "write full");
        CHECK(ota_local_finish(NULL) == FW_VALIDATE_IMAGE_INVALID, "end fail -> IMAGE_INVALID");
        ota_local_status(&st, &rec, &wr, &tot, &lerr);
        CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_IMAGE_INVALID,
              "end failure sets ERROR/IMAGE_INVALID");
        CHECK(g_end_calls == 1 && !g_boot_set, "no boot switch when esp_ota_end fails");
    }

    /* 缺身份块 => IDENTITY_MISSING 12 */
    reset_backend();
    build_valid_image(img, sizeof img);
    fill_pattern(img + 256, 72, 99); /* 覆盖掉身份块 */
    expect_finish_failure(img, sizeof img, "3.1.0", NULL, false,
                          FW_VALIDATE_NO_IDENTITY, OTA_LOCAL_ERR_IDENTITY_MISSING,
                          "identity missing");

    /* 坏身份块（CRC 错）=> IDENTITY_INVALID 13 */
    reset_backend();
    build_valid_image(img, sizeof img);
    img[256 + 68] ^= 0x01;
    expect_finish_failure(img, sizeof img, "3.1.0", NULL, false,
                          FW_VALIDATE_IDENTITY_INVALID, OTA_LOCAL_ERR_IDENTITY_INVALID,
                          "identity invalid");

    /* 身份块与镜像头版本不一致 => IDENTITY_CONFLICT 14 */
    reset_backend();
    build_valid_image(img, sizeof img);
    memset(img + 0x30, 0, 32);
    memcpy(img + 0x30, "3.1.1", 5);
    expect_finish_failure(img, sizeof img, "3.1.1", NULL, false,
                          FW_VALIDATE_IDENTITY_CONFLICT, OTA_LOCAL_ERR_IDENTITY_CONFLICT,
                          "identity conflict");

    /* profile 不匹配 => PROFILE_MISMATCH 15 */
    reset_backend();
    build_valid_image(img, sizeof img);
    strcpy(g_dev.profile, "s3x-n16");
    expect_finish_failure(img, sizeof img, "3.1.0", NULL, false,
                          FW_VALIDATE_PROFILE_MISMATCH, OTA_LOCAL_ERR_PROFILE_MISMATCH,
                          "profile mismatch");

    /* 身份块硬件事实与设备档位不符 => HARDWARE_MISMATCH 16 */
    reset_backend();
    build_valid_image(img, sizeof img);
    g_runtime_flash = 8; /* 运行时 Flash 与编译档位 16MB 不一致 */
    expect_finish_failure(img, sizeof img, "3.1.0", NULL, false,
                          FW_VALIDATE_HARDWARE_MISMATCH, OTA_LOCAL_ERR_HARDWARE_MISMATCH,
                          "runtime hardware mismatch");

    /* OTA_BEGIN version 提供且与镜像不一致 => VERSION_MISMATCH 17 */
    reset_backend();
    build_valid_image(img, sizeof img);
    expect_finish_failure(img, sizeof img, "9.9.9", NULL, false,
                          FW_VALIDATE_VERSION_MISMATCH, OTA_LOCAL_ERR_VERSION_MISMATCH,
                          "begin version mismatch");

    /* 超槽容量 => SLOT_EXCEEDED/TOO_LARGE(3) */
    reset_backend();
    build_valid_image(img, sizeof img);
    g_dev.ota_slot_bytes = TEST_IMG_SIZE - 1;
    expect_finish_failure(img, sizeof img, "3.1.0", NULL, false,
                          FW_VALIDATE_SLOT_EXCEEDED, OTA_LOCAL_ERR_TOO_LARGE,
                          "slot exceeded");

    /* 分区读失败 => IO_ERROR/FLASH(5) */
    reset_backend();
    build_valid_image(img, sizeof img);
    g_part_read_err = ESP_FAIL;
    expect_finish_failure(img, sizeof img, "3.1.0", NULL, false,
                          FW_VALIDATE_IO_ERROR, OTA_LOCAL_ERR_FLASH, "partition read IO error");

    /* commit_boot 失败 => ERROR/FLASH，不切分区 */
    reset_backend();
    build_valid_image(img, sizeof img);
    uint8_t sha[32];
    make_image_sha(img, sizeof img, sha);
    CHECK(ota_local_begin(sizeof img, sha, "3.1.0") == ESP_OK, "begin commit fail");
    CHECK(ota_local_write(img, sizeof img) == ESP_OK, "write full commit fail");
    CHECK(ota_local_finish(NULL) == FW_VALIDATE_OK, "validation OK before commit fail");
    g_set_boot_err = ESP_FAIL;
    CHECK(ota_local_commit_boot() == ESP_FAIL, "commit_boot propagates set_boot error");
    ota_local_status(&st, &rec, &wr, &tot, &lerr);
    CHECK(st == OTA_LOCAL_ERROR && lerr == OTA_LOCAL_ERR_FLASH,
          "commit failure sets ERROR/FLASH");
    CHECK(!g_boot_set, "no boot switch on set_boot failure");
}

static void test_abort_and_idempotent(void)
{
    reset_backend();
    uint8_t sha[32] = {0};
    uint8_t data[16];
    memset(data, 0x5A, sizeof data);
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
    CHECK(ota_local_finish(NULL) == FW_VALIDATE_IMAGE_INVALID, "finish after abort rejected");
    CHECK(ota_local_begin(64, sha, "y") == ESP_OK, "begin after abort allowed");
    ota_local_abort();
}

int main(void)
{
    test_begin_validation();
    test_write_validate_commit_success();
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
