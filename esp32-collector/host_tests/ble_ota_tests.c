/*
 * ble_ota_tests.c -- BLE OTA 会话层（环形队列/偏移校验/状态/超时/中止）宿主测试
 *
 * 被测 ble_ota.c 直接编译；ota_local_* 用可控假实现替代（记录写入镜像、
 * 注入 begin/write/finish 错误）；共享 OTA worker 钩子（ota_worker_*）用桩
 * 记录注册/懒启动/唤醒，测试通过 ble_ota_process_pending()/ble_ota_worker_poll()
 * 驱动排空。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ble_ota.h"
#include "ble_ota_internal.h"
#include "ota_local.h"
#include "ota_internal.h"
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
/* 共享 OTA staging 假实现（真实实现在 ota.c；这里只验证 owner 生命周期） */
/* ==================================================================== */
static int g_staging_owner = OTA_STAGING_OWNER_NONE;
static uint8_t g_staging_pool[OTA_WRITE_CHUNK_MAX];
static int g_staging_acquires;
static int g_staging_releases;
static int g_writes_without_staging;

esp_err_t ota_staging_acquire(ota_staging_owner_t owner, uint8_t **buf, size_t *cap)
{
    if (buf != NULL) *buf = NULL;
    if (cap != NULL) *cap = 0;
    if (buf == NULL || cap == NULL ||
        (owner != OTA_STAGING_OWNER_HTTP && owner != OTA_STAGING_OWNER_BLE &&
         owner != OTA_STAGING_OWNER_VERIFY)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_staging_owner != OTA_STAGING_OWNER_NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    g_staging_owner = (int)owner;
    g_staging_acquires++;
    *buf = g_staging_pool;
    *cap = sizeof g_staging_pool;
    return ESP_OK;
}

void ota_staging_release(ota_staging_owner_t owner)
{
    if (owner == OTA_STAGING_OWNER_NONE) {
        return;
    }
    if (g_staging_owner == (int)owner) {
        g_staging_owner = OTA_STAGING_OWNER_NONE;
        g_staging_releases++;
    }
}

/* ==================================================================== */
/* 共享 OTA worker 假实现（真实实现在 ota.c；验证 BLE 不再建独立任务）    */
/* ==================================================================== */
static bool g_ota_worker_started;
static esp_err_t g_ota_worker_start_err;
static int g_ota_worker_ensure_calls;
static int g_ota_worker_wake_calls;
static int g_ota_worker_set_ops_calls;
static bool g_ota_worker_hook_registered;
static uint32_t g_ota_worker_poll_period_ms;
static ota_ble_worker_ops_t g_ota_worker_ops;

esp_err_t ota_worker_ensure_started(void)
{
    g_ota_worker_ensure_calls++;
    if (g_ota_worker_start_err != ESP_OK) return g_ota_worker_start_err;
    g_ota_worker_started = true;
    return ESP_OK;
}

void ota_worker_wake(void)
{
    g_ota_worker_wake_calls++;
}

void ota_worker_set_ble_ops(const ota_ble_worker_ops_t *ops, uint32_t poll_period_ms)
{
    g_ota_worker_set_ops_calls++;
    if (ops != NULL) {
        g_ota_worker_ops = *ops;
        g_ota_worker_hook_registered = true;
        g_ota_worker_poll_period_ms = poll_period_ms;
    } else {
        g_ota_worker_ops.poll = NULL;
        g_ota_worker_ops.abort = NULL;
        g_ota_worker_hook_registered = false;
        g_ota_worker_poll_period_ms = 0;
    }
}

/* ==================================================================== */
/* ota_local 假实现（新契约：finish 只校验并输出身份；commit_boot 切分区）   */
/* ==================================================================== */
#define FAKE_PART_SIZE 65536u
static uint32_t g_part_size;
static bool g_http_busy;
static bool g_local_open;
static esp_err_t g_local_begin_err;
static fw_validate_result_t g_finish_result;
static esp_err_t g_commit_err;
static bool g_fail_write;
static uint32_t g_local_total;
static uint32_t g_local_written;
static uint8_t g_img[FAKE_PART_SIZE];
static uint8_t g_local_sha[32];
static char g_local_version[32];
static const char *g_parsed_version = "3.1.0";
static bool g_boot_set;
static bool g_commit_called;
static bool g_mark_aborted_called;
static int g_begin_calls, g_write_calls, g_finish_calls, g_abort_calls, g_commit_calls;
static void (*g_during_finish_hook)(void);
static void (*g_during_write_hook)(void);

uint32_t ota_local_partition_size(void) { return g_part_size; }
const char *ota_local_version(void) { return g_local_version; }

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
    void (*whook)(void) = g_during_write_hook;
    g_during_write_hook = NULL;
    if (whook != NULL) whook();
    g_write_calls++;
    /* 写入任务只允许在 BLE 持有共享 staging 时访问环形队列。 */
    if (g_staging_owner != OTA_STAGING_OWNER_BLE) {
        g_writes_without_staging++;
    }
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

fw_validate_result_t ota_local_finish(fw_image_identity_t *out_identity)
{
    g_finish_calls++;
    void (*hook)(void) = g_during_finish_hook;
    g_during_finish_hook = NULL;
    if (hook != NULL) hook();
    if (out_identity != NULL) memset(out_identity, 0, sizeof *out_identity);
    if (!g_local_open) return FW_VALIDATE_IMAGE_INVALID;
    g_local_open = false;
    if (g_finish_result != FW_VALIDATE_OK) return g_finish_result;
    if (g_local_written != g_local_total) return FW_VALIDATE_SIZE_MISMATCH;
    if (out_identity != NULL) {
        strcpy(out_identity->profile, "s3p-n16");
        snprintf(out_identity->version, sizeof out_identity->version, "%s",
                 g_parsed_version != NULL ? g_parsed_version : "");
        out_identity->chip_id = 9;
        out_identity->flash_mb = 16;
        out_identity->psram = true;
    }
    if (g_parsed_version != NULL) {
        memset(g_local_version, 0, sizeof g_local_version);
        size_t n = strlen(g_parsed_version);
        if (n >= sizeof g_local_version) n = sizeof g_local_version - 1u;
        memcpy(g_local_version, g_parsed_version, n);
    }
    return FW_VALIDATE_OK;
}

esp_err_t ota_local_commit_boot(void)
{
    g_commit_calls++;
    g_commit_called = true;
    if (g_commit_err != ESP_OK) return g_commit_err;
    g_boot_set = true;
    return ESP_OK;
}

void ota_local_mark_aborted(void)
{
    g_mark_aborted_called = true;
    g_local_open = false;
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
    g_finish_result = FW_VALIDATE_OK;
    g_commit_err = ESP_OK;
    g_fail_write = false;
    g_local_total = 0;
    g_local_written = 0;
    g_boot_set = false;
    g_commit_called = false;
    g_mark_aborted_called = false;
    g_during_finish_hook = NULL;
    g_during_write_hook = NULL;
    g_parsed_version = "3.1.0";
    g_begin_calls = g_write_calls = g_finish_calls = g_abort_calls = g_commit_calls = 0;
    g_alloc_fail = false;
    g_alloc_calls = 0;
    g_alloc_caps = 0;
    g_alloc_size = 0;
    g_staging_owner = OTA_STAGING_OWNER_NONE;
    g_staging_acquires = 0;
    g_staging_releases = 0;
    g_writes_without_staging = 0;
    g_ota_worker_started = false;
    g_ota_worker_start_err = ESP_OK;
    g_ota_worker_ensure_calls = 0;
    g_ota_worker_wake_calls = 0;
    g_ota_worker_set_ops_calls = 0;
    g_ota_worker_hook_registered = false;
    g_ota_worker_poll_period_ms = 0;
    g_ota_worker_ops.poll = NULL;
    g_ota_worker_ops.abort = NULL;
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
    /* 懒生命周期：init 只初始化锁/状态，不分配队列、不创建任务、不占 staging。
     * 即使堆分配全部失败也必须成功。 */
    g_alloc_fail = true;
    CHECK(ble_ota_init() == ESP_OK, "init succeeds without heap allocation");
    CHECK(g_alloc_calls == 0, "init does not allocate ring queue");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE && g_staging_acquires == 0,
          "init does not acquire staging");
    CHECK(!g_ota_worker_started && g_ota_worker_ensure_calls == 0,
          "init does not start the shared OTA worker");
    CHECK(g_ota_worker_hook_registered && g_ota_worker_ops.poll != NULL &&
          g_ota_worker_ops.abort != NULL && g_ota_worker_poll_period_ms == 250,
          "init registers BLE poll/abort hooks on the shared OTA worker");
    ble_ota_deinit();
    CHECK(!g_ota_worker_hook_registered && g_ota_worker_ops.poll == NULL &&
          g_ota_worker_ops.abort == NULL,
          "deinit unregisters BLE worker hooks");

    start_case();
    CHECK(g_alloc_calls == 0, "no queue alloc after init");
    CHECK(!g_ota_worker_started && g_ota_worker_ensure_calls == 0,
          "no shared worker start after init");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "no staging owner after init");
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
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE && g_staging_acquires == 0,
          "rejected begin does not acquire staging");
    CHECK(!g_ota_worker_started && g_ota_worker_ensure_calls == 0,
          "rejected begin does not start shared worker");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_IDLE && st.last_error == 0,
          "rejected begin leaves idle/no error");

    g_http_busy = true;
    CHECK(ble_ota_begin(512, sha, "v", &out) == ESP_ERR_INVALID_STATE,
          "HTTP OTA busy maps to invalid_state");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "failed local begin releases staging");
    CHECK(g_staging_acquires == 1 && g_staging_releases == 1,
          "failed local begin acquire/release balanced");
    CHECK(!g_ota_worker_started && g_ota_worker_ensure_calls == 0,
          "failed local begin does not start shared worker");
    g_http_busy = false;

    make_payload(512, 1);
    g_part_size = FAKE_PART_SIZE;
    CHECK(ble_ota_begin(512, sha, "2.10.0", &out) == ESP_OK, "begin ok");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_BLE, "begin acquires BLE staging");
    CHECK(g_staging_acquires == 2, "successful begin acquires staging once");
    CHECK(g_ota_worker_started && g_ota_worker_ensure_calls == 1,
          "begin lazily starts the shared OTA worker");
    CHECK(g_ota_worker_wake_calls >= 1, "begin wakes the shared OTA worker");
    CHECK(g_alloc_calls == 0, "begin does not heap-allocate queue");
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
    CHECK(g_staging_owner == OTA_STAGING_OWNER_BLE,
          "rejected second begin leaves staging owned by session");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_RECEIVING && st.total_size == 512,
          "active session intact after rejected begin");

    /* 未收满 finish -> incomplete */
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_SIZE, "finish incomplete rejected");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "incomplete finish releases staging");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_INCOMPLETE,
          "incomplete sets ERROR/INCOMPLETE");
    CHECK(!ble_ota_active(), "inactive after incomplete");
    ble_ota_process_pending();
    CHECK(g_abort_calls >= 1 && !g_local_open, "local aborted on incomplete");
    CHECK(g_writes_without_staging == 0, "no writer writes without staging");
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
    CHECK(g_boot_set && g_commit_called && g_finish_calls == 1 && g_abort_calls == 0,
          "boot partition set via commit, no abort on success");
    CHECK(!ble_ota_active(), "inactive after done");
    CHECK(strcmp(ble_ota_version(), "3.1.0") == 0,
          "version after finish is parsed image version");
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
    CHECK(g_off == 16 * 249, "queue accepted 16 chunks (4096 B shared ring) before full");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_BLE,
          "staging still held while abort is pending");
    ble_ota_process_pending();
    CHECK(g_abort_calls >= 1 && !ble_ota_active(), "queue full aborts local");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "queue full abort releases staging");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_STATE, "finish after queue full -> not_running");

    /* OTA_END 可选 sha 与 BEGIN 不一致 */
    uint8_t sha2[32];
    memcpy(sha2, sha, sizeof sha2);
    sha2[31] = 0x77;
    CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin sha mismatch end");
    g_off = 0;
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    CHECK(ble_ota_finish_checked(sha2) == ESP_ERR_INVALID_CRC, "END sha mismatch rejected");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "sha mismatch finish releases staging");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_SHA_MISMATCH,
          "END sha mismatch -> ERROR/SHA_MISMATCH");
    CHECK(!g_boot_set, "no boot switch on END sha mismatch");
    ble_ota_process_pending();

    /* 统一校验结果 -> BLE last_error 12–18 对齐映射（确定性失败不切分区） */
    struct { fw_validate_result_t vr; uint32_t expect_code; } cases[] = {
        { FW_VALIDATE_NO_IDENTITY, BLE_OTA_ERR_IDENTITY_MISSING },
        { FW_VALIDATE_IDENTITY_INVALID, BLE_OTA_ERR_IDENTITY_INVALID },
        { FW_VALIDATE_IDENTITY_CONFLICT, BLE_OTA_ERR_IDENTITY_CONFLICT },
        { FW_VALIDATE_PROFILE_MISMATCH, BLE_OTA_ERR_PROFILE_MISMATCH },
        { FW_VALIDATE_HARDWARE_MISMATCH, BLE_OTA_ERR_HARDWARE_MISMATCH },
        { FW_VALIDATE_VERSION_MISMATCH, BLE_OTA_ERR_VERSION_MISMATCH },
        { FW_VALIDATE_SIZE_MISMATCH, BLE_OTA_ERR_SIZE_MISMATCH },
        { FW_VALIDATE_SLOT_EXCEEDED, BLE_OTA_ERR_TOO_LARGE },
        { FW_VALIDATE_SHA_MISMATCH, BLE_OTA_ERR_SHA_MISMATCH },
        { FW_VALIDATE_IMAGE_INVALID, BLE_OTA_ERR_IMAGE_INVALID },
        { FW_VALIDATE_IO_ERROR, BLE_OTA_ERR_FLASH_ERROR },
    };
    ble_ota_deinit();
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_fakes();
        CHECK(ble_ota_init() == ESP_OK, "reinit for finish error case %u", (unsigned)i);
        g_finish_result = cases[i].vr;
        CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin finish err case");
        CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push finish err case");
        esp_err_t ferr = ble_ota_finish();
        CHECK(ferr != ESP_OK, "validation error propagated (case %u)", (unsigned)i);
        CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
              "validation error releases staging (case %u)", (unsigned)i);
        ble_ota_status(&st);
        CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == cases[i].expect_code,
              "validation error mapped to last_error %u got %u",
              (unsigned)cases[i].expect_code, (unsigned)st.last_error);
        CHECK(!g_boot_set && !g_commit_called, "no boot switch on validation error");
        /* OTA_END 重试：非接收态拒绝且不切分区 */
        CHECK(ble_ota_finish() == ESP_ERR_INVALID_STATE, "OTA_END retry after error rejected");
        ble_ota_status(&st);
        CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == cases[i].expect_code &&
              !g_commit_called, "retry does not overwrite ERROR or commit");
        ble_ota_deinit();
    }

    start_case();
    /* finish 未收满 */
    CHECK(ble_ota_begin(100, sha, "v", NULL) == ESP_OK, "begin incomplete");
    CHECK(push_raw(0, g_payload, 50) == ESP_OK, "push half");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_SIZE, "incomplete finish rejected");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "incomplete finish releases staging (second path)");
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
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "flash write error releases staging via writer");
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

    /* 终态 ERROR 上 abort 不改终态（状态只允许 RECEIVING→VERIFYING→DONE/ERROR/ABORTED） */
    CHECK(ble_ota_begin(200, sha, "err", NULL) == ESP_OK, "begin error then abort");
    CHECK(push_raw(0, g_payload, 10) == ESP_OK, "push 10");
    CHECK(push_raw(99, g_payload, 10) == ESP_ERR_INVALID_STATE, "force offset mismatch");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR && st.last_error == BLE_OTA_ERR_OFFSET_MISMATCH,
          "error before abort");
    ble_ota_abort();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR &&
          st.last_error == BLE_OTA_ERR_OFFSET_MISMATCH,
          "abort on terminal ERROR is no-op (keeps last_error)");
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

/* 验证中 abort/disconnect、切换前后 abort、commit 失败、OTA_END 重试。 */
static bool g_hook_saw_verifying;
static bool g_hook_saw_still_verifying_after_abort;
static void hook_abort_during_drain(void)
{
    ble_ota_abort();   /* 排空队列期间 disconnect */
}

static void hook_abort_during_verify(void)
{
    ble_ota_status_t st;
    ble_ota_status(&st);
    g_hook_saw_verifying = (st.state == BLE_OTA_STATE_VERIFYING);
    ble_ota_abort();   /* 模拟 disconnect/OTA_ABORT：只置原子中止标志 */
    ble_ota_status(&st);
    g_hook_saw_still_verifying_after_abort = (st.state == BLE_OTA_STATE_VERIFYING);
}

static void test_verifying_abort_disconnect_and_commit(void)
{
    uint8_t sha[32] = {0};
    make_payload(400, 9);

    /* 1) 验证中 abort/disconnect：不直接改终态；由 finish_checked 落 ABORTED，不切分区 */
    start_case();
    CHECK(ble_ota_begin(100, sha, "3.1.0", NULL) == ESP_OK, "begin verify abort");
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    g_hook_saw_verifying = false;
    g_hook_saw_still_verifying_after_abort = false;
    g_during_finish_hook = hook_abort_during_verify;
    CHECK(ble_ota_finish_checked(NULL) == ESP_ERR_INVALID_STATE,
          "aborted during verify -> INVALID_STATE");
    CHECK(g_hook_saw_verifying, "abort callback observed VERIFYING state");
    CHECK(g_hook_saw_still_verifying_after_abort,
          "abort during VERIFYING only sets flag (state not overwritten)");
    ble_ota_status_t st;
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED, "finish_checked lands ABORTED");
    CHECK(g_finish_calls == 1 && !g_commit_called && !g_boot_set,
          "no boot partition switch when aborted during verify");
    CHECK(g_mark_aborted_called, "ota_local_mark_aborted called");
    /* OTA_END 重试：状态保持 ABORTED，不再切分区 */
    CHECK(ble_ota_finish_checked(NULL) == ESP_ERR_INVALID_STATE,
          "OTA_END retry after ABORTED rejected");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED && g_finish_calls == 1 && !g_boot_set,
          "retry leaves ABORTED and boot untouched");
    ble_ota_deinit();

    /* 1b) 队列排空阶段 abort/disconnect（VERIFYING 已置、ota_local_finish 未开始）：
     * 只置标志，由 finish_checked 落 ABORTED，不切启动分区。 */
    start_case();
    CHECK(ble_ota_begin(200, sha, "3.1.0", NULL) == ESP_OK, "begin drain abort");
    CHECK(push_raw(0, g_payload, 200) == ESP_OK, "push 200 (queued)");
    g_during_write_hook = hook_abort_during_drain;
    CHECK(ble_ota_finish_checked(NULL) == ESP_ERR_INVALID_STATE,
          "abort during drain -> INVALID_STATE");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED, "abort during drain lands ABORTED");
    CHECK(g_finish_calls == 0 && !g_commit_called && !g_boot_set,
          "no validation/commit after abort during drain");
    CHECK(g_mark_aborted_called, "mark_aborted called after drain abort");
    ble_ota_deinit();

    /* 2) 验证中 disconnect 且校验失败：中止优先落 ABORTED，仍不切分区 */
    start_case();
    CHECK(ble_ota_begin(100, sha, "3.1.0", NULL) == ESP_OK, "begin verify abort+fail");
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    g_finish_result = FW_VALIDATE_PROFILE_MISMATCH;
    g_during_finish_hook = hook_abort_during_verify;
    CHECK(ble_ota_finish_checked(NULL) == ESP_ERR_INVALID_STATE,
          "abort wins over validation failure");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED && !g_commit_called && !g_boot_set,
          "aborted+failure -> ABORTED, no boot switch");
    ble_ota_deinit();

    /* 3) 校验失败（未中止）：ERROR + 具体码，不切分区 */
    start_case();
    CHECK(ble_ota_begin(100, sha, "3.1.0", NULL) == ESP_OK, "begin verify fail");
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    g_finish_result = FW_VALIDATE_VERSION_MISMATCH;
    CHECK(ble_ota_finish_checked(NULL) != ESP_OK, "validation failure propagated");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR &&
          st.last_error == BLE_OTA_ERR_VERSION_MISMATCH &&
          !g_commit_called && !g_boot_set, "ERROR/17, no boot switch");
    ble_ota_deinit();

    /* 4) 切换启动分区已完成后的迟到 abort 不得覆盖 DONE */
    start_case();
    CHECK(ble_ota_begin(100, sha, "begin-ver", NULL) == ESP_OK, "begin late abort");
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    CHECK(ble_ota_finish_checked(NULL) == ESP_OK, "finish switches boot");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_DONE && g_boot_set && g_commit_called,
          "DONE after commit");
    CHECK(strcmp(ble_ota_version(), "3.1.0") == 0, "parsed version restored on DONE");
    ble_ota_abort();  /* 迟到 abort */
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_DONE && !g_mark_aborted_called,
          "late abort after DONE is ignored");
    CHECK(ble_ota_finish_checked(NULL) == ESP_ERR_INVALID_STATE,
          "repeated OTA_END on DONE rejected");
    CHECK(g_commit_calls == 1 && g_boot_set, "no second boot switch");
    ble_ota_deinit();

    /* 5) commit_boot 失败：ERROR/FLASH，不声称 DONE */
    start_case();
    CHECK(ble_ota_begin(100, sha, "3.1.0", NULL) == ESP_OK, "begin commit fail");
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    g_commit_err = ESP_FAIL;
    CHECK(ble_ota_finish_checked(NULL) == ESP_FAIL, "commit failure propagated");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ERROR &&
          st.last_error == BLE_OTA_ERR_FLASH_ERROR && !g_boot_set,
          "commit failure -> ERROR/FLASH, no boot switch");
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

/* 共享 staging + 共享 OTA worker 生命周期：begin 获取 BLE owner、懒启动 worker，
 * finish/abort/断连/deinit 释放，释放后 worker 不得再访问缓冲；HTTP/VERIFY
 * 占用时 begin 拒绝。 */
static void test_staging_lifecycle(void)
{
    uint8_t sha[32] = {0};
    ble_ota_status_t st;
    make_payload(400, 11);

    start_case();
    CHECK(g_alloc_calls == 0, "no heap allocation at init");
    CHECK(!g_ota_worker_started && g_ota_worker_ensure_calls == 0,
          "init leaves shared OTA worker unstarted");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "init leaves staging free");

    /* 外部（HTTP/VERIFY）占用 staging 时 begin 被拒绝，且不破坏其 owner。 */
    uint8_t *ext_buf = NULL;
    size_t ext_cap = 0;
    CHECK(ota_staging_acquire(OTA_STAGING_OWNER_HTTP, &ext_buf, &ext_cap) == ESP_OK &&
          ext_buf == g_staging_pool && ext_cap == 4096,
          "external HTTP acquire");
    CHECK(ble_ota_begin(100, sha, "busy", NULL) == ESP_ERR_INVALID_STATE,
          "begin rejected while HTTP owns staging");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_HTTP, "external owner preserved");
    CHECK(g_begin_calls == 0, "local begin not called when staging busy");
    CHECK(!g_ota_worker_started && g_ota_worker_ensure_calls == 0,
          "busy staging does not start shared OTA worker");
    ota_staging_release(OTA_STAGING_OWNER_HTTP);
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "external HTTP release");

    /* 首次 begin 获取 BLE owner 并懒启动共享 OTA worker。 */
    int acquires_before = g_staging_acquires;
    CHECK(ble_ota_begin(400, sha, "v1", NULL) == ESP_OK, "begin acquires staging");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_BLE, "begin owns BLE staging");
    CHECK(g_ota_worker_started && g_ota_worker_ensure_calls == 1,
          "begin lazily starts shared OTA worker");
    CHECK(g_staging_acquires == acquires_before + 1, "begin acquires staging once");

    /* 主动 abort/断连：writer/process_pending 处理中止后释放 staging。 */
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push before abort");
    ble_ota_abort();
    ble_ota_process_pending();
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_ABORTED, "aborted after abort service");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "abort releases staging");
    int writes_after_abort = g_write_calls;
    ble_ota_process_pending();
    ble_ota_process_pending();
    CHECK(g_write_calls == writes_after_abort, "writer does not touch ring after release");
    CHECK(g_writes_without_staging == 0, "writer never wrote with released staging");

    /* 再次 begin：任务常驻复用，finish 成功后释放。 */
    make_payload(200, 12);
    CHECK(ble_ota_begin(200, sha, "v2", NULL) == ESP_OK, "second begin ok");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_BLE, "second begin owns staging");
    CHECK(g_ota_worker_ensure_calls == 2,
          "second begin reuses the already-resident shared OTA worker");
    CHECK(push_raw(0, g_payload, 200) == ESP_OK, "push 200");
    CHECK(ble_ota_finish() == ESP_OK, "finish drains and commits");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "finish releases staging");
    int releases_after_done = g_staging_releases;
    ble_ota_abort();
    ble_ota_process_pending();
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE &&
          g_staging_releases == releases_after_done,
          "late abort on DONE does not double-release staging");

    /* 失败 finish（未收满）同样释放 staging。 */
    CHECK(ble_ota_begin(100, sha, "v3", NULL) == ESP_OK, "begin for incomplete");
    CHECK(push_raw(0, g_payload, 50) == ESP_OK, "push half for incomplete");
    CHECK(ble_ota_finish() == ESP_ERR_INVALID_SIZE, "incomplete finish fails");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE,
          "failed finish releases staging");
    ble_ota_process_pending();
    CHECK(g_writes_without_staging == 0, "no writer access after failed finish");

    /* deinit 清理任务并释放仍持有的 staging。 */
    CHECK(ble_ota_begin(100, sha, "v4", NULL) == ESP_OK, "begin before deinit");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_BLE, "staging held before deinit");
    ble_ota_deinit();
    CHECK(!g_ota_worker_hook_registered,
          "deinit unregisters BLE hooks from the shared OTA worker");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "deinit releases staging");
    CHECK(g_writes_without_staging == 0, "all writes happened with staging held");
    CHECK(g_alloc_calls == 0, "no heap allocation throughout lifecycle");
}

static void test_shared_worker_poll_and_start_failure(void)
{
    uint8_t sha[32] = {0};
    ble_ota_status_t st;
    make_payload(300, 21);

    /* Worker start failure rolls back local begin/staging and does not attach
     * a BLE session. */
    start_case();
    g_ota_worker_start_err = ESP_ERR_NO_MEM;
    CHECK(ble_ota_begin(300, sha, "v1", NULL) == ESP_ERR_NO_MEM,
          "shared worker start failure propagates ESP_ERR_NO_MEM");
    CHECK(!ble_ota_active(), "worker start failure leaves session inactive");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE && g_local_open == false,
          "worker start failure releases staging and aborts local OTA");
    ble_ota_status(&st);
    CHECK(st.state == BLE_OTA_STATE_IDLE, "worker start failure leaves IDLE");
    g_ota_worker_start_err = ESP_OK;
    ble_ota_deinit();

    /* worker poll hook drives drain and reports whether polling is needed. */
    start_case();
    CHECK(ble_ota_begin(300, sha, "v2", NULL) == ESP_OK, "begin for poll");
    CHECK(g_ota_worker_wake_calls >= 1, "begin wakes shared worker");
    int wake_before = g_ota_worker_wake_calls;
    CHECK(push_raw(0, g_payload, 100) == ESP_OK, "push 100");
    CHECK(g_ota_worker_wake_calls == wake_before + 1,
          "push wakes the shared OTA worker");
    CHECK(ble_ota_worker_poll(), "poll reports active while receiving");
    ble_ota_status(&st);
    CHECK(st.bytes_written == 100 && st.state == BLE_OTA_STATE_RECEIVING,
          "worker poll drained queued data to flash");
    CHECK(g_writes_without_staging == 0, "poll writes only with staging held");

    ble_ota_abort();
    CHECK(g_ota_worker_wake_calls == wake_before + 2,
          "abort wakes the shared OTA worker");
    CHECK(!ble_ota_worker_poll(), "poll reports inactive after abort service");
    CHECK(g_staging_owner == OTA_STAGING_OWNER_NONE, "abort releases staging");

    /* Registered abort hook is the BLE-only abort entry used by ota_abort_source(BLE). */
    CHECK(g_ota_worker_ops.abort != NULL, "abort hook registered");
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
    test_verifying_abort_disconnect_and_commit();
    test_local_begin_errors();
    test_staging_lifecycle();
    test_shared_worker_poll_and_start_failure();
    if (g_failures != 0) {
        printf("ble_ota_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("ble_ota_tests: ALL PASS\n");
    return 0;
}
