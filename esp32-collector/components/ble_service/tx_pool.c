/**
 * @file tx_pool.c
 * @brief Pure-logic fixed TX response pool implementation.
 */
#include "tx_pool.h"

#include <string.h>

static void pool_lock(const ble_tx_pool_t *pool)
{
    if (pool != NULL && pool->lock.lock != NULL) {
        pool->lock.lock(pool->lock.ctx);
    }
}

static void pool_unlock(const ble_tx_pool_t *pool)
{
    if (pool != NULL && pool->lock.unlock != NULL) {
        pool->lock.unlock(pool->lock.ctx);
    }
}

size_t ble_tx_pool_bytes(uint8_t n_slots)
{
    if (n_slots == 0u || n_slots > BLE_TX_POOL_MAX_SLOTS) {
        return 0u;
    }
    return sizeof(ble_tx_pool_t) + (size_t)n_slots * sizeof(ble_tx_slot_t);
}

ble_tx_pool_t *ble_tx_pool_init(void *mem, size_t bytes, uint8_t n_slots,
                                const ble_tx_pool_lock_t *lock)
{
    const size_t need = ble_tx_pool_bytes(n_slots);
    if (mem == NULL || need == 0u || bytes < need) {
        return NULL;
    }
    if (((uintptr_t)mem % _Alignof(ble_tx_pool_t)) != 0u) {
        return NULL;
    }
    if (lock != NULL && ((lock->lock == NULL) != (lock->unlock == NULL))) {
        return NULL;
    }
    ble_tx_pool_t *pool = (ble_tx_pool_t *)mem;
    memset(pool, 0, sizeof(*pool));
    if (lock != NULL) {
        pool->lock = *lock;
    }
    pool->n_slots = n_slots;
    pool->free_mask = (1u << n_slots) - 1u;
    pool->used = 0u;
    memset(pool->slots, 0, (size_t)n_slots * sizeof(ble_tx_slot_t));
    return pool;
}

ble_tx_slot_t *ble_tx_pool_acquire(ble_tx_pool_t *pool, uint8_t *out_idx)
{
    if (pool == NULL) {
        return NULL;
    }
    pool_lock(pool);
    if (pool->free_mask == 0u) {
        pool->stats.full_drops++;
        pool_unlock(pool);
        return NULL;
    }
    uint32_t mask = pool->free_mask;
    uint8_t idx = 0u;
    while ((mask & 1u) == 0u && idx < BLE_TX_POOL_MAX_SLOTS) {
        mask >>= 1;
        idx++;
    }
    if (idx >= pool->n_slots) {
        pool->stats.invalid_ops++;
        pool_unlock(pool);
        return NULL;
    }
    pool->free_mask &= ~(1u << idx);
    pool->used++;
    pool->stats.acquired++;
    if (pool->used > pool->stats.max_used) {
        pool->stats.max_used = pool->used;
    }
    ble_tx_slot_t *slot = &pool->slots[idx];
    slot->generation = 0u;
    slot->conn_handle = 0u;
    slot->len = 0u;
    pool_unlock(pool);
    if (out_idx != NULL) {
        *out_idx = idx;
    }
    return slot;
}

bool ble_tx_pool_release(ble_tx_pool_t *pool, uint8_t idx)
{
    if (pool == NULL) {
        return false;
    }
    pool_lock(pool);
    if (idx >= pool->n_slots) {
        pool->stats.invalid_ops++;
        pool_unlock(pool);
        return false;
    }
    const uint32_t bit = 1u << idx;
    if ((pool->free_mask & bit) != 0u) {
        pool->stats.double_releases++;
        pool_unlock(pool);
        return false;
    }
    pool->free_mask |= bit;
    if (pool->used > 0u) {
        pool->used--;
    }
    pool->stats.released++;
    pool->slots[idx].generation = 0u;
    pool->slots[idx].conn_handle = 0u;
    pool->slots[idx].len = 0u;
    pool_unlock(pool);
    return true;
}

ble_tx_slot_t *ble_tx_pool_slot(ble_tx_pool_t *pool, uint8_t idx)
{
    if (pool == NULL || idx >= pool->n_slots) {
        return NULL;
    }
    return &pool->slots[idx];
}

uint8_t ble_tx_pool_free_count(ble_tx_pool_t *pool)
{
    if (pool == NULL) {
        return 0u;
    }
    pool_lock(pool);
    const uint8_t free_count = (uint8_t)(pool->n_slots - pool->used);
    pool_unlock(pool);
    return free_count;
}

void ble_tx_pool_get_stats(ble_tx_pool_t *pool, ble_tx_pool_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (pool == NULL) {
        return;
    }
    pool_lock(pool);
    *out = pool->stats;
    pool_unlock(pool);
}