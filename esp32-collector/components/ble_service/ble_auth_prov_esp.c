/**
 * @file ble_auth_prov_esp.c
 * @brief 未配置态蓝牙配网密码学原语（PSA API：ECDH P-256 + AES-256-GCM）
 *
 * Mbed TLS 4.1.1 的公共头不再提供 ecdh.h/hkdf.h/gcm.h/ecp.h，且 PSA 已启用
 * PSA_WANT_ALG_ECDH / PSA_WANT_ALG_GCM / PSA_WANT_ECC_SECP_R1_256，因此设备侧
 * 统一走 PSA API；HKDF/HMAC/AAD 的纯派生在 ble_auth_session.c（宿主可测）。
 *
 * 本文件只做 PSA 调用胶水，不缓存密钥：每次 KEY_EXCHANGE 生成新的临时密钥对，
 * 用完即销毁；ECdh shared/中间密钥材料全部清零。禁止弱符号兜底。
 */
#include "ble_auth.h"

#include <string.h>

#include "esp_err.h"
#include "psa/crypto.h"

static esp_err_t map_psa_status(psa_status_t st)
{
    switch (st) {
    case PSA_SUCCESS:                 return ESP_OK;
    case PSA_ERROR_INVALID_SIGNATURE: return ESP_ERR_INVALID_CRC; /* GCM tag 校验失败 */
    case PSA_ERROR_INVALID_ARGUMENT:  return ESP_ERR_INVALID_ARG;
    case PSA_ERROR_BUFFER_TOO_SMALL:  return ESP_ERR_INVALID_SIZE;
    case PSA_ERROR_INSUFFICIENT_MEMORY: return ESP_ERR_NO_MEM;
    case PSA_ERROR_NOT_SUPPORTED:     return ESP_ERR_NOT_SUPPORTED;
    default:                          return ESP_ERR_INVALID_MAC; /* crypto_fail */
    }
}

static void secure_zero(void *p, size_t n)
{
    if (p != NULL && n > 0) {
        volatile uint8_t *v = (volatile uint8_t *)p;
        while (n-- > 0) *v++ = 0;
    }
}

esp_err_t ble_auth_esp_ecdh_session(const uint8_t client_pub[BLE_AUTH_PUBKEY_LEN],
                                    const char *node_id,
                                    uint8_t server_pub[BLE_AUTH_PUBKEY_LEN],
                                    uint8_t k_sess_out[BLE_AUTH_SESSION_KEY_LEN])
{
    if (client_pub == NULL || node_id == NULL || server_pub == NULL ||
        k_sess_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(server_pub, 0, BLE_AUTH_PUBKEY_LEN);
    memset(k_sess_out, 0, BLE_AUTH_SESSION_KEY_LEN);

    psa_status_t pst = psa_crypto_init();
    if (pst != PSA_SUCCESS) {
        return map_psa_status(pst);
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDH);

    mbedtls_svc_key_id_t priv = MBEDTLS_SVC_KEY_ID_INIT;
    pst = psa_generate_key(&attr, &priv);
    psa_reset_key_attributes(&attr);
    if (pst != PSA_SUCCESS) {
        return map_psa_status(pst);
    }

    esp_err_t err = ESP_OK;

    /* 导出服务端 65 B 未压缩公钥（0x04 || X || Y）。 */
    uint8_t pub_tmp[BLE_AUTH_PUBKEY_LEN];
    size_t pub_len = 0;
    pst = psa_export_public_key(priv, pub_tmp, sizeof pub_tmp, &pub_len);
    if (pst != PSA_SUCCESS || pub_len != BLE_AUTH_PUBKEY_LEN) {
        err = (pst != PSA_SUCCESS) ? map_psa_status(pst) : ESP_ERR_INVALID_MAC;
        goto cleanup;
    }

    /* ECDH shared secret（P-256 → 32 B）。 */
    uint8_t shared[BLE_AUTH_SHARED_LEN];
    size_t shared_len = 0;
    pst = psa_raw_key_agreement(PSA_ALG_ECDH, priv, client_pub, BLE_AUTH_PUBKEY_LEN,
                                shared, sizeof shared, &shared_len);
    if (pst != PSA_SUCCESS || shared_len != BLE_AUTH_SHARED_LEN) {
        secure_zero(shared, sizeof shared);
        err = (pst != PSA_SUCCESS) ? map_psa_status(pst) : ESP_ERR_INVALID_MAC;
        goto cleanup;
    }

    /* K_sess = HKDF-SHA256(salt=client_pub||server_pub, ikm=shared,
     *                     info="EHOME-BLE-PROVISION-V1"||node_id, L=32)。 */
    err = ble_auth_session_hkdf_key(ble_auth_esp_hmac_sha256, NULL, shared,
                                    client_pub, pub_tmp, node_id, k_sess_out);
    secure_zero(shared, sizeof shared);
    if (err != ESP_OK) {
        goto cleanup;
    }
    memcpy(server_pub, pub_tmp, BLE_AUTH_PUBKEY_LEN);

cleanup:
    psa_destroy_key(priv);
    secure_zero(pub_tmp, sizeof pub_tmp);
    if (err != ESP_OK) {
        memset(server_pub, 0, BLE_AUTH_PUBKEY_LEN);
        memset(k_sess_out, 0, BLE_AUTH_SESSION_KEY_LEN);
    }
    return err;
}

esp_err_t ble_auth_esp_gcm_decrypt(const uint8_t key[BLE_AUTH_SESSION_KEY_LEN],
                                   const uint8_t iv[BLE_AUTH_GCM_IV_LEN],
                                   const uint8_t *aad, size_t aad_len,
                                   const uint8_t *ciphertext, size_t ciphertext_len,
                                   uint8_t *plaintext, size_t plaintext_size,
                                   size_t *plaintext_len)
{
    if (key == NULL || iv == NULL || ciphertext == NULL || plaintext == NULL ||
        plaintext_len == NULL || (aad == NULL && aad_len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ciphertext_len < BLE_AUTH_GCM_TAG_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (plaintext_size < ciphertext_len - BLE_AUTH_GCM_TAG_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }
    *plaintext_len = 0;

    psa_status_t pst = psa_crypto_init();
    if (pst != PSA_SUCCESS) {
        return map_psa_status(pst);
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);

    mbedtls_svc_key_id_t aes_key = MBEDTLS_SVC_KEY_ID_INIT;
    pst = psa_import_key(&attr, key, BLE_AUTH_SESSION_KEY_LEN, &aes_key);
    psa_reset_key_attributes(&attr);
    if (pst != PSA_SUCCESS) {
        return map_psa_status(pst);
    }

    size_t out_len = 0;
    pst = psa_aead_decrypt(aes_key, PSA_ALG_GCM, iv, BLE_AUTH_GCM_IV_LEN,
                           aad, aad_len, ciphertext, ciphertext_len,
                           plaintext, plaintext_size, &out_len);
    psa_destroy_key(aes_key);

    if (pst != PSA_SUCCESS) {
        /* tag 校验失败返回 bad_tag（INVALID_CRC）；其余映射 crypto_fail。 */
        secure_zero(plaintext, plaintext_size);
        return map_psa_status(pst);
    }
    *plaintext_len = out_len;
    return ESP_OK;
}
