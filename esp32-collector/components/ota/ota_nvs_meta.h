/**
 * @file ota_nvs_meta.h
 * @brief `ota` 命名空间「单 key 单 blob」replay 元数据格式（方案 v0.2 §4.2）
 *
 * 为什么是单个 blob（而不是旧实现的 9 个 key）
 * ---------------------------------------------
 * 旧实现每次进度回调写 9 个 key，写入顺序是 `replay_id` → `replay_url` → …。
 * 若在中间断电/写失败，NVS 里留下的是「新 ota_id + 旧字段」的**混合状态**，
 * 重启后同一条 OtaCmd 既不等于已存字段（判 COLLISION，class=2），也无法重放，
 * 平台只能等 90 秒重试超时。单个 blob 写入是原子的：要么是上一份完整元数据，
 * 要么是新的一份，不存在混合。读取时用 magic/version/crc32 三重校验，
 * 任何一项不符都视为「无 replay」——而**不是** collision。
 *
 * 为什么不存 URL
 * ---------------
 * 签名 URL 有 131~164 字节，且每次重试都会被重签（同一份下载，URL 不同）。
 * 把它写进身份等于让重签后的重试变成 collision。命令身份改用
 * `ota_id + cmd_digest`（对 ota_id/version/checksum/size/sequence 的摘要），
 * 既省 NVS 空间，又能正确识别「同一份下载、新 URL」的重试。
 *
 * 本文件是**纯 C**（不 include 任何 IDF/NVS 头），因此 blob 的逐字节格式可以
 * 在宿主机上完整验证（host_tests/ota_nvs_meta_tests.c）；
 * 落盘策略（何时写、写失败怎么办）在 ota_replay.c。
 *
 * blob 布局（小端定长，不依赖结构体 padding/对齐）：
 *   偏移  长度  字段
 *   0     4     magic           固定 OTA_NVS_META_MAGIC
 *   4     1     version         结构版本 OTA_NVS_META_VERSION
 *   5     1     state           OTA 全局状态（0=none/1=downloading/2=verifying）
 *   6     1     progress_status OtaProg 状态（0=下载中/1=完成/2=验证中/3=失败）
 *   7     1     progress_pct    OtaProg 进度百分比
 *   8     32    fw_version      目标固件版本（NUL 结尾）
 *   40    65    checksum        SHA-256 十六进制串（NUL 结尾）
 *   105   64    ota_id          命令 ID（NUL 结尾）
 *   169   16    cmd_digest      命令身份摘要（不含 URL，见上）
 *   185   8     size_bytes      固件字节数
 *   193   4     sequence        命令序号
 *   197   96    error           最近一次失败原因（NUL 结尾）
 *   293   4     crc32          覆盖 0..292 的 CRC-32
 *   297 = OTA_NVS_META_BLOB_SIZE
 */

#ifndef OTA_NVS_META_H
#define OTA_NVS_META_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** replay 元数据所在的 NVS 命名空间（出厂重置白名单内，见 factory_reset_namespaces.c）。 */
#define OTA_NVS_NAMESPACE "ota"

/** 单 blob 的 key。旧版多 key 字段只用于迁移清理（OTA_NVS_LEGACY_KEYS）。 */
#define OTA_NVS_META_KEY "meta"

#define OTA_NVS_META_MAGIC   0x4F54414DU /* 'O''T''A''M'（小端） */
#define OTA_NVS_META_VERSION 1U

#define OTA_NVS_META_FW_VERSION_MAX 32
#define OTA_NVS_META_CHECKSUM_MAX   65  /* SHA-256 十六进制 64 + NUL */
#define OTA_NVS_META_OTA_ID_MAX     64
#define OTA_NVS_META_DIGEST_LEN     16
#define OTA_NVS_META_ERROR_MAX      96

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  state;
    uint8_t  progress_status;
    uint8_t  progress_pct;
    char     fw_version[OTA_NVS_META_FW_VERSION_MAX];
    char     checksum[OTA_NVS_META_CHECKSUM_MAX];
    char     ota_id[OTA_NVS_META_OTA_ID_MAX];
    uint8_t  cmd_digest[OTA_NVS_META_DIGEST_LEN];
    uint64_t size_bytes;
    uint32_t sequence;
    char     error[OTA_NVS_META_ERROR_MAX];
    uint32_t crc32;
} ota_nvs_meta_t;

/* 各字段在 blob 中的偏移。集中定义，避免编/解码两处各写一份魔数。 */
enum {
    OTA_NVS_META_OFF_MAGIC           = 0,
    OTA_NVS_META_OFF_VERSION         = 4,
    OTA_NVS_META_OFF_STATE           = 5,
    OTA_NVS_META_OFF_PROGRESS_STATUS = 6,
    OTA_NVS_META_OFF_PROGRESS_PCT    = 7,
    OTA_NVS_META_OFF_FW_VERSION      = 8,
    OTA_NVS_META_OFF_CHECKSUM        = 40,
    OTA_NVS_META_OFF_OTA_ID          = 105,
    OTA_NVS_META_OFF_CMD_DIGEST      = 169,
    OTA_NVS_META_OFF_SIZE_BYTES      = 185,
    OTA_NVS_META_OFF_SEQUENCE        = 193,
    OTA_NVS_META_OFF_ERROR           = 197,
    OTA_NVS_META_OFF_CRC32           = 293,
    OTA_NVS_META_BLOB_SIZE           = 297,
};

/**
 * @brief 把元数据清零并把 magic/version 置为当前格式。
 *
 * 写新命令前先 reset，避免把上一条命令的字段（尤其是 error）带进新身份。
 */
void ota_nvs_meta_reset(ota_nvs_meta_t *meta);

/**
 * @brief 编码成定长 blob（含 CRC-32）。
 * @param out 目标缓冲，至少 OTA_NVS_META_BLOB_SIZE 字节
 * @param cap 目标缓冲容量
 * @return 写入的字节数（恒为 OTA_NVS_META_BLOB_SIZE）；容量不足或参数非法返回 0
 */
size_t ota_nvs_meta_encode(const ota_nvs_meta_t *meta, uint8_t *out, size_t cap);

/**
 * @brief 解码 blob。
 *
 * 长度不符（半写/旧格式）、magic 不符、version 不符、CRC 不符 —— 任一情况返回
 * false，调用方据此判定「无 replay」。**不要**把 false 当成 collision：
 * 损坏的元数据说明的是「我们不知道上一条命令是什么」，不是「同 id 不同内容」。
 *
 * @return true 表示 blob 完整且通过校验
 */
bool ota_nvs_meta_decode(const uint8_t *blob, size_t len, ota_nvs_meta_t *out);

/** @brief 是否保存了一条命令身份（ota_id 非空）。false = 无 replay 可重放。 */
bool ota_nvs_meta_has_identity(const ota_nvs_meta_t *meta);

/** @brief CRC-32（IEEE 802.3，反射，多项式 0xEDB88320）。暴露给测试构造半写/损坏 blob。 */
uint32_t ota_nvs_meta_crc32(const uint8_t *data, size_t len);

/**
 * @brief 旧版（多 key）replay 字段名，仅用于迁移清理。
 *
 * 单 blob 落地后这些 key 不再读取；启动时若 blob 不存在但旧 key 还在，
 * 说明设备是从旧固件升级上来的，清掉它们以回收 NVS entry。
 */
#define OTA_NVS_LEGACY_KEYS_INIT                     \
    {                                                \
        "ota_state", "ota_version", "ota_checksum", \
        "replay_id", "replay_url", "replay_size",   \
        "replay_seq", "replay_status", "replay_pct", \
        "replay_error"                               \
    }

extern const char *const OTA_NVS_LEGACY_KEYS[];
extern const size_t OTA_NVS_LEGACY_KEY_COUNT;

#ifdef __cplusplus
}
#endif

#endif /* OTA_NVS_META_H */
