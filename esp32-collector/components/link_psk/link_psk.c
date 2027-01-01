/**
 * @file link_psk.c
 * @brief link_psk 的加密 NVS 后端（命名空间 link_psk / key psk）
 */
#include "link_psk.h"

#include <string.h>

#include "esp_log.h"
#include "nvs_flash.h"

#define TAG "LINK_PSK"

#define LINK_PSK_NAMESPACE "link_psk"
#define LINK_PSK_NVS_KEY   "psk"

esp_err_t link_psk_load(uint8_t key_out[LINK_PSK_KEY_LEN])
{
    if (key_out == NULL) return ESP_ERR_INVALID_ARG;
    memset(key_out, 0, LINK_PSK_KEY_LEN);

    nvs_handle_t h;
    esp_err_t err = nvs_open(LINK_PSK_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            /* 未配置是正常首启状态（等待蓝牙配网），DEBUG 级别避免刷屏。 */
            ESP_LOGD(TAG, "NVS %s 不存在：尚未配网", LINK_PSK_NAMESPACE);
            return ESP_ERR_NOT_FOUND;
        }
        ESP_LOGE(TAG, "nvs_open(%s) 失败: %s", LINK_PSK_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    uint8_t blob[LINK_PSK_BLOB_BYTES];
    size_t len = sizeof blob;
    err = nvs_get_blob(h, LINK_PSK_NVS_KEY, blob, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        memset(blob, 0, sizeof blob);
        if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_ERR_NOT_FOUND;
        ESP_LOGE(TAG, "读取 %s/%s 失败: %s",
                 LINK_PSK_NAMESPACE, LINK_PSK_NVS_KEY, esp_err_to_name(err));
        return err;
    }

    err = link_psk_blob_decode(blob, len, key_out);
    memset(blob, 0, sizeof blob);
    if (err != ESP_OK) {
        memset(key_out, 0, LINK_PSK_KEY_LEN);
        /* 损坏必须可见：不静默回退成"未配置"，避免链路反复重连。 */
        ESP_LOGW(TAG, "NVS %s/%s 损坏或版本不符: %s",
                 LINK_PSK_NAMESPACE, LINK_PSK_NVS_KEY, esp_err_to_name(err));
    }
    return err;
}

esp_err_t link_psk_store(const uint8_t key[LINK_PSK_KEY_LEN])
{
    if (key == NULL) return ESP_ERR_INVALID_ARG;

    uint8_t blob[LINK_PSK_BLOB_BYTES];
    link_psk_blob_encode(key, blob);

    nvs_handle_t h;
    esp_err_t err = nvs_open(LINK_PSK_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        memset(blob, 0, sizeof blob);
        ESP_LOGE(TAG, "nvs_open(%s) 失败: %s", LINK_PSK_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(h, LINK_PSK_NVS_KEY, blob, sizeof blob);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    memset(blob, 0, sizeof blob);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写入 %s/%s 失败: %s",
                 LINK_PSK_NAMESPACE, LINK_PSK_NVS_KEY, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "设备链路 PSK 已写入加密 NVS（不记录密钥内容）");
    return ESP_OK;
}

esp_err_t link_psk_clear(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(LINK_PSK_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;   /* 没有命名空间 = 已清空 */
    if (err != ESP_OK) return err;

    err = nvs_erase_key(h, LINK_PSK_NVS_KEY);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    return err;
}
