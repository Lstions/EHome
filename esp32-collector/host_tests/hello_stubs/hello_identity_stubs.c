/* Host stubs for board_profile + esp_app_get_description used by hello_builder.c. */
#include "hello_identity_stubs.h"
#include "esp_app_desc.h"
#include "board_profile.h"
#include <string.h>

static const esp_app_desc_t kDesc = {
    .version = "3.1.0",
    .project_name = "ehome_collector",
    .app_elf_sha256 = {
        0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
        0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF,
        0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7,
        0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF,
    },
};

const esp_app_desc_t *esp_app_get_description(void) { return &kDesc; }
const char *board_profile_compile_profile(void) { return HELLO_STUB_PROFILE; }
uint16_t board_profile_runtime_flash_mb(void) { return HELLO_STUB_FLASH_MB; }
bool board_profile_runtime_psram(void) { return HELLO_STUB_PSRAM != 0; }
void board_profile_init(void) {}
void board_profile_device(fw_device_profile_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    strcpy(out->profile, HELLO_STUB_PROFILE);
    out->chip_id = 9;
    out->flash_mb = HELLO_STUB_FLASH_MB;
    out->psram = HELLO_STUB_PSRAM != 0;
    out->ota_slot_bytes = 6815744u;
}
uint16_t board_profile_compile_flash_mb(void) { return HELLO_STUB_FLASH_MB; }
uint16_t board_profile_chip_id(void) { return 9; }
bool board_profile_compile_psram(void) { return HELLO_STUB_PSRAM != 0; }
uint32_t board_profile_ota_slot_bytes(void) { return 6815744u; }
bool board_profile_hardware_matches_compile(void) { return true; }
