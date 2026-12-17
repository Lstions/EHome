#ifndef HOST_TEST_NVS_FLASH_H
#define HOST_TEST_NVS_FLASH_H

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "nvs.h"

/* 见 nvs.h：宿主桩的声明统一放在那里，nvs_flash.h 在 IDF 里也 re-export 它。 */
esp_err_t nvs_flash_init(void);
esp_err_t nvs_flash_erase(void);

#endif
