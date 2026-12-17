/**
 * @file ota_replay.h
 * @brief OTA replay 身份与元数据落盘策略（方案 v0.2 §4.2 / §4.3）
 *
 * 本模块只做两件事：
 *   1. 判定一条 OtaCmd 与已持久化的 replay 身份的关系（NEW / EXACT_REPLAY /
 *      COLLISION / BUSY）——「是否正在升级」由调用方（ota.c）传入，本模块不持有
 *      升级状态；
 *   2. 把 OTA 状态/进度按「只在状态变化时写」的策略落到 `ota` 命名空间的单 blob。
 *
 * 落盘失败**绝不阻塞升级**（方案 §4.2）：第一次写失败即记录精确错误码，并关闭
 * 本次启动的 replay 持久化（后续不再重试，避免 OTA 期间反复写坏块），
 * OtaCmd 仍然按 NEW 接受。
 *
 * 依赖只有 nvs + esp_log（两者都有宿主桩），因此策略本身可在宿主机上验证：
 * 见 host_tests/ota_replay_tests.c。
 */

#ifndef OTA_REPLAY_H
#define OTA_REPLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "ota.h"
#include "ota_nvs_meta.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OTA 全局状态（与 ota.c 的 ota_nvs_state_t 取值一致）。 */
#define OTA_REPLAY_STATE_NONE        0U /* 空闲/已完成 */
#define OTA_REPLAY_STATE_DOWNLOADING 1U /* 下载中 */
#define OTA_REPLAY_STATE_VERIFYING   2U /* 验证/安装中 */

/* OtaProg 状态（与 ota.h 的进度回调文档一致）。 */
#define OTA_REPLAY_PROGRESS_DOWNLOADING 0U /* 下载进度：只发 OtaProg，不写 NVS */

/**
 * @brief 启动时载入一次 replay 元数据。
 *
 * blob 缺失 ⇒ 无 replay；blob 损坏/半写 ⇒ 视为无 replay 并清掉损坏内容
 * （**不是** collision）；旧版多 key 字段一并清理（迁移）。幂等。
 */
void ota_replay_init(void);

/**
 * @brief 判定收到的 OtaCmd 与已持久化身份的关系。
 *
 * @param cmd        已通过字段校验的 OtaCmd（NULL/ota_id 为空 ⇒ 视为 malformed）
 * @param digest     命令身份摘要（16 字节，覆盖 ota_id/version/checksum/size/sequence，
 *                    **不含**签名 URL；由 ota.c 用 SHA-256 计算，本模块只做比较）
 * @param upgrading  ota_is_upgrading() 的当前值：只有真正升级中才可能返回 BUSY
 * @param reason_out 非 NULL 时写入拒绝原因（未被拒绝时为 OTA_REJECT_NONE）
 * @return OTA_CMD_NEW / OTA_CMD_EXACT_REPLAY / OTA_CMD_COLLISION / OTA_CMD_BUSY
 *
 * 返回 OTA_CMD_NEW 时已把新身份写入 RAM 并尽力落盘；落盘失败仍然返回 NEW。
 */
ota_cmd_class_t ota_replay_classify(const ota_cmd_t *cmd,
                                    const uint8_t digest[OTA_NVS_META_DIGEST_LEN],
                                    bool upgrading,
                                    ota_reject_reason_t *reason_out);

/**
 * @brief 更新 OTA 全局状态（下载开始/进入验证/结束）。
 *
 * 状态未变化时不写 NVS —— 这正是「10% 进度不写 NVS」的实现方式。
 */
void ota_replay_set_state(uint8_t state);

/**
 * @brief 更新 OtaProg 进度缓存；仅在状态变化且为终态/验证态时落盘。
 *
 * @param status 0=下载中（不落盘）1=完成 2=验证中 3=失败
 */
void ota_replay_report_progress(uint8_t status, uint8_t pct, const char *error);

/**
 * @brief 取回某个 ota_id 最近一次记录的进度（用于 EXACT_REPLAY 重放）。
 * @return false 表示该 ota_id 不是已持久化的身份（无可重放内容）
 */
bool ota_replay_get_progress(const char *ota_id, uint8_t *status, uint8_t *pct,
                             char *error, size_t error_cap);

/** @brief ota_id 是否等于当前持久化的 replay 身份。 */
bool ota_replay_identity_is(const char *ota_id);

/** @brief 当前持久化状态（OTA_REPLAY_STATE_*）。无元数据时为 NONE。 */
uint8_t ota_replay_state(void);

/**
 * @brief ota_id 与当前身份一致时清除 replay 元数据。
 *
 * 用于 ota_start() 失败后撤销「已接受」：不清除会让同一条命令的重试被判成
 * EXACT_REPLAY 而不真正重试。
 */
void ota_replay_forget(const char *ota_id);

/** @brief 当前是否保存了一条命令身份。 */
bool ota_replay_has_identity(void);

/** @brief 本次启动的 replay 持久化是否因写失败而关闭（诊断/日志用）。 */
bool ota_replay_persist_disabled(void);

/** @brief 最近一次持久化失败的错误码（ESP_OK = 未失败）。 */
esp_err_t ota_replay_last_error(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_REPLAY_H */
