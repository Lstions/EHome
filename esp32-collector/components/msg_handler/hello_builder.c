/**
 * @file hello_builder.c
 * @brief Hello(0x01) 统一编码 + 运行期身份事实收集。
 */
#include "hello_builder.h"

#include <string.h>

#include "board_profile.h"
#include "esp_app_desc.h"
#include "msg_handler_internal.h"

/* 最坏字段组合（长度按生产上限）：
 *   type 1 + f1(1+1+31)=33 + f2 33 + f3(1+1+15)=17 + f4(1+1)=2 + f5(1+10)=11
 *   + f6 2 + f7 33 + f8(1+1+3)=5 + f9(1+5)=6 + f10 17 + f11(1+3)=4 + f12 2
 *   + f13(1+1+32)=34 = 200 B */
#define HELLO_WORST_CASE_BYTES 200u
_Static_assert(HELLO_WORST_CASE_BYTES <= HELLO_ENCODED_MAX_BYTES,
               "HELLO_ENCODED_MAX_BYTES must cover the longest legal Hello");

void hello_identity_collect(hello_identity_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    const char *profile = board_profile_compile_profile();
    if (profile != NULL) {
        size_t n = strlen(profile);
        if (n >= sizeof(out->profile)) {
            n = sizeof(out->profile) - 1u;
        }
        memcpy(out->profile, profile, n);
    }
    out->flash_mb = board_profile_runtime_flash_mb();
    out->psram = board_profile_runtime_psram();
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc != NULL) {
        memcpy(out->elf_sha256, desc->app_elf_sha256, HELLO_ELF_SHA256_LEN);
    }
}

static bool str_fits(const char *s, size_t max_len)
{
    return s != NULL && strlen(s) <= max_len;
}

frame_err_t hello_encode_fields(uint8_t *buf, size_t cap, const hello_fields_t *fields,
                                size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0u;
    }
    if (buf == NULL || fields == NULL || out_len == NULL) {
        return FRAME_ERR_UNDERFLOW;
    }
    if (!str_fits(fields->node_id, HELLO_NODE_ID_MAX) ||
        !str_fits(fields->fw_version, HELLO_FW_VERSION_MAX) ||
        !str_fits(fields->model, HELLO_MODEL_MAX) ||
        !str_fits(fields->hw_profile, HELLO_PROFILE_MAX) ||
        fields->elf_sha256 == NULL) {
        return FRAME_ERR_OVERFLOW;
    }
    if (fields->last_manifest_id != NULL &&
        strlen(fields->last_manifest_id) > HELLO_MANIFEST_ID_MAX) {
        return FRAME_ERR_OVERFLOW;
    }

    frame_encoder_t enc;
    frame_encoder_init(&enc, buf, cap, MSG_HELLO);
    frame_err_t err;

#define HELLO_ENCODE(expr)                    \
    do {                                      \
        err = (expr);                         \
        if (err != FRAME_OK) {                \
            /* 任一字段失败：整条作废（调用方不得发布半条 Hello） */ \
            *out_len = 0u;                    \
            return err;                       \
        }                                     \
    } while (0)

    HELLO_ENCODE(frame_encode_string(&enc, HELLO_F_NODE_ID, fields->node_id));
    HELLO_ENCODE(frame_encode_string(&enc, HELLO_F_FW_VERSION, fields->fw_version));
    HELLO_ENCODE(frame_encode_string(&enc, HELLO_F_MODEL, fields->model));
    HELLO_ENCODE(frame_encode_varint(&enc, HELLO_F_CHANNEL_COUNT, fields->channel_count));
    HELLO_ENCODE(frame_encode_varint(&enc, HELLO_F_EPOCH, fields->config_epoch));
    HELLO_ENCODE(frame_encode_varint(&enc, HELLO_F_HAS_MANIFEST,
                                     fields->has_manifest ? 1u : 0u));
    if (fields->last_manifest_id != NULL && fields->last_manifest_id[0] != '\0') {
        HELLO_ENCODE(frame_encode_string(&enc, HELLO_F_LAST_MANIFEST,
                                         fields->last_manifest_id));
    }
    HELLO_ENCODE(frame_encode_string(&enc, HELLO_F_PROTO_VERSION, "2.6"));
    HELLO_ENCODE(frame_encode_varint(&enc, HELLO_F_HANDSHAKE_NONCE,
                                     fields->handshake_nonce));
    /* 字段 10–13：整组出现（§3.4） */
    HELLO_ENCODE(frame_encode_string(&enc, HELLO_F_HW_PROFILE, fields->hw_profile));
    HELLO_ENCODE(frame_encode_varint(&enc, HELLO_F_FLASH_MB, fields->flash_mb));
    HELLO_ENCODE(frame_encode_varint(&enc, HELLO_F_PSRAM, fields->psram ? 1u : 0u));
    HELLO_ENCODE(frame_encode_bytes(&enc, HELLO_F_ELF_SHA256, fields->elf_sha256,
                                    HELLO_ELF_SHA256_LEN));
#undef HELLO_ENCODE

    size_t len = frame_encoder_size(&enc);
    if (len > HELLO_ENCODED_MAX_BYTES) {
        return FRAME_ERR_OVERFLOW;
    }
    *out_len = len;
    return FRAME_OK;
}
