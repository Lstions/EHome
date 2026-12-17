/**
 * @file ota_nvs_meta.c
 * @brief 单 blob replay 元数据编解码（纯 C，宿主可测）
 */

#include "ota_nvs_meta.h"

#include <string.h>

const char *const OTA_NVS_LEGACY_KEYS[] = OTA_NVS_LEGACY_KEYS_INIT;
const size_t OTA_NVS_LEGACY_KEY_COUNT =
    sizeof(OTA_NVS_LEGACY_KEYS) / sizeof(OTA_NVS_LEGACY_KEYS[0]);

/* 显式小端读写：blob 必须与结构体 padding/对齐无关，否则同一份固件在
 * Xtensa（固件）与 x86_64（host tests）上的字节布局可能不同。 */
static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    put_u32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFULL));
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

/* 定长字符串字段：写满 cap-1 字节并强制 NUL 结尾（超长按截断处理，
 * 身份摘要另算，不接受静默混淆）。 */
static void put_str(uint8_t *p, const char *s, size_t cap)
{
    if (cap == 0) return;
    size_t n = 0;
    if (s) {
        n = strlen(s);
        if (n > cap - 1) n = cap - 1;
        memcpy(p, s, n);
    }
    memset(p + n, 0, cap - n);
}

static void get_str(const uint8_t *p, size_t cap, char *out, size_t out_cap)
{
    if (out_cap == 0) return;
    size_t n = 0;
    while (n < cap && p[n] != '\0') n++;
    if (n > out_cap - 1) n = out_cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}

uint32_t ota_nvs_meta_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    if (!data) return 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
        }
    }
    return ~crc;
}

void ota_nvs_meta_reset(ota_nvs_meta_t *meta)
{
    if (!meta) return;
    memset(meta, 0, sizeof(*meta));
    meta->magic = OTA_NVS_META_MAGIC;
    meta->version = (uint8_t)OTA_NVS_META_VERSION;
}

size_t ota_nvs_meta_encode(const ota_nvs_meta_t *meta, uint8_t *out, size_t cap)
{
    if (!meta || !out || cap < OTA_NVS_META_BLOB_SIZE) return 0;

    put_u32(out + OTA_NVS_META_OFF_MAGIC, OTA_NVS_META_MAGIC);
    out[OTA_NVS_META_OFF_VERSION] = (uint8_t)OTA_NVS_META_VERSION;
    out[OTA_NVS_META_OFF_STATE] = meta->state;
    out[OTA_NVS_META_OFF_PROGRESS_STATUS] = meta->progress_status;
    out[OTA_NVS_META_OFF_PROGRESS_PCT] = meta->progress_pct;
    put_str(out + OTA_NVS_META_OFF_FW_VERSION, meta->fw_version,
            OTA_NVS_META_FW_VERSION_MAX);
    put_str(out + OTA_NVS_META_OFF_CHECKSUM, meta->checksum,
            OTA_NVS_META_CHECKSUM_MAX);
    put_str(out + OTA_NVS_META_OFF_OTA_ID, meta->ota_id,
            OTA_NVS_META_OTA_ID_MAX);
    memcpy(out + OTA_NVS_META_OFF_CMD_DIGEST, meta->cmd_digest,
           OTA_NVS_META_DIGEST_LEN);
    put_u64(out + OTA_NVS_META_OFF_SIZE_BYTES, meta->size_bytes);
    put_u32(out + OTA_NVS_META_OFF_SEQUENCE, meta->sequence);
    put_str(out + OTA_NVS_META_OFF_ERROR, meta->error,
            OTA_NVS_META_ERROR_MAX);
    put_u32(out + OTA_NVS_META_OFF_CRC32,
            ota_nvs_meta_crc32(out, OTA_NVS_META_OFF_CRC32));
    return OTA_NVS_META_BLOB_SIZE;
}

bool ota_nvs_meta_decode(const uint8_t *blob, size_t len, ota_nvs_meta_t *out)
{
    if (!blob || !out) return false;
    /* 长度不符 ⇒ 半写（写了一半断电）或旧格式。视为「无 replay」。 */
    if (len != OTA_NVS_META_BLOB_SIZE) return false;
    if (get_u32(blob + OTA_NVS_META_OFF_MAGIC) != OTA_NVS_META_MAGIC) return false;
    if (blob[OTA_NVS_META_OFF_VERSION] != (uint8_t)OTA_NVS_META_VERSION) return false;
    if (get_u32(blob + OTA_NVS_META_OFF_CRC32) != ota_nvs_meta_crc32(blob, OTA_NVS_META_OFF_CRC32))
        return false;

    ota_nvs_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.magic = OTA_NVS_META_MAGIC;
    meta.version = (uint8_t)OTA_NVS_META_VERSION;
    meta.state = blob[OTA_NVS_META_OFF_STATE];
    meta.progress_status = blob[OTA_NVS_META_OFF_PROGRESS_STATUS];
    meta.progress_pct = blob[OTA_NVS_META_OFF_PROGRESS_PCT];
    get_str(blob + OTA_NVS_META_OFF_FW_VERSION, OTA_NVS_META_FW_VERSION_MAX,
            meta.fw_version, sizeof(meta.fw_version));
    get_str(blob + OTA_NVS_META_OFF_CHECKSUM, OTA_NVS_META_CHECKSUM_MAX,
            meta.checksum, sizeof(meta.checksum));
    get_str(blob + OTA_NVS_META_OFF_OTA_ID, OTA_NVS_META_OTA_ID_MAX,
            meta.ota_id, sizeof(meta.ota_id));
    memcpy(meta.cmd_digest, blob + OTA_NVS_META_OFF_CMD_DIGEST,
           OTA_NVS_META_DIGEST_LEN);
    meta.size_bytes = get_u64(blob + OTA_NVS_META_OFF_SIZE_BYTES);
    meta.sequence = get_u32(blob + OTA_NVS_META_OFF_SEQUENCE);
    get_str(blob + OTA_NVS_META_OFF_ERROR, OTA_NVS_META_ERROR_MAX,
            meta.error, sizeof(meta.error));
    meta.crc32 = get_u32(blob + OTA_NVS_META_OFF_CRC32);
    *out = meta;
    return true;
}

bool ota_nvs_meta_has_identity(const ota_nvs_meta_t *meta)
{
    return meta && meta->ota_id[0] != '\0';
}
