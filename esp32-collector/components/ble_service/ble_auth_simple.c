/**
 * @file ble_auth_simple.c
 * @brief 首期鉴权实现：16 B 双向 HMAC-SHA256 握手（方案 §6.2 第 3 条）。
 *
 * 为什么不需要 PIN/按键/二维码/SMP：设备在**物理近场**（BLE 约 10 m）暴露管理面，
 * 而密钥存在设备加密 NVS（ble_auth/key，由蓝牙配网 PROVISION 下发），
 * 攻击者要执行管理命令必须同时拿到网络侧登录态与近场射频（连设备）。
 * 方案 §10.2 明确首期不做系统配对，§8 的风险缓解是「抽象接口隔离 + 每设备密钥 +
 * 除握手外全部命令认证后执行」—— 本文件就是这三点的实现。
 *
 * ## 实现要点（每一条都由 ble_auth_tests.c 锁定）
 * 1. **nonce 一次性**：`begin()` 生成 device_nonce；`verify_client()` 无论成功失败
 *    都消费掉 nonce。失败后必须重新 HELLO ⇒ 攻击者无法在固定 nonce 上做在线
 *    猜测累加（每次猜测都要新的 HELLO，且每次只允许 1 次 PROOF）。
 * 2. **方向绑定**：client_proof 用 `Nc||Nd`，server_proof 用 `Nd||Nc`。
 *    两个方向的 MAC 输入不同 ⇒ 不能把客户端证明原样回放给客户端。
 * 3. **恒定时比较**：proof 比较必须是常数时间（`ct_equal`），避免按字节提前返回
 *    泄露前缀匹配长度。
 * 4. **失败关闭**：无密钥（provider 返回 has_key=false）或 provider 缺失 ⇒
 *    `ESP_ERR_INVALID_STATE`，绝不返回 OK。
 * 5. **密钥不缓存**：每次握手前重新向 provider 取，轮换后即时生效；用完立刻清零。
 */

#include "ble_auth.h"

#include <stdlib.h>
#include <string.h>

#define TAG_LEN (sizeof(BLE_AUTH_DOMAIN_TAG) - 1u)  /* 不含结尾 NUL */

typedef struct {
    ble_auth_simple_cfg_t cfg;                 /* 复制一份；node_id 指向本结构内缓冲 */
    char     node_id[BLE_AUTH_NODE_ID_MAX];
    uint8_t  client_nonce[BLE_AUTH_NONCE_LEN];
    uint8_t  server_nonce[BLE_AUTH_NONCE_LEN];
    bool     handshake_open;                   /* begin() 之后、verify 之前 */
    bool     authenticated;
    /* 已认证态配网会话密钥 K_sess（verify 成功时派生；reset/deinit 清零）。 */
    uint8_t  session_key[BLE_AUTH_SESSION_KEY_LEN];
    bool     has_session_key;
} ble_auth_simple_t;

/* === 内部工具 === */

/** 常数时间比较（不看数据，只看是否全等）。 */
static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/** 从 provider 取每设备密钥。失败/无密钥都返回错误（fail closed）。 */
static esp_err_t load_key(ble_auth_simple_t *s, uint8_t key_out[BLE_AUTH_KEY_LEN])
{
    if (s->cfg.key_provider == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    bool has_key = false;
    esp_err_t err = s->cfg.key_provider(s->cfg.key_provider_ctx, key_out, &has_key);
    if (err != ESP_OK) {
        return err;
    }
    if (!has_key) {
        return ESP_ERR_INVALID_STATE;  /* 设备未完成产线/恢复流程：拒绝，不放行 */
    }
    return ESP_OK;
}

/**
 * @brief 计算一个方向的 proof（取 HMAC 前 16 B）。
 *
 * 输入 = TAG || node_id || first_nonce || second_nonce。
 * 客户端方向 first=client / second=device；服务端方向相反。
 */
static esp_err_t compute_proof(ble_auth_simple_t *s, const uint8_t key[BLE_AUTH_KEY_LEN],
                               const uint8_t *first, size_t first_len,
                               const uint8_t *second, size_t second_len,
                               uint8_t out[BLE_AUTH_PROOF_LEN])
{
    if (s->cfg.hmac == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 89 B 定长栈缓冲：门禁 -Wframe-larger-than=1024 之内。 */
    uint8_t msg[TAG_LEN + BLE_AUTH_NODE_ID_MAX + 2 * BLE_AUTH_NONCE_LEN];
    size_t  pos = 0;

    memcpy(&msg[pos], BLE_AUTH_DOMAIN_TAG, TAG_LEN);
    pos += TAG_LEN;
    size_t nid_len = strlen(s->cfg.node_id);
    memcpy(&msg[pos], s->cfg.node_id, nid_len);
    pos += nid_len;
    memcpy(&msg[pos], first, first_len);
    pos += first_len;
    memcpy(&msg[pos], second, second_len);
    pos += second_len;

    uint8_t mac[BLE_AUTH_HMAC_FULL_LEN];
    esp_err_t err = s->cfg.hmac(s->cfg.hmac_ctx, key, BLE_AUTH_KEY_LEN, msg, pos, mac);
    if (err != ESP_OK) {
        memset(mac, 0, sizeof mac);
        memset(msg, 0, sizeof msg);
        return err;
    }

    memcpy(out, mac, BLE_AUTH_PROOF_LEN);
    memset(mac, 0, sizeof mac);
    memset(msg, 0, sizeof msg);
    return ESP_OK;
}

static void simple_reset_state(ble_auth_simple_t *s)
{
    memset(s->client_nonce, 0, sizeof s->client_nonce);
    memset(s->server_nonce, 0, sizeof s->server_nonce);
    memset(s->session_key, 0, sizeof s->session_key);
    s->has_session_key = false;
    s->handshake_open = false;
    s->authenticated = false;
}

/* === ble_auth_ops_t 实现 === */

static esp_err_t simple_begin(void *ctx, const uint8_t *client_nonce, size_t client_len,
                              uint8_t *server_nonce, size_t *server_len)
{
    ble_auth_simple_t *s = (ble_auth_simple_t *)ctx;
    if (s == NULL || client_nonce == NULL || server_nonce == NULL || server_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (client_len != BLE_AUTH_NONCE_LEN || *server_len < BLE_AUTH_NONCE_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s->cfg.random == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 先验密钥可用性：产线未写 key 时在 HELLO 阶段就拒绝，
     * 而不是让 App 拿到 device_nonce、发完 PROOF 才发现设备没有密钥。 */
    uint8_t key[BLE_AUTH_KEY_LEN];
    esp_err_t err = load_key(s, key);
    memset(key, 0, sizeof key);
    if (err != ESP_OK) {
        simple_reset_state(s);
        return err;
    }

    /* 重新握手 = 丢掉上一轮 nonce（防「旧 nonce + 新 HELLO」混用）。 */
    simple_reset_state(s);
    s->cfg.random(s->cfg.random_ctx, s->server_nonce, BLE_AUTH_NONCE_LEN);
    memcpy(s->client_nonce, client_nonce, BLE_AUTH_NONCE_LEN);
    s->handshake_open = true;

    memcpy(server_nonce, s->server_nonce, BLE_AUTH_NONCE_LEN);
    *server_len = BLE_AUTH_NONCE_LEN;
    return ESP_OK;
}

static esp_err_t simple_verify_client(void *ctx, const uint8_t *client_proof,
                                      size_t proof_len, uint8_t *server_proof,
                                      size_t *server_proof_len)
{
    ble_auth_simple_t *s = (ble_auth_simple_t *)ctx;
    if (s == NULL || client_proof == NULL || server_proof == NULL ||
        server_proof_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 没有打开的握手 ⇒ 必须先 HELLO（也挡住「直接 PROOF 猜密钥」）。 */
    if (!s->handshake_open) {
        return ESP_ERR_INVALID_STATE;
    }
    if (proof_len != BLE_AUTH_PROOF_LEN || *server_proof_len < BLE_AUTH_PROOF_LEN) {
        simple_reset_state(s);
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t key[BLE_AUTH_KEY_LEN];
    esp_err_t err = load_key(s, key);
    if (err != ESP_OK) {
        simple_reset_state(s);
        return err;
    }

    uint8_t expect[BLE_AUTH_PROOF_LEN];
    err = compute_proof(s, key, s->client_nonce, BLE_AUTH_NONCE_LEN,
                        s->server_nonce, BLE_AUTH_NONCE_LEN, expect);
    if (err != ESP_OK) {
        memset(key, 0, sizeof key);
        simple_reset_state(s);
        return err;
    }

    if (!ct_equal(expect, client_proof, BLE_AUTH_PROOF_LEN)) {
        /* 密钥不对或 proof 伪造：直接关掉本轮握手（nonce 一次性）。 */
        memset(key, 0, sizeof key);
        memset(expect, 0, sizeof expect);
        simple_reset_state(s);
        return ESP_ERR_INVALID_ARG;
    }
    memset(expect, 0, sizeof expect);

    /* 服务端证明：nonce 顺序相反，证明「设备也持有同一密钥」。 */
    err = compute_proof(s, key, s->server_nonce, BLE_AUTH_NONCE_LEN,
                        s->client_nonce, BLE_AUTH_NONCE_LEN, server_proof);
    if (err != ESP_OK) {
        memset(key, 0, sizeof key);
        simple_reset_state(s);
        return err;
    }

    /* 已认证态配网会话密钥：
     * HMAC-SHA256(ble_auth_key, INFO || node_id || 0x00 || client_nonce || server_nonce)。
     * 必须在清 nonce 之前派生；失败按握手失败处理（不留下半个会话）。 */
    err = ble_auth_session_hmac_key(s->cfg.hmac, s->cfg.hmac_ctx, key,
                                    s->cfg.node_id, s->client_nonce,
                                    s->server_nonce, s->session_key);
    memset(key, 0, sizeof key);
    if (err != ESP_OK) {
        simple_reset_state(s);
        return err;
    }
    s->has_session_key = true;

    *server_proof_len = BLE_AUTH_PROOF_LEN;
    s->authenticated = true;
    /* 握手完成：nonce 与 handshake_open 一并作废（重放同一 PROOF 无效）。 */
    memset(s->client_nonce, 0, sizeof s->client_nonce);
    memset(s->server_nonce, 0, sizeof s->server_nonce);
    s->handshake_open = false;
    return ESP_OK;
}

static bool simple_is_authenticated(const void *ctx)
{
    const ble_auth_simple_t *s = (const ble_auth_simple_t *)ctx;
    return s != NULL && s->authenticated;
}

static void simple_reset(void *ctx)
{
    ble_auth_simple_t *s = (ble_auth_simple_t *)ctx;
    if (s == NULL) {
        return;
    }
    simple_reset_state(s);
}

static esp_err_t simple_get_session_key(void *ctx,
                                        uint8_t key_out[BLE_AUTH_SESSION_KEY_LEN])
{
    const ble_auth_simple_t *s = (const ble_auth_simple_t *)ctx;
    if (s == NULL || key_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s->authenticated || !s->has_session_key) {
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(key_out, s->session_key, BLE_AUTH_SESSION_KEY_LEN);
    return ESP_OK;
}

static void simple_deinit(void *ctx)
{
    ble_auth_simple_t *s = (ble_auth_simple_t *)ctx;
    if (s == NULL) {
        return;
    }
    /* 擦除密钥派生中间态（nonce/session_key 属于敏感材料）。 */
    simple_reset_state(s);
    memset(s, 0, sizeof *s);
}

static const ble_auth_ops_t s_simple_ops = {
    .begin = simple_begin,
    .verify_client = simple_verify_client,
    .is_authenticated = simple_is_authenticated,
    .reset = simple_reset,
    .deinit = simple_deinit,
    .session_key = simple_get_session_key,
};

/* === 构造/销毁 === */

ble_auth_t *ble_auth_simple_create(const ble_auth_simple_cfg_t *cfg)
{
    if (cfg == NULL || cfg->node_id == NULL || cfg->key_provider == NULL ||
        cfg->hmac == NULL || cfg->random == NULL) {
        return NULL;
    }
    size_t nid_len = strlen(cfg->node_id);
    if (nid_len == 0 || nid_len >= BLE_AUTH_NODE_ID_MAX) {
        return NULL;  /* node_id 是 HMAC 输入的一部分，缺失/超长都不允许 */
    }

    ble_auth_simple_t *s = (ble_auth_simple_t *)calloc(1, sizeof *s);
    if (s == NULL) {
        return NULL;
    }
    s->cfg = *cfg;
    memcpy(s->node_id, cfg->node_id, nid_len + 1);
    s->cfg.node_id = s->node_id;  /* 指向自身副本：调用方的字符串可以释放 */

    ble_auth_t *auth = (ble_auth_t *)calloc(1, sizeof *auth);
    if (auth == NULL) {
        memset(s, 0, sizeof *s);
        free(s);
        return NULL;
    }
    auth->ops = &s_simple_ops;
    auth->ctx = s;
    return auth;
}

void ble_auth_simple_destroy(ble_auth_t *auth)
{
    if (auth == NULL) {
        return;
    }
    if (auth->ops != NULL && auth->ops->deinit != NULL) {
        auth->ops->deinit(auth->ctx);
    }
    free(auth->ctx);
    auth->ctx = NULL;
    auth->ops = NULL;
    free(auth);
}
