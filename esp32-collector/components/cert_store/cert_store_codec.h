/**
 * @file cert_store_codec.h
 * @brief certs 分区的**纯编解码**（槽头 / 证书包 / BLE 上传字节流 / 选槽判据）
 *
 * 为什么单独一层：这些是"有判断"的部分（CRC、SHA-256、长度前缀、损坏判定、
 * 选槽规则），必须能在**宿主**上被穷举；而 esp_partition / nvs 的胶水在
 * cert_store_idf.c 里（结构上无法宿主编译）。判据藏在 IDF 胶水里就等于没测
 * （本仓 D-24 门禁的既定口径）。
 *
 * 本头文件【不依赖 IDF】，只 include cert_store.h（它只带 esp_err.h 桩）。
 */
#ifndef EHOME_CERT_STORE_CODEC_H
#define EHOME_CERT_STORE_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cert_store.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 校验和 ── */

/** CRC-32 (IEEE 802.3, 反射, 初值 0xFFFFFFFF, 结果取反)。 */
uint32_t cert_store_crc32(const uint8_t *data, size_t len);

/** SHA-256（FIPS 180-4）。自包含实现：宿主与固件**同一份**，避免两套字节。 */
void cert_store_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

/** 三段拼接的 SHA-256（CERT_PUSH 的 sha256 覆盖 ca||cert||key，不额外分配缓冲）。 */
void cert_store_sha256_parts(const uint8_t *a, size_t alen,
                             const uint8_t *b, size_t blen,
                             const uint8_t *c, size_t clen,
                             uint8_t out[32]);

/** 摘要转小写 hex（写 64 字符 + NUL，需 65 字节）。 */
void cert_store_sha256_hex(const uint8_t digest[32], char out[65]);

/** 解析 64 位 hex（大小写均可）。返回 false 表示不是 64 个合法 hex 字符。 */
bool cert_store_sha256_hex_parse(const char *hex, uint8_t out[32]);

/* ── 槽头 ── */

typedef struct {
    uint32_t           magic;
    uint16_t           format_version;
    cert_slot_state_t  state;
    uint32_t           epoch;
    uint32_t           bundle_len;
    uint8_t            sha256[32];   /* 覆盖证书包原始字节 */
    uint32_t           crc32;        /* 覆盖本结构前 48 B */
} cert_slot_header_t;

/** 编码槽头（恰好写 CERT_SLOT_HEADER_BYTES 字节，其余补 0）。 */
void cert_store_slot_header_encode(const cert_slot_header_t *hdr,
                                  uint8_t out[CERT_SLOT_HEADER_BYTES]);

/**
 * 解码 + 校验槽头。
 * @return ESP_OK；ESP_ERR_INVALID_SIZE（长度不足）；ESP_ERR_INVALID_CRC（magic/
 *         version/CRC 任一不符 —— "这个槽没有可用记录"）。
 */
esp_err_t cert_store_slot_header_decode(const uint8_t *raw, size_t len,
                                        cert_slot_header_t *out);

/* ── 证书包 ── */

/**
 * 编码证书包（长度前缀 + 三段 PEM + 可选 16 B BLE 密钥）。
 *
 * @param sha_hex_out 可选：输出**证书包原始字节**的 SHA-256 hex（65 B）
 * @return ESP_OK；ESP_ERR_INVALID_ARG（空材料/超上限）；ESP_ERR_INVALID_SIZE（cap 不足）
 */
esp_err_t cert_store_bundle_encode(const cert_bundle_t *bundle,
                                  uint8_t *out, size_t cap, size_t *out_len,
                                  char sha_hex_out[65]);

/**
 * 解码证书包（`out` 的指针**指向 raw**，调用方持有 raw 的生命周期）。
 * 会做长度/上界/PEM 形状校验。
 */
esp_err_t cert_store_bundle_decode(const uint8_t *raw, size_t len,
                                  cert_bundle_t *out);

/** PEM 形状与长度校验（空 / 超上限 / 不是 PEM 开头 / 私钥不是私钥）。 */
esp_err_t cert_store_bundle_validate(const cert_bundle_t *bundle);

/** 解析 BLE 上传字节流：[u16 ca_len][ca][u16 cert_len][cert][u16 key_len][key]。
 *  指针指向 stream（调用方持有）；epoch 置 0、has_ble_auth_key=false。 */
esp_err_t cert_store_ble_stream_parse(const uint8_t *stream, size_t len,
                                     cert_bundle_t *out);

/* ── 选槽判据（纯函数：规则改了必须同时改宿主用例） ── */

typedef struct {
    bool                valid;   /* 槽头合法（magic/version/CRC 通过）*/
    cert_slot_header_t  hdr;
} cert_store_slot_info_t;

/**
 * 启动选槽。
 * @return CERT_SLOT_A / CERT_SLOT_B；两槽都无合法记录时返回 (cert_slot_t)-1。
 *
 * 规则（方案 §5.2）：
 *   1. 有 ACTIVE ⇒ 用它（若两个都 ACTIVE —— 只可能来自异常写入 ⇒ 取 epoch 大的）；
 *   2. 无 ACTIVE ⇒ 合法且 epoch 最大者；
 *   3. 平局（epoch 相同）⇒ A；
 *   4. 都不合法 ⇒ -1（调用方回退旧 NVS）。
 */
cert_slot_t cert_store_select_slot(const cert_store_slot_info_t slots[CERT_SLOT_COUNT]);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_CERT_STORE_CODEC_H */