/*
 * bus_core_pool_tests.c
 *
 * Pure host tests for the bus_core shared command pool (bus_pool.h).
 * Covers:
 *   - 16-slot sample area + 4-slot control reserve capacity rules
 *   - pool-full returns ESP_ERR_NO_MEM (old queue-full semantics)
 *   - control priority with bounded burst fairness (bus_queue_policy)
 *   - per-channel FIFO within one priority class
 *   - per-channel isolation (a command only leaves for its own channel)
 *   - non-blocking response fence (fenced head stays queued instead of blocking)
 *   - control spill into the sample area once the reserve is used
 */

#include <stdio.h>
#include <string.h>

#include "config_mgr.h"
#include "bus_dma.h"
#include "bus_pool.h"

static int g_failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

static bus_cmd_t make_cmd(uint32_t channel_id, cmd_type_t type, uint32_t rid,
                          uint32_t read_size, bool v2)
{
    bus_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.channel_id = channel_id;
    cmd.bus_type = BUS_TYPE_UART;
    cmd.type = type;
    cmd.request_id = rid;
    cmd.read_size = read_size;
    cmd.channel_cmd_v2 = v2;
    cmd.tx_len = 2;
    cmd.tx_data[0] = (uint8_t)(rid & 0xff);
    return cmd;
}

static void test_capacity_and_reserve(void)
{
    bus_cmd_pool_t pool;
    bus_pool_init(&pool);

    for (uint32_t i = 0; i < BUS_CMD_POOL_SAMPLE_SLOTS; i++) {
        bus_cmd_t s = make_cmd(1, CMD_SAMPLE, i + 1, 0, false);
        CHECK(bus_pool_submit(&pool, &s, BUS_CMD_PRIO_SAMPLE) == ESP_OK,
              "sample slot within the 16-slot area must be accepted");
    }
    CHECK(pool.queued_sample == BUS_CMD_POOL_SAMPLE_SLOTS,
          "16 samples must be queued");
    CHECK(bus_pool_sample_free(&pool) == 0,
          "sample area must report no free slot after 16 samples");

    bus_cmd_t extra = make_cmd(1, CMD_SAMPLE, 99, 0, false);
    CHECK(bus_pool_submit(&pool, &extra, BUS_CMD_PRIO_SAMPLE) == ESP_ERR_NO_MEM,
          "17th sample must fail with ESP_ERR_NO_MEM (old queue full)");

    /* The 4 control reserve slots must still be available. */
    for (uint32_t i = 0; i < BUS_CMD_POOL_CONTROL_SLOTS; i++) {
        bus_cmd_t c = make_cmd(1, CMD_WRITE, 100 + i, 0, false);
        CHECK(bus_pool_submit(&pool, &c, BUS_CMD_PRIO_CONTROL) == ESP_OK,
              "control reserve slot must stay available to controls");
    }
    CHECK(pool.queued_control == BUS_CMD_POOL_CONTROL_SLOTS,
          "4 controls must be queued in the reserve");
    bus_cmd_t c5 = make_cmd(1, CMD_WRITE, 200, 0, false);
    CHECK(bus_pool_submit(&pool, &c5, BUS_CMD_PRIO_CONTROL) == ESP_ERR_NO_MEM,
          "pool full must reject a 5th control");
}

static void test_control_spills_into_sample_area(void)
{
    bus_cmd_pool_t pool;
    bus_pool_init(&pool);

    for (uint32_t i = 0; i < BUS_CMD_POOL_CONTROL_SLOTS; i++) {
        bus_cmd_t c = make_cmd(1, CMD_WRITE, i + 1, 0, false);
        CHECK(bus_pool_submit(&pool, &c, BUS_CMD_PRIO_CONTROL) == ESP_OK,
              "reserve control must fit");
    }
    /* Reserve exhausted: the next control uses a free sample-area slot. */
    bus_cmd_t spill = make_cmd(1, CMD_WRITE, 50, 0, false);
    CHECK(bus_pool_submit(&pool, &spill, BUS_CMD_PRIO_CONTROL) == ESP_OK,
          "control must spill into the free sample area");
    CHECK(bus_pool_sample_free(&pool) == BUS_CMD_POOL_SAMPLE_SLOTS - 1,
          "the spilled control consumes one sample-area slot");

    /* Samples still fit until the sample area is exhausted; they can never
     * take the reserved slots. */
    uint32_t accepted = 0;
    for (uint32_t i = 0; i < BUS_CMD_POOL_SAMPLE_SLOTS + 2; i++) {
        bus_cmd_t s = make_cmd(2, CMD_SAMPLE, 1000 + i, 0, false);
        if (bus_pool_submit(&pool, &s, BUS_CMD_PRIO_SAMPLE) == ESP_OK) accepted++;
    }
    CHECK(accepted == BUS_CMD_POOL_SAMPLE_SLOTS - 1,
          "samples may only fill the remaining sample-area slots");
    CHECK(pool.queued_sample == BUS_CMD_POOL_SAMPLE_SLOTS - 1,
          "queued sample count matches accepted samples");
}

static void test_channel_fifo_and_priority(void)
{
    bus_cmd_pool_t pool;
    bus_pool_init(&pool);
    uint8_t burst = 0;
    bus_cmd_t out;

    /* Two samples then one control on channel 1, plus a sample on channel 2. */
    bus_cmd_t s1 = make_cmd(1, CMD_SAMPLE, 1, 0, false);
    bus_cmd_t s2 = make_cmd(1, CMD_SAMPLE, 2, 0, false);
    bus_cmd_t c1 = make_cmd(1, CMD_WRITE, 10, 0, false);
    bus_cmd_t other = make_cmd(2, CMD_SAMPLE, 20, 0, false);
    CHECK(bus_pool_submit(&pool, &s1, BUS_CMD_PRIO_SAMPLE) == ESP_OK, "submit s1");
    CHECK(bus_pool_submit(&pool, &s2, BUS_CMD_PRIO_SAMPLE) == ESP_OK, "submit s2");
    CHECK(bus_pool_submit(&pool, &c1, BUS_CMD_PRIO_CONTROL) == ESP_OK, "submit c1");
    CHECK(bus_pool_submit(&pool, &other, BUS_CMD_PRIO_SAMPLE) == ESP_OK, "submit other");

    /* Control wins first even though it arrived after the samples. */
    CHECK(bus_pool_pick(&pool, 1, true, &burst, &out), "channel 1 must dispatch");
    CHECK(out.request_id == 10, "control must be picked before samples");
    CHECK(burst == 1, "control burst counter must increment");

    /* Samples keep FIFO order per channel. */
    CHECK(bus_pool_pick(&pool, 1, true, &burst, &out) && out.request_id == 1,
          "first sample must be s1 (FIFO)");
    CHECK(bus_pool_pick(&pool, 1, true, &burst, &out) && out.request_id == 2,
          "second sample must be s2 (FIFO)");
    CHECK(!bus_pool_pick(&pool, 1, true, &burst, &out),
          "channel 1 queue must be empty");

    /* Channel 2's sample must still be waiting for channel 2 only. */
    CHECK(bus_pool_pick(&pool, 2, true, &burst, &out) && out.request_id == 20,
          "channel 2 command must be picked for channel 2");
}

static void test_control_burst_fairness(void)
{
    bus_cmd_pool_t pool;
    bus_pool_init(&pool);
    uint8_t burst = 0;
    bus_cmd_t out;

    for (uint32_t i = 0; i < BUS_CONTROL_BURST_MAX + 1; i++) {
        bus_cmd_t c = make_cmd(1, CMD_WRITE, 100 + i, 0, false);
        CHECK(bus_pool_submit(&pool, &c, BUS_CMD_PRIO_CONTROL) == ESP_OK, "submit control");
    }
    bus_cmd_t s = make_cmd(1, CMD_SAMPLE, 500, 0, false);
    CHECK(bus_pool_submit(&pool, &s, BUS_CMD_PRIO_SAMPLE) == ESP_OK, "submit sample");

    for (uint32_t i = 0; i < BUS_CONTROL_BURST_MAX; i++) {
        CHECK(bus_pool_pick(&pool, 1, true, &burst, &out) && out.request_id == 100 + i,
              "control burst must run in FIFO order");
    }
    /* After BUS_CONTROL_BURST_MAX consecutive controls a ready sample gets a turn. */
    CHECK(bus_pool_pick(&pool, 1, true, &burst, &out) && out.request_id == 500,
          "sample must get a turn after the control burst cap");
    CHECK(burst == 0, "sample turn resets the control burst counter");
    CHECK(bus_pool_pick(&pool, 1, true, &burst, &out) && out.request_id == 104,
          "the remaining control resumes afterwards");
}

static void test_fence_predicate_and_nonblocking_pick(void)
{
    bus_cmd_pool_t pool;
    bus_pool_init(&pool);
    uint8_t burst = 0;
    bus_cmd_t out;

    bus_cmd_t sample = make_cmd(1, CMD_SAMPLE, 1, 0, false);
    bus_cmd_t write_read = make_cmd(1, CMD_WRITE, 2, 8, false);
    bus_cmd_t v2 = make_cmd(1, CMD_WRITE, 3, 0, true);
    bus_cmd_t legacy_tx = make_cmd(1, CMD_WRITE, 4, 0, false);

    CHECK(bus_cmd_requires_response_fence(&sample), "CMD_SAMPLE is fenced");
    CHECK(bus_cmd_requires_response_fence(&write_read), "write with read_size>0 is fenced");
    CHECK(bus_cmd_requires_response_fence(&v2), "V2 command is fenced even with read_size=0");
    CHECK(!bus_cmd_requires_response_fence(&legacy_tx), "legacy TX-only write is unfenced");

    bus_cmd_t spi = make_cmd(1, CMD_SAMPLE, 5, 0, true);
    spi.bus_type = BUS_TYPE_SPI;
    CHECK(!bus_cmd_requires_response_fence(&spi), "SPI never needs the fence");
    CHECK(!bus_cmd_requires_response_fence(NULL), "NULL is not fenced");

    /* Channel already has a response in flight: allow_fenced=false.
     * A fenced head must stay queued, and pick must return false (engine
     * moves on to other channels) without removing it. */
    CHECK(bus_pool_submit(&pool, &sample, BUS_CMD_PRIO_SAMPLE) == ESP_OK, "submit sample");
    CHECK(!bus_pool_pick(&pool, 1, false, &burst, &out),
          "fenced sample must not leave while a response is outstanding");
    CHECK(pool.queued_sample == 1, "the fenced sample must remain queued");
    CHECK(bus_pool_pick(&pool, 1, true, &burst, &out) && out.request_id == 1,
          "once the fence clears the sample is picked");

    /* An unfenced TX-only write may still dispatch while a response is pending. */
    CHECK(bus_pool_submit(&pool, &legacy_tx, BUS_CMD_PRIO_CONTROL) == ESP_OK,
          "submit legacy write");
    CHECK(bus_pool_pick(&pool, 1, false, &burst, &out) && out.request_id == 4,
          "unfenced legacy write must dispatch even with the fence closed");

    /* A fenced control behind the fence stays queued; a legacy write queued
     * behind it must not jump the control because control priority + FIFO. */
    bus_cmd_t v2b = make_cmd(1, CMD_WRITE, 6, 0, true);
    bus_cmd_t legacy2 = make_cmd(1, CMD_WRITE, 7, 0, false);
    CHECK(bus_pool_submit(&pool, &v2b, BUS_CMD_PRIO_CONTROL) == ESP_OK, "submit v2");
    CHECK(bus_pool_submit(&pool, &legacy2, BUS_CMD_PRIO_CONTROL) == ESP_OK, "submit legacy2");
    /* v2b is the oldest control and is fenced; legacy2 is newer but unfenced.
     * The pool evaluates only the head of the control class => nothing leaves. */
    CHECK(!bus_pool_pick(&pool, 1, false, &burst, &out),
          "a fenced control head blocks a newer unfenced control (per-channel FIFO)");
    CHECK(pool.queued_control == 2, "both controls remain queued");
}

int main(void)
{
    test_capacity_and_reserve();
    test_control_spills_into_sample_area();
    test_channel_fifo_and_priority();
    test_control_burst_fairness();
    test_fence_predicate_and_nonblocking_pick();

    if (g_failures > 0) {
        fprintf(stderr, "\nbus_core_pool_tests: %d FAILURES\n", g_failures);
        return 1;
    }
    puts("bus_core_pool_tests: all tests passed");
    return 0;
}
