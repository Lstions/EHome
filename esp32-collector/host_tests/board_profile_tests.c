/*
 * board_profile_tests.c -- 编译期档位 + 运行时 Flash/PSRAM 探测宿主测试
 *
 * 编译时注入 s3p-n16 事实（与生成的 fw_identity_block_test.c 一致），用桩模拟
 * esp_flash_get_size / heap_caps_get_total_size；验证如实上报、编译事实暴露、
 * 与运行期探测一致性判定，以及 fw_identity 运行身份块被引用。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "board_profile.h"
#include "fw_identity.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"

static int g_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static uint32_t g_flash_bytes;
static size_t g_psram_bytes;
static int g_flash_calls;

esp_err_t esp_flash_get_size(esp_flash_t *chip, uint32_t *out_size)
{
    (void)chip;
    g_flash_calls++;
    if (out_size == NULL) return ESP_ERR_INVALID_ARG;
    *out_size = g_flash_bytes;
    return ESP_OK;
}

size_t heap_caps_get_total_size(unsigned caps)
{
    return (caps == MALLOC_CAP_SPIRAM) ? g_psram_bytes : 0;
}

void host_test_log_record(char level, const char *tag, const char *format, ...)
{
    (void)level; (void)tag; (void)format;
}

const char *esp_err_to_name(esp_err_t err)
{
    return err == ESP_OK ? "ESP_OK" : "ESP_ERR";
}

int main(void)
{
    g_flash_bytes = 16u * 1024u * 1024u;
    g_psram_bytes = 8u * 1024u * 1024u;

    CHECK(strcmp(board_profile_compile_profile(), "s3p-n16") == 0, "compile profile");
    CHECK(board_profile_chip_id() == 0x0009, "chip_id S3");
    CHECK(board_profile_compile_flash_mb() == 16, "compile flash 16MB");
    CHECK(board_profile_compile_psram() == true, "compile psram true");
    CHECK(board_profile_ota_slot_bytes() == 6815744u, "catalog ota slot bytes");

    board_profile_init();
    board_profile_init();   /* 幂等 */
    CHECK(g_flash_calls == 1, "flash probed once (idempotent init)");
    CHECK(board_profile_runtime_flash_mb() == 16, "runtime flash 16MB");
    CHECK(board_profile_runtime_psram() == true, "runtime psram detected");
    CHECK(board_profile_hardware_matches_compile(), "runtime matches compile");

    fw_device_profile_t dev;
    memset(&dev, 0xAA, sizeof dev);
    board_profile_device(&dev);
    CHECK(strcmp(dev.profile, "s3p-n16") == 0, "device profile");
    CHECK(dev.chip_id == 0x0009 && dev.flash_mb == 16 && dev.psram &&
          dev.ota_slot_bytes == 6815744u, "device facts");

    fw_image_identity_t id;
    CHECK(fw_identity_running_identity(&id), "running identity block parses");
    CHECK(strcmp(id.profile, dev.profile) == 0 && id.chip_id == dev.chip_id &&
          id.flash_mb == dev.flash_mb && id.psram == dev.psram,
          "identity block matches compile facts");

    if (g_failures != 0) {
        printf("board_profile_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("board_profile_tests: ALL PASS\n");
    return 0;
}
