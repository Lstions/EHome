#ifndef EHOME_BLE_TX_POOL_H
#define EHOME_BLE_TX_POOL_H
/**
 * @file tx_pool.h
 * @brief Pure-logic fixed TX response pool for ble_service (no IDF/NimBLE deps).
 *
 * Each slot stores one complete response frame (opcode + fields) plus the
 * connection generation/handle captured by the BLE worker. The pool is
 * allocated once at BLE init from internal heap and freed on release; the TX
 * queue carries only slot indices. Callers may supply lock/unlock callbacks
 * (ble_service passes a FreeRTOS critical section; host tests pass a pthread
 * mutex) so acquire/release are safe across the worker and NimBLE host tasks.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Kconfig range is 2..8; the module accepts 1..8. */
#define BLE_TX_POOL_MAX_SLOTS 8u
/* Must stay equal to BLE_PROTO_MAX_TX (asserted in ble_service.c). */
#define BLE_TX_POOL_DATA_MAX 1024u
#define BLE_TX_POOL_INVALID_IDX 0xFFu

typedef struct {
    uint32_t generation;
    uint16_t conn_handle;
    uint16_t len;
    uint8_t  data[BLE_TX_POOL_DATA_MAX];
} ble_tx_slot_t;

typedef struct {
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void *ctx;
} ble_tx_pool_lock_t;

typedef struct {
    uint32_t acquired;
    uint32_t released;
    uint32_t full_drops;
    uint32_t double_releases;
    uint32_t invalid_ops;
    uint32_t max_used;
} ble_tx_pool_stats_t;

typedef struct {
    ble_tx_pool_lock_t lock;
    ble_tx_pool_stats_t stats;
    uint32_t free_mask;      /* bit i == 1 => slot i is free */
    uint16_t n_slots;
    uint16_t used;
    ble_tx_slot_t slots[];   /* flexible array: exactly n_slots entries */
} ble_tx_pool_t;

/** Bytes needed for a pool of @p n_slots (0 if out of range). */
size_t ble_tx_pool_bytes(uint8_t n_slots);

/**
 * @brief Initialize a pool in caller-provided memory (e.g. heap_caps_malloc).
 * @param mem     aligned writable memory of at least ble_tx_pool_bytes(n_slots)
 * @param bytes   size of @p mem
 * @param n_slots 1..BLE_TX_POOL_MAX_SLOTS
 * @param lock    optional lock callbacks (both NULL or both non-NULL)
 * @return pool pointer, or NULL on invalid arguments.
 */
ble_tx_pool_t *ble_tx_pool_init(void *mem, size_t bytes, uint8_t n_slots,
                                const ble_tx_pool_lock_t *lock);

/** Acquire a free slot. Returns NULL (and counts full_drops) when exhausted. */
ble_tx_slot_t *ble_tx_pool_acquire(ble_tx_pool_t *pool, uint8_t *out_idx);

/** Release slot @p idx. Returns false (and counts) on invalid/double release. */
bool ble_tx_pool_release(ble_tx_pool_t *pool, uint8_t idx);

/** Borrow slot @p idx (caller must own the slot; no state change). */
ble_tx_slot_t *ble_tx_pool_slot(ble_tx_pool_t *pool, uint8_t idx);

uint8_t ble_tx_pool_free_count(ble_tx_pool_t *pool);
void ble_tx_pool_get_stats(ble_tx_pool_t *pool, ble_tx_pool_stats_t *out);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_BLE_TX_POOL_H */