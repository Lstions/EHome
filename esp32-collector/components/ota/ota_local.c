/**
 * @file ota_local.c
 * @brief BLE 本地固件升级的镜像写入 + 统一流式校验（不切换启动分区）。
 */

#include "ota_local.h"
#include "ota.h"
#include "ota_internal.h"
#include "board_profile.h"

#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "OTA_LOCAL"

static SemaphoreHandle_t s_lock;
static ota_local_state_t s_state = OTA_LOCAL_IDLE;
/* begin 抢占用途中的标志：让 ota_local_active() 在 esp_ota_begin 前即可见，
 * 与 HTTP ota_start() 的 s_upgrading 做双向检查避免同时开始。 */
static bool s_reserved;
static esp_ota_handle_t s_handle;
static uint64_t s_total;
static uint64_t s_received;
static uint64_t s_written;
static uint8_t s_sha[OTA_LOCAL_SHA256_LEN];
static char s_version[OTA_LOCAL_VERSION_MAX];
static uint32_t s_last_error = OTA_LOCAL_ERR_NONE;
static fw_image_identity_t s_identity;
static bool s_has_identity;

/* 惰性创建互斥量（宿主测试与未显式 init 的调用点均可工作）。 */
static void ota_local_lock(void)
{
    SemaphoreHandle_t lock = __atomic_load_n(&s_lock, __ATOMIC_ACQUIRE);
    if (lock == NULL) {
        SemaphoreHandle_t fresh = xSemaphoreCreateMutex();
        if (fresh == NULL) {
            ESP_LOGE(TAG, "mutex create failed; continuing without lock");
            return;
        }
        SemaphoreHandle_t expected = NULL;
        if (__atomic_compare_exchange_n(&s_lock, &expected, fresh, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            vSemaphoreDelete(fresh);
            lock = expected;
        }
    }
    if (lock != NULL) {
        (void)xSemaphoreTake(lock, portMAX_DELAY);
    }
}

static void ota_local_unlock(void)
{
    SemaphoreHandle_t lock = __atomic_load_n(&s_lock, __ATOMIC_ACQUIRE);
    if (lock != NULL) {
        (void)xSemaphoreGive(lock);
    }
}

static bool active_locked(void)
{
    return s_reserved || s_state == OTA_LOCAL_RECEIVING ||
           s_state == OTA_LOCAL_VERIFYING;
}

static void version_copy(char *dst, const char *src)
{
    memset(dst, 0, OTA_LOCAL_VERSION_MAX);
    if (src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n >= OTA_LOCAL_VERSION_MAX) {
        n = OTA_LOCAL_VERSION_MAX - 1u;
    }
    memcpy(dst, src, n);
}

/* fw_validate_result_t -> OTA_LOCAL_ERR_*（与 BLE_OTA_ERR_* 数值对齐） */
static uint32_t map_validate_error(fw_validate_result_t vr)
{
    switch (vr) {
    case FW_VALIDATE_OK:                return OTA_LOCAL_ERR_NONE;
    case FW_VALIDATE_NO_IDENTITY:       return OTA_LOCAL_ERR_IDENTITY_MISSING;
    case FW_VALIDATE_IDENTITY_INVALID:  return OTA_LOCAL_ERR_IDENTITY_INVALID;
    case FW_VALIDATE_IDENTITY_CONFLICT: return OTA_LOCAL_ERR_IDENTITY_CONFLICT;
    case FW_VALIDATE_PROFILE_MISMATCH:  return OTA_LOCAL_ERR_PROFILE_MISMATCH;
    case FW_VALIDATE_HARDWARE_MISMATCH: return OTA_LOCAL_ERR_HARDWARE_MISMATCH;
    case FW_VALIDATE_VERSION_MISMATCH:  return OTA_LOCAL_ERR_VERSION_MISMATCH;
    case FW_VALIDATE_SIZE_MISMATCH:     return OTA_LOCAL_ERR_SIZE_MISMATCH;
    case FW_VALIDATE_SHA_MISMATCH:      return OTA_LOCAL_ERR_SHA_MISMATCH;
    case FW_VALIDATE_SLOT_EXCEEDED:     return OTA_LOCAL_ERR_TOO_LARGE;
    case FW_VALIDATE_IMAGE_INVALID:     return OTA_LOCAL_ERR_IMAGE_INVALID;
    case FW_VALIDATE_IO_ERROR:          return OTA_LOCAL_ERR_FLASH;
    default:                            return OTA_LOCAL_ERR_IMAGE_INVALID;
    }
}

static esp_err_t partition_read_cb(void *ctx, uint32_t offset, uint8_t *buf,
                                   size_t len, size_t *out_read)
{
    const esp_partition_t *part = (const esp_partition_t *)ctx;
    if (out_read != NULL) {
        *out_read = 0;
    }
    if (part == NULL || buf == NULL || out_read == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = esp_partition_read(part, (size_t)offset, buf, len);
    if (err == ESP_OK) {
        *out_read = len;
    }
    return err;
}

esp_err_t ota_local_begin(uint64_t total_size, const uint8_t sha256[32],
                          const char *version)
{
    if (sha256 == NULL || total_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (version != NULL && strlen(version) >= OTA_LOCAL_VERSION_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (total_size > UINT32_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    ota_local_lock();
    if (active_locked()) {
        ota_local_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_reserved = true;
    /* 与 HTTP ota_start() 双向检查（见 ota.c）：对方先置忙标志再读本地 active。 */
    if (ota_http_is_upgrading()) {
        s_reserved = false;
        ota_local_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (upd == NULL || (run != NULL && upd->address == run->address)) {
        s_reserved = false;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        ota_local_unlock();
        ESP_LOGE(TAG, "no usable update partition");
        return ESP_ERR_NOT_FOUND;
    }
    if (total_size > upd->size) {
        s_reserved = false;
        s_last_error = OTA_LOCAL_ERR_TOO_LARGE;
        ota_local_unlock();
        ESP_LOGW(TAG, "image too large: %llu > partition %u",
                 (unsigned long long)total_size, (unsigned)upd->size);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_ota_handle_t handle = 0;
    /* 顺序写/按需擦除：避免整分区预擦除（一次关闭 cache ~1.8s，拖慢 BLE Notify）。 */
    esp_err_t err = esp_ota_begin(upd, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        s_reserved = false;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        ota_local_unlock();
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return err;
    }

    s_handle = handle;
    s_total = total_size;
    s_received = 0;
    s_written = 0;
    memcpy(s_sha, sha256, OTA_LOCAL_SHA256_LEN);
    version_copy(s_version, version);
    memset(&s_identity, 0, sizeof s_identity);
    s_has_identity = false;
    s_last_error = OTA_LOCAL_ERR_NONE;
    s_state = OTA_LOCAL_RECEIVING;
    s_reserved = false;
    ota_local_unlock();

    ESP_LOGI(TAG,
             "local OTA begin: total=%llu partition=%s size=%u version=%s",
             (unsigned long long)total_size, upd->label, (unsigned)upd->size,
             s_version[0] ? s_version : "(none)");
    return ESP_OK;
}

esp_err_t ota_local_write(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    ota_local_lock();
    if (s_state != OTA_LOCAL_RECEIVING || s_handle == 0) {
        ota_local_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (len > OTA_WRITE_CHUNK_MAX || s_received + (uint64_t)len > s_total) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = (s_received + (uint64_t)len > s_total)
                           ? OTA_LOCAL_ERR_TOO_LARGE
                           : OTA_LOCAL_ERR_INVALID_PARAM;
        (void)esp_ota_abort(s_handle);
        s_handle = 0;
        ota_local_unlock();
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = ota_write_chunk(s_handle, data, len);
    if (err != ESP_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        (void)esp_ota_abort(s_handle);
        s_handle = 0;
        ota_local_unlock();
        ESP_LOGE(TAG, "ota_write_chunk failed at %llu: %s",
                 (unsigned long long)s_written, esp_err_to_name(err));
        return err;
    }
    s_received += len;
    s_written += len;
    ota_local_unlock();
    return ESP_OK;
}

fw_validate_result_t ota_local_finish(fw_image_identity_t *out_identity)
{
    if (out_identity != NULL) {
        memset(out_identity, 0, sizeof(*out_identity));
    }

    ota_local_lock();
    if (s_state != OTA_LOCAL_RECEIVING || s_handle == 0) {
        ota_local_unlock();
        return FW_VALIDATE_IMAGE_INVALID;
    }
    if (s_received != s_total) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_INCOMPLETE;
        (void)esp_ota_abort(s_handle);
        s_handle = 0;
        ota_local_unlock();
        ESP_LOGE(TAG, "local OTA finish: incomplete %llu/%llu",
                 (unsigned long long)s_received, (unsigned long long)s_total);
        return FW_VALIDATE_IMAGE_INVALID;
    }
    s_state = OTA_LOCAL_VERIFYING;

    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    if (upd == NULL) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        (void)esp_ota_abort(s_handle);
        s_handle = 0;
        ota_local_unlock();
        return FW_VALIDATE_IMAGE_INVALID;
    }

    esp_ota_handle_t handle = s_handle;
    esp_err_t eerr = esp_ota_end(handle);
    s_handle = 0;   /* esp_ota_end 无论成败都会释放句柄 */
    if (eerr != ESP_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_IMAGE_INVALID;
        ota_local_unlock();
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(eerr));
        return FW_VALIDATE_IMAGE_INVALID;
    }

    /* 升级分区流式统一校验：复用本函数栈上 512B 缓冲（≤1KB 栈帧），不新增静态大缓冲。 */
    fw_device_profile_t dev;
    board_profile_device(&dev);
    fw_expected_t exp;
    memset(&exp, 0, sizeof exp);
    exp.device = &dev;
    exp.runtime_flash_mb = board_profile_runtime_flash_mb();
    exp.runtime_psram = board_profile_runtime_psram();
    /* OTA_BEGIN 的 version 可选：提供则必须等于镜像/身份块版本；未提供以镜像为准。 */
    exp.expected_version = s_version[0] != '\0' ? s_version : NULL;
    exp.expected_artifact_sha256 = s_sha;
    exp.expected_size = s_total;
    exp.allow_legacy_no_identity = false; /* BLE 路径恒为严格模式 */

    uint8_t read_buf[OTA_LOCAL_VALIDATE_CHUNK];
    fw_validate_workspace_t ws = { .buf = read_buf, .buf_len = sizeof read_buf };
    fw_image_identity_t id;
    fw_validate_result_t vr = fw_validate_image(partition_read_cb, (void *)upd, s_total,
                                                 &exp, &ws, &id);
    memset(read_buf, 0, sizeof read_buf);

    if (vr != FW_VALIDATE_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = map_validate_error(vr);
        ota_local_unlock();
        ESP_LOGE(TAG, "local OTA validation failed: %s", fw_validate_result_name(vr));
        return vr;
    }

    s_identity = id;
    s_has_identity = true;
    if (id.version[0] != '\0') {
        version_copy(s_version, id.version); /* 保存镜像解析出的真实版本 */
    }
    s_last_error = OTA_LOCAL_ERR_NONE;
    /* 状态保持 VERIFYING：由调用方在状态锁内检查 abort 后 commit_boot()/mark_aborted()。 */
    ota_local_unlock();

    if (out_identity != NULL) {
        *out_identity = id;
    }
    ESP_LOGI(TAG, "local OTA verified: %llu bytes, profile=%s version=%s (awaiting boot commit)",
             (unsigned long long)s_total, id.profile, id.version);
    return FW_VALIDATE_OK;
}

esp_err_t ota_local_commit_boot(void)
{
    ota_local_lock();
    if (s_state != OTA_LOCAL_VERIFYING) {
        ota_local_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    if (upd == NULL) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        ota_local_unlock();
        return ESP_FAIL;
    }
    esp_err_t err = esp_ota_set_boot_partition(upd);
    if (err != ESP_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        ota_local_unlock();
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return err;
    }
    s_state = OTA_LOCAL_DONE;
    s_last_error = OTA_LOCAL_ERR_NONE;
    ota_local_unlock();
    ESP_LOGI(TAG, "local OTA boot partition committed: %s", upd->label);
    return ESP_OK;
}

void ota_local_mark_aborted(void)
{
    ota_local_lock();
    if (s_state == OTA_LOCAL_VERIFYING || s_state == OTA_LOCAL_RECEIVING ||
        s_state == OTA_LOCAL_ERROR) {
        if (s_handle != 0) {
            (void)esp_ota_abort(s_handle);
            s_handle = 0;
        }
        s_state = OTA_LOCAL_ABORTED;
    }
    ota_local_unlock();
}

void ota_local_abort(void)
{
    ota_local_lock();
    if (s_state == OTA_LOCAL_RECEIVING || s_state == OTA_LOCAL_VERIFYING) {
        if (s_handle != 0) {
            (void)esp_ota_abort(s_handle);
            s_handle = 0;
        }
        s_state = OTA_LOCAL_ABORTED;
        ESP_LOGW(TAG, "local OTA aborted at %llu/%llu bytes",
                 (unsigned long long)s_written, (unsigned long long)s_total);
    }
    ota_local_unlock();
}

void ota_local_status(ota_local_state_t *state, uint64_t *received,
                      uint64_t *written, uint64_t *total, uint32_t *last_error)
{
    ota_local_lock();
    if (state != NULL) *state = s_state;
    if (received != NULL) *received = s_received;
    if (written != NULL) *written = s_written;
    if (total != NULL) *total = s_total;
    if (last_error != NULL) *last_error = s_last_error;
    ota_local_unlock();
}

bool ota_local_active(void)
{
    ota_local_lock();
    bool active = active_locked();
    ota_local_unlock();
    return active;
}

uint32_t ota_local_partition_size(void)
{
    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    return upd != NULL ? upd->size : 0u;
}

const char *ota_local_version(void)
{
    return s_version;
}

bool ota_local_identity_get(fw_image_identity_t *out_identity)
{
    if (out_identity == NULL) {
        return false;
    }
    ota_local_lock();
    bool ok = s_has_identity;
    if (ok) {
        *out_identity = s_identity;
    }
    ota_local_unlock();
    return ok;
}
