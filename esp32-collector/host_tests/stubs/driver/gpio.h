#ifndef HOST_TEST_DRIVER_GPIO_H
#define HOST_TEST_DRIVER_GPIO_H

#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint64_t pin_bit_mask;
    int mode;
    int pull_up_en;
    int pull_down_en;
    int intr_type;
} gpio_config_t;

enum {
    GPIO_MODE_INPUT = 1,
    GPIO_MODE_OUTPUT = 2,
    GPIO_PULLUP_DISABLE = 0,
    GPIO_PULLUP_ENABLE = 1,
    GPIO_PULLDOWN_DISABLE = 0,
    GPIO_PULLDOWN_ENABLE = 1,
    GPIO_INTR_DISABLE = 0,
};

esp_err_t gpio_config(const gpio_config_t *config);
esp_err_t gpio_set_level(int pin, int level);
int gpio_get_level(int pin);
esp_err_t gpio_reset_pin(int pin);
esp_err_t gpio_pullup_en(int pin);
esp_err_t gpio_pullup_dis(int pin);
esp_err_t gpio_pulldown_dis(int pin);

#ifdef CONFIG_IDF_TARGET_ESP32S3
#define GPIO_IS_VALID_GPIO(pin) ((pin) >= 0 && (pin) <= 48)
#else
#define GPIO_IS_VALID_GPIO(pin) ((pin) >= 0 && (pin) <= 30)
#endif

#endif
