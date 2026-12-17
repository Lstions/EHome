/**
 * @file ota_replay.c
 * @brief 单 blob replay 元数据的落盘策略与身份判定（方案 v0.2 §4.2 / §4.3）
 */

#include "ota_replay.h"

#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <string.h>

#define TAG "OTA_REPLAY"

/* RAM 镜像：一直是「我们打算让 NVS 里保存的那份」。
 * 读只发生在 ota_replay_init()；写入经 ota_replay_flush() 单点。 */
static ota_nvs_meta_t s_meta;
static bool s_loaded;
/* 写失败后关闭本次启动的持久化：OTA 不能被 NVS 状态拖住（方案 §4.2）。 */
static bool s_persist_disabled;
static esp_err_t s_last_err = ESP_OK;

/* 并发保护（评审 P2#7）：s_meta 同时被网络任务（msg_handler/devlink 收 OtaCmd、
 * 查 replay 进度）与 ota_task（下载/验证状态推进）读写。所有对 s_meta、
 * s_loaded/s_persist_disabled/s_last_err 以及 NVS 单 blob 的访问都必须持有该锁，
 * 否则会出现「读到半更新的 ota_id/error」或「forget 清掉后又被在途 flush 写回」。
 *
 * 锁在 ota_replay_init()（ota_init() 于启动时调用）创建；这里仍保留惰性兜底，
 * 让宿主测试/未显式 init 的调用点也能工作。创建失败时降级为无锁（记录错误），
 * 与「落盘失败绝不阻塞 OTA」同一原则：锁分配失败不应让 OTA 无法接受命令。 */
static SemaphoreHandle_t s_meta_lock;

static void ota_replay_lock(void)
{
    /* 惰性创建也要无竞态：两个任务同时首次调用时，只允许一个发布的锁生效。
     * 各自先建好自己的互斥量，再用 CAS 抢发布；失败方删除多余的锁，改用
     * 胜出方的锁 —— 否则两个任务会各自持有不同的互斥量，等于没有锁。 */
    SemaphoreHandle_t lock = __atomic_load_n(&s_meta_lock, __ATOMIC_ACQUIRE);
    if (lock == NULL) {
        SemaphoreHandle_t fresh = xSemaphoreCreateMutex();
        if (fresh == NULL) {
            ESP_LOGE(TAG, "replay 元数据互斥量创建失败；本次降级为无锁访问");
            return;
        }
        SemaphoreHandle_t expected = NULL;
        if (__atomic_compare_exchange_n(&s_meta_lock, &expected, fresh, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            /* expected 被写回为胜出方已发布的锁。 */
            vSemaphoreDelete(fresh);
            lock = expected;
        }
    }
    if (lock != NULL) xSemaphoreTake(lock, portMAX_DELAY);
}

static void ota_replay_unlock(void)
{
    SemaphoreHandle_t lock = __atomic_load_n(&s_meta_lock, __ATOMIC_ACQUIRE);
    if (lock != NULL) xSemaphoreGive(lock);
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n > cap - 1) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* --- 单 blob 读写（方案 §4.3 的 ota_meta_* 接口） --- */

static esp_err_t ota_meta_save_unlocked(const ota_nvs_meta_t *meta)
{
    if (!meta) return ESP_ERR_INVALID_ARG;

    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    if (ota_nvs_meta_encode(meta, blob, sizeof(blob)) == 0) {
        ESP_LOGE(TAG, "replay 元数据编码失败（step=encode, size=%u）",
                 (unsigned)sizeof(blob));
        return ESP_ERR_INVALID_SIZE;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "replay 元数据写入失败（step=open ns=%s, err=%s）",
                 OTA_NVS_NAMESPACE, esp_err_to_name(err));
        return err;
    }
    err = nvs_set_blob(handle, OTA_NVS_META_KEY, blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "replay 元数据写入失败（step=commit key=%s, err=%s）",
                     OTA_NVS_META_KEY, esp_err_to_name(err));
        }
    } else {
        ESP_LOGE(TAG, "replay 元数据写入失败（step=set_blob key=%s size=%u, err=%s）",
                 OTA_NVS_META_KEY, (unsigned)sizeof(blob), esp_err_to_name(err));
    }
    nvs_close(handle);
    return err;
}

esp_err_t ota_meta_save(const ota_nvs_meta_t *meta)
{
    ota_replay_lock();
    esp_err_t err = ota_meta_save_unlocked(meta);
    ota_replay_unlock();
    return err;
}

static esp_err_t ota_meta_load_unlocked(ota_nvs_meta_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        /* 命名空间不存在 = 从未升级过，不是错误。 */
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "replay 元数据读取失败（step=open ns=%s, err=%s）",
                     OTA_NVS_NAMESPACE, esp_err_to_name(err));
        }
        return err;
    }

    uint8_t blob[OTA_NVS_META_BLOB_SIZE];
    size_t len = sizeof(blob);
    err = nvs_get_blob(handle, OTA_NVS_META_KEY, blob, &len);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return err;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "replay 元数据读取失败（step=get_blob key=%s, err=%s）",
                 OTA_NVS_META_KEY, esp_err_to_name(err));
        return err;
    }
    if (!ota_nvs_meta_decode(blob, len, out)) {
        /* 半写/损坏/旧格式：视为「无 replay」，由调用方清掉。 */
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

esp_err_t ota_meta_load(ota_nvs_meta_t *out)
{
    ota_replay_lock();
    esp_err_t err = ota_meta_load_unlocked(out);
    ota_replay_unlock();
    return err;
}

static esp_err_t ota_meta_clear_unlocked(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    err = nvs_erase_key(handle, OTA_NVS_META_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK; /* 本来就没有：幂等 */
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "replay 元数据清除失败（step=erase_key key=%s, err=%s）",
                 OTA_NVS_META_KEY, esp_err_to_name(err));
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "replay 元数据清除失败（step=commit, err=%s）",
                     esp_err_to_name(err));
        }
    }
    nvs_close(handle);
    return err;
}

esp_err_t ota_meta_clear(void)
{
    ota_replay_lock();
    esp_err_t err = ota_meta_clear_unlocked();
    ota_replay_unlock();
    return err;
}

/* 旧版多 key 残留（从旧固件升级上来）：只清不读，回收 entry。 */
static void ota_replay_erase_legacy_keys(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return;

    size_t erased = 0;
    for (size_t i = 0; i < OTA_NVS_LEGACY_KEY_COUNT; i++) {
        if (nvs_erase_key(handle, OTA_NVS_LEGACY_KEYS[i]) == ESP_OK) erased++;
    }
    if (erased > 0) {
        (void)nvs_commit(handle);
        ESP_LOGW(TAG, "清理旧版 replay 元数据 %u 个 key（单 blob 迁移）",
                 (unsigned)erased);
    }
    nvs_close(handle);
}

/* --- 落盘策略 --- */

static void ota_replay_flush_locked(void)
{
    if (s_persist_disabled) return;

    esp_err_t err = ota_meta_save_unlocked(&s_meta);
    if (err == ESP_OK) return;

    /* 只记录并关闭本次持久化：OTA 必须照常开始（方案 §4.2）。 */
    s_last_err = err;
    s_persist_disabled = true;
    ESP_LOGE(TAG, "关闭本次启动的 replay 持久化（err=%s）；OTA 继续，不因此阻塞升级",
             esp_err_to_name(err));
}

/* 调用方必须已持有 s_meta_lock。 */
static void ota_replay_init_locked(void)
{
    if (s_loaded) return;
    s_loaded = true;
    s_persist_disabled = false;
    s_last_err = ESP_OK;
    ota_nvs_meta_reset(&s_meta);

    ota_nvs_meta_t loaded;
    esp_err_t err = ota_meta_load_unlocked(&loaded);
    if (err == ESP_OK) {
        s_meta = loaded;
        ESP_LOGI(TAG, "replay 元数据已载入: ota_id=%s state=%u status=%u pct=%u%% "
                      "version=%s size=%llu seq=%lu",
                 s_meta.ota_id, (unsigned)s_meta.state,
                 (unsigned)s_meta.progress_status, (unsigned)s_meta.progress_pct,
                 s_meta.fw_version, (unsigned long long)s_meta.size_bytes,
                 (unsigned long)s_meta.sequence);
        return;
    }

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "无 replay 元数据（首次启动或已清除）");
    } else if (err == ESP_ERR_INVALID_CRC) {
        /* 半写/损坏：当作无 replay，不能当作 collision（方案 §4.2）。 */
        ESP_LOGW(TAG, "replay 元数据损坏/半写 ⇒ 视为无 replay 并清除（不是 collision）");
        (void)ota_meta_clear_unlocked();
    } else {
        ESP_LOGW(TAG, "replay 元数据不可读（err=%s）⇒ 按无 replay 继续",
                 esp_err_to_name(err));
    }
    ota_replay_erase_legacy_keys();
}

void ota_replay_init(void)
{
    ota_replay_lock();
    ota_replay_init_locked();
    ota_replay_unlock();
}

static void ota_replay_ensure_loaded_locked(void)
{
    if (!s_loaded) ota_replay_init_locked();
}

/* --- 身份判定 --- */

static bool ota_replay_identity_is_locked(const char *ota_id)
{
    if (!ota_id || ota_id[0] == '\0') return false;
    return ota_nvs_meta_has_identity(&s_meta) && strcmp(s_meta.ota_id, ota_id) == 0;
}

bool ota_replay_identity_is(const char *ota_id)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    bool match = ota_replay_identity_is_locked(ota_id);
    ota_replay_unlock();
    return match;
}

ota_cmd_class_t ota_replay_classify(const ota_cmd_t *cmd,
                                    const uint8_t digest[OTA_NVS_META_DIGEST_LEN],
                                    bool upgrading,
                                    ota_reject_reason_t *reason_out)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    ota_cmd_class_t result;
    if (reason_out) *reason_out = OTA_REJECT_NONE;

    if (!cmd || cmd->ota_id[0] == '\0') {
        if (reason_out) *reason_out = OTA_REJECT_MALFORMED;
        result = OTA_CMD_COLLISION;
        goto out;
    }

    if (ota_nvs_meta_has_identity(&s_meta) && strcmp(s_meta.ota_id, cmd->ota_id) == 0) {
        /* 同 ota_id：身份摘要相同 ⇒ 同一条命令的重试（含重签 URL 的重试）。 */
        if (digest && memcmp(digest, s_meta.cmd_digest, OTA_NVS_META_DIGEST_LEN) == 0) {
            result = OTA_CMD_EXACT_REPLAY;
            goto out;
        }
        if (reason_out) *reason_out = OTA_REJECT_COLLISION;
        result = OTA_CMD_COLLISION;
        goto out;
    }

    /* 只有真正升级中才 BUSY：元数据写失败不再降级成 BUSY（旧实现的缺陷）。 */
    if (upgrading) {
        if (reason_out) *reason_out = OTA_REJECT_BUSY;
        result = OTA_CMD_BUSY;
        goto out;
    }

    ota_nvs_meta_reset(&s_meta);
    copy_str(s_meta.ota_id, sizeof(s_meta.ota_id), cmd->ota_id);
    copy_str(s_meta.fw_version, sizeof(s_meta.fw_version), cmd->version);
    copy_str(s_meta.checksum, sizeof(s_meta.checksum), cmd->checksum);
    if (digest) {
        memcpy(s_meta.cmd_digest, digest, OTA_NVS_META_DIGEST_LEN);
    }
    s_meta.size_bytes = cmd->size_bytes;
    s_meta.sequence = cmd->sequence;
    s_meta.state = (uint8_t)OTA_REPLAY_STATE_DOWNLOADING;
    s_meta.progress_status = (uint8_t)OTA_REPLAY_PROGRESS_DOWNLOADING;
    s_meta.progress_pct = 0;
    /* 尽力落盘：失败只关持久化，仍返回 NEW（方案 §4.2）。 */
    ota_replay_flush_locked();
    result = OTA_CMD_NEW;
out:
    ota_replay_unlock();
    return result;
}

/* --- 状态 / 进度 --- */

void ota_replay_set_state(uint8_t state)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    if (s_meta.state != state) {
        s_meta.state = state;
        ota_replay_flush_locked();
    }
    ota_replay_unlock();
}

void ota_replay_report_progress(uint8_t status, uint8_t pct, const char *error)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();

    bool status_changed = (s_meta.progress_status != status);
    s_meta.progress_status = status;
    s_meta.progress_pct = pct;
    copy_str(s_meta.error, sizeof(s_meta.error), error ? error : "");

    /* 下载进度（10%/20%/…）只更新 RAM 并照常上报 OtaProg，不写 NVS。 */
    if (status_changed && status != OTA_REPLAY_PROGRESS_DOWNLOADING) {
        ota_replay_flush_locked();
    }
    ota_replay_unlock();
}

bool ota_replay_get_progress(const char *ota_id, uint8_t *status, uint8_t *pct,
                             char *error, size_t error_cap)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    bool match = ota_replay_identity_is_locked(ota_id);
    if (match) {
        if (status) *status = s_meta.progress_status;
        if (pct) *pct = s_meta.progress_pct;
        if (error && error_cap > 0) copy_str(error, error_cap, s_meta.error);
    }
    ota_replay_unlock();
    return match;
}

uint8_t ota_replay_state(void)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    uint8_t state = ota_nvs_meta_has_identity(&s_meta)
                        ? s_meta.state
                        : (uint8_t)OTA_REPLAY_STATE_NONE;
    ota_replay_unlock();
    return state;
}

void ota_replay_forget(const char *ota_id)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    if (ota_replay_identity_is_locked(ota_id)) {
        ota_nvs_meta_reset(&s_meta);
        esp_err_t err = ota_meta_clear_unlocked();
        if (err != ESP_OK) {
            s_last_err = err;
            ESP_LOGW(TAG, "replay 元数据清除失败（err=%s）；本次启动内已按无 replay 处理",
                     esp_err_to_name(err));
        }
    }
    ota_replay_unlock();
}

bool ota_replay_has_identity(void)
{
    ota_replay_lock();
    ota_replay_ensure_loaded_locked();
    bool has = ota_nvs_meta_has_identity(&s_meta);
    ota_replay_unlock();
    return has;
}

bool ota_replay_persist_disabled(void)
{
    ota_replay_lock();
    bool disabled = s_persist_disabled;
    ota_replay_unlock();
    return disabled;
}

esp_err_t ota_replay_last_error(void)
{
    ota_replay_lock();
    esp_err_t err = s_last_err;
    ota_replay_unlock();
    return err;
}

const char *ota_reject_reason_str(ota_reject_reason_t reason)
{
    switch (reason) {
    case OTA_REJECT_MALFORMED:
        return "malformed OtaCmd: required field missing or invalid";
    case OTA_REJECT_BUSY:
        return "OTA busy: another upgrade is in progress";
    case OTA_REJECT_COLLISION:
        return "OTA collision: ota_id reused with different content";
    case OTA_REJECT_MEMORY:
        return "insufficient memory to start OTA";
    case OTA_REJECT_NONE:
        break;
    }
    return "";
}
