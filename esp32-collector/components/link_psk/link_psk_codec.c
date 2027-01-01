/**
 * @file link_psk_codec.c
 * @brief link_psk 的单 blob 编解码（纯逻辑，宿主可测）
 */
#include "link_psk.h"

#include <string.h>

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void link_psk_blob_encode(const uint8_t key[LINK_PSK_KEY_LEN],
                          uint8_t out[LINK_PSK_BLOB_BYTES])
{
    if (out == NULL) return;
    memset(out, 0, LINK_PSK_BLOB_BYTES);
    if (key == NULL) return;

    put_u32le(out + 0, LINK_PSK_MAGIC);
    out[4] = (uint8_t)LINK_PSK_VERSION;
    out[5] = (uint8_t)LINK_PSK_KEY_LEN;
    /* 6..7 保留为 0 */
    memcpy(out + 8, key, LINK_PSK_KEY_LEN);
}

esp_err_t link_psk_blob_decode(const uint8_t *blob, size_t len,
                               uint8_t key_out[LINK_PSK_KEY_LEN])
{
    if (blob == NULL || key_out == NULL) return ESP_ERR_INVALID_ARG;
    if (len != LINK_PSK_BLOB_BYTES) return ESP_ERR_INVALID_SIZE;
    if (get_u32le(blob + 0) != LINK_PSK_MAGIC) return ESP_ERR_INVALID_CRC;
    if (blob[4] != (uint8_t)LINK_PSK_VERSION) return ESP_ERR_INVALID_CRC;
    if (blob[5] != (uint8_t)LINK_PSK_KEY_LEN) return ESP_ERR_INVALID_CRC;

    memcpy(key_out, blob + 8, LINK_PSK_KEY_LEN);
    return ESP_OK;
}
