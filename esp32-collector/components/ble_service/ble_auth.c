/**
 * @file ble_auth.c
 * @brief 鉴权抽象层的通用入口：只做参数校验 + 转发给 `ble_auth_ops_t`。
 *
 * 为什么单独一个文件而不是把转发写成头文件里的 static inline：
 *   - 本仓的宿主测试覆盖率门禁（check_host_coverage.py）按**生产 .c 是否进宿主
 *     测试**计数；转发逻辑虽然小，但它是「实现未安装时是否放行」的唯一闸门，
 *     值得被真正编译、真正跑到（ble_auth_tests.c 覆盖 NULL ops / 未实现实现）。
 *   - 头文件 inline 会让「ops == NULL 就返回 OK」这类错误无法被测试发现。
 */

#include "ble_auth.h"

#include <string.h>

esp_err_t ble_auth_begin(ble_auth_t *auth, const uint8_t *client_nonce, size_t client_len,
                         uint8_t *server_nonce, size_t *server_nonce_len)
{
    if (auth == NULL || auth->ops == NULL || auth->ops->begin == NULL) {
        /* 未安装实现 ⇒ 拒绝。不返回 ESP_OK：所有命令都靠这个结果决定是否放行。 */
        return ESP_ERR_INVALID_STATE;
    }
    return auth->ops->begin(auth->ctx, client_nonce, client_len, server_nonce,
                            server_nonce_len);
}

esp_err_t ble_auth_verify_client(ble_auth_t *auth, const uint8_t *client_proof,
                                 size_t proof_len, uint8_t *server_proof,
                                 size_t *server_proof_len)
{
    if (auth == NULL || auth->ops == NULL || auth->ops->verify_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return auth->ops->verify_client(auth->ctx, client_proof, proof_len, server_proof,
                                    server_proof_len);
}

bool ble_auth_is_authenticated(const ble_auth_t *auth)
{
    if (auth == NULL || auth->ops == NULL || auth->ops->is_authenticated == NULL) {
        return false;  /* 未安装实现 ⇒ 未认证（fail closed） */
    }
    return auth->ops->is_authenticated(auth->ctx);
}

void ble_auth_reset(ble_auth_t *auth)
{
    if (auth == NULL || auth->ops == NULL || auth->ops->reset == NULL) {
        return;
    }
    auth->ops->reset(auth->ctx);
}

esp_err_t ble_auth_get_session_key(ble_auth_t *auth,
                                   uint8_t key_out[BLE_AUTH_SESSION_KEY_LEN])
{
    if (key_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (auth == NULL || auth->ops == NULL || auth->ops->session_key == NULL) {
        /* 实现未提供会话密钥能力 ⇒ 拒绝（不会返回全零"密钥"）。 */
        return ESP_ERR_INVALID_STATE;
    }
    return auth->ops->session_key(auth->ctx, key_out);
}
