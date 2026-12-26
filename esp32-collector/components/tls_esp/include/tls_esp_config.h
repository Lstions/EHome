/**
 * @file tls_esp_config.h
 * @brief tls_esp 的纯配置判定（IDF 无关，可宿主测试）
 */
#ifndef EHOME_TLS_ESP_CONFIG_H
#define EHOME_TLS_ESP_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 32 字节 PSK（256 bit）；与服务端 PSK 文件/设备构建配置约束一致。 */
#define TLS_ESP_PSK_LEN 32u
/** PSK identity（node_id）最大长度。 */
#define TLS_ESP_PSK_IDENTITY_MAX 64u

/**
 * 判断 TLS 1.3 external PSK 配置是否有效：
 *   psk != NULL && psk_len == 32 && identity 非空且为 1..64 个可打印 ASCII（无空白）。
 * 无效时 tls_esp_connect 按本地配置错误（FATAL）处理，不发起握手。
 */
bool tls_esp_psk_config_valid(const uint8_t *psk, size_t psk_len, const char *identity);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_TLS_ESP_CONFIG_H */
