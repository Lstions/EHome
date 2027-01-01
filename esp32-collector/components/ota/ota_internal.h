/**
 * @file ota_internal.h
 * @brief Internal OTA seams shared by HTTP and BLE OTA.
 *
 * Not a user-facing header: it exists so the HTTP download path and the BLE
 * GATT transfer can share ONE write path, ONE RAM policy and ONE OTA worker
 * without pulling esp_ota_ops.h into ota.h (host tests include ota.h).
 *
 * WS-C memory contract (Lead 2026-10-05):
 *   - The chunk buffer (s_ota_io_buf, 4 KiB) is a single static .bss buffer
 *     reused serially by the HTTP download phase and the SHA-256 verify phase.
 *   - It MUST stay in internal RAM: esp_ota_write() runs with the flash cache
 *     disabled for part of the operation, so touching PSRAM from this path
 *     would fault.  Never allocate this buffer through
 *     collector_mem_alloc_pref_psram(), and never relocate it.
 *   - BLE calls ota_write_chunk() through ota_local_write() and shares the
 *     same 4 KiB staging buffer (OTA_STAGING_OWNER_BLE) plus the static
 *     ota_task worker (via ota_worker_* below).  The function performs the
 *     handle/bounds checks; the caller owns retry/flow control.
 */
#ifndef OTA_INTERNAL_H
#define OTA_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_ota_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Largest single write accepted by ota_write_chunk(); equals the shared buffer
 * size, so a full HTTP read and a BLE chunk both go through one code path. */
#define OTA_WRITE_CHUNK_MAX 4096

/* Owner of the shared 4 KiB staging buffer (s_ota_io_buf in ota.c).
 * At any instant at most one owner may hold it; HTTP download and BLE ring
 * queue are mutually exclusive through the existing OTA/HTTP busy guards.
 * VERIFY is used for the post-download streaming validation phase. */
typedef enum {
    OTA_STAGING_OWNER_NONE = 0,
    OTA_STAGING_OWNER_HTTP,
    OTA_STAGING_OWNER_BLE,
    OTA_STAGING_OWNER_VERIFY,
} ota_staging_owner_t;

/**
 * @brief Acquire the single shared OTA staging buffer.
 *
 * The buffer is the static 4 KiB internal-RAM s_ota_io_buf in ota.c; no heap
 * allocation is performed.  Ownership is exclusive and thread-safe; a second
 * acquire while another owner holds it returns ESP_ERR_INVALID_STATE.  On
 * failure *buf is NULL and *cap is 0 (when the pointers are non-NULL).
 *
 * @param owner OTA_STAGING_OWNER_HTTP / _BLE / _VERIFY (NONE is invalid).
 * @param buf   Receives the staging buffer pointer on success.
 * @param cap   Receives the staging buffer capacity (4096) on success.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, or ESP_ERR_INVALID_STATE if busy.
 */
esp_err_t ota_staging_acquire(ota_staging_owner_t owner, uint8_t **buf, size_t *cap);

/**
 * @brief Release the shared OTA staging buffer for @p owner.
 *
 * A release with the wrong owner is ignored (it never frees another owner's
 * buffer); owner NONE is ignored.  Safe to call on paths that may not own it.
 */
void ota_staging_release(ota_staging_owner_t owner);

/* OTA data source for source-aware abort/arbitration. */
typedef enum {
    OTA_SOURCE_HTTP = 0,
    OTA_SOURCE_BLE,
} ota_source_t;

/* BLE transport hooks registered by ble_ota_init().  The shared OTA worker
 * (ota_task, static 4 KiB stack/TCB) calls poll() to drain BLE ring data,
 * service aborts and check the 15 s idle timeout; poll() returns true while
 * the session still needs periodic polling.  abort() performs a BLE-only
 * source-aware abort and must never touch an active HTTP OTA. */
typedef struct {
    bool (*poll)(void);
    void (*abort)(void);
} ota_ble_worker_ops_t;

/**
 * @brief Lazily ensure the single static OTA worker task exists.
 *
 * Reuses ota.c's static 4 KiB stack/TCB `ota_task` (xTaskCreateStatic) for
 * both HTTP and BLE OTA.  Idempotent; first BLE OTA begin / HTTP ota_start()
 * creates the task, later calls just return ESP_OK.  No heap task stack is
 * allocated and no BLE queue is preallocated by this call.
 */
esp_err_t ota_worker_ensure_started(void);

/** @brief Wake the shared OTA worker (no-op before the worker exists). */
void ota_worker_wake(void);

/**
 * @brief Register or clear BLE hooks on the shared OTA worker.
 *
 * @param ops          BLE poll/abort hooks; NULL clears the registration.
 * @param poll_period_ms polling period while BLE poll() returns true
 *                       (0 selects the default 250 ms).
 */
void ota_worker_set_ble_ops(const ota_ble_worker_ops_t *ops, uint32_t poll_period_ms);

/**
 * @brief Source-aware abort request.
 *
 * OTA_SOURCE_HTTP only raises the HTTP abort flag when an HTTP OTA is active;
 * it never calls the BLE abort hook.  OTA_SOURCE_BLE calls the registered BLE
 * abort hook only and never touches HTTP state (so BLE disconnect/abort
 * cannot abort an HTTP OTA, and HTTP abort cannot affect a BLE session).
 */
void ota_abort_source(ota_source_t source);

/**
 * Write one firmware payload chunk to the running OTA update handle.
 *
 * @param handle  Handle returned by esp_ota_begin() (0 is rejected).
 * @param data    Payload bytes (NULL only when len==0 is allowed by esp_ota).
 * @param len     Byte count; must be <= OTA_WRITE_CHUNK_MAX.
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on a bad call, or the
 *         esp_ota_write() error otherwise.
 */
esp_err_t ota_write_chunk(esp_ota_handle_t handle,
                          const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* OTA_INTERNAL_H */
