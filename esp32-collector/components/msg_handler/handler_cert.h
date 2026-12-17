/**
 * @file handler_cert.h
 * @brief MSG_CERT_PUSH (0x24) / MSG_CERT_PUSH_ACK (0x25) 的处理契约
 *
 * ## 协议（与后端/方案一致，字段号是契约）
 *
*     MSG_CERT_PUSH = 0x24  (SVR -> ESP)
 *       1 epoch          varint      必须 >= 1；小于设备当前 epoch 拒绝（防重放/降级）；
 *                                    **等于当前 ACTIVE epoch** 时按幂等处理：
 *                                    sha256 与当前 ACTIVE 槽材料一致 => OK ACK
 *                                    （active_slot/active_epoch，不重复激活）；
 *                                    材料不一致 => REJECT
 *       2 sha256         bytes(hex)  覆盖 3+4+5 三段 PEM 的拼接（64 个 hex 字符）
 *       3 ca_pem         bytes
 *       4 cert_pem       bytes
 *       5 key_pem        bytes       私钥走链路是必需的：设备没有别的收法
 *       6 ble_auth_key   bytes(16)   可选；缺省 => 保留设备已有的密钥
 *       7 slot_hint      varint(0/1) 可选；缺省 => 非激活槽
 *
*     MSG_CERT_PUSH_ACK = 0x25  (ESP -> SVR)
 *       1 epoch          varint      被处理的 epoch（原样回显，便于服务端收敛）；
 *                                    **恒 >= 1**（后端 DecodeCertPushAck 拒绝 0）：
 *                                    畸形帧优先回显已解析的 epoch，其次当前生效
 *                                    epoch，都没有则用 1 占位
 *       2 status         varint      0=OK 1=reject 2=verify_failed 3=trial_failed
 *       3 error_msg      str 可选
 *       4 active_slot    varint      当前 ACTIVE 槽（0/1）
 *       5 active_epoch   varint
 *
 * ## 为什么"试连成功"是唯一的激活条件
 * 写进分区成功只证明"字节搬对了"，不证明"这套材料能建立 mTLS"。
 * ⇒ 必须先用候选材料**另开一条 TLS** 连上服务端，成功后才 activate。
 * 失败则丢弃 provisional 槽，**在役槽一个字节都没被动过**（设备仍在线）。
 *
* ## 依赖注入
 * 试连要用 main 的设备链路（tls_esp + 当前 host/port），ACK 要走上行成帧；
 * 两者都在 main 里。沿用本仓既有 DIP 模式（handler_diag / handler_device_op 同理）：
* main 启动时注入，这里只调用函数指针。**未注入就不假装成功**。
 *
 * ## 并发
 * `handler_cert_process` 在整段 读状态→stage→verify→trial→activate 期间持有
 * `cert_store_lock()`（stage 前的幂等检查/状态读取也在锁内），ACK 与 apply 在
 * 锁外执行。锁由 main 注入 FreeRTOS 互斥量，与 BLE 本地换证（main 的
 * cert_commit 任务）共用同一把 `cert_store_lock()`；锁不可重入，handler_cert
 * 内部不会再嵌套加锁。
 */
#ifndef EHOME_HANDLER_CERT_H
#define EHOME_HANDLER_CERT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cert_store.h"
#include "frame_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/** CERT_PUSH_ACK 的 status 取值（与后端一致，不得重排）。 */
typedef enum {
    CERT_PUSH_STATUS_OK            = 0,
    CERT_PUSH_STATUS_REJECT        = 1,   /* 帧非法 / epoch 过旧 / 写入失败 */
    CERT_PUSH_STATUS_VERIFY_FAILED = 2,   /* 读回校验（CRC/SHA/PEM）不通过 */
    CERT_PUSH_STATUS_TRIAL_FAILED  = 3,   /* 校验通过但试连失败 */
} cert_push_status_t;

typedef struct {
    /** 用候选材料试连一次；ESP_OK = 连上（唯一可激活的证据）。 */
    esp_err_t (*trial_connect)(const cert_bundle_t *candidate);
    /** 把 ACK payload（首字节 = 0x25）发出去；true = 已交给链路。 */
    bool (*send_ack)(const uint8_t *payload, size_t len);
    /** 激活成功后请求链路按新证书重连（可为 NULL：由调用方另行处理）。 */
    void (*apply)(void);
} handler_cert_hooks_t;

void handler_cert_set_hooks(const handler_cert_hooks_t *hooks);

/** CERT_PUSH 的解析结果。指针指向**输入帧内部**，只在本次调用内有效。 */
typedef struct {
    uint32_t       epoch;
    uint8_t        sha256[32];      /* 已从 hex 解析 */
    bool           has_sha256;
    const uint8_t *ca_pem;   size_t ca_len;
    const uint8_t *cert_pem; size_t cert_len;
    const uint8_t *key_pem;  size_t key_len;
    bool           has_ble_auth_key;
    uint8_t        ble_auth_key[CERT_BLE_AUTH_KEY_LEN];
    bool           has_slot_hint;
    uint8_t        slot_hint;
} cert_push_fields_t;

/** 纯解析（dec 已跳过类型首字节）。返回 false = 畸形（字段类型/长度/必填项）。 */
bool handler_cert_parse_push(frame_decoder_t *dec, cert_push_fields_t *out);

/** 编码 0x25。返回 false = 缓冲不足/参数错（此时**一个字节都没写**）。 */
bool handler_cert_encode_ack(uint8_t *out, size_t cap,
                             uint32_t epoch, cert_push_status_t status,
                             const char *error_msg,
                             cert_slot_t active_slot, uint32_t active_epoch,
                             size_t *out_len);

/** 分发入口（route 注册由集成代理在 msg_handler.c 的 s_msg_routes 完成）。 */
void handler_cert_process(frame_decoder_t *dec);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_HANDLER_CERT_H */
