/*
 * ota_replay_tests.c
 *
 * Host tests for OTA replay identity + single-blob persistence policy
 * (方案 v0.2 §4.2 / §4.3).
 *
 * Why these tests matter (acceptance §9.1):
 *   - a corrupted / half-written replay blob must read as "no replay", NOT
 *     COLLISION (old multi-key implementation left mixed state -> class=2);
 *   - NVS write failure must NOT block OTA: classify still returns NEW;
 *   - 10% progress must not write NVS — only state transitions do;
 *   - only a real in-progress upgrade returns BUSY.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include <time.h>

#include "esp_err.h"
#include "nvs.h"
#include "ota.h"
#include "ota_replay.h"

static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); g_failures++; } \
} while (0)

void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag; (void)format;
}
const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ESP_OK";
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    case ESP_ERR_NVS_NOT_ENOUGH_SPACE: return "ESP_ERR_NVS_NOT_ENOUGH_SPACE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    default: return "ESP_ERR";
    }
}

/* ======================================================================
 * Minimal in-memory NVS double (only what ota_replay.c touches)
 * ====================================================================== */
#define MOCK_BLOB_CAP 512
static uint8_t  g_blob[MOCK_BLOB_CAP];
static size_t   g_blob_len;
static bool     g_blob_present;
static bool     g_ns_absent;
static bool     g_legacy_present;
static int      g_legacy_erase_calls;
static int      g_set_blob_calls;
static int      g_commit_calls;
static int      g_erase_key_calls;
static esp_err_t g_fail_open = ESP_OK;
static esp_err_t g_fail_set_blob = ESP_OK;
static esp_err_t g_fail_commit = ESP_OK;

/* 并发用例用的 NVS 观测：检测两个任务是否同时进入 NVS 写路径。
 * 修复后 s_meta 互斥量应保证该计数永远不超过 1。 */
static volatile int g_nvs_active;
static volatile int g_nvs_overlap;
static bool g_nvs_slow;
static pthread_mutex_t g_mock_mtx = PTHREAD_MUTEX_INITIALIZER;

static void nvs_enter(void)
{
    int active = __sync_add_and_fetch(&g_nvs_active, 1);
    if (active > 1) __sync_lock_test_and_set(&g_nvs_overlap, 1);
    if (g_nvs_slow) {
        struct timespec ts = { 0, 200000 }; /* 200us，放大无锁时的重叠窗口 */
        (void)nanosleep(&ts, NULL);
    }
}

static void nvs_leave(void)
{
    (void)__sync_sub_and_fetch(&g_nvs_active, 1);
}

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle)
{
    (void)mode;
    if (!name || strcmp(name, OTA_NVS_NAMESPACE) != 0 || g_ns_absent) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (g_fail_open != ESP_OK) return g_fail_open;
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length)
{
    (void)handle;
    if (!key || strcmp(key, OTA_NVS_META_KEY) != 0 || !g_blob_present) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (!length) return ESP_ERR_INVALID_ARG;
    if (*length < g_blob_len) return ESP_ERR_INVALID_SIZE;
    if (out_value && g_blob_len) memcpy(out_value, g_blob, g_blob_len);
    *length = g_blob_len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    (void)handle;
    if (!key || strcmp(key, OTA_NVS_META_KEY) != 0) return ESP_ERR_INVALID_ARG;
    nvs_enter();
    pthread_mutex_lock(&g_mock_mtx);
    g_set_blob_calls++;
    esp_err_t ret = ESP_OK;
    if (g_fail_set_blob != ESP_OK) {
        ret = g_fail_set_blob;
    } else if (length > MOCK_BLOB_CAP) {
        ret = ESP_ERR_INVALID_SIZE;
    } else {
        memcpy(g_blob, value, length);
        g_blob_len = length;
        g_blob_present = true;
    }
    pthread_mutex_unlock(&g_mock_mtx);
    nvs_leave();
    return ret;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    (void)handle;
    if (!key) return ESP_ERR_INVALID_ARG;
    nvs_enter();
    pthread_mutex_lock(&g_mock_mtx);
    g_erase_key_calls++;
    esp_err_t ret = ESP_ERR_NVS_NOT_FOUND;
    if (strcmp(key, OTA_NVS_META_KEY) == 0) {
        if (g_blob_present) {
            g_blob_present = false;
            g_blob_len = 0;
            ret = ESP_OK;
        }
    } else if (g_legacy_present) {
        g_legacy_erase_calls++;
        ret = ESP_OK;
    }
    pthread_mutex_unlock(&g_mock_mtx);
    nvs_leave();
    return ret;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    (void)handle;
    nvs_enter();
    (void)__sync_add_and_fetch(&g_commit_calls, 1);
    esp_err_t ret = g_fail_commit;
    nvs_leave();
    return ret;
}

void nvs_close(nvs_handle_t handle) { (void)handle; }

/* Unused-by-replay declarations from nvs.h that the linker might reference
 * through other translation units are not needed here. */

/* Include the implementation under test so the test can reset its file-static
 * state between cases (same pattern as handler_data_tests.c). */
#include "../components/ota/ota_replay.c"

static void reset_all(void)
{
    memset(g_blob, 0, sizeof(g_blob));
    g_blob_len = 0;
    g_blob_present = false;
    g_ns_absent = false;
    g_legacy_present = false;
    g_legacy_erase_calls = 0;
    g_set_blob_calls = 0;
    g_commit_calls = 0;
    g_erase_key_calls = 0;
    g_fail_open = ESP_OK;
    g_fail_set_blob = ESP_OK;
    g_fail_commit = ESP_OK;

    s_loaded = false;
    s_persist_disabled = false;
    s_last_err = ESP_OK;
    memset(&s_meta, 0, sizeof(s_meta));
    ota_nvs_meta_reset(&s_meta);
    if (s_meta_lock != NULL) {
        vSemaphoreDelete(s_meta_lock);
        s_meta_lock = NULL;
    }
    g_nvs_active = 0;
    g_nvs_overlap = 0;
    g_nvs_slow = false;
}

static ota_cmd_t make_cmd(const char *id, const char *url, const char *checksum,
                          const char *version, uint64_t size, uint32_t seq)
{
    ota_cmd_t c;
    memset(&c, 0, sizeof(c));
    snprintf(c.ota_id, sizeof(c.ota_id), "%s", id);
    snprintf(c.firmware_url, sizeof(c.firmware_url), "%s", url);
    snprintf(c.checksum, sizeof(c.checksum), "%s", checksum);
    snprintf(c.version, sizeof(c.version), "%s", version);
    c.size_bytes = size;
    c.sequence = seq;
    return c;
}

static uint8_t g_digest_a[OTA_NVS_META_DIGEST_LEN];
static uint8_t g_digest_b[OTA_NVS_META_DIGEST_LEN];

static void init_digests(void)
{
    for (int i = 0; i < OTA_NVS_META_DIGEST_LEN; i++) {
        g_digest_a[i] = (uint8_t)(0x10 + i);
        g_digest_b[i] = (uint8_t)(0x80 + i);
    }
}

/* --- 1. fresh boot: no replay metadata ------------------------------- */
static void test_no_replay_on_fresh_boot(void)
{
    reset_all();
    ota_replay_init();
    CHECK(s_meta_lock != NULL, "ota_replay_init creates the s_meta mutex");
    CHECK(!ota_replay_has_identity(), "fresh boot has no replay identity");
    CHECK(ota_replay_state() == OTA_REPLAY_STATE_NONE, "fresh boot state is NONE");
    CHECK(!ota_replay_persist_disabled(), "persistence enabled on fresh boot");
    CHECK(ota_replay_last_error() == ESP_OK, "no error on fresh boot");
}

/* --- 2. NEW writes one single blob ---------------------------------- */
static void test_new_command_persists_single_blob(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin?sig=1", "abc", "2.8.1", 1024, 7);
    ota_reject_reason_t reason = OTA_REJECT_MALFORMED;
    ota_cmd_class_t cls = ota_replay_classify(&cmd, g_digest_a, false, &reason);
    CHECK(cls == OTA_CMD_NEW, "unseen command classified NEW");
    CHECK(reason == OTA_REJECT_NONE, "NEW has no reject reason");
    CHECK(g_set_blob_calls == 1, "exactly one nvs_set_blob on accept");
    CHECK(g_blob_present && g_blob_len == OTA_NVS_META_BLOB_SIZE,
          "stored blob has fixed size");

    ota_nvs_meta_t meta;
    CHECK(ota_nvs_meta_decode(g_blob, g_blob_len, &meta), "stored blob decodes");
    CHECK(strcmp(meta.ota_id, "ota-1") == 0, "ota_id persisted");
    CHECK(strcmp(meta.fw_version, "2.8.1") == 0, "version persisted");
    CHECK(strcmp(meta.checksum, "abc") == 0, "checksum persisted");
    CHECK(meta.size_bytes == 1024 && meta.sequence == 7, "size/sequence persisted");
    CHECK(memcmp(meta.cmd_digest, g_digest_a, OTA_NVS_META_DIGEST_LEN) == 0,
          "digest persisted");
    CHECK(meta.state == OTA_REPLAY_STATE_DOWNLOADING, "state is downloading");
    /* The signed URL must NOT be stored anywhere in the blob. */
    for (size_t i = 0; i < g_blob_len; i++) {
        if (i + 4 <= g_blob_len && memcmp(&g_blob[i], "?sig", 4) == 0) {
            CHECK(0, "URL must not be persisted in replay metadata");
            break;
        }
    }
}

/* --- 3. exact replay ignores re-signed URL --------------------------- */
static void test_exact_replay_ignores_new_url(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin?sig=1", "abc", "2.8.1", 1024, 7);
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, NULL) == OTA_CMD_NEW, "first is NEW");
    int writes = g_set_blob_calls;

    /* Same identity, re-signed URL: must replay, not collide. */
    ota_cmd_t retry = make_cmd("ota-1", "http://fw/a.bin?sig=2", "abc", "2.8.1", 1024, 7);
    ota_reject_reason_t reason = OTA_REJECT_MALFORMED;
    CHECK(ota_replay_classify(&retry, g_digest_a, false, &reason) == OTA_CMD_EXACT_REPLAY,
          "same identity + new URL is EXACT_REPLAY");
    CHECK(reason == OTA_REJECT_NONE, "EXACT_REPLAY has no reject reason");
    CHECK(g_set_blob_calls == writes, "replay does not rewrite NVS");
}

/* --- 4. same ota_id, different content -> COLLISION ------------------ */
static void test_collision_same_id_different_content(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_replay_classify(&cmd, g_digest_a, false, NULL);
    int writes = g_set_blob_calls;

    ota_cmd_t other = make_cmd("ota-1", "http://fw/b.bin", "def", "2.8.2", 2048, 8);
    ota_reject_reason_t reason = OTA_REJECT_NONE;
    CHECK(ota_replay_classify(&other, g_digest_b, false, &reason) == OTA_CMD_COLLISION,
          "same ota_id with different digest is COLLISION");
    CHECK(reason == OTA_REJECT_COLLISION, "reason is COLLISION");
    CHECK(g_set_blob_calls == writes, "collision does not overwrite metadata");
}

/* --- 5. BUSY only while really upgrading ----------------------------- */
static void test_busy_only_when_upgrading(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_reject_reason_t reason = OTA_REJECT_NONE;
    CHECK(ota_replay_classify(&cmd, g_digest_a, true, &reason) == OTA_CMD_BUSY,
          "different id while upgrading is BUSY");
    CHECK(reason == OTA_REJECT_BUSY, "reason is BUSY");
    CHECK(g_set_blob_calls == 0, "BUSY writes nothing");

    /* Not upgrading -> accepted, regardless of existing metadata. */
    reset_all();
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, &reason) == OTA_CMD_NEW,
          "not upgrading -> NEW");
}

/* --- 6. write failure must NOT block OTA ----------------------------- */
static void test_write_failure_does_not_block_ota(void)
{
    reset_all();
    g_fail_set_blob = ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_reject_reason_t reason = OTA_REJECT_MALFORMED;

    CHECK(ota_replay_classify(&cmd, g_digest_a, false, &reason) == OTA_CMD_NEW,
          "NVS write failure still classifies NEW (never BUSY)");
    CHECK(reason == OTA_REJECT_NONE, "no reject reason on write failure");
    CHECK(ota_replay_persist_disabled(), "persistence disabled after write failure");
    CHECK(ota_replay_last_error() == ESP_ERR_NVS_NOT_ENOUGH_SPACE,
          "exact error code recorded");
    CHECK(g_set_blob_calls == 1, "first failure tried exactly once");

    /* Subsequent state changes must not keep hammering NVS. */
    ota_replay_set_state(OTA_REPLAY_STATE_VERIFYING);
    ota_replay_report_progress(1, 100, NULL);
    ota_replay_set_state(OTA_REPLAY_STATE_NONE);
    CHECK(g_set_blob_calls == 1, "no further NVS writes after persistence disabled");

    /* A new command still starts while persistence is disabled. */
    ota_cmd_t next = make_cmd("ota-2", "http://fw/b.bin", "def", "2.8.2", 2048, 8);
    CHECK(ota_replay_classify(&next, g_digest_b, false, NULL) == OTA_CMD_NEW,
          "new command accepted even with persistence disabled");
    CHECK(g_set_blob_calls == 1, "no retry write attempted for new command");
}

/* --- 7. commit failure also disables persistence --------------------- */
static void test_commit_failure_disables_persistence(void)
{
    reset_all();
    g_fail_commit = ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, NULL) == OTA_CMD_NEW,
          "commit failure still NEW");
    CHECK(ota_replay_persist_disabled(), "commit failure disables persistence");
    CHECK(ota_replay_last_error() == ESP_ERR_NVS_NOT_ENOUGH_SPACE,
          "commit error recorded");
}

/* --- 8. progress does not write NVS; state changes do ---------------- */
static void test_progress_not_persisted_only_state_changes(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_replay_classify(&cmd, g_digest_a, false, NULL);
    int writes = g_set_blob_calls;

    ota_replay_report_progress(0, 10, NULL);
    ota_replay_report_progress(0, 20, NULL);
    ota_replay_report_progress(0, 30, NULL);
    ota_replay_report_progress(0, 90, NULL);
    CHECK(g_set_blob_calls == writes, "download progress must not write NVS");

    /* Status change (downloading -> completed) is persisted. */
    ota_replay_report_progress(1, 100, NULL);
    CHECK(g_set_blob_calls == writes + 1, "status change writes NVS");
    uint8_t status = 0, pct = 0;
    char err[OTA_NVS_META_ERROR_MAX] = {0};
    CHECK(ota_replay_get_progress("ota-1", &status, &pct, err, sizeof(err)),
          "progress available for current identity");
    CHECK(status == 1 && pct == 100, "cached progress reflects completed");
    CHECK(!ota_replay_get_progress("other", &status, &pct, err, sizeof(err)),
          "progress unavailable for foreign id");

    /* Repeated same status does not rewrite. */
    int after = g_set_blob_calls;
    ota_replay_report_progress(1, 100, NULL);
    CHECK(g_set_blob_calls == after, "unchanged status does not write NVS");

    /* Failure is a status change and stores the reason. */
    ota_replay_report_progress(3, 0, "download failed after retries");
    CHECK(g_set_blob_calls == after + 1, "failure status writes NVS");
    CHECK(ota_replay_get_progress("ota-1", &status, &pct, err, sizeof(err)),
          "failure progress readable");
    CHECK(status == 3 && strcmp(err, "download failed after retries") == 0,
          "failure reason persisted in metadata");
}

static void test_state_change_only_writes_once(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_replay_classify(&cmd, g_digest_a, false, NULL);
    int writes = g_set_blob_calls;  /* already DOWNLOADING */

    ota_replay_set_state(OTA_REPLAY_STATE_DOWNLOADING);
    CHECK(g_set_blob_calls == writes, "same state does not write");

    ota_replay_set_state(OTA_REPLAY_STATE_VERIFYING);
    CHECK(g_set_blob_calls == writes + 1, "state change writes once");
    CHECK(ota_replay_state() == OTA_REPLAY_STATE_VERIFYING, "state updated");

    ota_replay_set_state(OTA_REPLAY_STATE_VERIFYING);
    CHECK(g_set_blob_calls == writes + 1, "repeated state does not write");

    ota_replay_set_state(OTA_REPLAY_STATE_NONE);
    CHECK(g_set_blob_calls == writes + 2, "terminal state writes once");
    CHECK(ota_replay_state() == OTA_REPLAY_STATE_NONE, "terminal state observable");
}

/* --- 9. corrupted / half-written blob = no replay, not collision ----- */
static void test_corrupted_blob_is_no_replay_not_collision(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, NULL) == OTA_CMD_NEW, "seed NEW");

    /* Simulate a corrupted blob on flash (bit flip). */
    g_blob[OTA_NVS_META_OFF_OTA_ID] ^= 0x01;
    s_loaded = false;
    ota_replay_init();
    CHECK(!ota_replay_has_identity(), "corrupted blob reads as no replay");
    CHECK(!g_blob_present, "corrupted blob is cleared");

    /* The same command must be accepted again, not rejected as collision. */
    ota_reject_reason_t reason = OTA_REJECT_NONE;
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, &reason) == OTA_CMD_NEW,
          "command after corrupted metadata is NEW, not COLLISION");
    CHECK(reason == OTA_REJECT_NONE, "no collision reason");
}

static void test_half_written_blob_is_no_replay(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_replay_classify(&cmd, g_digest_a, false, NULL);

    /* Power loss mid-write: only the first 100 bytes landed. */
    g_blob_len = 100;
    s_loaded = false;
    ota_replay_init();
    CHECK(!ota_replay_has_identity(), "short blob reads as no replay");
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, NULL) == OTA_CMD_NEW,
          "command is retried as NEW after short write");
}

/* --- 10. legacy multi-key metadata is cleaned up on migration -------- */
static void test_legacy_keys_cleaned_on_init(void)
{
    reset_all();
    g_legacy_present = true;
    ota_replay_init();
    CHECK(g_legacy_erase_calls == (int)OTA_NVS_LEGACY_KEY_COUNT,
          "all legacy keys erased when no blob exists");
    CHECK(!ota_replay_has_identity(), "legacy keys are not read as replay");
}

/* --- 11. forget clears identity only for matching id ----------------- */
static void test_forget_only_matching_id(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    ota_replay_classify(&cmd, g_digest_a, false, NULL);

    ota_replay_forget("ota-other");
    CHECK(ota_replay_has_identity(), "forget(foreign id) keeps metadata");

    ota_replay_forget("ota-1");
    CHECK(!ota_replay_has_identity(), "forget(current id) clears identity");
    CHECK(!g_blob_present, "forget(current id) clears blob");
    CHECK(ota_replay_state() == OTA_REPLAY_STATE_NONE, "state back to NONE");

    CHECK(ota_replay_classify(&cmd, g_digest_a, false, NULL) == OTA_CMD_NEW,
          "retry after forget is NEW");
}

/* --- 12. malformed command has its own reason ------------------------ */
static void test_malformed_and_reason_strings(void)
{
    reset_all();
    ota_reject_reason_t reason = OTA_REJECT_NONE;
    ota_cmd_t bad;
    memset(&bad, 0, sizeof(bad));
    CHECK(ota_replay_classify(NULL, g_digest_a, false, &reason) == OTA_CMD_COLLISION,
          "NULL command is rejected");
    CHECK(reason == OTA_REJECT_MALFORMED, "NULL command reason MALFORMED");
    CHECK(ota_replay_classify(&bad, g_digest_a, false, &reason) == OTA_CMD_COLLISION,
          "empty ota_id is rejected");
    CHECK(reason == OTA_REJECT_MALFORMED, "empty ota_id reason MALFORMED");

    CHECK(ota_reject_reason_str(OTA_REJECT_MALFORMED)[0] != '\0', "malformed reason text");
    CHECK(ota_reject_reason_str(OTA_REJECT_BUSY)[0] != '\0', "busy reason text");
    CHECK(ota_reject_reason_str(OTA_REJECT_COLLISION)[0] != '\0', "collision reason text");
    CHECK(ota_reject_reason_str(OTA_REJECT_MEMORY)[0] != '\0', "memory reason text");
    CHECK(ota_reject_reason_str(OTA_REJECT_NONE)[0] == '\0', "no reason for NONE");
}

/* --- 13. P2#7: 并发进度更新必须被 s_meta 互斥量串行化 ----------------
 *
 * 两个任务交替调用 report_progress（每次状态变化都会落盘）。NVS 桩在进入
 * 写路径时记录并发度：无锁时两个任务会同时进入 nvs_set_blob（重叠），
 * 有锁时永远只有一个。同时检查读回的 status/error 必须是一次完整更新的
 * 组合，不能是半更新的撕裂值。 */
static void *progress_writer_a(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100; i++) {
        ota_replay_report_progress(1, 100, "writer A failed at step 1");
        ota_replay_report_progress(2, 50, "writer A failed at step 2");
    }
    return NULL;
}

static void *progress_writer_b(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100; i++) {
        ota_replay_report_progress(3, 0, "writer B failed at step 3");
        ota_replay_report_progress(1, 10, "writer B failed at step 1");
    }
    return NULL;
}

static void test_concurrent_progress_updates_serialized(void)
{
    reset_all();
    ota_cmd_t cmd = make_cmd("ota-1", "http://fw/a.bin", "abc", "2.8.1", 1024, 7);
    CHECK(ota_replay_classify(&cmd, g_digest_a, false, NULL) == OTA_CMD_NEW,
          "seed identity");
    g_set_blob_calls = 0;
    g_commit_calls = 0;
    g_nvs_overlap = 0;
    g_nvs_slow = true;

    pthread_t ta, tb;
    CHECK(pthread_create(&ta, NULL, progress_writer_a, NULL) == 0, "spawn writer A");
    CHECK(pthread_create(&tb, NULL, progress_writer_b, NULL) == 0, "spawn writer B");
    (void)pthread_join(ta, NULL);
    (void)pthread_join(tb, NULL);
    g_nvs_slow = false;

    CHECK(g_set_blob_calls > 0, "concurrent writers actually persisted status changes");
    CHECK(!g_nvs_overlap,
          "NVS writes must never overlap across tasks when s_meta lock is held");

    uint8_t st = 0, pct = 0;
    char err[OTA_NVS_META_ERROR_MAX] = {0};
    CHECK(ota_replay_get_progress("ota-1", &st, &pct, err, sizeof(err)),
          "identity still readable after concurrent updates");
    bool pair_ok =
        (st == 1 && (strcmp(err, "writer A failed at step 1") == 0 ||
                     strcmp(err, "writer B failed at step 1") == 0)) ||
        (st == 2 && strcmp(err, "writer A failed at step 2") == 0) ||
        (st == 3 && strcmp(err, "writer B failed at step 3") == 0);
    CHECK(pair_ok, "read back a complete status/error pair, never a torn update");
}

/* --- 14. P2#7: classify/forget 与 report_progress 的 NVS 访问也串行 ---
 *
 * 一个任务不断 classify（写 blob）+ forget（erase blob），另一个任务推进
 * 进度（写 blob）。NVS 写/擦除路径不得重叠；完成后元数据仍须是完整状态。 */
static void *classify_forget_loop(void *arg)
{
    (void)arg;
    for (int i = 0; i < 60; i++) {
        const char *id = (i % 2 == 0) ? "ota-a" : "ota-b";
        ota_cmd_t c = make_cmd(id, "http://fw/x.bin", "abc", "2.8.1", 1024, 7);
        (void)ota_replay_classify(&c, g_digest_a, false, NULL);
        ota_replay_forget(id);
    }
    return NULL;
}

static void *progress_loop(void *arg)
{
    (void)arg;
    for (int i = 0; i < 120; i++) {
        ota_replay_report_progress((i % 2) ? 1 : 2, (uint8_t)(i % 100), "progress error");
    }
    return NULL;
}

static void test_concurrent_classify_forget_and_progress(void)
{
    reset_all();
    g_set_blob_calls = 0;
    g_erase_key_calls = 0;
    g_nvs_overlap = 0;
    g_nvs_slow = true;

    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, classify_forget_loop, NULL) == 0, "spawn classify/forget");
    CHECK(pthread_create(&t2, NULL, progress_loop, NULL) == 0, "spawn progress");
    (void)pthread_join(t1, NULL);
    (void)pthread_join(t2, NULL);
    g_nvs_slow = false;

    CHECK(g_set_blob_calls > 0 && g_erase_key_calls > 0,
          "both write and erase paths exercised concurrently");
    CHECK(!g_nvs_overlap,
          "set_blob and erase_key must never overlap across tasks");
    /* 最终状态只能是「无身份」或「一个完整的已知身份」，不能是撕裂字符串。 */
    bool has = ota_replay_has_identity();
    CHECK(!has || ota_replay_identity_is("ota-a") || ota_replay_identity_is("ota-b"),
          "identity after concurrent classify/forget is complete");
}

int main(void)
{
    init_digests();
    test_no_replay_on_fresh_boot();
    test_new_command_persists_single_blob();
    test_exact_replay_ignores_new_url();
    test_collision_same_id_different_content();
    test_busy_only_when_upgrading();
    test_write_failure_does_not_block_ota();
    test_commit_failure_disables_persistence();
    test_progress_not_persisted_only_state_changes();
    test_state_change_only_writes_once();
    test_corrupted_blob_is_no_replay_not_collision();
    test_half_written_blob_is_no_replay();
    test_legacy_keys_cleaned_on_init();
    test_forget_only_matching_id();
    test_malformed_and_reason_strings();
    test_concurrent_progress_updates_serialized();
    test_concurrent_classify_forget_and_progress();
    if (g_failures) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ota_replay_tests: all passed\n");
    return 0;
}
