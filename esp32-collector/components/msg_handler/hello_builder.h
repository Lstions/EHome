/**
 * @file hello_builder.h
 * @brief Hello(0x01) 统一编码（2.x msg_handler_send_hello 与 3.0 device_link_wiring 共用）。
 *
 * 字段 10–13（方案 §3.4）：hw_profile / flash_mb / psram / elf_sha256，整组出现。
 * 每个 frame_encode_* 的返回值都检查；任一字段写不下就整条失败，调用方不得发布
 * 半条 Hello。HELLO_ENCODED_MAX_BYTES 覆盖生产字段上限的最坏组合（200 B），
 * 3.0 的本地缓冲由 128 B 扩到 256 B（或更多），2.x 沿用 384 B。
 */
#ifndef EHOME_HELLO_BUILDER_H
#define EHOME_HELLO_BUILDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "frame_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 生产字段上限（app_state NODE_ID_MAX_LEN=32 / config_mgr manifest_id[32] /
 * fw_identity profile[16]/version[32]）；hello_encode_fields 对这些上限做硬检查。 */
#define HELLO_NODE_ID_MAX     31u
#define HELLO_FW_VERSION_MAX  31u
#define HELLO_MODEL_MAX       15u
#define HELLO_MANIFEST_ID_MAX 31u
#define HELLO_PROFILE_MAX     15u
#define HELLO_ELF_SHA256_LEN  32u

/* 最坏字段组合 200 B（见 hello_builder.c 的静态断言），256 留余量。 */
#define HELLO_ENCODED_MAX_BYTES 256u

typedef struct {
    const char *node_id;
    const char *fw_version;
    const char *model;
    uint8_t     channel_count;
    uint64_t    config_epoch;
    bool        has_manifest;
    const char *last_manifest_id; /* NULL / 空串 = 不发字段 7 */
    uint32_t    handshake_nonce;
    const char *hw_profile;       /* 字段 10（编译档位，非空） */
    uint16_t    flash_mb;         /* 字段 11（运行时实际探测值） */
    bool        psram;            /* 字段 12（运行时实际探测值） */
    const uint8_t *elf_sha256;    /* 字段 13（app descriptor，32 字节） */
} hello_fields_t;

/** 运行期身份事实（board_profile + esp_app_get_description）。 */
typedef struct {
    char     profile[16];
    uint16_t flash_mb;
    bool     psram;
    uint8_t  elf_sha256[HELLO_ELF_SHA256_LEN];
} hello_identity_t;

/** 从 board_profile 与 app descriptor 收集字段 10–13 的值（2.x/3.0 共用）。 */
void hello_identity_collect(hello_identity_t *out);

/**
 * @brief 编码完整 Hello 帧（含消息类型字节）。
 *
 * @param buf      输出缓冲（至少 HELLO_ENCODED_MAX_BYTES；2.x 用 384B）
 * @param cap      缓冲容量
 * @param fields   字段值（必填指针不得为 NULL；长度超上限按溢出拒绝）
 * @param out_len  成功时写帧长；失败时写 0（整条不发）
 * @return FRAME_OK 或首个编码/参数错误
 */
frame_err_t hello_encode_fields(uint8_t *buf, size_t cap, const hello_fields_t *fields,
                                size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_HELLO_BUILDER_H */
