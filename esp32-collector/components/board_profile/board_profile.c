/**
 * @file board_profile.c
 * @brief 编译期硬件档位常量 + 运行时 Flash/PSRAM 如实探测。
 */
#include "board_profile.h"

#include <string.h>

#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define TAG "BOARD_PROFILE"

#ifndef EHOME_HW_PROFILE
#define EHOME_HW_PROFILE "unknown"
#endif
#ifndef EHOME_BOARD_CHIP_ID
#define EHOME_BOARD_CHIP_ID 0u
#endif
#ifndef EHOME_BOARD_FLASH_MB
#define EHOME_BOARD_FLASH_MB 0u
#endif
#ifndef EHOME_BOARD_PSRAM
#define EHOME_BOARD_PSRAM 0
#endif
#ifndef EHOME_BOARD_OTA_SLOT_BYTES
#define EHOME_BOARD_OTA_SLOT_BYTES 0u
#endif

static bool s_inited;
static uint16_t s_runtime_flash_mb;
static bool s_runtime_psram;

static void copy_profile(char *dst, size_t dst_sz, const char *src)
{
    memset(dst, 0, dst_sz);
    if (src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz) {
        n = dst_sz - 1u;
    }
    memcpy(dst, src, n);
}

void board_profile_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;

    /* 运行时 Flash：esp_flash_get_size 返回字节数；如实换算 MB（不截断/不猜目录档位）。 */
    uint32_t flash_bytes = 0;
    esp_err_t ferr = esp_flash_get_size(NULL, &flash_bytes);
    if (ferr == ESP_OK && flash_bytes > 0u) {
        s_runtime_flash_mb = (uint16_t)(flash_bytes / (1024u * 1024u));
    } else {
        s_runtime_flash_mb = 0u;
        ESP_LOGE(TAG, "esp_flash_get_size failed (%s); runtime flash unknown",
                 esp_err_to_name(ferr));
    }

#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    s_runtime_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0u;
#else
    s_runtime_psram = false;
#endif

    /* 引用同组件的运行期身份块（保持生成数组被链接，并核对编译事实一致性）。 */
    fw_image_identity_t running;
    if (fw_identity_running_identity(&running)) {
        if (strcmp(running.profile, EHOME_HW_PROFILE) != 0 ||
            running.chip_id != (uint16_t)(EHOME_BOARD_CHIP_ID) ||
            running.flash_mb != (uint16_t)(EHOME_BOARD_FLASH_MB) ||
            (running.psram ? 1 : 0) != ((EHOME_BOARD_PSRAM) ? 1 : 0)) {
            ESP_LOGE(TAG,
                     "identity block (%s chip=0x%04x flash=%u psram=%d) != compile facts "
                     "(%s chip=0x%04x flash=%u psram=%d)",
                     running.profile, running.chip_id, running.flash_mb,
                     running.psram ? 1 : 0, EHOME_HW_PROFILE,
                     (unsigned)EHOME_BOARD_CHIP_ID, (unsigned)EHOME_BOARD_FLASH_MB,
                     (EHOME_BOARD_PSRAM) ? 1 : 0);
        }
    } else {
        ESP_LOGE(TAG, "embedded identity block is invalid (generated build artifact)");
    }

    ESP_LOGI(TAG, "compile profile=%s chip=0x%04x flash=%uMB psram=%d slot=%u | "
                  "runtime flash=%uMB psram=%d",
             EHOME_HW_PROFILE, (unsigned)EHOME_BOARD_CHIP_ID,
             (unsigned)EHOME_BOARD_FLASH_MB, (EHOME_BOARD_PSRAM) ? 1 : 0,
             (unsigned)EHOME_BOARD_OTA_SLOT_BYTES,
             (unsigned)s_runtime_flash_mb, s_runtime_psram ? 1 : 0);

    if (!board_profile_hardware_matches_compile()) {
        ESP_LOGE(TAG, "runtime Flash/PSRAM (flash=%uMB psram=%d) does not match compile "
                      "profile %s (flash=%uMB psram=%d): all OTA upgrades will be rejected",
                 (unsigned)s_runtime_flash_mb, s_runtime_psram ? 1 : 0,
                 EHOME_HW_PROFILE, (unsigned)EHOME_BOARD_FLASH_MB,
                 (EHOME_BOARD_PSRAM) ? 1 : 0);
    }
}

const char *board_profile_compile_profile(void)
{
    return EHOME_HW_PROFILE;
}

uint16_t board_profile_chip_id(void)
{
    return (uint16_t)(EHOME_BOARD_CHIP_ID);
}

uint16_t board_profile_compile_flash_mb(void)
{
    return (uint16_t)(EHOME_BOARD_FLASH_MB);
}

bool board_profile_compile_psram(void)
{
    return (EHOME_BOARD_PSRAM) != 0;
}

uint32_t board_profile_ota_slot_bytes(void)
{
    return (uint32_t)(EHOME_BOARD_OTA_SLOT_BYTES);
}

void board_profile_device(fw_device_profile_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    copy_profile(out->profile, sizeof(out->profile), EHOME_HW_PROFILE);
    out->chip_id = (uint16_t)(EHOME_BOARD_CHIP_ID);
    out->flash_mb = (uint16_t)(EHOME_BOARD_FLASH_MB);
    out->psram = (EHOME_BOARD_PSRAM) != 0;
    out->ota_slot_bytes = (uint32_t)(EHOME_BOARD_OTA_SLOT_BYTES);
}

uint16_t board_profile_runtime_flash_mb(void)
{
    if (!s_inited) {
        board_profile_init();
    }
    return s_runtime_flash_mb;
}

bool board_profile_runtime_psram(void)
{
    if (!s_inited) {
        board_profile_init();
    }
    return s_runtime_psram;
}

bool board_profile_hardware_matches_compile(void)
{
    return s_runtime_flash_mb == (uint16_t)(EHOME_BOARD_FLASH_MB) &&
           s_runtime_psram == ((EHOME_BOARD_PSRAM) != 0);
}
