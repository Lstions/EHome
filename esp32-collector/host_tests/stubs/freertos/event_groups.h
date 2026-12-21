#ifndef FREERTOS_EVENT_GROUPS_H
#define FREERTOS_EVENT_GROUPS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"

typedef uint32_t EventBits_t;
typedef void *EventGroupHandle_t;

/* Optional host-test controls for the static event-group implementation. */
static __attribute__((unused)) EventBits_t host_event_group_bits;
static __attribute__((unused)) bool host_event_group_use_bits;
typedef EventBits_t (*host_event_group_wait_fn)(EventGroupHandle_t group,
                                                EventBits_t bits,
                                                int clear_on_exit,
                                                int wait_for_all,
                                                TickType_t wait_ticks);
static __attribute__((unused)) host_event_group_wait_fn host_event_group_wait_hook;

#ifndef pdMS_TO_TICKS
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms))
#endif
#define portMAX_DELAY 0xffffffffu
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0

typedef int BaseType_t;

static inline EventGroupHandle_t xEventGroupCreate(void) { return (EventGroupHandle_t)1; }
static inline EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *storage)
{
    return storage ? (EventGroupHandle_t)storage : NULL;
}
static inline void vEventGroupDelete(EventGroupHandle_t eg) { (void)eg; }
static inline EventBits_t xEventGroupSetBits(EventGroupHandle_t eg, const EventBits_t bits)
{
    (void)eg;
    host_event_group_bits |= bits;
    return bits;
}
static inline EventBits_t xEventGroupClearBits(EventGroupHandle_t eg, const EventBits_t bits)
{
    (void)eg;
    host_event_group_bits &= ~bits;
    return 0;
}
static inline EventBits_t xEventGroupWaitBits(EventGroupHandle_t eg,
                                              const EventBits_t bits, int clearOnExit,
                                              int waitForAll, TickType_t ticks)
{
    if (host_event_group_wait_hook) {
        EventBits_t result = host_event_group_wait_hook(eg, bits, clearOnExit,
                                                        waitForAll, ticks);
        if (clearOnExit) host_event_group_bits &= ~bits;
        return result;
    }
    if (host_event_group_use_bits) return host_event_group_bits & bits;
    (void)eg; (void)bits; (void)clearOnExit; (void)waitForAll; (void)ticks;
    return 0xffffffffu;
}

#endif /* FREERTOS_EVENT_GROUPS_H */
