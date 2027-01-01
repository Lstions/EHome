/**
 * @file ble_ota.h
 * @brief BLE 本地固件升级会话：共享 4 KB OTA staging 环 + 复用 OTA 单 worker
 *        （方案 §6.6 / R4.2）
 *
 * 线程/入口约定：
 *   - begin/finish/abort/status/active 可由 BLE 命令 worker 调用；
 *   - push 由 NimBLE host 任务的 BULK 写回调调用，只做校验 + 拷贝入队，
 *     不等待 Flash 操作；
 *   - abort 可在任意任务调用（含 NimBLE host 断开/新连接事件）：只更新
 *     状态并置中止请求，Flash 句柄清理由共享 OTA worker/下次 begin/finish 在
 *     IO 锁内完成，不阻塞 host；且只作用于 BLE 会话，不影响 HTTP OTA；
 *   - 无数据超时：begin/每次成功 push 刷新时间戳，超过
 *     CONFIG_EHOME_BLE_OTA_IDLE_TIMEOUT_MS（默认 15 s）由写入任务判失败。
 *
 * 状态/错误数值与 protocol 0x41 OTA_STATUS 的 state/last_error 字段一致。
 */
#ifndef EHOME_BLE_OTA_H
#define EHOME_BLE_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_OTA_VERSION_MAX 32
#define BLE_OTA_MIN_PACKET  5u   /* 4 B offset + 至少 1 B data */

typedef enum {
    BLE_OTA_STATE_IDLE      = 0,
    BLE_OTA_STATE_RECEIVING = 1,
    BLE_OTA_STATE_VERIFYING = 2,
    BLE_OTA_STATE_DONE      = 3,
    BLE_OTA_STATE_ERROR     = 4,
    BLE_OTA_STATE_ABORTED   = 5,
} ble_ota_state_t;

typedef enum {
    BLE_OTA_ERR_NONE            = 0,
    BLE_OTA_ERR_NOT_RUNNING     = 1,
    BLE_OTA_ERR_BUSY            = 2,
    BLE_OTA_ERR_TOO_LARGE       = 3,
    BLE_OTA_ERR_OFFSET_MISMATCH = 4,
    BLE_OTA_ERR_FLASH_ERROR     = 5,
    BLE_OTA_ERR_SHA_MISMATCH    = 6,
    BLE_OTA_ERR_IMAGE_INVALID   = 7,
    BLE_OTA_ERR_QUEUE_FULL      = 8,
    BLE_OTA_ERR_TIMEOUT         = 9,
    BLE_OTA_ERR_INVALID_PARAM   = 10,
    BLE_OTA_ERR_INCOMPLETE      = 11,
    /* 12–18 与 OTA_LOCAL_ERR_* 数值对齐（方案 §3.6） */
    BLE_OTA_ERR_IDENTITY_MISSING  = 12,
    BLE_OTA_ERR_IDENTITY_INVALID  = 13,
    BLE_OTA_ERR_IDENTITY_CONFLICT = 14,
    BLE_OTA_ERR_PROFILE_MISMATCH  = 15,
    BLE_OTA_ERR_HARDWARE_MISMATCH = 16,
    BLE_OTA_ERR_VERSION_MISMATCH  = 17,
    BLE_OTA_ERR_SIZE_MISMATCH     = 18,
} ble_ota_err_t;

typedef struct {
    uint32_t chunk_max;      /* OTA_BEGIN field 10 */
    uint32_t window_bytes;   /* OTA_BEGIN field 11 */
    uint32_t max_image_size; /* OTA_BEGIN field 12 */
    uint32_t partition_size; /* OTA_BEGIN field 13 */
} ble_ota_begin_result_t;

typedef struct {
    uint8_t  state;          /* OTA_STATUS field 10 */
    uint32_t bytes_received; /* OTA_STATUS field 11（已入队字节数） */
    uint32_t bytes_written;  /* OTA_STATUS field 12（已写 Flash 字节数） */
    uint32_t total_size;     /* OTA_STATUS field 13 */
    uint32_t last_error;     /* OTA_STATUS field 14（ble_ota_err_t） */
} ble_ota_status_t;

/**
 * @brief 初始化本地 OTA 会话层：只初始化锁/状态并向共享 OTA worker 注册
 *        BLE 轮询/中止钩子；不分配队列、不创建独立任务（首次 begin 懒启动）。
 * @return ESP_OK；ESP_ERR_INVALID_STATE（重复 init）；ESP_ERR_NO_MEM；
 *         ESP_ERR_INVALID_ARG（队列 < 窗口等配置非法）。
 */
esp_err_t ble_ota_init(void);

/**
 * @brief 释放会话层资源（仅 BLE/OTA 已停止时调用；正常固件运行期不调用）。 */
void ble_ota_deinit(void);

/**
 * @brief 开始一次镜像接收（校验大小/分区/互斥后调用 ota_local_begin）。
 * @param total_size 镜像总字节数（>0）；sha256 32 B 原始值；version 可 NULL。
 * @param out 成功时填 OTA_BEGIN 响应字段（可为 NULL）。
 * @return ESP_OK / ESP_ERR_INVALID_STATE（已有 OTA 运行中/busy） /
 *         ESP_ERR_INVALID_SIZE（超分区） / ESP_ERR_INVALID_ARG / esp_ota_begin 错误。
 */
esp_err_t ble_ota_begin(uint64_t total_size, const uint8_t sha256[32],
                        const char *version, ble_ota_begin_result_t *out);

/**
 * @brief BULK 数据入口（NimBLE host 写回调调用，非阻塞）。
 *
 * 载荷格式：offset(uint32 little-endian) + data；data 长度 1..chunk_max。
 * offset 必须等于当前 bytes_received；任何格式/偏移/超总长/队列满错误都会
 * 置会话 ERROR + last_error，并请求中止本地 OTA（由写入任务异步清理）。
 * 仅在 RECEIVING 且未中止时接受数据，否则返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t ble_ota_push(const uint8_t *data, size_t len);

/**
 * @brief 结束接收（不等可选 SHA）：排空队列 → ota_local_finish()（esp_ota_end +
 *        统一流式校验），通过后在状态锁内检查 abort 标志再切换启动分区并落 DONE。
 *        仅 RECEIVING 且已收满时有效。进入 VERIFYING 后的 abort/disconnect 只置
 *        原子标志，最终由本函数决定落 DONE/ERROR/ABORTED（不切换启动分区）。
 * @return ESP_OK / ESP_ERR_INVALID_STATE（不在接收态/已中止） /
 *         ESP_ERR_INVALID_SIZE（未收满） / ESP_ERR_INVALID_CRC（SHA 不匹配） /
 *         ESP_ERR_INVALID_RESPONSE（镜像/身份/档位校验失败） / 其它 flash 错误。
 *         具体码见 OTA_STATUS.last_error（12–18 等）。
 */
esp_err_t ble_ota_finish(void);

/**
 * @brief 带可选 SHA 一致性检查的结束入口（OTA_END field 2）。
 * @param sha256_opt 非 NULL 时必须与 BEGIN 的 sha256 完全一致，否则按 sha_mismatch 失败。
 */
esp_err_t ble_ota_finish_checked(const uint8_t *sha256_opt);

/**
 * @brief 中止当前会话（幂等、非阻塞）。RECEIVING → ABORTED 并置原子中止标志；
 *        VERIFYING 仅置原子中止标志（不改终态，由 finish_checked 统一落终态）；
 *        已 ABORTED/DONE/ERROR/IDLE 不变。Flash 句柄由写入任务/下次 begin/finish 清理。
 */
void ble_ota_abort(void);

/** @brief 读取状态快照（out 可为 NULL）。 */
void ble_ota_status(ble_ota_status_t *out);

/** @return true = 接收/校验中（OTA 期间其它管理命令返回 busy 的依据）。 */
bool ble_ota_active(void);

/** @return 本次/最近一次会话的版本串（NUL 结尾）。 */
const char *ble_ota_version(void);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_OTA_H */
