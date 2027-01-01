/**
 * @file ble_auth_key.c
 * @brief BLE 鉴权密钥 hex 解析（兼容/测试用纯函数，宿主可测）
 *
 * 生产密钥来自加密 NVS（ble_auth_key_store.c 的 ble_auth_key_load/store/clear），
 * 由蓝牙配网 PROVISION 下发，不再使用构建期 Kconfig 注入；本函数保留供旧测试与
 * 迁移工具使用。空串/非法返回 ESP_ERR_INVALID_ARG，不产生半个密钥，也不打印密钥内容。
 */
#include "ble_auth.h"

#include <string.h>

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

esp_err_t ble_auth_key_parse_hex(const char *hex, uint8_t key_out[BLE_AUTH_KEY_LEN])
{
    if (hex == NULL || key_out == NULL) return ESP_ERR_INVALID_ARG;
    if (strlen(hex) != (size_t)BLE_AUTH_KEY_LEN * 2u) return ESP_ERR_INVALID_ARG;

    uint8_t tmp[BLE_AUTH_KEY_LEN];
    for (size_t i = 0; i < BLE_AUTH_KEY_LEN; i++) {
        int hi = hex_nibble(hex[2u * i]);
        int lo = hex_nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) {
            memset(tmp, 0, sizeof tmp);
            return ESP_ERR_INVALID_ARG;
        }
        tmp[i] = (uint8_t)((hi << 4) | lo);
    }
    memcpy(key_out, tmp, sizeof tmp);
    memset(tmp, 0, sizeof tmp);
    return ESP_OK;
}
