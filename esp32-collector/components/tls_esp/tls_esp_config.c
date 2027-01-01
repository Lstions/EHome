/**
 * @file tls_esp_config.c
 * @brief tls_esp 纯配置判定实现（无 IDF 依赖）
 */
#include "tls_esp_config.h"

#include "tls_guard.h"

bool tls_esp_psk_config_valid(const uint8_t *psk, size_t psk_len, const char *identity)
{
    if (psk == NULL || psk_len != TLS_ESP_PSK_LEN || identity == NULL) return false;
    size_t n = 0;
    for (; identity[n] != '\0'; n++) {
        if (n >= TLS_ESP_PSK_IDENTITY_MAX) return false;
        unsigned char c = (unsigned char)identity[n];
        if (c < 0x21u || c > 0x7eu) return false;
    }
    return n >= 1u;
}

const char *tls_esp_probe_result_name(tls_esp_probe_result_t r)
{
    switch (r) {
    case TLS_ESP_PROBE_OK:           return "OK";
    case TLS_ESP_PROBE_UNREACHABLE:  return "UNREACHABLE";
    case TLS_ESP_PROBE_TLS_FAILED:   return "TLS_FAILED";
    case TLS_ESP_PROBE_LOCAL_CONFIG: return "LOCAL_CONFIG";
    case TLS_ESP_PROBE_OTHER:        return "OTHER";
    default:                         return "UNKNOWN";
    }
}

tls_esp_probe_result_t tls_esp_probe_classify(unsigned last_error,
                                              int esp_tls_code, int cert_flags)
{
    /* 证书 flags（TLS-PSK 探针正常不会出现；出现即按 TLS 层失败）。 */
    if (cert_flags != 0) return TLS_ESP_PROBE_TLS_FAILED;

    switch (last_error) {
    case TLS_ESP_ERR_CANNOT_RESOLVE_HOSTNAME:
    case TLS_ESP_ERR_CANNOT_CREATE_SOCKET:
    case TLS_ESP_ERR_UNSUPPORTED_PROTO_FAM:
    case TLS_ESP_ERR_FAILED_CONNECT_TO_HOST:
    case TLS_ESP_ERR_SOCKET_SETOPT_FAILED:
    case TLS_ESP_ERR_CONNECTION_TIMEOUT:
        return TLS_ESP_PROBE_UNREACHABLE;

    /* TCP 已连通后发生的错误 → TLS/PSK 失败（server 可达但握手不成功）。 */
    case TLS_ESP_ERR_TCP_CLOSED_FIN:
    case TLS_ESP_ERR_SERVER_HANDSHAKE_TIMEOUT:
    case TLS_ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED:
    case TLS_ESP_ERR_MBEDTLS_SSL_CONF_PSK_FAILED:
        return TLS_ESP_PROBE_TLS_FAILED;

    case TLS_ESP_ERR_SE_FAILED:
        return TLS_ESP_PROBE_LOCAL_CONFIG;

    default:
        break;
    }

    if (esp_tls_code == TLS_MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE ||
        esp_tls_code == TLS_MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE ||
        esp_tls_code == TLS_MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION) {
        return TLS_ESP_PROBE_TLS_FAILED;
    }
    /* mbedtls 码段（0x8010+）：按 TLS 层失败处理。 */
    if (last_error >= TLS_ESP_ERR_MBEDTLS_FIRST) return TLS_ESP_PROBE_TLS_FAILED;
    /* 其它网络码段内的未知码：按不可达处理。 */
    if (last_error >= TLS_ESP_ERR_NET_FIRST && last_error <= TLS_ESP_ERR_NET_LAST) {
        return TLS_ESP_PROBE_UNREACHABLE;
    }
    return TLS_ESP_PROBE_OTHER;
}
