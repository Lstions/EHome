/**
 * @file ble_auth.h
 * @brief 蓝牙本地管理鉴权抽象接口（方案 v0.2 §6.2 / 决策 §10.2）
 *
 * ## 为什么要有抽象层
 * 方案 §9.3 的验收条款是「`ble_auth` 抽象接口可在不改 GATT/协议层的前提下替换实现」。
 * 因此 GATT（ble_mgr）与命令协议（ble_proto）只允许依赖本文件的 `ble_auth_ops_t`，
 * 不得直接调用任何具体算法（HMAC、PIN、证书、SMP）。首期实现是
 * `ble_auth_simple`（16 B 双向 HMAC-SHA256 握手），后续换成 eFuse/OOB/
 * Passkey/证书双向认证时只替换实现文件。
 *
 * ## 首期握手（每次连接独立，不需 PIN/按键/二维码/系统配对弹窗）
 * ```text
 *   App                       设备
 *    |-- AUTH_HELLO ---------->|  client_nonce = Nc（16 B）
 *    |<-------- device_nonce --|  device_nonce = Nd（16 B，每次连接重新生成）
 *    |-- AUTH_PROOF ---------->|  client_proof = trunc16(HMAC(K, TAG||node_id||Nc||Nd))
 *    |<-------- server_proof --|  server_proof = trunc16(HMAC(K, TAG||node_id||Nd||Nc))
 * ```
 * 两个方向的消息**只差 nonce 顺序**：客户端证明用 `Nc||Nd`，服务端证明用 `Nd||Nc`。
 * 这样同一个 nonce 对只产生两条互不相同、方向可区分的证明，回放其中一个方向
 * 不能冒充另一个方向。
 *
 * ## 密钥从哪来
 * 每台设备一个 16 字节 `ble_auth_key`，存在加密 NVS（命名空间 ble_auth / key key，
 * 24 B 单 blob，见本文件 ble_auth_key_load/store/clear）；未配置时（尚无 key）
 * 设备处于蓝牙待配网态，provider 返回 has_key=false ⇒ 握手 fail-closed。
 * 密钥由蓝牙配网 PROVISION 下发（未配置态 ECDH 会话 / 已配置态 HMAC 会话），
 * 不再使用构建期 Kconfig；设备证书/证书分区/cert_store 已移除。
 * 本组件仍只通过 `ble_auth_key_provider_t` 取密钥，由 main.c 的 provider
 * 每次从 NVS 读取提供（组件自身可宿主测试，provider 可换成测试密钥）。
 *
 * ## 线程/并发约定
 * 状态是**每连接**的：`begin()` 打开一次握手，`verify_client()` 消费它。
 * 所有调用必须来自同一个 NimBLE host 任务上下文（ble_mgr 保证），
 * 因此本组件**不加锁**；`reset()` 在断开/超时时调用。
 *
 * ## 内存
 * 实例约 120 B（一次 calloc）。HMAC 输入缓冲
 * （TAG 17 + node_id ≤ 40 + 2×16 = 89 B）在栈上，满足组件 1 KiB 栈帧门禁。
 */
#ifndef EHOME_BLE_AUTH_H
#define EHOME_BLE_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* === 线上/密钥尺寸（协议契约，改动即破坏 App 兼容性）=== */
#define BLE_AUTH_NONCE_LEN      16  /* client/device nonce 长度 */
#define BLE_AUTH_PROOF_LEN      16  /* 两个方向 proof 的截断长度（取 HMAC 前 16 B） */
#define BLE_AUTH_HMAC_FULL_LEN  32  /* HMAC-SHA256 完整输出 */
#define BLE_AUTH_KEY_LEN        16  /* 每设备 ble_auth_key 长度 */
#define BLE_AUTH_NODE_ID_MAX    40  /* node_id 上限（app_state NODE_ID_MAX_LEN=32） */

/** 握手域分隔标签。放进 HMAC 输入，避免同一密钥在别的协议里被复用。 */
#define BLE_AUTH_DOMAIN_TAG     "EHOME-BLE-AUTH-V1"

/** 配网会话密钥域分隔标签（设计文档 §10）。 */
#define BLE_AUTH_PROVISION_INFO "EHOME-BLE-PROVISION-V1"
#define BLE_AUTH_SESSION_KEY_LEN 32   /* K_sess 长度 */
#define BLE_AUTH_PUBKEY_LEN      65   /* P-256 未压缩公钥（0x04 || X || Y） */
#define BLE_AUTH_SHARED_LEN      32   /* ECDH shared secret */
#define BLE_AUTH_GCM_IV_LEN      12   /* AES-256-GCM IV */
#define BLE_AUTH_GCM_TAG_LEN     16   /* AES-256-GCM tag */
#define BLE_AUTH_PROVISION_OPCODE 0x16u
/** AAD = "EHOME-BLE-PROVISION-V1" || 0x16 || request_id_le32 = 22+1+4。 */
#define BLE_AUTH_PROVISION_AAD_LEN 27u

/* === ble_auth_key 加密 NVS 存储（24 B 单 blob：magic BLEK/ver/len/rsv/key[16]）=== */
#define BLE_AUTH_KEY_BLOB_BYTES 24u
#define BLE_AUTH_KEY_MAGIC      0x4B454C42u  /* "BLEK" 小端 */
#define BLE_AUTH_KEY_BLOB_VERSION 1u

/** 编码（写满 BLE_AUTH_KEY_BLOB_BYTES；key == NULL 时写全零 blob）。 */
void ble_auth_key_blob_encode(const uint8_t key[BLE_AUTH_KEY_LEN],
                              uint8_t out[BLE_AUTH_KEY_BLOB_BYTES]);
/** 解码并校验 magic/version/len；失败时**不**改写 key_out。 */
esp_err_t ble_auth_key_blob_decode(const uint8_t *blob, size_t len,
                                   uint8_t key_out[BLE_AUTH_KEY_LEN]);
/** 从加密 NVS 读取 ble_auth_key；未配置返回 ESP_ERR_NOT_FOUND，失败时 key_out 清零。 */
esp_err_t ble_auth_key_load(uint8_t key_out[BLE_AUTH_KEY_LEN]);
/** 写入加密 NVS（单 blob + commit）。不打印密钥内容。 */
esp_err_t ble_auth_key_store(const uint8_t key[BLE_AUTH_KEY_LEN]);
/** 清除 NVS 中的 ble_auth_key；本来不存在时也返回 ESP_OK。 */
esp_err_t ble_auth_key_clear(void);

/**
 * @brief 鉴权实现的操作表（方案 §6.2 的签名，逐字保留）。
 *
 * 语义约定（实现方与调用方共同遵守，宿主测试逐条锁定）：
 *   - `begin()`：入参 `client_nonce` 必须恰好 `BLE_AUTH_NONCE_LEN`；
 *     `*server_len` 入参是输出缓冲容量，成功时写回实际长度（16）。
 *     无可用密钥返回 `ESP_ERR_INVALID_STATE`（**不是**静默放行）。
 *   - `verify_client()`：只有在 `begin()` 之后、且未消费时有效；
 *     证明正确才写 `server_proof` 并把状态置为已认证；
 *     **任何失败都重置状态**（nonce 一次性，失败后必须重新 HELLO）。
 *   - `is_authenticated()`：只读，不得有副作用。
 *   - `reset()`：清空 nonce 与已认证状态（断开/超时/重新握手）。
 *   - `deinit()`：擦除密钥材料后释放实例。
 */
typedef struct {
    esp_err_t (*begin)(void *ctx, const uint8_t *client_nonce, size_t client_len,
                       uint8_t *server_nonce, size_t *server_len);
    esp_err_t (*verify_client)(void *ctx, const uint8_t *client_proof, size_t proof_len,
                               uint8_t *server_proof, size_t *server_proof_len);
    bool (*is_authenticated)(const void *ctx);
    void (*reset)(void *ctx);
    void (*deinit)(void *ctx);
    /**
     * 可选：读取握手成功时派生的配网会话密钥 K_sess（32 B）。
     * 未认证/无会话密钥返回 ESP_ERR_INVALID_STATE；reset/deinit 后必须失效。
     * 为 NULL 时 ble_auth_get_session_key() 返回 ESP_ERR_INVALID_STATE。
     */
    esp_err_t (*session_key)(void *ctx, uint8_t key_out[BLE_AUTH_SESSION_KEY_LEN]);
} ble_auth_ops_t;

/** 句柄：操作表 + 实现私有上下文。调用方只持有指针，不解释 `ctx`。 */
typedef struct {
    const ble_auth_ops_t *ops;
    void *ctx;
} ble_auth_t;

/* === 通用入口（GATT/协议层只调这些）=== */

/** @return ESP_OK 成功；其它为鉴权失败原因（见 ops 语义）。 */
esp_err_t ble_auth_begin(ble_auth_t *auth, const uint8_t *client_nonce, size_t client_len,
                         uint8_t *server_nonce, size_t *server_nonce_len);

/** @return ESP_OK 表示对端持有正确密钥；失败时状态已重置。 */
esp_err_t ble_auth_verify_client(ble_auth_t *auth, const uint8_t *client_proof,
                                 size_t proof_len, uint8_t *server_proof,
                                 size_t *server_proof_len);

/** @return true 表示本次连接已完成双向握手。 */
bool ble_auth_is_authenticated(const ble_auth_t *auth);

/** 复位为未认证（断开连接、超时、或重新握手前调用）。 */
void ble_auth_reset(ble_auth_t *auth);

/**
 * @brief 读取本次连接成功握手后派生的会话密钥 K_sess（32 B）。
 *
 * 已认证态：K_sess = HMAC-SHA256(ble_auth_key, "EHOME-BLE-PROVISION-V1" ||
 * node_id || 0x00 || client_nonce || server_nonce)（见 ble_auth_session.c）。
 * reset/deinit/重新 HELLO 后失效；未认证或实现不支持时返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t ble_auth_get_session_key(ble_auth_t *auth,
                                   uint8_t key_out[BLE_AUTH_SESSION_KEY_LEN]);

/* === 密钥/随机/哈希 provider（集成交付绑定；密钥来自加密 NVS）=== */

/**
 * @brief 读取本设备的 16 字节 `ble_auth_key`。
 *
 * 集成实现：main.c 的 provider 每次从加密 NVS 读取（`ble_auth_key_load`）；
 * 未配置/非法时 `has_key_out=false`（拒绝握手，设备处于待蓝牙配网态）。
 * 每次握手都会调用 provider（轮换后即时生效），实现方不得缓存密钥。
 *
 * @param key_out       输出，恰好 BLE_AUTH_KEY_LEN 字节
 * @param has_key_out   输出，false 表示设备尚无密钥（拒绝握手，而不是放行）
 */
typedef esp_err_t (*ble_auth_key_provider_t)(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN],
                                             bool *has_key_out);

/**
 * @brief 解析 32 位 hex 字符串为 16 字节 BLE 鉴权密钥（兼容/测试用纯函数）。
 *
 * 生产密钥来自加密 NVS（ble_auth_key_load），不再由构建期 hex 注入；
 * 本函数保留供旧测试/迁移工具使用。空串、长度不符、非 hex 字符或 NULL 参数
 * 返回 ESP_ERR_INVALID_ARG；失败时不写 key_out。不打印/记录密钥内容。
 */
esp_err_t ble_auth_key_parse_hex(const char *hex, uint8_t key_out[BLE_AUTH_KEY_LEN]);

/**
 * @brief 计算 HMAC-SHA256。
 *
 * 设备侧实现用 mbedtls（见 ble_auth_esp.c）；宿主测试注入独立实现
 * （测试文件里带 RFC 4231 用例自检），这样「握手逻辑」与「密码学原语」
 * 不会因为共用同一份代码而互相掩盖缺陷。
 *
 * @return ESP_OK 成功；其它为失败（调用方按鉴权失败处理）。
 */
typedef esp_err_t (*ble_auth_hmac_sha256_fn)(void *ctx, const uint8_t *key, size_t key_len,
                                       const uint8_t *msg, size_t msg_len,
                                       uint8_t out[BLE_AUTH_HMAC_FULL_LEN]);

/** @brief 填随机字节。设备侧用 `esp_fill_random()`；宿主测试用确定性序列。 */
typedef void (*ble_auth_random_fn)(void *ctx, uint8_t *buf, size_t len);

/* === 配网会话密钥派生纯函数（ble_auth_session.c；宿主可测）=== */

/**
 * @brief RFC 5869 HKDF-SHA256（Extract + Expand）。
 *
 * 设备侧无可用的公共 HKDF 头（Mbed TLS 4.x PSA 配置未启用 HKDF），
 * 因此用注入的 HMAC-SHA256 手写实现。info 上限 BLE_AUTH_SESSION_INFO_MAX，
 * 超限返回 ESP_ERR_INVALID_ARG。out 不超过 255*32。
 */
#define BLE_AUTH_HKDF_MAX_INFO 128u
esp_err_t ble_auth_hkdf_sha256(ble_auth_hmac_sha256_fn hmac, void *hmac_ctx,
                               const uint8_t *salt, size_t salt_len,
                               const uint8_t *ikm, size_t ikm_len,
                               const uint8_t *info, size_t info_len,
                               uint8_t *out, size_t out_len);

/**
 * @brief 已认证态会话密钥：
 * HMAC-SHA256(ble_auth_key[16], "EHOME-BLE-PROVISION-V1" || node_id || 0x00 ||
 * client_nonce[16] || server_nonce[16]) → 32 B。
 */
esp_err_t ble_auth_session_hmac_key(ble_auth_hmac_sha256_fn hmac, void *hmac_ctx,
                                    const uint8_t ble_auth_key[BLE_AUTH_KEY_LEN],
                                    const char *node_id,
                                    const uint8_t client_nonce[BLE_AUTH_NONCE_LEN],
                                    const uint8_t server_nonce[BLE_AUTH_NONCE_LEN],
                                    uint8_t out[BLE_AUTH_SESSION_KEY_LEN]);

/**
 * @brief 未配置态会话密钥：
 * HKDF-SHA256(salt=client_pub||server_pub (65+65 B), ikm=ECDH shared(32 B),
 * info="EHOME-BLE-PROVISION-V1"||node_id, L=32)。
 */
esp_err_t ble_auth_session_hkdf_key(ble_auth_hmac_sha256_fn hmac, void *hmac_ctx,
                                    const uint8_t shared[BLE_AUTH_SHARED_LEN],
                                    const uint8_t client_pub[BLE_AUTH_PUBKEY_LEN],
                                    const uint8_t server_pub[BLE_AUTH_PUBKEY_LEN],
                                    const char *node_id,
                                    uint8_t out[BLE_AUTH_SESSION_KEY_LEN]);

/**
 * @brief 构造 PROVISION(0x16) 的 GCM AAD：
 * "EHOME-BLE-PROVISION-V1" || 0x16 || request_id_le32（27 B）。
 */
void ble_auth_provision_aad(uint32_t request_id,
                            uint8_t out[BLE_AUTH_PROVISION_AAD_LEN]);

/**
 * @brief `ble_auth_simple` 的构造参数。
 *
 * 全部 provider 必须非 NULL —— 缺一个就构造失败（NULL），
 * 不允许「参数缺失 ⇒ 默认放行」这种静默降级。
 */
typedef struct {
    /** 设备 node_id（作为 HMAC 输入的一部分，绑定设备身份）；最长 BLE_AUTH_NODE_ID_MAX-1。 */
    const char *node_id;
    ble_auth_key_provider_t key_provider;
    void *key_provider_ctx;
    ble_auth_hmac_sha256_fn hmac;
    void *hmac_ctx;
    ble_auth_random_fn random;
    void *random_ctx;
} ble_auth_simple_cfg_t;

/**
 * @brief 创建「16 B 双向 HMAC-SHA256 握手」实现实例。
 * @return 句柄；参数非法或内存不足返回 NULL。
 *
 * 句柄生命周期：`ble_auth_simple_destroy()`。断开连接**不要**销毁
 * （NimBLE 栈复用同一实例），只调 `ble_auth_reset()`。
 */
ble_auth_t *ble_auth_simple_create(const ble_auth_simple_cfg_t *cfg);

/** 擦除密钥材料并释放实例（可传 NULL）。 */
void ble_auth_simple_destroy(ble_auth_t *auth);

/* === 设备侧 provider 实现（ble_auth_esp.c；宿主测试不编）=== */

/** mbedtls 的 HMAC-SHA256 实现（见该文件的实现说明）。 */
esp_err_t ble_auth_esp_hmac_sha256(void *ctx, const uint8_t *key, size_t key_len,
                                   const uint8_t *msg, size_t msg_len,
                                   uint8_t out[BLE_AUTH_HMAC_FULL_LEN]);

/** `esp_fill_random()` 包装。 */
void ble_auth_esp_random(void *ctx, uint8_t *buf, size_t len);

/* === 未配置态配网密码学原语（ble_auth_prov_esp.c；PSA API，宿主不编）=== */

/**
 * @brief 生成 P-256 临时密钥对，与 client_pub 做 ECDH 并派生未配置态 K_sess。
 *
 * 单次调用生成新密钥对（不复用），server_pub 输出 65 B 未压缩公钥；
 * shared = ECDH(priv, client_pub)；K_sess 见 ble_auth_session_hkdf_key()。
 * 失败时 server_pub/k_sess_out 清零并返回错误（不留下半份会话）。
 */
esp_err_t ble_auth_esp_ecdh_session(const uint8_t client_pub[BLE_AUTH_PUBKEY_LEN],
                                    const char *node_id,
                                    uint8_t server_pub[BLE_AUTH_PUBKEY_LEN],
                                    uint8_t k_sess_out[BLE_AUTH_SESSION_KEY_LEN]);

/**
 * @brief AES-256-GCM 解密（ciphertext 末尾 16 B 为 tag）。
 *
 * @param plaintext_size 输出缓冲容量
 * @return ESP_OK；ESP_ERR_INVALID_CRC（tag 校验失败）；ESP_ERR_INVALID_MAC（crypto_fail）；
 *         ESP_ERR_INVALID_ARG；ESP_ERR_NO_MEM。
 */
esp_err_t ble_auth_esp_gcm_decrypt(const uint8_t key[BLE_AUTH_SESSION_KEY_LEN],
                                   const uint8_t iv[BLE_AUTH_GCM_IV_LEN],
                                   const uint8_t *aad, size_t aad_len,
                                   const uint8_t *ciphertext, size_t ciphertext_len,
                                   uint8_t *plaintext, size_t plaintext_size,
                                   size_t *plaintext_len);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_AUTH_H */
