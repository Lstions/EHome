/**
 * @file ble_auth_esp.c
 * @brief 设备侧 provider：HMAC-SHA256（mbedtls）与随机数（esp_fill_random）。
 *
 * ## 为什么不是 `mbedtls_md_hmac()`
 * IDF 6.1.1 带的是 Mbed TLS 4.1.1：MD 模块的 HMAC 一把梭接口在 4.x 已降级为
 * 「TF-PSA-Crypto extras」，且 `mbedtls_md_hmac()` 的声明被
 * `MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS` 门控 —— 用它对配置很敏感（这个宏一关，
 * 编译期就没声明；链接期才炸）。本仓 `components/ota/ota.c` 已经在用
 * `mbedtls/private/sha256.h` 的 SHA-256 流式接口（同一份 IDF 配置下确定可用）。
 * ⇒ 这里用两个 SHA-256 拼出标准的 HMAC 构造（RFC 2104：H((K⊕opad)||H((K⊕ipad)||m))）。
 * 该构造的正确性由 `host_tests/ble_auth_tests.c` 用 RFC 4231 向量 + Python `hmac`
 * 独立实现交叉验证（不是自己比自己）。
 *
 * ## 为什么 `ble_auth_key` 不在这里
 * 密钥由 main.c 的 provider 从编译期配置
 * `CONFIG_EHOME_DEVICE_BLE_AUTH_KEY_HEX` 提供（见 ble_auth_key.c）。
 * 本文件**只做密码学原语**，不持有、不缓存密钥材料。
 */

#include "ble_auth.h"

#include <string.h>

#include "esp_random.h"

/* Mbed TLS 4.x：`mbedtls_sha256_*` 在 private/sha256.h 里被
 * `#if defined(MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS)` 门控。ota.c 用同样方式
 * 在 include 前显式打开（仅定义 MBEDTLS_ALLOW_PRIVATE_ACCESS 不够：
 * sha256.h 先 include private_access.h，再 include build_info.h/esp_config.h）。 */
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"

/** HMAC 的块长（SHA-256 固定 64 B）。 */
#define HMAC_BLOCK_LEN 64

/** 两段拼接的 SHA-256：H(a || b)（b 可为空）。 */
static void sha256_concat(const uint8_t *a, size_t a_len,
                          const uint8_t *b, size_t b_len,
                          uint8_t out[BLE_AUTH_HMAC_FULL_LEN])
{
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, a, a_len);
    if (b != NULL && b_len > 0) {
        mbedtls_sha256_update(&ctx, b, b_len);
    }
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

esp_err_t ble_auth_esp_hmac_sha256(void *ctx, const uint8_t *key, size_t key_len,
                                   const uint8_t *msg, size_t msg_len,
                                   uint8_t out[BLE_AUTH_HMAC_FULL_LEN])
{
    (void)ctx;
    if (out == NULL || (msg == NULL && msg_len > 0) || (key == NULL && key_len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t k[HMAC_BLOCK_LEN];
    uint8_t ipad[HMAC_BLOCK_LEN];
    uint8_t opad[HMAC_BLOCK_LEN];
    uint8_t inner[BLE_AUTH_HMAC_FULL_LEN];

    memset(k, 0, sizeof k);
    if (key_len > HMAC_BLOCK_LEN) {
        /* 密钥比块长时先哈希（RFC 2104 §2）。 */
        sha256_concat(key, key_len, NULL, 0, k);
    } else if (key_len > 0) {
        memcpy(k, key, key_len);
    }
    for (size_t i = 0; i < HMAC_BLOCK_LEN; i++) {
        ipad[i] = (uint8_t)(k[i] ^ 0x36);
        opad[i] = (uint8_t)(k[i] ^ 0x5c);
    }

    sha256_concat(ipad, sizeof ipad, msg, msg_len, inner);
    sha256_concat(opad, sizeof opad, inner, sizeof inner, out);

    /* 中间态清零：k/ipad/opad/inner 都是密钥派生材料。 */
    memset(k, 0, sizeof k);
    memset(ipad, 0, sizeof ipad);
    memset(opad, 0, sizeof opad);
    memset(inner, 0, sizeof inner);
    return ESP_OK;
}

void ble_auth_esp_random(void *ctx, uint8_t *buf, size_t len)
{
    (void)ctx;
    if (buf == NULL || len == 0) {
        return;
    }
    /* 硬件 RNG：device_nonce 必须不可预测，否则 client_proof 可被离线枚举。 */
    esp_fill_random(buf, len);
}
