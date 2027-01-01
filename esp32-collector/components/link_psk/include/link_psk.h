/**
 * @file link_psk.h
 * @brief 设备链路 TLS 1.3 external PSK 的加密 NVS 存储（40 B 单 blob）
 *
 * 生产路径：蓝牙配网 PROVISION 校验后写入 NVS 命名空间 link_psk / key psk；
 * 3.0 链路启动时由 device_link_wiring_init() 调 link_psk_load()，读不到/损坏
 * 一律 fail-closed（不发起 TLS 连接）。密钥只在内存短暂使用，日志不打印密钥。
 *
 * 本头文件不依赖 IDF（只 include esp_err.h），宿主测试可直接编译。
 */
#ifndef EHOME_LINK_PSK_H
#define EHOME_LINK_PSK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** PSK 明文长度（与后端 /certs/link-psk.keys 对齐）。 */
#define LINK_PSK_KEY_LEN 32u
/** NVS blob 固定长度：magic(4) + ver(1) + len(1) + rsv(2) + key(32)。 */
#define LINK_PSK_BLOB_BYTES 40u
/** "LPSK" 小端。 */
#define LINK_PSK_MAGIC 0x4B53504Cu
#define LINK_PSK_VERSION 1u

/** 编码（写满 LINK_PSK_BLOB_BYTES；key == NULL 时写全零 blob）。 */
void link_psk_blob_encode(const uint8_t key[LINK_PSK_KEY_LEN],
                          uint8_t out[LINK_PSK_BLOB_BYTES]);

/** 解码并校验 magic/version/len；失败时**不**改写 key_out。 */
esp_err_t link_psk_blob_decode(const uint8_t *blob, size_t len,
                               uint8_t key_out[LINK_PSK_KEY_LEN]);

/**
 * @brief 从加密 NVS 读取 PSK。
 * @return ESP_OK；ESP_ERR_NOT_FOUND（未配置）；ESP_ERR_INVALID_CRC/INVALID_ARG
 *         （blob 损坏/版本非法）；其它为 NVS 错误。失败时 key_out 清零。
 */
esp_err_t link_psk_load(uint8_t key_out[LINK_PSK_KEY_LEN]);

/** 校验后写入加密 NVS（单 blob + commit）。不打印密钥。 */
esp_err_t link_psk_store(const uint8_t key[LINK_PSK_KEY_LEN]);

/** 清除 NVS 中的 PSK；本来不存在时也返回 ESP_OK。 */
esp_err_t link_psk_clear(void);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_LINK_PSK_H */
