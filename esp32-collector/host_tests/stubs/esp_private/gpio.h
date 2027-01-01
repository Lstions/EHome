#ifndef HOST_TEST_ESP_PRIVATE_GPIO_H
#define HOST_TEST_ESP_PRIVATE_GPIO_H

/* Minimal host-test shim for the IDF private GPIO helper header.  bus_dma.c
 * uses gpio_func_sel()/PIN_FUNC_GPIO for the UART RX pull-up restore path.
 * Those calls are target-only; the host build only needs them to compile and
 * link. */
#include "driver/gpio.h"

#ifndef HOST_TEST_GPIO_NUM_T
#define HOST_TEST_GPIO_NUM_T
typedef int gpio_num_t;
#endif

#ifndef PIN_FUNC_GPIO
#define PIN_FUNC_GPIO 1
#endif

static inline esp_err_t gpio_func_sel(gpio_num_t pin, int func)
{
    (void)pin; (void)func;
    return ESP_OK;
}

#endif
