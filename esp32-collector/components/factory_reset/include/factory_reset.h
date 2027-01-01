#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Initialize factory reset button monitor.
 * Configures the BOOT button GPIO and records the boot-window start time.
 * No task is created; factory_reset_tick() drives the state machine from the
 * shared housekeeping tick (periph_worker).
 */
void factory_reset_init(void);

/**
 * Non-blocking button state machine; call from the housekeeping tick.
 * @param now_ms monotonic milliseconds, same clock base as factory_reset_init.
 * Samples every 100 ms inside the 10 s boot window (500 ms outside); a hold of
 * 5 s started in the window triggers reset: it atomically claims the single-
 * flight flag, switches LED state and renders one frame immediately, then
 * dispatches erase + 2 s delay + reboot to a temporary task so the caller
 * (periph_worker) returns without blocking. Falls back inline only if that
 * task cannot be created.
 */
void factory_reset_tick(uint32_t now_ms);

/**
 * Check if factory reset is currently in progress.
 */
bool factory_reset_in_progress(void);

/**
 * Trigger factory reset immediately (blocks: erases NVS, waits 2 s, reboots).
 * Kept for the BLE factory-reset path which runs it in a temporary task.
 */
void factory_reset_trigger(void);
