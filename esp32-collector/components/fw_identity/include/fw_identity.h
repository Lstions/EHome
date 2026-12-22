/**
 * @file fw_identity.h
 * @brief 72-byte EHOMEID1 firmware identity block: parse/scan/streaming validate.
 *
 * 规格真源：docs/设计/固件OTA.md §3.4（身份块布局/设备侧校验）；
 * 格式与黄金向量：protocol/firmware-identity/README.md 与 vectors/。
 *
 * 本组件是**纯解析/校验组件**：不依赖 board_profile、RTOS 任务或 HTTP/BLE。
 * 编译档位事实、槽容量、运行时 Flash/PSRAM 全部由调用方通过 fw_expected_t 传入。
 * 身份块扫描与整镜像 SHA-256/镜像头解析在**一次流式遍历**中完成，复用调用方缓冲
 * （fw_validate_workspace_t），不新增静态大缓冲、不在栈上分配 >1KB 数组。
 */
#ifndef EHOME_FW_IDENTITY_H
#define EHOME_FW_IDENTITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 身份块固定布局（小端，72 字节；偏移与 protocol/firmware-identity 一致）---- */
/* 魔数为 8 字节 ASCII；C 代码不得把明文魔数字符串放进 .rodata（见 fw_identity.c）。 */
#define FW_IDENTITY_MAGIC_LEN      8u
#define FW_IDENTITY_BLOCK_SIZE     72u
#define FW_IDENTITY_FORMAT_VERSION 1u
#define FW_IDENTITY_PROFILE_FIELD  16u
#define FW_IDENTITY_VERSION_FIELD  32u
#define FW_IDENTITY_PROFILE_MAX    (FW_IDENTITY_PROFILE_FIELD - 1u)  /* 15 */
#define FW_IDENTITY_VERSION_MAX    (FW_IDENTITY_VERSION_FIELD - 1u)  /* 31 */

#define FW_IDENTITY_OFF_MAGIC          0u
#define FW_IDENTITY_OFF_FORMAT_VERSION 8u
#define FW_IDENTITY_OFF_FLAGS          9u
#define FW_IDENTITY_OFF_CHIP_ID        10u
#define FW_IDENTITY_OFF_FLASH_MB       12u
#define FW_IDENTITY_OFF_PSRAM          14u
#define FW_IDENTITY_OFF_RESERVED0      15u
#define FW_IDENTITY_OFF_PROFILE        16u
#define FW_IDENTITY_OFF_VERSION        32u
#define FW_IDENTITY_OFF_RESERVED4      64u
#define FW_IDENTITY_OFF_CRC32          68u

#define FW_IDENTITY_CHIP_ID_ESP32S3 0x0009u
#define FW_IDENTITY_CHIP_ID_ESP32C6 0x000Du

/* ESP app image header/descriptor 前缀（fw_validate_image 需要读取的最小长度）。 */
#define FW_IMAGE_HEADER_SIZE 0xD0u
#define FW_IMAGE_MAGIC       0xE9u
#define FW_IMAGE_DESC_MAGIC  0xABCD5432u

/** 解析出的身份块字段（字符串 NUL 结尾）。 */
typedef struct {
    char     profile[FW_IDENTITY_PROFILE_FIELD];
    char     version[FW_IDENTITY_VERSION_FIELD];
    uint16_t chip_id;
    uint16_t flash_mb;
    bool     psram;
} fw_image_identity_t;

/** 调用方提供的设备/编译事实（由 board_profile 提供；校验器不读 board_profile）。 */
typedef struct {
    char     profile[FW_IDENTITY_PROFILE_FIELD]; /* 编译档位 */
    uint16_t chip_id;
    uint16_t flash_mb;
    bool     psram;
    uint32_t ota_slot_bytes; /* 目录/分区槽容量；0 表示调用方不提供槽上限 */
} fw_device_profile_t;

/** 流式读取回调：读 offset 处最多 len 字节到 buf，*out_read 返回实际字节数。 */
typedef esp_err_t (*fw_image_read_fn)(void *ctx, uint32_t offset, uint8_t *buf,
                                      size_t len, size_t *out_read);

/** 调用方已有缓冲（HTTP 复用 s_ota_io_buf，BLE 复用 ota_local 的 512B 缓冲）。 */
typedef struct {
    uint8_t *buf;
    size_t   buf_len;
} fw_validate_workspace_t;

typedef enum {
    FW_VALIDATE_OK = 0,
    FW_VALIDATE_NO_IDENTITY,
    FW_VALIDATE_IDENTITY_INVALID,
    FW_VALIDATE_IDENTITY_CONFLICT,
    FW_VALIDATE_PROFILE_MISMATCH,
    FW_VALIDATE_HARDWARE_MISMATCH,
    FW_VALIDATE_VERSION_MISMATCH,
    FW_VALIDATE_SIZE_MISMATCH,
    FW_VALIDATE_SHA_MISMATCH,
    FW_VALIDATE_SLOT_EXCEEDED,
    FW_VALIDATE_IMAGE_INVALID,
    FW_VALIDATE_IO_ERROR,
} fw_validate_result_t;

/** 统一流式校验的期望输入。 */
typedef struct {
    const fw_device_profile_t *device; /* 编译档位 + 目录事实 + 槽容量 */
    uint16_t runtime_flash_mb;         /* 运行时实际探测值（如实，不截断） */
    bool     runtime_psram;
    const char *expected_version;      /* HTTP/BLE_BEGIN 提供；NULL/空 = 只校验镜像内部一致 */
    const uint8_t *expected_artifact_sha256; /* 整镜像 SHA-256，必填 */
    uint64_t expected_size;            /* 必填且必须 > 0 */
    bool allow_legacy_no_identity;     /* HTTP true，BLE false */
} fw_expected_t;

/* ---- 块级解析与流式扫描（与 protocol/firmware-identity/vectors 对齐）---- */

/**
 * @brief 解析一个恰好 72 字节的身份块（结构/CRC/字符串/保留字节；不判目录归属）。
 * @return true 合法并填充 out（out 可为 NULL）；false 损坏/截断。
 */
bool fw_identity_parse_block(const uint8_t *data, size_t len, fw_image_identity_t *out);

typedef enum {
    FW_IDENTITY_SCAN_OK = 0,
    FW_IDENTITY_SCAN_NO_IDENTITY,
    FW_IDENTITY_SCAN_INVALID,
} fw_identity_scan_result_t;

/** 流式扫描器状态（71 字节重叠；逐字节查找魔数，不合法即损坏）。 */
typedef struct {
    uint8_t  cand[FW_IDENTITY_BLOCK_SIZE];
    uint32_t cand_len;
    uint8_t  match_len;
    uint8_t  invalid;
    uint8_t  _pad[2];
    uint64_t pos;
    uint64_t valid_count;
    uint64_t valid_offset;
    fw_image_identity_t identity;
} fw_identity_scanner_t;

void fw_identity_scanner_init(fw_identity_scanner_t *s);
void fw_identity_scanner_feed(fw_identity_scanner_t *s, const uint8_t *data, size_t len);
/**
 * @brief 结束扫描：返回 OK / NO_IDENTITY / INVALID，ok 时输出 identity 与 offset。
 * 魔数出现但不足 72 字节到 EOF（截断）判 INVALID。
 */
fw_identity_scan_result_t fw_identity_scanner_finish(fw_identity_scanner_t *s,
                                                     fw_image_identity_t *out,
                                                     uint32_t *offset);

/** @brief 一次性扫描整块内存（测试/工具用；与流式结果一致）。 */
fw_identity_scan_result_t fw_identity_scan_buffer(const uint8_t *data, size_t len,
                                                  fw_image_identity_t *out,
                                                  uint32_t *offset);

/**
 * @brief 统一流式校验（HTTP/BLE 共用）。
 *
 * 一次遍历完成：镜像头/app descriptor 解析 → 镜像头与 device 芯片/Flash 比对 →
 * 身份块扫描（71B 重叠）→ 身份块与镜像头一致 → 身份块与 device 一致 → profile →
 * 运行时 Flash/PSRAM 与 device 事实一致 → 大小/槽容量 → 整镜像 SHA-256 →
 * expected_version（非空时）。
 *
 * 参数非法（expected_size==0、SHA 为空、workspace 缓冲非法等）以
 * FW_VALIDATE_IMAGE_INVALID 拒绝（fail-closed）。
 *
 * out（可为 NULL）：
 *   - 成功且有身份块：profile/version/chip_id/flash_mb/psram 取自身份块；
 *   - 成功且 allow_legacy_no_identity 跳过身份块：profile 为空，version 为镜像
 *     descriptor 版本，chip_id/flash_mb 为镜像头值，psram=false（未知）。
 *   - 失败时清零。
 */
fw_validate_result_t fw_validate_image(fw_image_read_fn read, void *ctx, uint64_t total_len,
                                       const fw_expected_t *expected,
                                       fw_validate_workspace_t *ws,
                                       fw_image_identity_t *out);

/** @brief 当前构建嵌入的 72 字节身份块（生成源文件中的只读数组）。 */
const uint8_t *fw_identity_running_block(void);

/** @brief 解析当前构建嵌入的身份块；返回 false 表示生成物损坏（不应发生）。 */
bool fw_identity_running_identity(fw_image_identity_t *out);

/** @brief 结果短名（日志/错误消息用）。 */
const char *fw_validate_result_name(fw_validate_result_t result);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_FW_IDENTITY_H */
