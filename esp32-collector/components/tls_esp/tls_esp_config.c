/**
 * @file tls_esp_config.c
 * @brief tls_esp 纯配置判定实现（无 IDF 依赖）
 */
#include "tls_esp_config.h"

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
