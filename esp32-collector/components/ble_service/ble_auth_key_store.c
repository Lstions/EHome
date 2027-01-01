/**
 * @file ble_auth_key_store.c
 * @brief ble_auth_key 的加密 NVS 存储与纯编解码
 *
 * NVS 命名空间 ble_auth / key key，24 B 单 blob：
 * magic BLEK(4) + ver(1) + len(1) + rsv(2) + key[16]。
 * 不打印/记录密钥内容；失败时清零输出与临时缓冲。
 */
#include "ble_auth.h"

#include <string.h>

#include "esp_log.h"
#include "nvs_flash.h"

#define TAG "BLE_AUTH_KEY"
#define BLE_AUTH_KEY_NAMESPACE "ble_auth"
#define BLE_AUTH_KEY_NVS_KEY   "key"

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void ble_auth_key_blob_encode(const uint8_t key[BLE_AUTH_KEY_LEN],
                              uint8_t out[BLE_AUTH_KEY_BLOB_BYTES])
{
    if (out == NULL) return;
    memset(out, 0, BLE_AUTH_KEY_BLOB_BYTES);
    if (key == NULL) return;

    put_u32le(out + 0, BLE_AUTH_KEY_MAGIC);
    out[4] = (uint8_t)BLE_AUTH_KEY_BLOB_VERSION;
    out[5] = (uint8_t)BLE_AUTH_KEY_LEN;
    /* 6..7 保留为 0 */
    memcpy(out + 8, key, BLE_AUTH_KEY_LEN);
}

esp_err_t ble_auth_key_blob_decode(const uint8_t *blob, size_t len,
                                   uint8_t key_out[BLE_AUTH_KEY_LEN])
{
    if (blob == NULL || key_out == NULL) return ESP_ERR_INVALID_ARG;
    if (len != BLE_AUTH_KEY_BLOB_BYTES) return ESP_ERR_INVALID_SIZE;
    if (get_u32le(blob + 0) != BLE_AUTH_KEY_MAGIC) return ESP_ERR_INVALID_CRC;
    if (blob[4] != (uint8_t)BLE_AUTH_KEY_BLOB_VERSION) return ESP_ERR_INVALID_CRC;
    if (blob[5] != (uint8_t)BLE_AUTH_KEY_LEN) return ESP_ERR_INVALID_CRC;

    memcpy(key_out, blob + 8, BLE_AUTH_KEY_LEN);
    return ESP_OK;
}

esp_err_t ble_auth_key_load(uint8_t key_out[BLE_AUTH_KEY_LEN])
{
    if (key_out == NULL) return ESP_ERR_INVALID_ARG;
    memset(key_out, 0, BLE_AUTH_KEY_LEN);

    nvs_handle_t h;
    esp_err_t err = nvs_open(BLE_AUTH_KEY_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            /* 未配置为正常待配网状态。 */
            ESP_LOGD(TAG, "NVS %s 不存在：尚未配网", BLE_AUTH_KEY_NAMESPACE);
            return ESP_ERR_NOT_FOUND;
        }
        ESP_LOGE(TAG, "nvs_open(%s) 失败: %s", BLE_AUTH_KEY_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    uint8_t blob[BLE_AUTH_KEY_BLOB_BYTES];
    size_t len = sizeof blob;
    err = nvs_get_blob(h, BLE_AUTH_KEY_NVS_KEY, blob, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        memset(blob, 0, sizeof blob);
        if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_ERR_NOT_FOUND;
        ESP_LOGE(TAG, "读取 %s/%s 失败: %s",
                 BLE_AUTH_KEY_NAMESPACE, BLE_AUTH_KEY_NVS_KEY, esp_err_to_name(err));
        return err;
    }

    err = ble_auth_key_blob_decode(blob, len, key_out);
    memset(blob, 0, sizeof blob);
    if (err != ESP_OK) {
        memset(key_out, 0, BLE_AUTH_KEY_LEN);
        ESP_LOGW(TAG, "NVS %s/%s 损坏或版本不符: %s",
                 BLE_AUTH_KEY_NAMESPACE, BLE_AUTH_KEY_NVS_KEY, esp_err_to_name(err));
    }
    return err;
}

esp_err_t ble_auth_key_store(const uint8_t key[BLE_AUTH_KEY_LEN])
{
    if (key == NULL) return ESP_ERR_INVALID_ARG;

    uint8_t blob[BLE_AUTH_KEY_BLOB_BYTES];
    ble_auth_key_blob_encode(key, blob);

    nvs_handle_t h;
    esp_err_t err = nvs_open(BLE_AUTH_KEY_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        memset(blob, 0, sizeof blob);
        ESP_LOGE(TAG, "nvs_open(%s) 失败: %s", BLE_AUTH_KEY_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(h, BLE_AUTH_KEY_NVS_KEY, blob, sizeof blob);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    memset(blob, 0, sizeof blob);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写入 %s/%s 失败: %s",
                 BLE_AUTH_KEY_NAMESPACE, BLE_AUTH_KEY_NVS_KEY, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "BLE 鉴权密钥已写入加密 NVS（不记录密钥内容）");
    return ESP_OK;
}

esp_err_t ble_auth_key_clear(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(BLE_AUTH_KEY_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;   /* 没有命名空间 = 已清空 */
    if (err != ESP_OK) return err;

    err = nvs_erase_key(h, BLE_AUTH_KEY_NVS_KEY);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    return err;
}
