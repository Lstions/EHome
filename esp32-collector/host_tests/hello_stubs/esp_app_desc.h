#ifndef HELLO_HOST_ESP_APP_DESC_H
#define HELLO_HOST_ESP_APP_DESC_H
#include <stdint.h>
/* Host stub mirroring the two fields hello_builder.c reads. */
typedef struct {
    char version[32];
    char project_name[32];
    uint8_t app_elf_sha256[32];
} esp_app_desc_t;
const esp_app_desc_t *esp_app_get_description(void);
#endif
