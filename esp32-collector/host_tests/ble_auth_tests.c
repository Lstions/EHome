/* ble_auth_tests.c —— BLE 本地管理鉴权的**握手语义**（方案 v0.2 §6.2 / §9.3）
 *
 * 被测对象：components/ble_service/ble_auth.c + ble_auth_simple.c
 * （ble_auth_esp.c 只在设备侧编译 —— 它 include mbedtls；密码学原语的正确性
 *  由本文件里独立的 SHA-256/HMAC 实现 + RFC 4231 向量交叉验证）。
 *
 * 为什么这些断言值得写（每条都对应一种「看起来能用、实际被攻破」的失败）：
 *   1. nonce 一次性 —— 否则攻击者可以拿同一 device_nonce 反复试 key（离线/在线
 *      都成立），密钥强度退化成「能试多少次」。
 *   2. 方向绑定（Nc||Nd vs Nd||Nc）—— 否则把客户端证明原样回放给客户端就能
 *      伪装成设备（App 会认为「设备确实持有密钥」）。
 *   3. 失败即关握手 —— 否则「错一次不影响后续」会让在线猜测无成本。
 *   4. 无密钥/缺 provider 必须**拒绝**（fail closed）—— 静默放行会让一台没写
 *      密钥的设备在近场完全敞开，而且没有任何日志。
 *   5. node_id 参与 MAC —— 否则同一密钥的批量设备可互换（一个设备证书能管一片）。
 *
 * 跨语言锚点：下面 kVecClientProof16 / kVecServerProof16 由 Python
 * `hmac.new(key, b"EHOME-BLE-AUTH-V1" + node_id + nonceA + nonceB, sha256)` 算出，
 * 因此本用例同时锁住「设备侧实现」与「App 侧实现」的字节级一致。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ble_auth.h"
#include "esp_err.h"
#include "ble_test_crypto.h"

static int s_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            s_failures++;                                                    \
        }                                                                    \
    } while (0)

/* === 固定向量（与 Python hmac 对拍）=== */
static const char *kNodeId = "F0F5BDFFFE02";
static const uint8_t kKey[16]   = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                   0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
static const uint8_t kClientNonce[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                          0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
static const uint8_t kDeviceNonce[16] = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
                                          0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f};
/** Python: hmac.new(key, TAG+node+client+device, sha256).hexdigest()[:32] */
static const char *kVecClientProof = "b1b8b136e5dd7a25a1a4ca2e3f2c87c5";
/** Python: hmac.new(key, TAG+node+device+client, sha256).hexdigest()[:32] */
static const char *kVecServerProof = "9e8b50f7fa511d2a18689a8bf511162d";
/** 已认证态 K_sess：Python hmac(key, INFO+node+0x00+client_nonce+server_nonce, sha256) */
static const char *kVecHmacSessionKey =
    "31280a43a40c120b05cb32f7846d88e70e485ea2674aa4218378402fba2f22f2";
/** 未配置态 K_sess：Python HKDF-SHA256(salt=cpub||spub, ikm=shared, info=INFO+node, L=32) */
static const char *kVecHkdfSessionKey =
    "a601e235f69bef631d4d2023948e3bc4c2f213439e14b6c86f547627ed2f8027";
/** RFC 5869 test case 1 OKM (L=42). */
static const char *kVecRfc5869Case1 =
    "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
    "34007208d5b887185865";

/* === 注入的 provider === */

static uint8_t s_key[16];
static bool    s_has_key = true;
static uint8_t s_random[16];
static int     s_key_calls = 0;

static esp_err_t prov_key(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN], bool *has_key_out)
{
    (void)ctx;
    s_key_calls++;
    memcpy(key_out, s_key, BLE_AUTH_KEY_LEN);
    *has_key_out = s_has_key;
    return ESP_OK;
}

static esp_err_t prov_hmac(void *ctx, const uint8_t *key, size_t key_len,
                           const uint8_t *msg, size_t msg_len,
                           uint8_t out[BLE_AUTH_HMAC_FULL_LEN])
{
    (void)ctx;
    tests_hmac_sha256(key, key_len, msg, msg_len, out);
    return ESP_OK;
}

static void prov_random(void *ctx, uint8_t *buf, size_t len)
{
    (void)ctx;
    if (len <= sizeof s_random) {
        memcpy(buf, s_random, len);
    }
}

static ble_auth_t *make_auth(const char *node_id)
{
    ble_auth_simple_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.node_id = node_id;
    cfg.key_provider = prov_key;
    cfg.hmac = prov_hmac;
    cfg.random = prov_random;
    return ble_auth_simple_create(&cfg);
}

static void reset_providers(void)
{
    memcpy(s_key, kKey, sizeof s_key);
    memcpy(s_random, kDeviceNonce, sizeof s_random);
    s_has_key = true;
    s_key_calls = 0;
}

/* === 自检：SHA-256 / HMAC 实现本身 === */

static void test_crypto_selftest(void)
{
    uint8_t digest[32];
    char hex[65];

    /* FIPS 180-4：空串 */
    tests_sha256((const uint8_t *)"", 0, digest);
    tests_to_hex(digest, 32, hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
          "SHA-256(empty) 不匹配：%s", hex);

    /* FIPS 180-4："abc" */
    tests_sha256((const uint8_t *)"abc", 3, digest);
    tests_to_hex(digest, 32, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
          "SHA-256(abc) 不匹配：%s", hex);

    /* RFC 4231 用例 1：20 B 的 0x0b 密钥 */
    uint8_t key1[20];
    memset(key1, 0x0b, sizeof key1);
    tests_hmac_sha256(key1, sizeof key1, (const uint8_t *)"Hi There", 8, digest);
    tests_to_hex(digest, 32, hex);
    CHECK(strcmp(hex, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7") == 0,
          "RFC4231 #1 不匹配：%s", hex);

    /* RFC 4231 用例 2 */
    tests_hmac_sha256((const uint8_t *)"Jefe", 4,
                      (const uint8_t *)"what do ya want for nothing?", 28, digest);
    tests_to_hex(digest, 32, hex);
    CHECK(strcmp(hex, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843") == 0,
          "RFC4231 #2 不匹配：%s", hex);

    /* 长密钥（> 块长，必须先哈希） */
    uint8_t k64[64];
    for (size_t i = 0; i < sizeof k64; i++) {
        k64[i] = (uint8_t)i;
    }
    tests_hmac_sha256(k64, sizeof k64, (const uint8_t *)"test", 4, digest);
    tests_to_hex(digest, 32, hex);
    CHECK(strcmp(hex, "b51b8858e830bed279f26f431778821b8c553a8e9014eff1b17cefb7a3ce5931") == 0,
          "长密钥 HMAC 不匹配：%s", hex);
}

/* === 正常握手：字节级对锚 === */

static void test_handshake_known_vector(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth(kNodeId);
    CHECK(auth != NULL, "create 返回 NULL");
    if (auth == NULL) {
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    CHECK(!ble_auth_is_authenticated(auth), "握手前不应是已认证");
    uint8_t sess_probe[BLE_AUTH_SESSION_KEY_LEN];
    CHECK(ble_auth_get_session_key(auth, sess_probe) == ESP_ERR_INVALID_STATE,
          "握手前取会话密钥必须返回 INVALID_STATE");

    esp_err_t err = ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                                  &server_nonce_len);
    CHECK(err == ESP_OK, "begin 失败: %d", (int)err);
    CHECK(server_nonce_len == BLE_AUTH_NONCE_LEN, "server_nonce_len=%zu", server_nonce_len);
    CHECK(memcmp(server_nonce, kDeviceNonce, sizeof kDeviceNonce) == 0,
          "device_nonce 应来自注入的 random provider");
    CHECK(!ble_auth_is_authenticated(auth), "HELLO 之后仍未认证");
    CHECK(ble_auth_get_session_key(auth, sess_probe) == ESP_ERR_INVALID_STATE,
          "HELLO 之后尚未认证不得有会话密钥");

    uint8_t client_proof[BLE_AUTH_PROOF_LEN];
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;
    CHECK(tests_from_hex(kVecClientProof, client_proof, sizeof client_proof) == 0,
          "向量解析失败");
    err = ble_auth_verify_client(auth, client_proof, sizeof client_proof, server_proof,
                                 &server_proof_len);
    CHECK(err == ESP_OK, "verify 失败: %d", (int)err);
    CHECK(server_proof_len == BLE_AUTH_PROOF_LEN, "server_proof_len=%zu", server_proof_len);

    char hex[33];
    tests_to_hex(server_proof, BLE_AUTH_PROOF_LEN, hex);
    CHECK(strcmp(hex, kVecServerProof) == 0, "server_proof 与 Python 锚点不一致: %s", hex);
    CHECK(ble_auth_is_authenticated(auth), "握手成功后应为已认证");

    /* 已认证态会话密钥向量（HMAC-SHA256）。 */
    uint8_t sess[BLE_AUTH_SESSION_KEY_LEN];
    memset(sess, 0, sizeof sess);
    CHECK(ble_auth_get_session_key(auth, sess) == ESP_OK, "认证后应能取会话密钥");
    char shex[65];
    tests_to_hex(sess, sizeof sess, shex);
    CHECK(strcmp(shex, kVecHmacSessionKey) == 0, "HMAC K_sess 不一致: %s", shex);

    ble_auth_simple_destroy(auth);
}

/* === 错误密钥 === */

static void test_wrong_key_rejected(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth(kNodeId);
    CHECK(auth != NULL, "create 返回 NULL");
    if (auth == NULL) {
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");

    /* 攻击者用错密钥算出的 proof（Python: hmac(ff*16, ...)[:16]） */
    uint8_t bad_proof[BLE_AUTH_PROOF_LEN];
    CHECK(tests_from_hex("584102812d3726a48048eb30c9fc46f1", bad_proof,
                         sizeof bad_proof) == 0, "向量解析失败");
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;
    esp_err_t err = ble_auth_verify_client(auth, bad_proof, sizeof bad_proof, server_proof,
                                           &server_proof_len);
    CHECK(err != ESP_OK, "错误密钥不应通过");
    CHECK(!ble_auth_is_authenticated(auth), "失败后必须保持未认证");

    /* 失败即关握手：拿正确 proof 重试也必须失败（必须重新 HELLO）。 */
    uint8_t good_proof[BLE_AUTH_PROOF_LEN];
    CHECK(tests_from_hex(kVecClientProof, good_proof, sizeof good_proof) == 0,
          "向量解析失败");
    err = ble_auth_verify_client(auth, good_proof, sizeof good_proof, server_proof,
                                 &server_proof_len);
    CHECK(err != ESP_OK, "失败后同一 nonce 重试必须被拒绝（nonce 一次性）");
    CHECK(!ble_auth_is_authenticated(auth), "重试不应变成已认证");

    ble_auth_simple_destroy(auth);
}

/* === 回放：成功后再发一次同一 proof === */

static void test_replay_rejected(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth(kNodeId);
    if (auth == NULL) {
        CHECK(false, "create 返回 NULL");
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    uint8_t proof[BLE_AUTH_PROOF_LEN];
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;

    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    CHECK(tests_from_hex(kVecClientProof, proof, sizeof proof) == 0, "向量解析失败");
    CHECK(ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                 &server_proof_len) == ESP_OK, "首次 verify 应成功");

    /* 重放同一 proof（不再 HELLO） */
    server_proof_len = sizeof server_proof;
    esp_err_t err = ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                           &server_proof_len);
    CHECK(err != ESP_OK, "重放必须被拒绝");

    ble_auth_simple_destroy(auth);
}

/* === 方向绑定：把 server_proof 当 client_proof 提交必须失败 === */

static void test_direction_binding(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth(kNodeId);
    if (auth == NULL) {
        CHECK(false, "create 返回 NULL");
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    uint8_t swapped[BLE_AUTH_PROOF_LEN];
    CHECK(tests_from_hex(kVecServerProof, swapped, sizeof swapped) == 0, "向量解析失败");

    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;
    esp_err_t err = ble_auth_verify_client(auth, swapped, sizeof swapped, server_proof,
                                           &server_proof_len);
    CHECK(err != ESP_OK, "反方向 proof 不应通过（nonce 顺序必须绑定方向）");
    CHECK(!ble_auth_is_authenticated(auth), "反方向 proof 不应设置已认证");

    ble_auth_simple_destroy(auth);
}

/* === node_id 参与 MAC === */

static void test_node_id_binding(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth("AAAAAAAAAAAA");  /* 与向量里的 node_id 不同 */
    if (auth == NULL) {
        CHECK(false, "create 返回 NULL");
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    uint8_t proof[BLE_AUTH_PROOF_LEN];
    CHECK(tests_from_hex(kVecClientProof, proof, sizeof proof) == 0, "向量解析失败");

    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;
    esp_err_t err = ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                           &server_proof_len);
    CHECK(err != ESP_OK, "node_id 不同时 proof 必须失效（防批量设备互换）");

    ble_auth_simple_destroy(auth);
}

/* === 状态机：未 HELLO 直接 PROOF / 参数非法 / reset === */

static void test_state_machine(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth(kNodeId);
    if (auth == NULL) {
        CHECK(false, "create 返回 NULL");
        return;
    }

    uint8_t proof[BLE_AUTH_PROOF_LEN];
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;
    CHECK(tests_from_hex(kVecClientProof, proof, sizeof proof) == 0, "向量解析失败");

    /* 未 HELLO */
    CHECK(ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                 &server_proof_len) == ESP_ERR_INVALID_STATE,
          "未 HELLO 时 verify 必须返回 INVALID_STATE");

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    /* 非法 client_nonce 长度 */
    CHECK(ble_auth_begin(auth, kClientNonce, 15, server_nonce, &server_nonce_len) ==
              ESP_ERR_INVALID_ARG, "15 B nonce 必须被拒绝");
    /* 输出缓冲太小 */
    size_t tiny = 8;
    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce, &tiny) ==
              ESP_ERR_INVALID_ARG, "输出缓冲不足必须被拒绝");

    /* 正常 HELLO 后 proof 长度非法 */
    server_nonce_len = sizeof server_nonce;
    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    server_proof_len = sizeof server_proof;
    CHECK(ble_auth_verify_client(auth, proof, 15, server_proof, &server_proof_len) ==
              ESP_ERR_INVALID_ARG, "15 B proof 必须被拒绝");
    /* 长度非法时**也**关握手（否则可以无限试探长度/内容） */
    server_proof_len = sizeof server_proof;
    CHECK(ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                 &server_proof_len) == ESP_ERR_INVALID_STATE,
          "长度失败后必须重新 HELLO");

    /* reset 清状态 */
    server_nonce_len = sizeof server_nonce;
    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    server_proof_len = sizeof server_proof;
    CHECK(ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                 &server_proof_len) == ESP_OK, "verify 失败");
    CHECK(ble_auth_is_authenticated(auth), "应为已认证");
    uint8_t sess[BLE_AUTH_SESSION_KEY_LEN];
    CHECK(ble_auth_get_session_key(auth, sess) == ESP_OK, "认证后应能取会话密钥");
    ble_auth_reset(auth);
    CHECK(!ble_auth_is_authenticated(auth), "reset 后必须未认证");
    CHECK(ble_auth_get_session_key(auth, sess) == ESP_ERR_INVALID_STATE,
          "reset 后会话密钥必须失效（清零）");

    /* 重新 begin 也要清掉已认证状态与会话密钥（换密钥/重连场景） */
    server_nonce_len = sizeof server_nonce;
    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    CHECK(!ble_auth_is_authenticated(auth), "begin 必须清掉上一轮的已认证状态");
    CHECK(ble_auth_get_session_key(auth, sess) == ESP_ERR_INVALID_STATE,
          "重新 begin 后会话密钥必须失效");

    ble_auth_simple_destroy(auth);
}

/* === 无密钥 / 缺 provider === */

static void test_no_key_fails_closed(void)
{
    reset_providers();
    s_has_key = false;
    ble_auth_t *auth = make_auth(kNodeId);
    if (auth == NULL) {
        CHECK(false, "create 返回 NULL");
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_ERR_INVALID_STATE,
          "无 ble_auth_key 时必须拒绝 HELLO（不能静默放行）");
    CHECK(!ble_auth_is_authenticated(auth), "无密钥不应是已认证");
    ble_auth_simple_destroy(auth);

    /* 缺 provider ⇒ 构造失败（不是「构造成功但全都放行」） */
    ble_auth_simple_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.node_id = kNodeId;
    cfg.hmac = prov_hmac;
    cfg.random = prov_random;
    CHECK(ble_auth_simple_create(&cfg) == NULL, "缺 key_provider 必须构造失败");
    cfg.key_provider = prov_key;
    cfg.hmac = NULL;
    CHECK(ble_auth_simple_create(&cfg) == NULL, "缺 hmac 必须构造失败");
    cfg.hmac = prov_hmac;
    cfg.random = NULL;
    CHECK(ble_auth_simple_create(&cfg) == NULL, "缺 random 必须构造失败");
    cfg.random = prov_random;
    cfg.node_id = NULL;
    CHECK(ble_auth_simple_create(&cfg) == NULL, "缺 node_id 必须构造失败");

    /* node_id 超长 */
    char long_id[BLE_AUTH_NODE_ID_MAX + 4];
    memset(long_id, 'A', sizeof long_id - 1);
    long_id[sizeof long_id - 1] = '\0';
    cfg.node_id = long_id;
    CHECK(ble_auth_simple_create(&cfg) == NULL, "超长 node_id 必须构造失败");

    /* 空实现（ops == NULL）也必须 fail closed */
    ble_auth_t empty;
    memset(&empty, 0, sizeof empty);
    uint8_t proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  plen = sizeof proof;
    CHECK(ble_auth_begin(&empty, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_ERR_INVALID_STATE,
          "未安装实现时 begin 必须拒绝");
    CHECK(ble_auth_verify_client(&empty, proof, sizeof proof, proof, &plen) ==
              ESP_ERR_INVALID_STATE, "未安装实现时 verify 必须拒绝");
    CHECK(!ble_auth_is_authenticated(&empty), "未安装实现时不得视为已认证");
    CHECK(!ble_auth_is_authenticated(NULL), "NULL 句柄不得视为已认证");
}

/* === 密钥轮换：provider 每次重新取 === */

static void test_key_refetch_each_handshake(void)
{
    reset_providers();
    ble_auth_t *auth = make_auth(kNodeId);
    if (auth == NULL) {
        CHECK(false, "create 返回 NULL");
        return;
    }
    int before = s_key_calls;
    uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
    size_t  server_nonce_len = sizeof server_nonce;
    uint8_t proof[BLE_AUTH_PROOF_LEN];
    uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
    size_t  server_proof_len = sizeof server_proof;
    CHECK(tests_from_hex(kVecClientProof, proof, sizeof proof) == 0, "向量解析失败");

    CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                         &server_nonce_len) == ESP_OK, "begin 失败");
    CHECK(ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                 &server_proof_len) == ESP_OK, "verify 失败");
    CHECK(s_key_calls >= before + 2, "每次握手至少取两次密钥（HELLO/ PROOF 各一次）");

    ble_auth_simple_destroy(auth);
    /* destroy 必须可重入（NULL 安全） */
    ble_auth_simple_destroy(NULL);
}

/* === 编译期 BLE 鉴权密钥 hex 解析 + provider 正向/缺失负向 === */

static uint8_t s_compiled_key[BLE_AUTH_KEY_LEN];
static bool    s_compiled_key_valid;

static esp_err_t prov_compiled_key(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN],
                                   bool *has_key_out)
{
    (void)ctx;
    if (!s_compiled_key_valid) {
        *has_key_out = false;
        return ESP_OK;  /* 缺密钥：has_key=false ⇒ ble_auth_simple fail-closed */
    }
    memcpy(key_out, s_compiled_key, BLE_AUTH_KEY_LEN);
    *has_key_out = true;
    return ESP_OK;
}

static ble_auth_t *make_compiled_auth(void)
{
    ble_auth_simple_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.node_id = kNodeId;
    cfg.key_provider = prov_compiled_key;
    cfg.hmac = prov_hmac;
    cfg.random = prov_random;
    return ble_auth_simple_create(&cfg);
}

static void test_compiled_key_parse_and_provider(void)
{
    uint8_t out[BLE_AUTH_KEY_LEN];
    memset(out, 0xAA, sizeof out);
    CHECK(ble_auth_key_parse_hex(
              "000102030405060708090a0b0c0d0e0f", out) == ESP_OK,
          "合法 32 位 hex（小写）应解析成功");
    CHECK(memcmp(out, kKey, sizeof kKey) == 0, "解析结果与密钥字节不一致");

    CHECK(ble_auth_key_parse_hex(
              "000102030405060708090A0B0C0D0E0F", out) == ESP_OK,
          "合法 32 位 hex（大写）应解析成功");
    CHECK(memcmp(out, kKey, sizeof kKey) == 0, "大写解析结果不一致");

    static const char *const bad[] = {
        NULL,
        "",
        "00010203",
        "000102030405060708090a0b0c0d0e0f00",
        "000102030405060708090a0b0c0d0e0g",
        "000102030405060708090a0b0c0d0e0 ",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memset(out, 0xAA, sizeof out);
        CHECK(ble_auth_key_parse_hex(bad[i], out) == ESP_ERR_INVALID_ARG,
              "非法密钥 hex #%u 应被拒绝", (unsigned)i);
        CHECK(out[0] == 0xAA && out[BLE_AUTH_KEY_LEN - 1] == 0xAA,
              "解析失败不得改写输出缓冲 #%u", (unsigned)i);
    }
    CHECK(ble_auth_key_parse_hex("000102030405060708090a0b0c0d0e0f", NULL)
              == ESP_ERR_INVALID_ARG, "key_out=NULL 应拒绝");

    /* 正向：provider 提供解析后的编译期密钥 ⇒ 已知向量握手成功 */
    memset(out, 0, sizeof out);
    CHECK(ble_auth_key_parse_hex(
              "000102030405060708090a0b0c0d0e0f", out) == ESP_OK, "解析失败");
    memcpy(s_compiled_key, out, sizeof s_compiled_key);
    s_compiled_key_valid = true;
    reset_providers();  /* 复位 nonce/随机源 */

    ble_auth_t *auth = make_compiled_auth();
    CHECK(auth != NULL, "编译期密钥 provider 应能构造鉴权实例");
    if (auth != NULL) {
        uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
        size_t server_nonce_len = sizeof server_nonce;
        CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                             &server_nonce_len) == ESP_OK,
              "有编译期密钥时 begin 应成功");
        uint8_t proof[BLE_AUTH_PROOF_LEN];
        uint8_t expected_server[BLE_AUTH_PROOF_LEN];
        uint8_t server_proof[BLE_AUTH_PROOF_LEN] = {0};
        size_t server_proof_len = sizeof server_proof;
        CHECK(tests_from_hex(kVecClientProof, proof, sizeof proof) == 0 &&
              tests_from_hex(kVecServerProof, expected_server, sizeof expected_server) == 0,
              "已知向量解析失败");
        CHECK(ble_auth_verify_client(auth, proof, sizeof proof, server_proof,
                                     &server_proof_len) == ESP_OK,
              "有编译期密钥时应通过已知向量握手");
        CHECK(server_proof_len == sizeof expected_server &&
              memcmp(server_proof, expected_server, sizeof expected_server) == 0,
              "server_proof 与已知向量不一致");
        CHECK(ble_auth_is_authenticated(auth), "握手成功后应为已认证");
        ble_auth_simple_destroy(auth);
    }

    /* 负向：编译期密钥为空/非法 ⇒ has_key=false ⇒ 握手 fail-closed（不崩溃） */
    uint8_t dummy[BLE_AUTH_KEY_LEN];
    memset(dummy, 0, sizeof dummy);
    CHECK(ble_auth_key_parse_hex("", dummy) != ESP_OK, "空配置应解析失败");
    s_compiled_key_valid = false;
    memset(s_compiled_key, 0, sizeof s_compiled_key);
    reset_providers();
    auth = make_compiled_auth();
    CHECK(auth != NULL, "无密钥时实例仍可构造（运行时拒绝握手）");
    if (auth != NULL) {
        uint8_t server_nonce[BLE_AUTH_NONCE_LEN] = {0};
        size_t server_nonce_len = sizeof server_nonce;
        CHECK(ble_auth_begin(auth, kClientNonce, sizeof kClientNonce, server_nonce,
                             &server_nonce_len) == ESP_ERR_INVALID_STATE,
              "无编译期密钥时必须拒绝 HELLO（fail-closed）");
        CHECK(!ble_auth_is_authenticated(auth), "无密钥不得视为已认证");
        ble_auth_simple_destroy(auth);
    }
}

/* === 会话密钥派生纯函数：HMAC / HKDF / AAD 向量 === */

static void test_session_key_vectors(void)
{
    /* 1) RFC 5869 test case 1：ikm=0x0b*22, salt=00..0c, info=f0..f9, L=42 */
    uint8_t ikm[22];
    memset(ikm, 0x0b, sizeof ikm);
    uint8_t salt[13];
    for (size_t i = 0; i < sizeof salt; i++) salt[i] = (uint8_t)i;
    uint8_t info[10];
    for (size_t i = 0; i < sizeof info; i++) info[i] = (uint8_t)(0xf0 + i);
    uint8_t okm[42];
    CHECK(ble_auth_hkdf_sha256(prov_hmac, NULL, salt, sizeof salt,
                              ikm, sizeof ikm, info, sizeof info,
                              okm, sizeof okm) == ESP_OK, "RFC5869 HKDF 调用失败");
    char hex[128];
    tests_to_hex(okm, sizeof okm, hex);
    CHECK(strcmp(hex, kVecRfc5869Case1) == 0, "RFC5869 向量不一致: %s", hex);

    /* 2) 未配置态 K_sess：HKDF(salt=cpub||spub, ikm=shared, info=INFO||node) */
    uint8_t shared[BLE_AUTH_SHARED_LEN];
    for (size_t i = 0; i < sizeof shared; i++) shared[i] = (uint8_t)i;
    uint8_t cpub[BLE_AUTH_PUBKEY_LEN];
    uint8_t spub[BLE_AUTH_PUBKEY_LEN];
    for (size_t i = 0; i < BLE_AUTH_PUBKEY_LEN; i++) {
        cpub[i] = (uint8_t)((i * 3) & 0xff);
        spub[i] = (uint8_t)((i * 5 + 7) & 0xff);
    }
    uint8_t ks[BLE_AUTH_SESSION_KEY_LEN];
    CHECK(ble_auth_session_hkdf_key(prov_hmac, NULL, shared, cpub, spub,
                                    kNodeId, ks) == ESP_OK, "unkonwn HKDF K_sess failed");
    tests_to_hex(ks, sizeof ks, hex);
    CHECK(strcmp(hex, kVecHkdfSessionKey) == 0, "未配置态 K_sess 不一致: %s", hex);

    /* 3) 已认证态 K_sess：HMAC(ble_auth_key, INFO||node||0x00||cn||sn) */
    uint8_t kh[BLE_AUTH_SESSION_KEY_LEN];
    CHECK(ble_auth_session_hmac_key(prov_hmac, NULL, kKey, kNodeId,
                                    kClientNonce, kDeviceNonce, kh) == ESP_OK,
          "HMAC K_sess failed");
    tests_to_hex(kh, sizeof kh, hex);
    CHECK(strcmp(hex, kVecHmacSessionKey) == 0, "HMAC K_sess 不一致: %s", hex);

    /* 4) PROVISION(0x16) AAD = INFO || 0x16 || request_id_le32 */
    static const char *kVecAad = "45484f4d452d424c452d50524f564953494f4e2d56311644332211";
    uint8_t aad[BLE_AUTH_PROVISION_AAD_LEN];
    ble_auth_provision_aad(0x11223344u, aad);
    tests_to_hex(aad, sizeof aad, hex);
    CHECK(strcmp(hex, kVecAad) == 0, "PROVISION AAD 不一致: %s", hex);

    /* 5) 参数边界 */
    CHECK(ble_auth_hkdf_sha256(NULL, NULL, salt, sizeof salt, ikm, sizeof ikm,
                               info, sizeof info, okm, sizeof okm)
              == ESP_ERR_INVALID_ARG, "NULL hmac 应拒绝");
    CHECK(ble_auth_hkdf_sha256(prov_hmac, NULL, salt, sizeof salt, ikm, sizeof ikm,
                               info, sizeof info, NULL, 1) == ESP_ERR_INVALID_ARG,
          "NULL out 应拒绝");
    CHECK(ble_auth_session_hmac_key(prov_hmac, NULL, kKey, NULL,
                                    kClientNonce, kDeviceNonce, kh)
              == ESP_ERR_INVALID_ARG, "NULL node_id 应拒绝");
    CHECK(ble_auth_session_hkdf_key(prov_hmac, NULL, shared, cpub, spub,
                                    "", ks) == ESP_ERR_INVALID_ARG,
          "空 node_id 应拒绝");
}

/* === ble_auth_get_session_key 的 ops 转发/缺省拒绝 === */

static esp_err_t mock_session_key_op(void *ctx, uint8_t out[BLE_AUTH_SESSION_KEY_LEN])
{
    const uint8_t *src = (const uint8_t *)ctx;
    memcpy(out, src, BLE_AUTH_SESSION_KEY_LEN);
    return ESP_OK;
}

static void test_session_key_forwarding(void)
{
    uint8_t fixed[BLE_AUTH_SESSION_KEY_LEN];
    for (size_t i = 0; i < sizeof fixed; i++) fixed[i] = (uint8_t)(0xa0 + i);
    ble_auth_ops_t ops;
    memset(&ops, 0, sizeof ops);
    ops.session_key = mock_session_key_op;
    ble_auth_t auth = { .ops = &ops, .ctx = fixed };
    uint8_t out[BLE_AUTH_SESSION_KEY_LEN];
    memset(out, 0, sizeof out);
    CHECK(ble_auth_get_session_key(&auth, out) == ESP_OK, "session_key 转发失败");
    CHECK(memcmp(out, fixed, sizeof fixed) == 0, "session_key 转发内容不一致");
    CHECK(ble_auth_get_session_key(&auth, NULL) == ESP_ERR_INVALID_ARG,
          "out=NULL 应拒绝");

    /* ops 未实现 session_key ⇒ fail-closed */
    ble_auth_ops_t no_op;
    memset(&no_op, 0, sizeof no_op);
    ble_auth_t auth2 = { .ops = &no_op, .ctx = fixed };
    memset(out, 0xAA, sizeof out);
    CHECK(ble_auth_get_session_key(&auth2, out) == ESP_ERR_INVALID_STATE,
          "实现不支持 session_key 时应拒绝");
    CHECK(out[0] == 0xAA, "拒绝时不得改写输出缓冲");
    CHECK(ble_auth_get_session_key(NULL, out) == ESP_ERR_INVALID_STATE,
          "NULL auth 应拒绝");
}

int main(void)
{
    test_crypto_selftest();
    test_handshake_known_vector();
    test_wrong_key_rejected();
    test_replay_rejected();
    test_direction_binding();
    test_node_id_binding();
    test_state_machine();
    test_no_key_fails_closed();
    test_key_refetch_each_handshake();
    test_compiled_key_parse_and_provider();
    test_session_key_vectors();
    test_session_key_forwarding();

    if (s_failures != 0) {
        printf("ble_auth_tests: %d FAILED\n", s_failures);
        return 1;
    }
    printf("ble_auth_tests: all checks passed\n");
    return 0;
}
