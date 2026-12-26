/**
 * @file ble_auth_key.c
 * @brief 编译期注入的 BLE 鉴权密钥解析（纯逻辑，宿主可测）
 *
 * 密钥来源：构建期 Kconfig `CONFIG_EHOME_DEVICE_BLE_AUTH_KEY_HEX`（32 位 hex =
 * 16 字节）。该值必须与后端该设备的 BLE auth key 一致（后端从现有
 * device_ble_auth_keys API/数据库导出，构建时经仓库外 build defaults 注入）。
 * 默认空串 = 未配置：provider 返回 has_key=false，BLE 鉴权 fail-closed。
 * 这里不读 cert_store / certs 分区 / NVS，也不打印密钥内容。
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
