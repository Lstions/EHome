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

/** 配网服务器 TLS-PSK 探针失败分类（用于映射 server_unreachable / server_tls_failed）。 */
typedef enum {
    TLS_ESP_PROBE_OK = 0,
    TLS_ESP_PROBE_UNREACHABLE,  /* DNS 解析失败 / socket/TCP 连接失败 / 连接超时 */
    TLS_ESP_PROBE_TLS_FAILED,   /* TLS/PSK 握手失败/被拒绝/握手超时/TCP 握手中关闭 */
    TLS_ESP_PROBE_LOCAL_CONFIG, /* 本地 PSK/identity 配置非法或分配失败等本地问题 */
    TLS_ESP_PROBE_OTHER,        /* 无法归类的其它错误（调用方按服务器 TLS 失败处理） */
} tls_esp_probe_result_t;

const char *tls_esp_probe_result_name(tls_esp_probe_result_t r);

/**
 * @brief 把 esp_tls 失败三样（last_error/esp_tls_code/cert_flags）归约为探针失败分类。
 *
 * 判据：DNS/socket/TCP 连接失败/连接超时 → UNREACHABLE；
 *       证书 flags、TLS/PSK 握手失败、对端 alert、握手超时、TCP 在握手中关闭、
 *       mbedtls 层错误 → TLS_FAILED；SE/config/alloc 类 → LOCAL_CONFIG/OTHER。
 */
tls_esp_probe_result_t tls_esp_probe_classify(unsigned last_error,
                                              int esp_tls_code, int cert_flags);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_TLS_ESP_CONFIG_H */
