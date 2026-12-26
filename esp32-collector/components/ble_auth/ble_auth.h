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
 * 每台设备一个 16 字节 `ble_auth_key`，通过构建期 Kconfig
 * `CONFIG_EHOME_DEVICE_BLE_AUTH_KEY_HEX`（32 位 hex）注入固件，
 * 必须与后端该设备的 BLE auth key 一致；默认空串 = fail-closed（拒绝握手）。
 * 设备证书/证书分区/cert_store 已移除，BLE 鉴权不再从它们读取密钥；
 * 本组件仍只通过 `ble_auth_key_provider_t` 取密钥，由 main.c 的 provider
 * 解析编译期配置提供（组件自身可宿主测试，provider 可换成测试密钥）。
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

/* === 密钥/随机/哈希 provider（集成交付绑定；密钥来自编译期注入）=== */

/**
 * @brief 读取本设备的 16 字节 `ble_auth_key`。
 *
 * 集成实现：main.c 的 provider 解析编译期 `CONFIG_EHOME_DEVICE_BLE_AUTH_KEY_HEX`
 * （经由 `ble_auth_key_parse_hex`）；未配置/非法时 `has_key_out=false`（拒绝握手）。
 * 每次握手都会调用 provider；实现方可以缓存编译期解析结果。
 *
 * @param key_out       输出，恰好 BLE_AUTH_KEY_LEN 字节
 * @param has_key_out   输出，false 表示设备尚无密钥（拒绝握手，而不是放行）
 */
typedef esp_err_t (*ble_auth_key_provider_t)(void *ctx, uint8_t key_out[BLE_AUTH_KEY_LEN],
                                             bool *has_key_out);

/**
 * @brief 解析 32 位 hex 字符串为 16 字节 BLE 鉴权密钥。
 *
 * 空串、长度不符、非 hex 字符或 NULL 参数都返回 ESP_ERR_INVALID_ARG；
 * 失败时不会写 key_out（不产生半个密钥）。成功返回 ESP_OK。
 * 本函数不打印/记录密钥内容，供 main.c provider 与宿主测试共用。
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

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_AUTH_H */
