/**
 * @file ble_ota.c
 * @brief BLE 本地固件升级会话实现（环形队列 + 独立 Flash 写入任务）
 */

#include "ble_ota.h"
#include "ble_ota_internal.h"
#include "ota_local.h"
#include "ota_internal.h"

#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "ble_ota"

#ifndef CONFIG_EHOME_BLE_OTA_QUEUE_BYTES
#define CONFIG_EHOME_BLE_OTA_QUEUE_BYTES 4096
#endif
#ifndef CONFIG_EHOME_BLE_OTA_WINDOW_BYTES
#define CONFIG_EHOME_BLE_OTA_WINDOW_BYTES 4096
#endif
#ifndef CONFIG_EHOME_BLE_OTA_CHUNK_MAX
#define CONFIG_EHOME_BLE_OTA_CHUNK_MAX 249
#endif
#ifndef CONFIG_EHOME_BLE_OTA_TASK_STACK_SIZE
#define CONFIG_EHOME_BLE_OTA_TASK_STACK_SIZE 4096
#endif
#ifndef CONFIG_EHOME_BLE_OTA_TASK_PRIORITY
#define CONFIG_EHOME_BLE_OTA_TASK_PRIORITY 5
#endif
#ifndef CONFIG_EHOME_BLE_OTA_IDLE_TIMEOUT_MS
#define CONFIG_EHOME_BLE_OTA_IDLE_TIMEOUT_MS 15000
#endif

/* 单次交给 ota_local_write() 的最大字节数 = ota_write_chunk 上限。 */
#define BLE_OTA_WRITE_CHUNK_MAX 4096u
_Static_assert(BLE_OTA_WRITE_CHUNK_MAX == OTA_WRITE_CHUNK_MAX,
               "BLE writer chunk limit must match shared OTA staging buffer");
/* 写入任务无事件时最长等待（也是超时检查周期）。 */
#define BLE_OTA_TASK_POLL_MS 250u

_Static_assert((int)BLE_OTA_ERR_NOT_RUNNING == (int)OTA_LOCAL_ERR_NOT_RUNNING,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_BUSY == (int)OTA_LOCAL_ERR_BUSY,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_TOO_LARGE == (int)OTA_LOCAL_ERR_TOO_LARGE,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_QUEUE_FULL == (int)OTA_LOCAL_ERR_QUEUE_FULL,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_INVALID_PARAM == (int)OTA_LOCAL_ERR_INVALID_PARAM,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_NONE == (int)OTA_LOCAL_ERR_NONE,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_OFFSET_MISMATCH == (int)OTA_LOCAL_ERR_OFFSET_MISMATCH,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_FLASH_ERROR == (int)OTA_LOCAL_ERR_FLASH,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_SHA_MISMATCH == (int)OTA_LOCAL_ERR_SHA_MISMATCH,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_IMAGE_INVALID == (int)OTA_LOCAL_ERR_IMAGE_INVALID,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_TIMEOUT == (int)OTA_LOCAL_ERR_TIMEOUT,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_INCOMPLETE == (int)OTA_LOCAL_ERR_INCOMPLETE,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_IDENTITY_MISSING == (int)OTA_LOCAL_ERR_IDENTITY_MISSING,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_IDENTITY_INVALID == (int)OTA_LOCAL_ERR_IDENTITY_INVALID,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_IDENTITY_CONFLICT == (int)OTA_LOCAL_ERR_IDENTITY_CONFLICT,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_PROFILE_MISMATCH == (int)OTA_LOCAL_ERR_PROFILE_MISMATCH,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_HARDWARE_MISMATCH == (int)OTA_LOCAL_ERR_HARDWARE_MISMATCH,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_VERSION_MISMATCH == (int)OTA_LOCAL_ERR_VERSION_MISMATCH,
               "error code drift");
_Static_assert((int)BLE_OTA_ERR_SIZE_MISMATCH == (int)OTA_LOCAL_ERR_SIZE_MISMATCH,
               "error code drift");

static bool s_inited;
static volatile bool s_stop;
static uint8_t *s_queue;        /* 共享 staging 缓冲（仅 BLE 持有 owner 期间有效） */
static uint32_t s_queue_size;
static uint32_t s_window_bytes;
static uint32_t s_chunk_max;
static uint32_t s_idle_timeout_ms;
static bool s_staging_owned;    /* 当前是否持有 OTA_STAGING_OWNER_BLE */

static SemaphoreHandle_t s_lock;      /* 状态/计数/环形队列元数据 */
static SemaphoreHandle_t s_io_lock;   /* 串行化 Flash 操作与中止清理 */
static SemaphoreHandle_t s_wake;      /* 唤醒写入任务 */
static TaskHandle_t s_task;

static uint8_t  s_state = BLE_OTA_STATE_IDLE;
static uint32_t s_total;
static uint32_t s_received;      /* 已校验并入队的字节数 */
static uint32_t s_written;       /* 已写 Flash 的字节数 */
static uint32_t s_last_error = BLE_OTA_ERR_NONE;
static volatile bool s_abort_requested;
static uint32_t s_last_data_ms;
static uint8_t  s_sha[32];
static char     s_version[BLE_OTA_VERSION_MAX];

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool abort_requested(void)
{
    return __atomic_load_n(&s_abort_requested, __ATOMIC_SEQ_CST);
}

static void set_abort_requested(bool value)
{
    __atomic_store_n(&s_abort_requested, value, __ATOMIC_SEQ_CST);
}

/* fw_validate_result_t -> BLE_OTA_ERR_*（与 OTA_LOCAL_ERR_* 数值对齐，方案 §3.6） */
static uint32_t map_validate_to_ble(fw_validate_result_t vr)
{
    switch (vr) {
    case FW_VALIDATE_OK:                return BLE_OTA_ERR_NONE;
    case FW_VALIDATE_NO_IDENTITY:       return BLE_OTA_ERR_IDENTITY_MISSING;
    case FW_VALIDATE_IDENTITY_INVALID:  return BLE_OTA_ERR_IDENTITY_INVALID;
    case FW_VALIDATE_IDENTITY_CONFLICT: return BLE_OTA_ERR_IDENTITY_CONFLICT;
    case FW_VALIDATE_PROFILE_MISMATCH:  return BLE_OTA_ERR_PROFILE_MISMATCH;
    case FW_VALIDATE_HARDWARE_MISMATCH: return BLE_OTA_ERR_HARDWARE_MISMATCH;
    case FW_VALIDATE_VERSION_MISMATCH:  return BLE_OTA_ERR_VERSION_MISMATCH;
    case FW_VALIDATE_SIZE_MISMATCH:     return BLE_OTA_ERR_SIZE_MISMATCH;
    case FW_VALIDATE_SHA_MISMATCH:      return BLE_OTA_ERR_SHA_MISMATCH;
    case FW_VALIDATE_SLOT_EXCEEDED:     return BLE_OTA_ERR_TOO_LARGE;
    case FW_VALIDATE_IMAGE_INVALID:     return BLE_OTA_ERR_IMAGE_INVALID;
    case FW_VALIDATE_IO_ERROR:          return BLE_OTA_ERR_FLASH_ERROR;
    default:                            return BLE_OTA_ERR_IMAGE_INVALID;
    }
}

static esp_err_t map_validate_to_esp_err(fw_validate_result_t vr)
{
    switch (vr) {
    case FW_VALIDATE_OK:                return ESP_OK;
    case FW_VALIDATE_SHA_MISMATCH:      return ESP_ERR_INVALID_CRC;
    case FW_VALIDATE_SIZE_MISMATCH:
    case FW_VALIDATE_SLOT_EXCEEDED:     return ESP_ERR_INVALID_SIZE;
    case FW_VALIDATE_IO_ERROR:          return ESP_FAIL;
    case FW_VALIDATE_IMAGE_INVALID:     return ESP_ERR_INVALID_RESPONSE;
    case FW_VALIDATE_NO_IDENTITY:
    case FW_VALIDATE_IDENTITY_INVALID:
    case FW_VALIDATE_IDENTITY_CONFLICT:
    case FW_VALIDATE_PROFILE_MISMATCH:
    case FW_VALIDATE_HARDWARE_MISMATCH:
    case FW_VALIDATE_VERSION_MISMATCH:  return ESP_ERR_INVALID_RESPONSE;
    default:                            return ESP_ERR_INVALID_RESPONSE;
    }
}

static void lock_state(void)
{
    (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock_state(void)
{
    (void)xSemaphoreGive(s_lock);
}

static void lock_io(void)
{
    (void)xSemaphoreTake(s_io_lock, portMAX_DELAY);
}

static void unlock_io(void)
{
    (void)xSemaphoreGive(s_io_lock);
}

/**
 * @brief 归还 BLE 共享 staging（调用方必须持有 s_io_lock）。
 *
 * 只在状态已离开 RECEIVING/VERIFYING 时释放：先在状态锁内摘掉环形队列指针，
 * 再 release owner。写入任务随后即使拿到 s_io_lock，drain_locked() 也会因状态
 * 非接收/校验态且 s_queue==NULL 而不再解引用缓冲。
 */
static void release_staging_locked(void)
{
    bool owned = false;
    lock_state();
    if (s_staging_owned && s_state != BLE_OTA_STATE_RECEIVING &&
        s_state != BLE_OTA_STATE_VERIFYING) {
        s_queue = NULL;
        s_queue_size = 0;
        s_staging_owned = false;
        owned = true;
    }
    unlock_state();
    if (owned) {
        ota_staging_release(OTA_STAGING_OWNER_BLE);
    }
}

static void copy_version(char *dst, const char *src)
{
    memset(dst, 0, BLE_OTA_VERSION_MAX);
    if (src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n >= BLE_OTA_VERSION_MAX) {
        n = BLE_OTA_VERSION_MAX - 1u;
    }
    memcpy(dst, src, n);
}

/**
 * @brief 处理挂起的中止请求：调用 ota_local_abort() 释放 flash 句柄。
 *
 * 调用方必须持有 s_io_lock。标志在持锁后读取并清除，保证不会在另一线程
 * 已经 ota_local_begin() 之后才执行旧会话的 abort。
 */
static void service_abort_locked(void)
{
    for (;;) {
        lock_state();
        /* 进入 VERIFYING 后的 abort/disconnect 只置原子标志：句柄与终态由
         * ble_ota_finish_checked 在状态锁内统一处理，这里不得并发释放句柄或清标志。 */
        bool need = abort_requested() && s_state != BLE_OTA_STATE_VERIFYING;
        if (need) {
            set_abort_requested(false);
        }
        unlock_state();
        if (!need) {
            break;
        }
        ota_local_abort();
        /* abort/断连：句柄已释放、状态为 ABORTED/ERROR，归还共享暂存。 */
        release_staging_locked();
    }
}

/**
 * @brief 排空环形队列到 Flash。调用方必须持有 s_io_lock。
 *
 * @param include_verifying true = finish 校验阶段也排空（push 已被拒绝）；
 *                          false = 仅 RECEIVING 时写。
 */
static esp_err_t drain_locked(bool include_verifying)
{
    for (;;) {
        uint32_t start = 0;
        uint32_t chunk = 0;

        lock_state();
        if (abort_requested()) {
            const bool verifying_phase = (s_state == BLE_OTA_STATE_VERIFYING);
            unlock_state();
            if (verifying_phase) {
                /* 交给 finish_checked 决定终态/是否切启动分区；不得中途清标志。 */
                return ESP_ERR_INVALID_STATE;
            }
            service_abort_locked();
            continue;
        }
        const bool draining = (s_state == BLE_OTA_STATE_RECEIVING) ||
                              (include_verifying &&
                               s_state == BLE_OTA_STATE_VERIFYING);
        const bool has_queue = (s_queue != NULL && s_queue_size > 0);
        if (draining && has_queue && s_written < s_received) {
            const uint32_t occ = s_received - s_written;
            const uint32_t idx = s_written % s_queue_size;
            const uint32_t contig = s_queue_size - idx;
            chunk = (occ < contig) ? occ : contig;
            if (chunk > BLE_OTA_WRITE_CHUNK_MAX) {
                chunk = BLE_OTA_WRITE_CHUNK_MAX;
            }
            start = idx;
        }
        unlock_state();
        if (chunk == 0) {
            return ESP_OK;
        }

        /* 队列内存从 s_written 起至 chunk 尚未被生产者覆盖（占用计入
         * s_received - s_written），因此无需额外拷贝即可直接交给 Flash。 */
        esp_err_t err = ota_local_write(s_queue + start, chunk);
        lock_state();
        if (err == ESP_OK) {
            s_written += chunk;
        } else {
            if (s_state == BLE_OTA_STATE_RECEIVING ||
                (include_verifying && s_state == BLE_OTA_STATE_VERIFYING)) {
                s_state = BLE_OTA_STATE_ERROR;
            }
            s_last_error = BLE_OTA_ERR_FLASH_ERROR;
        }
        unlock_state();
        if (err != ESP_OK) {
            /* Flash 写失败：状态已落 ERROR，归还共享暂存，后续不再访问环形队列。 */
            release_staging_locked();
            ESP_LOGE(TAG, "flash write failed at %u: %s",
                     (unsigned)s_written, esp_err_to_name(err));
            return err;
        }
    }
}

static void ble_ota_writer_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "writer task started (stack=%u prio=%u)",
             (unsigned)CONFIG_EHOME_BLE_OTA_TASK_STACK_SIZE,
             (unsigned)CONFIG_EHOME_BLE_OTA_TASK_PRIORITY);
    for (;;) {
        (void)xSemaphoreTake(s_wake, pdMS_TO_TICKS(BLE_OTA_TASK_POLL_MS));
        if (__atomic_load_n(&s_stop, __ATOMIC_ACQUIRE)) {
            break;
        }
        ble_ota_process_pending();
    }
    ESP_LOGI(TAG, "writer task exiting");
    s_task = NULL;
    vTaskDelete(NULL);
}

void ble_ota_process_pending(void)
{
    if (!s_inited) {
        return;
    }

    lock_state();
    const bool need_work = (s_state == BLE_OTA_STATE_RECEIVING) ||
                           abort_requested() ||
                           (s_state == BLE_OTA_STATE_VERIFYING &&
                            s_written < s_received);
    unlock_state();
    if (!need_work) {
        return;
    }

    lock_io();
    service_abort_locked();
    (void)drain_locked(false);
    unlock_io();

    /* 无新数据超时（兜底：断连/客户端静默不扫码时自动失败并释放句柄）。 */
    bool timeout = false;
    lock_state();
    if (s_state == BLE_OTA_STATE_RECEIVING && !abort_requested() &&
        (uint32_t)(now_ms() - s_last_data_ms) >= s_idle_timeout_ms) {
        s_state = BLE_OTA_STATE_ERROR;
        s_last_error = BLE_OTA_ERR_TIMEOUT;
        set_abort_requested(true);
        timeout = true;
    }
    unlock_state();
    if (timeout) {
        ESP_LOGW(TAG, "no BULK data for %u ms: session timeout",
                 (unsigned)s_idle_timeout_ms);
        lock_io();
        service_abort_locked();
        unlock_io();
    }
}

esp_err_t ble_ota_init(void)
{
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t qsize = (uint32_t)CONFIG_EHOME_BLE_OTA_QUEUE_BYTES;
    const uint32_t window = (uint32_t)CONFIG_EHOME_BLE_OTA_WINDOW_BYTES;
    const uint32_t chunk_max = (uint32_t)CONFIG_EHOME_BLE_OTA_CHUNK_MAX;
    if (qsize < window || window == 0 || chunk_max == 0 ||
        chunk_max > (BLE_OTA_WRITE_CHUNK_MAX - 4u)) {
        ESP_LOGE(TAG, "invalid config queue=%u window=%u chunk_max=%u",
                 (unsigned)qsize, (unsigned)window, (unsigned)chunk_max);
        return ESP_ERR_INVALID_ARG;
    }

    s_lock = xSemaphoreCreateMutex();
    s_io_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_io_lock == NULL || s_wake == NULL) {
        goto fail;
    }
    /* 懒生命周期：init 只初始化锁/状态，不分配队列、不创建写入任务。
     * 环形队列复用 ota.c 的共享 staging 缓冲，在 ble_ota_begin() 获取。 */
    s_queue = NULL;
    s_queue_size = 0;
    s_staging_owned = false;
    s_task = NULL;
    s_window_bytes = window;
    s_chunk_max = chunk_max;
    s_idle_timeout_ms = (uint32_t)CONFIG_EHOME_BLE_OTA_IDLE_TIMEOUT_MS;
    s_state = BLE_OTA_STATE_IDLE;
    s_total = 0;
    s_received = 0;
    s_written = 0;
    s_last_error = BLE_OTA_ERR_NONE;
    set_abort_requested(false);
    s_last_data_ms = now_ms();
    memset(s_sha, 0, sizeof s_sha);
    memset(s_version, 0, sizeof s_version);
    __atomic_store_n(&s_stop, false, __ATOMIC_RELEASE);
    s_inited = true;
    ESP_LOGI(TAG, "initialized (lazy): queue_config=%u shared_staging=4096 window=%u chunk_max=%u timeout=%u ms",
             (unsigned)qsize, (unsigned)s_window_bytes,
             (unsigned)s_chunk_max, (unsigned)s_idle_timeout_ms);
    return ESP_OK;

fail:
    if (s_lock != NULL) { vSemaphoreDelete(s_lock); s_lock = NULL; }
    if (s_io_lock != NULL) { vSemaphoreDelete(s_io_lock); s_io_lock = NULL; }
    if (s_wake != NULL) { vSemaphoreDelete(s_wake); s_wake = NULL; }
    return ESP_ERR_NO_MEM;
}

void ble_ota_deinit(void)
{
    if (!s_inited) {
        return;
    }
    __atomic_store_n(&s_stop, true, __ATOMIC_RELEASE);
    if (s_wake != NULL) {
        (void)xSemaphoreGive(s_wake);
    }
    /* 正常固件运行期不调用；仅停机/宿主测试使用。等待写入任务退出需真实
     * 任务调度，调用方必须保证无并发访问（LED/主流程已停止）。 */
    vTaskDelay(pdMS_TO_TICKS(20));
    s_inited = false;
    if (s_task != NULL) {
        vTaskDelete(s_task);
        s_task = NULL;
    }
    if (s_lock != NULL && s_io_lock != NULL) {
        lock_io();
        /* 停机/测试场景：强制回 IDLE 后归还共享暂存，避免残留 owner 卡死
         * 后续 HTTP/VERIFY 路径。 */
        lock_state();
        const bool active = (s_state == BLE_OTA_STATE_RECEIVING) ||
                            (s_state == BLE_OTA_STATE_VERIFYING);
        s_state = BLE_OTA_STATE_IDLE;
        unlock_state();
        if (active) {
            ota_local_abort();
        }
        release_staging_locked();
        unlock_io();
    }
    s_queue = NULL;
    s_queue_size = 0;
    s_staging_owned = false;
    if (s_lock != NULL) { vSemaphoreDelete(s_lock); s_lock = NULL; }
    if (s_io_lock != NULL) { vSemaphoreDelete(s_io_lock); s_io_lock = NULL; }
    if (s_wake != NULL) { vSemaphoreDelete(s_wake); s_wake = NULL; }
    s_task = NULL;
}

esp_err_t ble_ota_begin(uint64_t total_size, const uint8_t sha256[32],
                        const char *version, ble_ota_begin_result_t *out)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (sha256 == NULL || total_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (version != NULL && strlen(version) >= BLE_OTA_VERSION_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (total_size > UINT32_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    lock_io();
    service_abort_locked();

    lock_state();
    const bool busy = (s_state == BLE_OTA_STATE_RECEIVING) ||
                      (s_state == BLE_OTA_STATE_VERIFYING);
    unlock_state();
    if (busy) {
        unlock_io();
        return ESP_ERR_INVALID_STATE;
    }

    const uint32_t part_size = ota_local_partition_size();
    if (part_size == 0) {
        unlock_io();
        return ESP_ERR_NOT_FOUND;
    }
    if (total_size > part_size) {
        unlock_io();
        return ESP_ERR_INVALID_SIZE;
    }

    /* 获取共享 staging 缓冲作为环形队列：owner 互斥（HTTP/VERIFY 占用时拒绝），
     * 容量必须 >= 流控窗口；无堆分配。 */
    uint8_t *staging_buf = NULL;
    size_t staging_cap = 0;
    esp_err_t staging_err = ota_staging_acquire(OTA_STAGING_OWNER_BLE,
                                                &staging_buf, &staging_cap);
    if (staging_err != ESP_OK) {
        ESP_LOGW(TAG, "staging acquire failed: %s", esp_err_to_name(staging_err));
        unlock_io();
        return staging_err;
    }
    if (staging_cap < (size_t)s_window_bytes) {
        ESP_LOGE(TAG, "shared staging capacity %u < window %u",
                 (unsigned)staging_cap, (unsigned)s_window_bytes);
        ota_staging_release(OTA_STAGING_OWNER_BLE);
        unlock_io();
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = ota_local_begin(total_size, sha256, version);
    if (err != ESP_OK) {
        ota_staging_release(OTA_STAGING_OWNER_BLE);
        unlock_io();
        return err;
    }

    /* 懒创建写入任务：首次成功 OTA 创建，之后常驻；deinit 回收。 */
    if (s_task == NULL) {
        __atomic_store_n(&s_stop, false, __ATOMIC_RELEASE);
        if (xTaskCreate(ble_ota_writer_task, "ble_ota",
                        (uint32_t)CONFIG_EHOME_BLE_OTA_TASK_STACK_SIZE, NULL,
                        (UBaseType_t)CONFIG_EHOME_BLE_OTA_TASK_PRIORITY,
                        &s_task) != pdPASS) {
            ESP_LOGE(TAG, "failed to create writer task (stack=%u)",
                     (unsigned)CONFIG_EHOME_BLE_OTA_TASK_STACK_SIZE);
            ota_local_abort();
            ota_staging_release(OTA_STAGING_OWNER_BLE);
            unlock_io();
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "writer task created lazily (stack=%u prio=%u)",
                 (unsigned)CONFIG_EHOME_BLE_OTA_TASK_STACK_SIZE,
                 (unsigned)CONFIG_EHOME_BLE_OTA_TASK_PRIORITY);
    }

    lock_state();
    s_queue = staging_buf;
    s_queue_size = (uint32_t)staging_cap;
    s_staging_owned = true;
    s_total = (uint32_t)total_size;
    s_received = 0;
    s_written = 0;
    s_last_error = BLE_OTA_ERR_NONE;
    set_abort_requested(false);
    s_last_data_ms = now_ms();
    memcpy(s_sha, sha256, sizeof s_sha);
    copy_version(s_version, version);
    s_state = BLE_OTA_STATE_RECEIVING;
    unlock_state();
    unlock_io();

    if (out != NULL) {
        out->chunk_max = s_chunk_max;
        out->window_bytes = s_window_bytes;
        out->max_image_size = part_size;
        out->partition_size = part_size;
    }
    ESP_LOGI(TAG,
             "begin: total=%u chunk_max=%u window=%u partition_size=%u version=%s",
             (unsigned)s_total, (unsigned)s_chunk_max, (unsigned)s_window_bytes,
             (unsigned)part_size, s_version[0] ? s_version : "(none)");
    return ESP_OK;
}

static esp_err_t mark_push_error_locked(uint32_t code, esp_err_t ret)
{
    s_state = BLE_OTA_STATE_ERROR;
    s_last_error = code;
    set_abort_requested(true);
    unlock_state();
    if (s_wake != NULL) {
        (void)xSemaphoreGive(s_wake);
    }
    return ret;
}

esp_err_t ble_ota_push(const uint8_t *data, size_t len)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    lock_state();
    if (s_state != BLE_OTA_STATE_RECEIVING || abort_requested()) {
        /* 非接收态（含 OTA_BEGIN 前的全 0 探测包、错误/中止/完成会话）：
         * 静默忽略，不置错误、不影响会话。 */
        unlock_state();
        return ESP_ERR_INVALID_STATE;
    }
    if (len < BLE_OTA_MIN_PACKET || len > (size_t)(4u + s_chunk_max)) {
        return mark_push_error_locked(BLE_OTA_ERR_INVALID_PARAM,
                                      ESP_ERR_INVALID_ARG);
    }
    const uint32_t offset = (uint32_t)data[0] |
                            ((uint32_t)data[1] << 8) |
                            ((uint32_t)data[2] << 16) |
                            ((uint32_t)data[3] << 24);
    const uint32_t dlen = (uint32_t)(len - 4u);
    if (offset != s_received) {
        ESP_LOGW(TAG, "offset mismatch: got %u expected %u",
                 (unsigned)offset, (unsigned)s_received);
        return mark_push_error_locked(BLE_OTA_ERR_OFFSET_MISMATCH,
                                      ESP_ERR_INVALID_STATE);
    }
    if ((uint64_t)s_received + (uint64_t)dlen > (uint64_t)s_total) {
        return mark_push_error_locked(BLE_OTA_ERR_TOO_LARGE,
                                      ESP_ERR_INVALID_SIZE);
    }
    const uint32_t occ = s_received - s_written;
    if ((uint64_t)occ + (uint64_t)dlen > (uint64_t)s_queue_size) {
        ESP_LOGW(TAG, "queue full: occ=%u add=%u cap=%u",
                 (unsigned)occ, (unsigned)dlen, (unsigned)s_queue_size);
        return mark_push_error_locked(BLE_OTA_ERR_QUEUE_FULL,
                                      ESP_ERR_NO_MEM);
    }

    const uint32_t idx = s_received % s_queue_size;
    uint32_t first = s_queue_size - idx;
    if (first > dlen) {
        first = dlen;
    }
    memcpy(s_queue + idx, data + 4, first);
    if (dlen > first) {
        memcpy(s_queue, data + 4 + first, dlen - first);
    }
    s_received += dlen;
    s_last_data_ms = now_ms();
    unlock_state();
    if (s_wake != NULL) {
        (void)xSemaphoreGive(s_wake);
    }
    return ESP_OK;
}

esp_err_t ble_ota_finish(void)
{
    return ble_ota_finish_checked(NULL);
}

esp_err_t ble_ota_finish_checked(const uint8_t *sha256_opt)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    lock_io();
    service_abort_locked();

    lock_state();
    if (s_state != BLE_OTA_STATE_RECEIVING) {
        unlock_state();
        release_staging_locked();
        unlock_io();
        return ESP_ERR_INVALID_STATE;
    }
    if (sha256_opt != NULL && memcmp(sha256_opt, s_sha, sizeof s_sha) != 0) {
        s_state = BLE_OTA_STATE_ERROR;
        s_last_error = BLE_OTA_ERR_SHA_MISMATCH;
        unlock_state();
        ota_local_abort();
        release_staging_locked();
        unlock_io();
        ESP_LOGE(TAG, "OTA_END sha256 differs from OTA_BEGIN");
        return ESP_ERR_INVALID_CRC;
    }
    if (s_received != s_total) {
        s_state = BLE_OTA_STATE_ERROR;
        s_last_error = BLE_OTA_ERR_INCOMPLETE;
        unlock_state();
        ota_local_abort();
        release_staging_locked();
        unlock_io();
        ESP_LOGE(TAG, "OTA_END before all bytes received: %u/%u",
                 (unsigned)s_received, (unsigned)s_total);
        return ESP_ERR_INVALID_SIZE;
    }
    s_state = BLE_OTA_STATE_VERIFYING;
    unlock_state();

    /* 先排空队列（push 在 VERIFYING 已被拒绝），再交给 ota_local_finish。 */
    esp_err_t err = drain_locked(true);
    if (err != ESP_OK) {
        lock_state();
        if (s_state == BLE_OTA_STATE_VERIFYING && abort_requested()) {
            /* 排空队列期间收到 abort/disconnect：校验未完成，统一落 ABORTED、不切分区 */
            s_state = BLE_OTA_STATE_ABORTED;
            s_last_error = BLE_OTA_ERR_NONE;
            ota_local_mark_aborted();
            set_abort_requested(false);
            unlock_state();
            release_staging_locked();
            unlock_io();
            ESP_LOGW(TAG, "OTA_END aborted while draining queue");
            return ESP_ERR_INVALID_STATE;
        }
        unlock_state();
        release_staging_locked();
        unlock_io();
        return err;
    }
    lock_state();
    if (s_state != BLE_OTA_STATE_VERIFYING) {
        unlock_state();
        release_staging_locked();
        unlock_io();
        return ESP_ERR_INVALID_STATE;
    }
    if (abort_requested()) {
        /* 校验开始前已收到 abort/disconnect：释放句柄、落 ABORTED、不切启动分区 */
        unlock_state();
        ota_local_abort();
        lock_state();
        s_state = BLE_OTA_STATE_ABORTED;
        set_abort_requested(false);
        unlock_state();
        release_staging_locked();
        unlock_io();
        ESP_LOGW(TAG, "OTA_END aborted before validation");
        return ESP_ERR_INVALID_STATE;
    }
    unlock_state();

    fw_image_identity_t parsed;
    memset(&parsed, 0, sizeof parsed);
    fw_validate_result_t vr = ota_local_finish(&parsed);

    bool committed = false;
    esp_err_t result = ESP_OK;
    lock_state();
    if (s_state != BLE_OTA_STATE_VERIFYING) {
        unlock_state();
        release_staging_locked();
        unlock_io();
        return ESP_ERR_INVALID_STATE;
    }
    const bool aborted = abort_requested();
    if (aborted) {
        /* 进入 VERIFYING 后的 abort/disconnect 只置标志：此处统一落 ABORTED，不切分区 */
        s_state = BLE_OTA_STATE_ABORTED;
        s_last_error = BLE_OTA_ERR_NONE;
        ota_local_mark_aborted();
        set_abort_requested(false);
        result = ESP_ERR_INVALID_STATE;
        ESP_LOGW(TAG, "OTA_END aborted before boot partition commit");
    } else if (vr != FW_VALIDATE_OK) {
        s_state = BLE_OTA_STATE_ERROR;
        s_last_error = map_validate_to_ble(vr);
        result = map_validate_to_esp_err(vr);
        ESP_LOGE(TAG, "OTA_END validation failed: %s (last_error=%u)",
                 fw_validate_result_name(vr), (unsigned)s_last_error);
    } else {
        /* 校验通过且未中止：在状态锁内切换启动分区并落 DONE（迟到的 abort 不再覆盖 DONE） */
        esp_err_t berr = ota_local_commit_boot();
        if (berr == ESP_OK) {
            s_state = BLE_OTA_STATE_DONE;
            s_last_error = BLE_OTA_ERR_NONE;
            set_abort_requested(false);
            if (parsed.version[0] != '\0') {
                copy_version(s_version, parsed.version);
            }
            committed = true;
            result = ESP_OK;
        } else {
            s_state = BLE_OTA_STATE_ERROR;
            s_last_error = BLE_OTA_ERR_FLASH_ERROR;
            result = berr;
        }
    }
    unlock_state();
    release_staging_locked();
    unlock_io();
    if (committed) {
        ESP_LOGI(TAG, "finish OK: %u bytes verified, boot partition set",
                 (unsigned)s_total);
    } else {
        ESP_LOGE(TAG, "finish failed: %s", esp_err_to_name(result));
    }
    return result;
}

void ble_ota_abort(void)
{
    if (!s_inited) {
        return;
    }
    bool wake = false;
    lock_state();
    if (s_state == BLE_OTA_STATE_RECEIVING) {
        s_state = BLE_OTA_STATE_ABORTED;
        set_abort_requested(true);
        wake = true;
    } else if (s_state == BLE_OTA_STATE_VERIFYING) {
        /* 进入 VERIFYING 后只置原子中止标志，不改终态；由 finish_checked 统一落终态。
         * 若启动分区切换已完成（state 已 DONE），迟到 abort 不影响本会话。 */
        if (!abort_requested()) {
            set_abort_requested(true);
            wake = true;
        }
    }
    unlock_state();
    if (wake && s_wake != NULL) {
        (void)xSemaphoreGive(s_wake);
    }
}

void ble_ota_status(ble_ota_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof *out);
    if (!s_inited) {
        out->state = BLE_OTA_STATE_IDLE;
        return;
    }
    lock_state();
    out->state = s_state;
    out->bytes_received = s_received;
    out->bytes_written = s_written;
    out->total_size = s_total;
    out->last_error = s_last_error;
    unlock_state();
}

bool ble_ota_active(void)
{
    if (!s_inited) {
        return false;
    }
    lock_state();
    const bool active = (s_state == BLE_OTA_STATE_RECEIVING) ||
                        (s_state == BLE_OTA_STATE_VERIFYING);
    unlock_state();
    return active;
}

const char *ble_ota_version(void)
{
    return s_version;
}

bool ble_ota_writer_task_created(void)
{
    return s_task != NULL;
}
