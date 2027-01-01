/**
 * @file ble_auth_session.c
 * @brief 蓝牙配网会话密钥派生（HKDF/HMAC/AAD）——纯逻辑，宿主可测
 *
 * 只依赖注入的 HMAC-SHA256 回调（设备侧 ble_auth_esp_hmac_sha256，宿主测试用
 * ble_test_crypto.h 独立实现），不 include 任何 IDF/mbedtls 头。
 * 密钥材料（PRK/T/消息缓冲）用完清零，不打印。
 */
#include "ble_auth.h"

#include <string.h>

#define INFO_LEN ((size_t)(sizeof(BLE_AUTH_PROVISION_INFO) - 1u))
#define HMAC_LEN BLE_AUTH_HMAC_FULL_LEN

esp_err_t ble_auth_hkdf_sha256(ble_auth_hmac_sha256_fn hmac, void *hmac_ctx,
                               const uint8_t *salt, size_t salt_len,
                               const uint8_t *ikm, size_t ikm_len,
                               const uint8_t *info, size_t info_len,
                               uint8_t *out, size_t out_len)
{
    if (hmac == NULL || out == NULL || out_len == 0 || out_len > 255u * HMAC_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((ikm == NULL && ikm_len > 0) || (salt == NULL && salt_len > 0) ||
        (info == NULL && info_len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (info_len > BLE_AUTH_HKDF_MAX_INFO) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Extract: PRK = HMAC(salt, ikm)。salt 空时按 RFC 5869 用 HashLen 个零。 */
    uint8_t zero_salt[HMAC_LEN];
    memset(zero_salt, 0, sizeof zero_salt);
    const uint8_t *salt_ptr = (salt != NULL && salt_len > 0) ? salt : zero_salt;
    size_t salt_use = (salt != NULL && salt_len > 0) ? salt_len : sizeof zero_salt;

    uint8_t prk[HMAC_LEN];
    esp_err_t err = hmac(hmac_ctx, salt_ptr, salt_use, ikm, ikm_len, prk);
    memset(zero_salt, 0, sizeof zero_salt);
    if (err != ESP_OK) {
        memset(prk, 0, sizeof prk);
        return err;
    }

    /* Expand: T(i) = HMAC(PRK, T(i-1) || info || i)，只取前 out_len 字节。 */
    uint8_t t[HMAC_LEN];
    uint8_t msg[HMAC_LEN + BLE_AUTH_HKDF_MAX_INFO + 1u];
    size_t t_len = 0;
    size_t done = 0;
    uint8_t counter = 1;
    while (done < out_len) {
        size_t pos = 0;
        if (t_len > 0) {
            memcpy(msg + pos, t, t_len);
            pos += t_len;
        }
        if (info_len > 0) {
            memcpy(msg + pos, info, info_len);
            pos += info_len;
        }
        msg[pos++] = counter;

        uint8_t block[HMAC_LEN];
        err = hmac(hmac_ctx, prk, sizeof prk, msg, pos, block);
        if (err != ESP_OK) {
            memset(t, 0, sizeof t);
            memset(msg, 0, sizeof msg);
            memset(prk, 0, sizeof prk);
            memset(block, 0, sizeof block);
            return err;
        }
        memcpy(t, block, HMAC_LEN);
        memset(block, 0, sizeof block);
        t_len = HMAC_LEN;

        size_t take = out_len - done;
        if (take > HMAC_LEN) take = HMAC_LEN;
        memcpy(out + done, t, take);
        done += take;
        counter++;
    }

    memset(t, 0, sizeof t);
    memset(msg, 0, sizeof msg);
    memset(prk, 0, sizeof prk);
    return ESP_OK;
}

esp_err_t ble_auth_session_hmac_key(ble_auth_hmac_sha256_fn hmac, void *hmac_ctx,
                                    const uint8_t ble_auth_key[BLE_AUTH_KEY_LEN],
                                    const char *node_id,
                                    const uint8_t client_nonce[BLE_AUTH_NONCE_LEN],
                                    const uint8_t server_nonce[BLE_AUTH_NONCE_LEN],
                                    uint8_t out[BLE_AUTH_SESSION_KEY_LEN])
{
    if (hmac == NULL || ble_auth_key == NULL || node_id == NULL ||
        client_nonce == NULL || server_nonce == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t nid_len = strlen(node_id);
    if (nid_len == 0 || nid_len >= BLE_AUTH_NODE_ID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 消息 = INFO || node_id || 0x00 || client_nonce || server_nonce。 */
    uint8_t msg[INFO_LEN + BLE_AUTH_NODE_ID_MAX + 1u +
                2u * BLE_AUTH_NONCE_LEN];
    size_t pos = 0;
    memcpy(msg + pos, BLE_AUTH_PROVISION_INFO, INFO_LEN);
    pos += INFO_LEN;
    memcpy(msg + pos, node_id, nid_len);
    pos += nid_len;
    msg[pos++] = 0x00u;
    memcpy(msg + pos, client_nonce, BLE_AUTH_NONCE_LEN);
    pos += BLE_AUTH_NONCE_LEN;
    memcpy(msg + pos, server_nonce, BLE_AUTH_NONCE_LEN);
    pos += BLE_AUTH_NONCE_LEN;

    uint8_t mac[HMAC_LEN];
    esp_err_t err = hmac(hmac_ctx, ble_auth_key, BLE_AUTH_KEY_LEN, msg, pos, mac);
    memset(msg, 0, sizeof msg);
    if (err != ESP_OK) {
        memset(mac, 0, sizeof mac);
        return err;
    }
    memcpy(out, mac, BLE_AUTH_SESSION_KEY_LEN);
    memset(mac, 0, sizeof mac);
    return ESP_OK;
}

esp_err_t ble_auth_session_hkdf_key(ble_auth_hmac_sha256_fn hmac, void *hmac_ctx,
                                    const uint8_t shared[BLE_AUTH_SHARED_LEN],
                                    const uint8_t client_pub[BLE_AUTH_PUBKEY_LEN],
                                    const uint8_t server_pub[BLE_AUTH_PUBKEY_LEN],
                                    const char *node_id,
                                    uint8_t out[BLE_AUTH_SESSION_KEY_LEN])
{
    if (hmac == NULL || shared == NULL || client_pub == NULL ||
        server_pub == NULL || node_id == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t nid_len = strlen(node_id);
    if (nid_len == 0 || nid_len >= BLE_AUTH_NODE_ID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    /* salt = client_pub || server_pub（65+65 B）。 */
    uint8_t salt[2u * BLE_AUTH_PUBKEY_LEN];
    memcpy(salt, client_pub, BLE_AUTH_PUBKEY_LEN);
    memcpy(salt + BLE_AUTH_PUBKEY_LEN, server_pub, BLE_AUTH_PUBKEY_LEN);

    /* info = "EHOME-BLE-PROVISION-V1" || node_id。 */
    uint8_t info[INFO_LEN + BLE_AUTH_NODE_ID_MAX];
    memcpy(info, BLE_AUTH_PROVISION_INFO, INFO_LEN);
    memcpy(info + INFO_LEN, node_id, nid_len);
    size_t info_len = INFO_LEN + nid_len;

    uint8_t okm[BLE_AUTH_SESSION_KEY_LEN];
    esp_err_t err = ble_auth_hkdf_sha256(hmac, hmac_ctx, salt, sizeof salt,
                                         shared, BLE_AUTH_SHARED_LEN,
                                         info, info_len,
                                         okm, sizeof okm);
    memset(salt, 0, sizeof salt);
    memset(info, 0, sizeof info);
    if (err != ESP_OK) {
        memset(okm, 0, sizeof okm);
        return err;
    }
    memcpy(out, okm, sizeof okm);
    memset(okm, 0, sizeof okm);
    return ESP_OK;
}

void ble_auth_provision_aad(uint32_t request_id,
                            uint8_t out[BLE_AUTH_PROVISION_AAD_LEN])
{
    if (out == NULL) return;
    memcpy(out, BLE_AUTH_PROVISION_INFO, INFO_LEN);
    out[INFO_LEN] = (uint8_t)BLE_AUTH_PROVISION_OPCODE;
    out[INFO_LEN + 1u] = (uint8_t)(request_id & 0xFFu);
    out[INFO_LEN + 2u] = (uint8_t)((request_id >> 8) & 0xFFu);
    out[INFO_LEN + 3u] = (uint8_t)((request_id >> 16) & 0xFFu);
    out[INFO_LEN + 4u] = (uint8_t)((request_id >> 24) & 0xFFu);
}
