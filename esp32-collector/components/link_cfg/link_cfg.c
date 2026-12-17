/**
 * @file link_cfg.c
 * @brief link_cfg 的 NVS 后端（**IDF 专用**；校验/编解码在 link_cfg_codec.c）
 *
 * 命名空间 link_cfg / 单 key cfg（80 B blob）。选择单独文件而不是混在 codec 里，
 * 是为了让"host 合法性/端口范围/CRC"这些判据留在宿主可测的一侧（D-24 口径）。
 */
#include "link_cfg.h"

#include <string.h>

#include "esp_log.h"
#include "nvs_flash.h"

#define TAG "LINK_CFG"

#define LINK_CFG_NAMESPACE "link_cfg"
#define LINK_CFG_KEY       "cfg"

static link_cfg_source_t s_source = LINK_CFG_SOURCE_DEFAULT;

link_cfg_source_t link_cfg_get_source(void)
{
    return s_source;
}

esp_err_t link_cfg_load(link_cfg_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;

    /* 先拿默认值：任何失败路径都回退到它（方案 §4.4：NVS 不可用时回退编译期
     * 默认值，绝不让"NVS 坏了"变成"链路拒绝启动"）。 */
    esp_err_t err = link_cfg_load_defaults(out);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "编译期默认值非法（host=%s port=%d）: %s",
                 CONFIG_EHOME_DEVICE_LINK_HOST, (int)CONFIG_EHOME_DEVICE_LINK_PORT,
                 esp_err_to_name(err));
        s_source = LINK_CFG_SOURCE_DEFAULT;
        memset(out, 0, sizeof(*out));
        return err;
    }
    s_source = LINK_CFG_SOURCE_DEFAULT;

    nvs_handle_t h;
    err = nvs_open(LINK_CFG_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        /* 命名空间不存在 = 从未配置过。这是**正常**启动路径，用 DEBUG 级别
         * 以免每次上电都刷一条 WARN（而真正的 CRC 损坏才该被看见）。 */
        ESP_LOGD(TAG, "NVS %s 不可用（%s）=> 用编译期默认 %s:%u",
                 LINK_CFG_NAMESPACE, esp_err_to_name(err), out->host, (unsigned)out->port);
        return ESP_OK;
    }

    uint8_t blob[LINK_CFG_BLOB_BYTES];
    size_t len = sizeof(blob);
    err = nvs_get_blob(h, LINK_CFG_KEY, blob, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "NVS 无 %s 覆盖值（%s）=> 用编译期默认 %s:%u",
                 LINK_CFG_KEY, esp_err_to_name(err), out->host, (unsigned)out->port);
        return ESP_OK;
    }

    link_cfg_t cfg;
    err = link_cfg_blob_decode(blob, len, &cfg);
    if (err != ESP_OK) {
        /* 损坏必须**可见**（WARN），但处置仍回退默认值：宁可连默认服务器，
         * 也不要因为一段坏 blob 让设备永久离线。 */
        ESP_LOGW(TAG, "NVS 覆盖值损坏（%s，%u B）=> 回退编译期默认 %s:%u",
                 esp_err_to_name(err), (unsigned)len, out->host, (unsigned)out->port);
        return ESP_OK;
    }

    *out = cfg;
    s_source = LINK_CFG_SOURCE_NVS;
    return ESP_OK;
}

esp_err_t link_cfg_save(const link_cfg_t *cfg)
{
    if (!link_cfg_validate(cfg)) {
        /* 不写非法值：BLE 侧据 ESP_ERR_INVALID_ARG 回 INVALID_PARAM（方案 §6.3）。 */
        ESP_LOGW(TAG, "拒绝保存非法配置（host 必须为 IPv4/域名<=63，port 1..65535）");
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t blob[LINK_CFG_BLOB_BYTES];
    link_cfg_blob_encode(cfg, blob);

    nvs_handle_t h;
    esp_err_t err = nvs_open(LINK_CFG_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(%s) 失败: %s", LINK_CFG_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(h, LINK_CFG_KEY, blob, sizeof(blob));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写入 %s/%s 失败: %s（配置未生效）",
                 LINK_CFG_NAMESPACE, LINK_CFG_KEY, esp_err_to_name(err));
        return err;
    }

    s_source = LINK_CFG_SOURCE_NVS;
    ESP_LOGI(TAG, "已保存连接配置：%s:%u（来源=NVS）", cfg->host, (unsigned)cfg->port);
    return ESP_OK;
}

esp_err_t link_cfg_clear(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(LINK_CFG_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;   /* 没有命名空间 = 已经是默认值 */

    err = nvs_erase_key(h, LINK_CFG_KEY);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    /* NOT_FOUND 表示本来就没有覆盖值 —— 目标状态已达成，如实返回 OK。 */
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) s_source = LINK_CFG_SOURCE_DEFAULT;
    return err;
}