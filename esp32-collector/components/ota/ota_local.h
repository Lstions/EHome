/**
 * @file ota_local.h
 * @brief BLE 本地固件升级的镜像写入/统一校验 API（方案 §3.6 / §4.3）
 *
 * 与 HTTP ota_start() 共用“同一时刻仅一个 OTA 在跑”的互斥：
 *   - HTTP OTA 运行中：ota_local_begin() 返回 ESP_ERR_INVALID_STATE；
 *   - 本地 OTA 接收/校验中：ota_start() 返回 ESP_ERR_INVALID_STATE。
 *
 * 生命周期：begin → write* → finish（esp_ota_end + fw_identity 统一流式校验，
 * 输出身份/真实版本，**不切换启动分区**）→ 调用方（ble_ota_finish_checked 在状态锁内
 * 检查原子 abort 标志后）调用 commit_boot() 设置启动分区并落 DONE；中止/失败调用
 * mark_aborted()/ota_local_abort()，保持旧启动分区。
 *
 * 不改既有启动确认/回滚（ota_confirm_valid / 引导器 pending verify）行为。
 */
#ifndef EHOME_OTA_LOCAL_H
#define EHOME_OTA_LOCAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "fw_identity.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_LOCAL_SHA256_LEN  32
#define OTA_LOCAL_VERSION_MAX 32
/** 统一流式校验复用的栈上读缓冲（不新增静态大缓冲；≤1KB 栈帧约束）。 */
#define OTA_LOCAL_VALIDATE_CHUNK 512u

/** 协议/BLE_OTA 共用状态码（与 OTA_STATUS state 字段一致）。 */
typedef enum {
    OTA_LOCAL_IDLE      = 0,
    OTA_LOCAL_RECEIVING = 1,
    OTA_LOCAL_VERIFYING = 2,
    OTA_LOCAL_DONE      = 3,
    OTA_LOCAL_ERROR     = 4,
    OTA_LOCAL_ABORTED   = 5,
} ota_local_state_t;

/**
 * 协议/BLE_OTA 共用的数值错误码（OTA_STATUS last_error 字段）。
 * 0 = 无错误；12–18 与 BLE_OTA_ERR_* 保持数值对齐（方案 §3.6）。
 */
typedef enum {
    OTA_LOCAL_ERR_NONE            = 0,
    OTA_LOCAL_ERR_NOT_RUNNING     = 1,
    OTA_LOCAL_ERR_BUSY            = 2,
    OTA_LOCAL_ERR_TOO_LARGE       = 3,
    OTA_LOCAL_ERR_OFFSET_MISMATCH = 4,
    OTA_LOCAL_ERR_FLASH           = 5,
    OTA_LOCAL_ERR_SHA_MISMATCH    = 6,
    OTA_LOCAL_ERR_IMAGE_INVALID   = 7,
    OTA_LOCAL_ERR_QUEUE_FULL      = 8,
    OTA_LOCAL_ERR_TIMEOUT         = 9,
    OTA_LOCAL_ERR_INVALID_PARAM   = 10,
    OTA_LOCAL_ERR_INCOMPLETE      = 11,
    OTA_LOCAL_ERR_IDENTITY_MISSING  = 12,
    OTA_LOCAL_ERR_IDENTITY_INVALID  = 13,
    OTA_LOCAL_ERR_IDENTITY_CONFLICT = 14,
    OTA_LOCAL_ERR_PROFILE_MISMATCH  = 15,
    OTA_LOCAL_ERR_HARDWARE_MISMATCH = 16,
    OTA_LOCAL_ERR_VERSION_MISMATCH  = 17,
    OTA_LOCAL_ERR_SIZE_MISMATCH     = 18,
} ota_local_err_t;

/**
 * @brief 开始一次本地镜像写入（target 固定为 esp_ota_get_next_update_partition）。
 *
 * @param total_size 镜像字节数（>0 且 ≤ 升级分区容量）。
 * @param sha256     镜像 SHA-256（32 字节原始值，非 hex）。
 * @param version    可选版本串（≤ OTA_LOCAL_VERSION_MAX-1 字节；NULL 视为空）。
 * @return ESP_OK / ESP_ERR_INVALID_STATE（已有 OTA/HTTP 运行中） /
 *         ESP_ERR_INVALID_SIZE（超分区） / ESP_ERR_INVALID_ARG / esp_ota_begin 错误。
 */
esp_err_t ota_local_begin(uint64_t total_size, const uint8_t sha256[32],
                          const char *version);

/**
 * @brief 追加一段镜像数据（由 OTA 写入任务调用）。
 *
 * 写入路径复用 ota_write_chunk()（单一分块上限与内部 RAM 约束）。
 * 长度超过分块上限/超出 total_size/flash 写失败 ⇒ 状态置 ERROR 并释放句柄。
 */
esp_err_t ota_local_write(const uint8_t *data, size_t len);

/**
 * @brief 结束写入：esp_ota_end 校验镜像 → 升级分区流式统一校验（fw_validate_image）。
 *
 * 校验通过后**不调用** esp_ota_set_boot_partition()，状态保持 VERIFYING，由调用方
 * （BLE 在状态锁内检查 abort 标志后）调用 ota_local_commit_boot() 切换启动分区。
 * 失败置 ERROR + 对齐的 last_error（12–18/3/5/6/7/11）并保持旧启动分区。
 *
 * @param out_identity 可为 NULL；成功时输出解析出的身份与真实版本。
 * @return FW_VALIDATE_OK 或首个校验失败结果。
 *         （不在 RECEIVING/未收满返回 FW_VALIDATE_IMAGE_INVALID 并记对应状态/错误码）
 */
fw_validate_result_t ota_local_finish(fw_image_identity_t *out_identity);

/**
 * @brief 校验通过后切换启动分区并落 DONE（仅在 VERIFYING 状态有效）。
 *
 * 调用方必须已完成中止标志检查（本函数不检查 BLE 会话中止标志）。
 * 失败置 ERROR/FLASH 并返回 esp_ota_set_boot_partition 的错误。
 */
esp_err_t ota_local_commit_boot(void);

/** @brief 校验通过但调用方判定中止：状态落 ABORTED，不切换启动分区。 */
void ota_local_mark_aborted(void);

/** @brief 中止接收/校验并释放 esp_ota 句柄；不切换启动分区。幂等。 */
void ota_local_abort(void);

/**
 * @brief 读取状态快照。任一输出指针可为 NULL。
 * @param state       当前状态（ota_local_state_t）
 * @param received    已交给 ota_local_write 的字节数
 * @param written     已成功写入 Flash 的字节数（= esp_ota_write 成功累计）
 * @param total       本次会话总字节数
 * @param last_error  ota_local_err_t（0 = 无）
 */
void ota_local_status(ota_local_state_t *state, uint64_t *received,
                      uint64_t *written, uint64_t *total, uint32_t *last_error);

/** @return true = 接收/校验中（含 begin 抢占用途中的瞬时窗口）。 */
bool ota_local_active(void);

/** @return 当前升级分区容量（字节）；无可用分区返回 0。用于 OTA_BEGIN 响应字段。 */
uint32_t ota_local_partition_size(void);

/** @return 本次/最近一次会话的版本串（NUL 结尾）。校验通过后为镜像解析出的真实版本。 */
const char *ota_local_version(void);

/** @brief 成功校验后读取解析出的身份（输出真实 profile/version/chip/flash/psram）。 */
bool ota_local_identity_get(fw_image_identity_t *out_identity);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_OTA_LOCAL_H */
