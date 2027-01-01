/**
 * @file bus_pool.h
 * @brief Shared command pool for bus_core (16 sample slots + 4 control reserve).
 *
 * Replaces the per-bus sample/control FreeRTOS queues in app_state.  The pool
 * is a fixed array (no heap, no queue objects) owned by bus_core:
 *
 *   - slots [0, BUS_CMD_POOL_SAMPLE_SLOTS)          : shared sample area
 *   - slots [16, BUS_CMD_POOL_SLOTS)                : control reserved area
 *
 * Capacity rules:
 *   - A SAMPLE submission may only occupy a slot in the sample area, so the
 *     four reserved slots can never be consumed by scheduled sampling.  A
 *     full sample area returns ESP_ERR_NO_MEM (the old "queue full" signal the
 *     scheduler already handles as local backpressure).
 *   - A CONTROL submission prefers the reserved slots and may spill into any
 *     free sample-area slot once the reserve is in use.  It returns
 *     ESP_ERR_NO_MEM only when the whole pool is occupied.
 *
 * Ordering rules (preserved from the per-bus workers):
 *   - control priority over sample, with the existing bounded control burst
 *     (bus_queue_policy.h) so a control storm cannot starve sampling;
 *   - within one priority class and one channel, FIFO by submission sequence;
 *   - a UART/USB request/response command is only handed out when the channel
 *     has no outstanding response (the "response fence"); the pool leaves it
 *     queued instead of blocking the engine.
 *
 * All functions are pure (no FreeRTOS calls) so the pool invariants are host
 * testable; bus_worker.c serialises access with a portMUX critical section.
 */

#ifndef BUS_POOL_H
#define BUS_POOL_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "esp_err.h"
#include "cmd_queue.h"
#include "bus_queue_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BUS_CMD_POOL_SAMPLE_SLOTS  16U
#define BUS_CMD_POOL_CONTROL_SLOTS 4U
#define BUS_CMD_POOL_SLOTS (BUS_CMD_POOL_SAMPLE_SLOTS + BUS_CMD_POOL_CONTROL_SLOTS)

#define BUS_CMD_PRIO_SAMPLE  0U
#define BUS_CMD_PRIO_CONTROL 1U

typedef struct {
    bool     used;
    uint8_t  priority;   /* BUS_CMD_PRIO_SAMPLE / BUS_CMD_PRIO_CONTROL */
    uint32_t sequence;   /* global submission order (monotonic) */
    bus_cmd_t cmd;
} bus_cmd_pool_slot_t;

typedef struct {
    bus_cmd_pool_slot_t slots[BUS_CMD_POOL_SLOTS];
    uint32_t next_sequence;
    uint16_t queued_sample;
    uint16_t queued_control;
} bus_cmd_pool_t;

static inline void bus_pool_init(bus_cmd_pool_t *pool)
{
    if (pool) memset(pool, 0, sizeof(*pool));
}

static inline uint16_t bus_pool_queued_sample(const bus_cmd_pool_t *pool)
{
    return pool ? pool->queued_sample : 0;
}

static inline uint16_t bus_pool_queued_control(const bus_cmd_pool_t *pool)
{
    return pool ? pool->queued_control : 0;
}

/* Free slots in the sample area.  Control submissions may spill into this
 * area, so the number can be lower than (16 - queued_sample). */
static inline uint16_t bus_pool_sample_free(const bus_cmd_pool_t *pool)
{
    if (!pool) return 0;
    uint16_t free_slots = 0;
    for (uint32_t i = 0; i < BUS_CMD_POOL_SAMPLE_SLOTS; i++) {
        if (!pool->slots[i].used) free_slots++;
    }
    return free_slots;
}

/* Place one command.  Returns ESP_OK, ESP_ERR_INVALID_ARG or ESP_ERR_NO_MEM. */
static inline esp_err_t bus_pool_submit(bus_cmd_pool_t *pool, const bus_cmd_t *cmd,
                                        uint8_t priority)
{
    if (!pool || !cmd || cmd->channel_id == 0) return ESP_ERR_INVALID_ARG;
    int placed = -1;
    if (priority == BUS_CMD_PRIO_CONTROL) {
        for (uint32_t i = BUS_CMD_POOL_SAMPLE_SLOTS; i < BUS_CMD_POOL_SLOTS; i++) {
            if (!pool->slots[i].used) { placed = (int)i; break; }
        }
        if (placed < 0) {
            for (uint32_t i = 0; i < BUS_CMD_POOL_SAMPLE_SLOTS; i++) {
                if (!pool->slots[i].used) { placed = (int)i; break; }
            }
        }
    } else {
        for (uint32_t i = 0; i < BUS_CMD_POOL_SAMPLE_SLOTS; i++) {
            if (!pool->slots[i].used) { placed = (int)i; break; }
        }
    }
    if (placed < 0) return ESP_ERR_NO_MEM;
    bus_cmd_pool_slot_t *slot = &pool->slots[placed];
    slot->used = true;
    slot->priority = priority;
    slot->sequence = ++pool->next_sequence;
    slot->cmd = *cmd;
    if (priority == BUS_CMD_PRIO_CONTROL) pool->queued_control++;
    else pool->queued_sample++;
    return ESP_OK;
}

/* Response-fence predicate (moved from bus_worker.c so the pool can decide
 * without blocking the engine).  UART/USB responses carry no request id, so a
 * response-bearing command must not be transmitted while the channel still
 * has an outstanding response.  SPI/I2C transact atomically and never need
 * the fence. */
static inline bool bus_cmd_requires_response_fence(const bus_cmd_t *cmd)
{
    if (!cmd) return false;
    if (cmd->bus_type != BUS_TYPE_UART && cmd->bus_type != BUS_TYPE_USB) return false;
    return cmd->channel_cmd_v2 || cmd->type == CMD_SAMPLE || cmd->read_size > 0;
}

/* Non-blocking selection for one channel.
 *
 * @param allow_fenced  true when the channel has no outstanding response and
 *                      a fenced command may leave the pool.
 * @param control_burst per-channel fairness counter (bus_queue_choose).
 * @return true when a command was removed from the pool into *out.
 *
 * When the highest-priority ready command needs the fence but allow_fenced is
 * false, the function returns false and leaves the command queued: the engine
 * moves on to other channels instead of blocking on this one. */
static inline bool bus_pool_pick(bus_cmd_pool_t *pool, uint32_t channel_id,
                                 bool allow_fenced, uint8_t *control_burst,
                                 bus_cmd_t *out)
{
    if (!pool || !out || !control_burst || channel_id == 0) return false;

    int ctrl_idx = -1, samp_idx = -1;
    uint32_t ctrl_seq = UINT32_MAX, samp_seq = UINT32_MAX;
    for (uint32_t i = 0; i < BUS_CMD_POOL_SLOTS; i++) {
        const bus_cmd_pool_slot_t *slot = &pool->slots[i];
        if (!slot->used || slot->cmd.channel_id != channel_id) continue;
        if (slot->priority == BUS_CMD_PRIO_CONTROL) {
            if (slot->sequence < ctrl_seq) { ctrl_seq = slot->sequence; ctrl_idx = (int)i; }
        } else {
            if (slot->sequence < samp_seq) { samp_seq = slot->sequence; samp_idx = (int)i; }
        }
    }

    bool control_ready = ctrl_idx >= 0 &&
        (allow_fenced || !bus_cmd_requires_response_fence(&pool->slots[ctrl_idx].cmd));
    bool sample_ready = samp_idx >= 0 &&
        (allow_fenced || !bus_cmd_requires_response_fence(&pool->slots[samp_idx].cmd));

    bus_queue_decision_t decision = bus_queue_choose(control_ready, sample_ready,
                                                     control_burst);
    int pick = -1;
    if (decision == BUS_QUEUE_DECISION_CONTROL) pick = ctrl_idx;
    else if (decision == BUS_QUEUE_DECISION_SAMPLE) pick = samp_idx;
    if (pick < 0) return false;

    bus_cmd_pool_slot_t *slot = &pool->slots[pick];
    *out = slot->cmd;
    if (slot->priority == BUS_CMD_PRIO_CONTROL) pool->queued_control--;
    else pool->queued_sample--;
    slot->used = false;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* BUS_POOL_H */
