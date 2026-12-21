/**
 * @file ota_local.c
 * @brief BLE 本地固件升级的镜像写入（复用 esp_ota_* 与既有校验/启动确认行为）。
 */

#include "ota_local.h"
#include "ota.h"
#include "ota_internal.h"

#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"

#define TAG "OTA_LOCAL"

/* 栈上 SHA 读回缓冲（1 KiB 栈帧门禁内）。 */
#define OTA_LOCAL_SHA_CHUNK 512u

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
    /* 顺序写/按需擦除：避免 OTA_WITH_SEQUENTIAL_WRITES 之外的整分区预擦除，
     * 否则一次 esp_ota_begin 会关闭 cache 约 ~1.8s，拖慢 BLE Notify。 */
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

static esp_err_t compute_partition_sha(const esp_partition_t *part, uint64_t total,
                                       uint8_t out[OTA_LOCAL_SHA256_LEN])
{
    uint8_t buf[OTA_LOCAL_SHA_CHUNK];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    esp_err_t err = ESP_OK;
    uint64_t off = 0;
    while (off < total) {
        size_t n = (total - off > OTA_LOCAL_SHA_CHUNK) ? OTA_LOCAL_SHA_CHUNK
                                                       : (size_t)(total - off);
        err = esp_partition_read(part, (size_t)off, buf, n);
        if (err != ESP_OK) {
            break;
        }
        mbedtls_sha256_update(&ctx, buf, n);
        off += n;
    }
    if (err == ESP_OK) {
        mbedtls_sha256_finish(&ctx, out);
    }
    mbedtls_sha256_free(&ctx);
    memset(buf, 0, sizeof buf);
    return err;
}

esp_err_t ota_local_finish(void)
{
    uint8_t digest[OTA_LOCAL_SHA256_LEN];
    memset(digest, 0, sizeof digest);

    ota_local_lock();
    if (s_state != OTA_LOCAL_RECEIVING || s_handle == 0) {
        ota_local_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_received != s_total) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_INCOMPLETE;
        (void)esp_ota_abort(s_handle);
        s_handle = 0;
        ota_local_unlock();
        ESP_LOGE(TAG, "local OTA finish: incomplete %llu/%llu",
                 (unsigned long long)s_received, (unsigned long long)s_total);
        return ESP_ERR_INVALID_SIZE;
    }
    s_state = OTA_LOCAL_VERIFYING;

    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    if (upd == NULL) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        (void)esp_ota_abort(s_handle);
        s_handle = 0;
        ota_local_unlock();
        return ESP_FAIL;
    }
    esp_ota_handle_t handle = s_handle;

    esp_err_t err = compute_partition_sha(upd, s_total, digest);
    if (err != ESP_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        (void)esp_ota_abort(handle);
        s_handle = 0;
        ota_local_unlock();
        ESP_LOGE(TAG, "local OTA sha read failed: %s", esp_err_to_name(err));
        return err;
    }
    if (memcmp(digest, s_sha, OTA_LOCAL_SHA256_LEN) != 0) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_SHA_MISMATCH;
        (void)esp_ota_abort(handle);
        s_handle = 0;
        ota_local_unlock();
        memset(digest, 0, sizeof digest);
        ESP_LOGE(TAG, "local OTA sha256 mismatch");
        return ESP_ERR_INVALID_CRC;
    }
    memset(digest, 0, sizeof digest);

    err = esp_ota_end(handle);
    s_handle = 0;   /* esp_ota_end 无论成败都会释放句柄 */
    if (err != ESP_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_IMAGE_INVALID;
        ota_local_unlock();
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return ESP_ERR_INVALID_RESPONSE;
    }

    err = esp_ota_set_boot_partition(upd);
    if (err != ESP_OK) {
        s_state = OTA_LOCAL_ERROR;
        s_last_error = OTA_LOCAL_ERR_FLASH;
        ota_local_unlock();
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    s_state = OTA_LOCAL_DONE;
    s_last_error = OTA_LOCAL_ERR_NONE;
    ota_local_unlock();
    ESP_LOGI(TAG, "local OTA verified: %llu bytes, boot partition set to %s",
             (unsigned long long)s_total, upd->label);
    return ESP_OK;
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