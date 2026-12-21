/*
 * ble_ota_tests.c -- BLE OTA 会话层（环形队列/偏移校验/状态/超时/中止）宿主测试
 *
 * 被测 ble_ota.c 直接编译；ota_local_* 用可控假实现替代（记录写入镜像、
 * 注入 begin/write/finish 错误）；FreeRTOS 任务创建使用 stubs 的 xTaskCreate
 * （不真正运行任务），测试通过内部入口 ble_ota_process_pending() 驱动排空。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ble_ota.h"
#include "ble_ota_internal.h"
#include "ota_local.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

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
/* 宿主运行期桩                                                          */
/* ==================================================================== */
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
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_INVALID_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    default: return "ESP_ERR";
    }
}

static bool g_alloc_fail;
static int g_alloc_calls;
static unsigned g_alloc_caps;
static size_t g_alloc_size;
void *heap_caps_malloc(size_t size, unsigned caps)
{
    g_alloc_calls++;
    g_alloc_caps = caps;
    g_alloc_size = size;
    if (g_alloc_fail) return NULL;
    return malloc(size);
}

/* ==================================================================== */
/* ota_local 假实现                                                      */
/* ==================================================================== */
#define FAKE_PART_SIZE 65536u
static uint32_t g_part_size;
static bool g_http_busy;
static bool g_local_open;
static esp_err_t g_local_begin_err;
static esp_err_t g_local_finish_err;
static bool g_fail_write;
static uint32_t g_local_total;
static uint32_t g_local_written;
static uint8_t g_img[FAKE_PART_SIZE];
static uint8_t g_local_sha[32];
static char g_local_version[32];
static bool g_boot_set;
static int g_begin_calls, g_write_calls, g_finish_calls, g_abort_calls;

uint32_t ota_local_partition_size(void) { return g_part_size; }

esp_err_t ota_local_begin(uint64_t total_size, const uint8_t sha256[32],
                          const char *version)
{
    g_begin_calls++;
    if (g_local_begin_err != ESP_OK) return g_local_begin_err;
    if (g_http_busy || g_local_open) return ESP_ERR_INVALID_STATE;
    if (total_size == 0 || total_size > g_part_size) return ESP_ERR_INVALID_SIZE;
    g_local_open = true;
    g_local_total = (uint32_t)total_size;
    g_local_written = 0;
    memset(g_img, 0xFF, sizeof g_img);
    memcpy(g_local_sha, sha256, sizeof g_local_sha);
    memset(g_local_version, 0, sizeof g_local_version);
    if (version != NULL) {
        size_t n = strlen(version);
        if (n >= sizeof g_local_version) n = sizeof g_local_version - 1u;
        memcpy(g_local_version, version, n);
    }
    g_boot_set = false;
    return ESP_OK;
}

esp_err_t ota_local_write(const uint8_t *data, size_t len)
{
    if (!g_local_open) return ESP_ERR_INVALID_STATE;
    g_write_calls++;
    if (g_fail_write) {
        g_local_open = false;
        return ESP_FAIL;
    }
    if (data == NULL || g_local_written + len > g_local_total ||
        g_local_written + len > sizeof g_img) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(g_img + g_local_written, data, len);
    g_local_written += (uint32_t)len;
    return ESP_OK;
}

esp_err_t ota_local_finish(void)
{
    g_finish_calls++;
    if (!g_local_open) return ESP_ERR_INVALID_STATE;
    g_local_open = false;
    if (g_local_finish_err != ESP_OK) return g_local_finish_err;
    if (g_local_written != g_local_total) return ESP_ERR_INVALID_SIZE;
    g_boot_set = true;
    return ESP_OK;
}

void ota_local_abort(void)
{
    g_abort_calls++;
    g_local_open = false;
}

/* ==================================================================== */
/* 测试辅助                                                              */
/* ==================================================================== */
static uint8_t g_payload[FAKE_PART_SIZE];

static void reset_fakes(void)
{
    memset(g_img, 0xFF, sizeof g_img);
    memset(g_local_sha, 0, sizeof g_local_sha);
    memset(g_local_version, 0, sizeof g_local_version);
    g_part_size = FAKE_PART_SIZE;
    g_http_busy = false;
    g_local_open = false;
    g_local_begin_err = ESP_OK;
    g_local_finish_err = ESP_OK;
    g_fail_write = false;
    g_local_total = 0;
    g_local_written = 0;
    g_boot_set = false;
    g_begin_calls = g_write_calls = g_finish_calls = g_abort_calls = 0;
    g_alloc_fail = false;
    g_alloc_calls = 0;
    g_alloc_caps = 0;
    g_alloc_size = 0;
    g_test_time_us = 0;
}

static void start_case(void)
{
    reset_fakes();
    CHECK(ble_ota_init() == ESP_OK, "ble_ota_init");
}

static void make_payload(size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) {
        g_payload[i] = (uint8_t)((i * 31u + seed * 7u + (i >> 8)) & 0xFFu);
    }
}

static uint32_t g_off;
static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static esp_err_t push_raw(uint32_t offset, const uint8_t *src, size_t n)
{
    uint8_t pkt[4 + 512];
    if (n > 512) return ESP_ERR_INVALID_SIZE;
    put_u32le(pkt, offset);
    if (n > 0 && src != NULL) memcpy(pkt + 4, src, n);
    return ble_ota_push(pkt, 4 + n);
}

/** 从 g_payload 的当前位置推一块（<= chunk_max 249），可选排空。 */
static esp_err_t push_next(size_t total, size_t chunk, bool drain)
{
    if (g_off >= total) return ESP_OK;
    size_t n = total - g_off;
    if (n > chunk) n = chunk;
    esp_err_t err = push_raw(g_off, g_payload + g_off, n);
    if (err == ESP_OK) g_off += (uint32_t)n;
    if (drain) ble_ota_process_pending();
    return err;
}

/* ==================================================================== */
/* 用例                                                                  */
/* ==================================================================== */
static void test_init_and_begin(void)
{
    reset_fakes();
    g_alloc_fail = true;
    CHECK(ble_ota_init() == ESP_ERR_NO_MEM, "init fails on queue alloc failure");
    CHECK(g_alloc_caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          "queue alloc requests internal 8-bit RAM");
    CHECK(g_alloc_size == 8192, "default queue size 8192");

    start_case();
    CHECK(g_alloc_calls == 1, "one queue alloc");
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_IDLE && st.total_size == 0 && st.last_error == 0,
          "status idle after init");
    CHECK(!ble_ota_active(), "not active at idle");

    uint8_t sha[32] = {0};
    ble_ota_begin_result_t out;
    memset(&out, 0xAA, sizeof out);
    CHECK(ble_ota_begin(0, sha, "v", &out) == ESP_ERR_INVALID_ARG, "zero size rejected");
    CHECK(ble_ota_begin(10, NULL, "v", &out) == ESP_ERR_INVALID_ARG, "NULL sha rejected");
    char longv[BLE_OTA_VERSION_MAX + 2];
    memset(longv, 'x', sizeof longv - 1);
    longv[sizeof longv - 1] = '\0';
    CHECK(ble_ota_begin(10, sha, longv, &out) == ESP_ERR_INVALID_ARG, "long version rejected");
    CHECK(ble_ota_begin(FAKE_PART_SIZE + 1u, sha, "v", &out) == ESP_ERR_INVALID_SIZE,
          "size > partition rejected");
    CHECK(ble_ota_begin((uint64_t)UINT32_MAX + 1u, sha, "v", &out) == ESP_ERR_INVALID_SIZE,
          ">4GiB size rejected");
    CHECK(g_begin_calls == 0, "no local begin on rejected args");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_IDLE && st.last_error == 0,
          "rejected begin leaves idle/no error");

    g_http_busy = true;
    CHECK(ble_ota_begin(512, sha, "v", &out) == ESP_ERR_INVALID_STATE,
          "HTTP OTA busy maps to invalid_state");
    g_http_busy = false;

    make_payload(512, 1);
    g_part_size = FAKE_PART_SIZE;
    CHECK(ble_ota_begin(512, sha, "2.10.0", &out) == ESP_OK, "begin ok");
    CHECK(out.chunk_max == 249 && out.window_bytes == 4096 &&
          out.max_image_size == FAKE_PART_SIZE && out.partition_size == FAKE_PART_SIZE,
          "begin response fields");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING && st.total_size == 512 &&
          st.bytes_received == 0 && st.bytes_written == 0 && st.last_error == 0,
          "status receiving after begin");
    CHECK(ble_ota_active(), "active while receiving");
    CHECK(strcmp(ble_ota_version(), "2.10.0") == 0, "version stored");
    CHECK(g_local_open, "local OTA started with sequential writes");

    CHECK(ble_ota_begin(100, sha, "v2", &out) == ESP_ERR_INVALID_STATE,
          "second begin while receiving rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING && st.total_size == 512,
          "active session intact after rejected begin");

    /* 未收满 finish -> incomplete */
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_SIZE, "finish incomplete rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_INCOMPLETE,
          "incomplete sets ERROR/INCOMPLETE");
    CHECK(!ble_ota_active(), "inactive after incomplete");
    ble_ota_process_pending();
    CHECK(g_abort_calls >= 1 && !g_local_open, "local aborted on incomplete");
    ble_ota_deinit();
}

static void test_probe_ignored_and_push_errors(void)
{
    start_case();
    uint8_t probe[249] = {0};
    /* OTA_BEGIN 前的全 0 探测包：必须被静默忽略，不改状态/错误。 */
    CHECK(ble_ota_push(probe, sizeof probe) == ESP_ERR_INVALID_STATE,
          "probe ignored before begin");
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_IDLE && st.last_error == 0 &&
          st.bytes_received == 0,
          "probe leaves idle status untouched");
    CHECK(g_abort_calls == 0, "probe does not abort local");

    make_payload(256, 2);
    uint8_t sha[32] = {0};
    /* 短包（仅 4B offset 无 data） */
    CHECK(ble_ota_begin(100, sha, NULL, NULL) == ESP_OK, "begin for short pkt");
    CHECK(strcmp(ble_ota_version(), "") == 0, "NULL version stored empty");
    CHECK(push_raw(0, NULL, 0) == ESP_ERR_INVALID_ARG, "short packet rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_INVALID_PARAM &&
          st.bytes_received == 0, "short packet -> ERROR/INVALID_PARAM");
    ble_ota_process_pending();
    CHECK(g_abort_calls >= 1 && !ble_ota_active(), "short packet aborts session");

    /* data 超过 chunk_max（249） */
    uint8_t big[251];
    memset(big, 0, sizeof big);
    CHECK(ble_ota_begin(1000, sha, "v", NULL) == ESP_OK, "begin for too-large chunk");
    CHECK(push_raw(0, big, 250) == ESP_ERR_INVALID_ARG, "chunk > chunk_max rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_INVALID_PARAM,
          "oversized chunk -> INVALID_PARAM");
    ble_ota_process_pending();

    /* 偏移不匹配（乱序/重复） */
    CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin for offset mismatch");
    CHECK(push_raw(0, g_payload, 10) == ESP_OK, "first chunk ok");
    CHECK(push_raw(5, g_payload + 10, 10) == ESP_ERR_INVALID_STATE,
          "non-contiguous offset rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_OFFSET_MISMATCH &&
          st.bytes_received == 10, "offset mismatch -> ERROR/OFFSET_MISMATCH");
    CHECK(!ble_ota_active(), "inactive after offset mismatch");
    ble_ota_process_pending();
    CHECK(g_abort_calls >= 1, "offset mismatch aborts local");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_STATE, "finish after error -> not_running");
    /* 错误后继续 push 不得改变状态/计数 */
    CHECK(push_raw(10, g_payload + 10, 10) == ESP_ERR_INVALID_STATE,
          "push after error ignored");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.bytes_received == 10,
          "ignored push does not change state/counters");

    /* 超出 total_size */
    CHECK(ble_ota_begin(10, sha, "v", NULL) == ESP_OK, "begin for total overflow");
    CHECK(push_raw(0, g_payload, 10) == ESP_OK, "exact total accepted");
    CHECK(push_raw(10, g_payload, 1) == ESP_ERR_INVALID_SIZE, "over total rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_TOO_LARGE,
          "total overflow -> ERROR/TOO_LARGE");
    ble_ota_process_pending();
    ble_ota_deinit();
}

static void test_transfer_finish_and_sha(void)
{
    start_case();
    make_payload(2000, 3);
    uint8_t sha[32];
    for (int i = 0; i < 32; i++) sha[i] = (uint8_t)(0x10 + i);
    ble_ota_begin_result_t out;
    CHECK(ble_ota_begin(2000, sha, "2.10.0", &out) == ESP_OK, "begin 2000");

    /* 逐块 push + 写任务排空；检查 bytes_received 与 bytes_written 的关系。 */
    g_off = 0;
    bool saw_written_behind = false;
    while (g_off < 2000) {
        size_t before_off = g_off;
        esp_err_t err = push_next(2000, 249, false);
        CHECK(err == ESP_OK, "push chunk at %u", (unsigned)before_off);
        ble_ota_status_t mid;
        ble_ota_status(&mid);
        CHECK(mid.state == BLE_OTA_STATE_RECEIVING, "receiving mid transfer");
        CHECK(mid.bytes_received > mid.bytes_written || mid.bytes_written == mid.bytes_received,
              "written <= received");
        if (mid.bytes_received > mid.bytes_written) saw_written_behind = true;
        ble_ota_process_pending();
    }
    CHECK(saw_written_behind, "received advances before writer drains");
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.bytes_received == 2000 && st.bytes_written == 2000 &&
          st.total_size == 2000 && st.last_error == 0,
          "counters after full transfer");
    CHECK(memcmp(g_img, g_payload, 2000) == 0, "flash image matches stream");
    CHECK(ble_ota_active(), "active before finish");
    CHECK(ble_ota_finish_checked(sha) == ESP_OK, "finish with matching sha ok");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_DONE && st.last_error == 0 &&
          st.bytes_received == 2000 && st.bytes_written == 2000,
          "DONE status");
    CHECK(g_boot_set && g_finish_calls == 1 && g_abort_calls == 0,
          "boot partition set, no abort on success");
    CHECK(!ble_ota_active(), "inactive after done");
    CHECK(strcmp(ble_ota_version(), "2.10.0") == 0, "version after finish");
    /* DONE 上 abort 不改状态 */
    ble_ota_abort();
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_DONE && g_abort_calls == 0, "abort on DONE is no-op");

    /* finish 自行排空尚未写出的队列（不调用 write task 泵） */
    make_payload(600, 4);
    CHECK(ble_ota_begin(600, sha, "2.10.1", &out) == ESP_OK, "begin 600");
    g_off = 0;
    while (g_off < 600) {
        CHECK(push_next(600, 249, false) == ESP_OK, "push 600 at %u", (unsigned)g_off);
    }
    ble_ota_status(&st);
    CHECK(st.bytes_received == 600 && st.bytes_written == 0,
          "queued data not yet written");
    CHECK(ble_ota_finish() == ESP_OK, "finish drains queue");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_DONE && st.bytes_written == 600,
          "finish drained queue to flash");
    CHECK(memcmp(g_img, g_payload, 600) == 0, "drained image matches");
    ble_ota_deinit();
}

static void test_ring_wrap(void)
{
    start_case();
    make_payload(9000, 5);
    uint8_t sha[32] = {0};
    CHECK(ble_ota_begin(9000, sha, "wrap", NULL) == ESP_OK, "begin 9000");
    g_off = 0;
    while (g_off < 9000) {
        esp_err_t err = push_next(9000, 249, true);
        CHECK(err == ESP_OK, "push/drain at %u", (unsigned)g_off);
    }
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.bytes_received == 9000 && st.bytes_written == 9000,
          "ring wrap counters");
    CHECK(memcmp(g_img, g_payload, 9000) == 0, "ring wrap preserves byte stream");
    CHECK(ble_ota_finish() == ESP_OK, "finish wrapped transfer");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_DONE && g_boot_set, "wrap finish done");
    ble_ota_deinit();
}

static void test_queue_full_and_finish_failures(void)
{
    start_case();
    make_payload(12000, 6);
    uint8_t sha[32] = {0};
    CHECK(ble_ota_begin(12000, sha, "qfull", NULL) == ESP_OK, "begin queue full");
    g_off = 0;
    esp_err_t err = ESP_OK;
    while (g_off + 249 <= 12000) {
        err = push_raw(g_off, g_payload + g_off, 249);
        if (err != ESP_OK) break;
        g_off += 249;
    }
    CHECK(err == ESP_ERR_NO_MEM, "queue full returns no_mem");
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_QUEUE_FULL &&
          st.bytes_received == g_off, "queue full -> ERROR/QUEUE_FULL, accepted count kept");
    CHECK(g_off == 32 * 249, "queue accepted 32 chunks before full");
    ble_ota_process_pending();
    CHECK(g_abort_calls >= 1 && !ble_ota_active(), "queue full aborts local");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_STATE, "finish after queue full -> not_running");

    /* OTA_END 可选 sha 与 BEGIN 不一致 */
    uint8_t sha2[32];
    memcpy(sha2, sha, sizeof sha2);
    sha2[31] = 0x77;
    CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin sha mismatch end");
    g_off = 0;
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    CHECK(ble_ota_finish_checked(sha2) == ESP_ERR_INVALID_CRC, "END sha mismatch rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_SHA_MISMATCH,
          "END sha mismatch -> ERROR/SHA_MISMATCH");
    CHECK(!g_boot_set, "no boot switch on END sha mismatch");
    ble_ota_process_pending();

    /* 本地 finish 错误映射 */
    struct { esp_err_t local_err; uint32_t expect_code; } cases[] = {
        { ESP_ERR_INVALID_CRC, BLE_OTA_ERR_SHA_MISMATCH },
        { ESP_ERR_INVALID_RESPONSE, BLE_OTA_ERR_IMAGE_INVALID },
        { ESP_FAIL, BLE_OTA_ERR_FLASH_ERROR },
    };
    ble_ota_deinit();
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_fakes();
        CHECK(ble_ota_init() == ESP_OK, "reinit for finish error case %u", (unsigned)i);
        g_local_finish_err = cases[i].local_err;
        CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin finish err case");
        CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push finish err case");
        esp_err_t ferr = ble_ota_finish();
        CHECK(ferr == cases[i].local_err, "local finish error propagated");
        ble_ota_status(&st);
        CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == cases[i].expect_code,
              "local finish error mapped to last_error %u", (unsigned)cases[i].expect_code);
        CHECK(!g_boot_set, "no boot switch on local finish error");
        ble_ota_deinit();
    }

    start_case();
    /* finish 未收满 */
    CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin incomplete");
    CHECK(push_raw(0, g_payload, 50) == ESP_OK, "push half");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_SIZE, "incomplete finish rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_INCOMPLETE &&
          st.bytes_received == 50 && !g_boot_set,
          "incomplete -> ERROR/INCOMPLETE, no boot switch");
    ble_ota_process_pending();

    /* 写入任务 flash 写失败 */
    CHECK(ble_ota_begin(200, sha, "v", NULL) == ESP_OK, "begin write fail");
    CHECK(push_raw(0, g_payload, 200) == ESP_OK, "push for write fail");
    g_fail_write = true;
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_FLASH_ERROR &&
          st.bytes_written == 0, "flash write error -> ERROR/FLASH_ERROR");
    CHECK(!ble_ota_active(), "inactive after flash error");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_STATE, "finish after flash error rejected");
    ble_ota_deinit();
}

static void test_timeout_and_abort(void)
{
    start_case();
    uint8_t sha[32] = {0};
    make_payload(400, 7);

    /* 14.999 s 尚未超时；15.000 s 触发 timeout -> ERROR/TIMEOUT + abort。 */
    CHECK(ble_ota_begin(200, sha, "v", NULL) == ESP_OK, "begin timeout");
    g_test_time_us = 14999000;
    ble_ota_process_pending();
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING, "not timed out at 14.999s");
    g_test_time_us = 15000000;
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_TIMEOUT,
          "timeout -> ERROR/TIMEOUT");
    CHECK(!ble_ota_active(), "inactive after timeout");
    CHECK(g_abort_calls >= 1 && !g_local_open, "timeout aborts local OTA");

    /* 成功数据刷新超时（10s 时 push，20s 时还不超时，25.001s 超时）。 */
    g_test_time_us = 0;
    CHECK(ble_ota_begin(200, sha, "v", NULL) == ESP_OK, "begin timeout reset");
    g_test_time_us = 10000000;
    CHECK(push_raw(0, g_payload, 50) == ESP_OK, "push at 10s");
    g_test_time_us = 20000000;
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING, "push refreshed timeout (20s < 25s)");
    g_test_time_us = 25001000;
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_TIMEOUT,
          "15s after last data times out");

    /* 主动 abort：状态 ABORTED，异步清句柄，幂等；之后可重新 begin。 */
    int abort_before = g_abort_calls;
    g_test_time_us = 0;
    CHECK(ble_ota_begin(200, sha, "abortme", NULL) == ESP_OK, "begin abort");
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push before abort");
    ble_ota_abort();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED, "abort -> ABORTED immediately");
    CHECK(st.bytes_received == 100, "abort keeps diagnostic counters");
    CHECK(!ble_ota_active(), "inactive after abort");
    ble_ota_process_pending();
    CHECK(g_abort_calls == abort_before + 1 && !g_local_open,
          "abort request service frees flash handle once");
    ble_ota_abort();
    ble_ota_process_pending();
    CHECK(g_abort_calls == abort_before + 1, "second abort idempotent");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_STATE, "finish after abort -> not_running");
    CHECK(ble_ota_begin(200, sha, "again", NULL) == ESP_OK, "begin after abort allowed");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING && st.bytes_received == 0 &&
          st.last_error == 0, "new begin resets counters/error");
    ble_ota_abort();
    ble_ota_process_pending();

    /* ERROR 上 abort -> ABORTED（保留 last_error 供诊断） */
    CHECK(ble_ota_begin(200, sha, "err", NULL) == ESP_OK, "begin error then abort");
    CHECK(push_raw(0, g_payload, 10) == ESP_OK, "push 10");
    CHECK(push_raw(99, g_payload, 10) == ESP_ERR_INVALID_STATE, "force offset mismatch");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_OFFSET_MISMATCH,
          "error before abort");
    ble_ota_abort();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED &&
          st.last_error == BLE_OTA_ERR_OFFSET_MISMATCH,
          "abort from ERROR -> ABORTED keeps last_error");
    ble_ota_process_pending();

    /* begin 时仍有挂起 abort 请求：内部先清旧句柄再开新会话。 */
    CHECK(ble_ota_begin(200, sha, "pending", NULL) == ESP_OK, "begin pending abort");
    abort_before = g_abort_calls;
    ble_ota_abort();
    CHECK(ble_ota_begin(200, sha, "after_pending", NULL) == ESP_OK,
          "begin services pending abort before starting");
    CHECK(g_abort_calls == abort_before + 1, "pending abort cleared once");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING, "new session is receiving");
    ble_ota_deinit();
}

static void test_local_begin_errors(void)
{
    start_case();
    uint8_t sha[32] = {0};
    ble_ota_begin_result_t out;
    g_part_size = 0;
    CHECK(ble_ota_begin(10, sha, "v", &out) == ESP_ERR_NOT_FOUND,
          "no partition -> not_found");
    CHECK(g_begin_calls == 0, "local begin not called when partition missing");
    ble_ota_deinit();
    reset_fakes();
    CHECK(ble_ota_init() == ESP_OK, "reinit");
    g_local_begin_err = ESP_ERR_INVALID_STATE;
    CHECK(ble_ota_begin(10, sha, "v", &out) == ESP_ERR_INVALID_STATE,
          "local begin busy propagated");
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_IDLE && st.total_size == 0,
          "failed local begin leaves idle");
    g_local_begin_err = ESP_ERR_INVALID_SIZE;
    CHECK(ble_ota_begin(10, sha, "v", &out) == ESP_ERR_INVALID_SIZE,
          "local begin size error propagated");
    /* 恰长 31 字节版本可接受 */
    g_local_begin_err = ESP_OK;
    char v31[BLE_OTA_VERSION_MAX];
    memset(v31, 'a', sizeof v31 - 1);
    v31[sizeof v31 - 1] = '\0';
    CHECK(strlen(v31) == BLE_OTA_VERSION_MAX - 1, "31-byte version prepared");
    CHECK(ble_ota_begin(32, sha, v31, NULL) == ESP_OK, "31-byte version accepted");
    CHECK(strcmp(ble_ota_version(), v31) == 0, "version max stored");
    ble_ota_abort();
    ble_ota_process_pending();
    ble_ota_deinit();
}

int main(void)
{
    test_init_and_begin();
    test_probe_ignored_and_push_errors();
    test_transfer_finish_and_sha();
    test_ring_wrap();
    test_queue_full_and_finish_failures();
    test_timeout_and_abort();
    test_local_begin_errors();
    if (g_failures != 0) {
        printf("ble_ota_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("ble_ota_tests: ALL PASS\n");
    return 0;
}
