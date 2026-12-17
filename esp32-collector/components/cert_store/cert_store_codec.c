/**
 * @file cert_store_codec.c
 * @brief certs 分区纯编解码实现（槽头 / 证书包 / BLE 字节流 / 选槽）
 */
#include "cert_store_codec.h"

#include <string.h>

/* ══════════════════════════ CRC-32 ══════════════════════════ */

uint32_t cert_store_crc32(const uint8_t *data, size_t len)
{
    static const uint32_t table[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };

    uint32_t crc = 0xFFFFFFFFu;
    if (data != NULL) {
        for (size_t i = 0; i < len; i++) {
            crc = (crc >> 4) ^ table[(crc ^ data[i]) & 0x0Fu];
            crc = (crc >> 4) ^ table[(crc ^ (data[i] >> 4)) & 0x0Fu];
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ══════════════════════════ SHA-256 ══════════════════════════
 *
 * 自包含实现（FIPS 180-4）。为什么不用 mbedtls_sha256：
 *   1. 宿主测试要能算同一个摘要（否则"设备侧算的"与"测试侧算的"是两套实现，
 *      而它们的**一致性**从未被验证 —— 本仓已有过这种"两处语义"的教训）；
 *   2. cert_store 不该为了算哈希而依赖 tls 组件的编译选项。
 * 代码量约 70 行，越界/回绕都只影响本函数，风险可控（且有已知向量用例）。
 */

typedef struct {
    uint32_t h[8];
    uint64_t total_bytes;
    uint8_t  block[64];
    size_t   block_len;
} cert_sha256_ctx_t;

static uint32_t cert_rotr32(uint32_t v, unsigned n)
{
    return (v >> n) | (v << (32u - n));
}

static void cert_sha256_block(cert_sha256_ctx_t *c, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    uint32_t w[64];
    for (unsigned i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (unsigned i = 16; i < 64; i++) {
        const uint32_t s0 = cert_rotr32(w[i - 15], 7) ^ cert_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = cert_rotr32(w[i - 2], 17) ^ cert_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];

    for (unsigned i = 0; i < 64; i++) {
        const uint32_t s1 = cert_rotr32(e, 6) ^ cert_rotr32(e, 11) ^ cert_rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
        const uint32_t s0 = cert_rotr32(a, 2) ^ cert_rotr32(a, 13) ^ cert_rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        const uint32_t t2 = s0 + maj;

        hh = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }

    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
}

static void cert_sha256_init(cert_sha256_ctx_t *c)
{
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u;
    c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu;
    c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total_bytes = 0;
    c->block_len = 0;
}

static void cert_sha256_update(cert_sha256_ctx_t *c, const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) return;
    c->total_bytes += (uint64_t)len;
    while (len > 0) {
        if (c->block_len == 0 && len >= 64) {
            cert_sha256_block(c, data);
            data += 64;
            len -= 64;
            continue;
        }
        const size_t take = 64u - c->block_len;
        const size_t n = (len < take) ? len : take;
        memcpy(c->block + c->block_len, data, n);
        c->block_len += n;
        data += n;
        len -= n;
        if (c->block_len == 64) {
            cert_sha256_block(c, c->block);
            c->block_len = 0;
        }
    }
}

static void cert_sha256_final(cert_sha256_ctx_t *c, uint8_t out[32])
{
    const uint64_t bits = c->total_bytes * 8u;
    uint8_t pad = 0x80;
    cert_sha256_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->block_len != 56) {
        cert_sha256_update(c, &zero, 1);
    }
    uint8_t lenbuf[8];
    for (unsigned i = 0; i < 8; i++) {
        lenbuf[i] = (uint8_t)(bits >> (56u - 8u * i));
    }
    /* 直接喂 8 字节长度：此时 block_len == 56，正好收尾一个块。 */
    cert_sha256_update(c, lenbuf, 8);

    for (unsigned i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->h[i]);
    }
}

void cert_store_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    cert_sha256_ctx_t c;
    cert_sha256_init(&c);
    cert_sha256_update(&c, data, len);
    cert_sha256_final(&c, out);
}

void cert_store_sha256_parts(const uint8_t *a, size_t alen,
                             const uint8_t *b, size_t blen,
                             const uint8_t *c, size_t clen,
                             uint8_t out[32])
{
    cert_sha256_ctx_t ctx;
    cert_sha256_init(&ctx);
    cert_sha256_update(&ctx, a, alen);
    cert_sha256_update(&ctx, b, blen);
    cert_sha256_update(&ctx, c, clen);
    cert_sha256_final(&ctx, out);
}

void cert_store_sha256_hex(const uint8_t digest[32], char out[65])
{
    static const char hexd[] = "0123456789abcdef";
    if (digest == NULL || out == NULL) return;
    for (unsigned i = 0; i < 32; i++) {
        out[i * 2] = hexd[digest[i] >> 4];
        out[i * 2 + 1] = hexd[digest[i] & 0x0Fu];
    }
    out[64] = '\0';
}

static int cert_hex_nibble(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

bool cert_store_sha256_hex_parse(const char *hex, uint8_t out[32])
{
    if (hex == NULL || out == NULL) return false;
    if (strlen(hex) != 64) return false;
    for (unsigned i = 0; i < 32; i++) {
        const int hi = cert_hex_nibble(hex[i * 2]);
        const int lo = cert_hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/* ══════════════════════════ 小端读写 ══════════════════════════ */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

size_t cert_store_record_bytes(size_t bundle_len)
{
    /* 4 字节向上取整：esp_partition_write 要求长度是 4 的倍数。 */
    return CERT_SLOT_HEADER_BYTES + ((bundle_len + 3u) & ~(size_t)3u);
}

/* ══════════════════════════ 槽头 ══════════════════════════ */

void cert_store_slot_header_encode(const cert_slot_header_t *hdr,
                                   uint8_t out[CERT_SLOT_HEADER_BYTES])
{
    if (out == NULL) return;
    memset(out, 0, CERT_SLOT_HEADER_BYTES);
    if (hdr == NULL) return;

    put_u32(out + 0, hdr->magic);
    put_u16(out + 4, hdr->format_version);
    put_u16(out + 6, (uint16_t)hdr->state);
    put_u32(out + 8, hdr->epoch);
    put_u32(out + 12, hdr->bundle_len);
    memcpy(out + 16, hdr->sha256, 32);
    put_u32(out + 48, cert_store_crc32(out, 48));
}

esp_err_t cert_store_slot_header_decode(const uint8_t *raw, size_t len,
                                        cert_slot_header_t *out)
{
    if (raw == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    if (len < CERT_SLOT_HEADER_BYTES) return ESP_ERR_INVALID_SIZE;

    cert_slot_header_t h;
    h.magic          = get_u32(raw + 0);
    h.format_version = get_u16(raw + 4);
    h.state          = (cert_slot_state_t)get_u16(raw + 6);
    h.epoch          = get_u32(raw + 8);
    h.bundle_len     = get_u32(raw + 12);
    memcpy(h.sha256, raw + 16, 32);
    h.crc32          = get_u32(raw + 48);

    /* 三个判据缺一不可：magic 判"这是我们的记录"，version 判"读得懂"，
     * CRC 判"没被半写"。任一不符都当作**该槽没有可用记录**。 */
    if (h.magic != CERT_SLOT_MAGIC) return ESP_ERR_INVALID_CRC;
    if (h.format_version != CERT_SLOT_FORMAT_VERSION) return ESP_ERR_INVALID_CRC;
    if (cert_store_crc32(raw, 48) != h.crc32) return ESP_ERR_INVALID_CRC;
    if (h.bundle_len == 0 || h.bundle_len > CERT_BUNDLE_MAX_BYTES) {
        return ESP_ERR_INVALID_CRC;
    }
    if (cert_store_record_bytes(h.bundle_len) > CERT_STORE_SLOT_BYTES) {
        return ESP_ERR_INVALID_CRC;
    }
    if (h.state != CERT_SLOT_PROVISIONAL && h.state != CERT_SLOT_ACTIVE &&
        h.state != CERT_SLOT_STANDBY) {
        return ESP_ERR_INVALID_CRC;
    }

    *out = h;
    return ESP_OK;
}

/* ══════════════════════════ 证书包 ══════════════════════════ */

static bool pem_looks_like_cert(const uint8_t *pem, size_t len)
{
    static const char kBegin[] = "-----BEGIN CERTIFICATE-----";
    if (pem == NULL || len < sizeof(kBegin)) return false;
    return memcmp(pem, kBegin, sizeof(kBegin) - 1u) == 0;
}

static bool pem_looks_like_key(const uint8_t *pem, size_t len)
{
    static const char kBegin[] = "-----BEGIN ";
    static const char kKeyTag[] = "PRIVATE KEY";
    if (pem == NULL || len < sizeof(kBegin)) return false;
    if (memcmp(pem, kBegin, sizeof(kBegin) - 1u) != 0) return false;
    /* 不限定 RSA/EC/无加密前缀，只要求是私钥块 —— 具体算法交给 mbedTLS。
     * 但必须**明确不是**公钥/证书（那是最容易写错的两种错材料）。 */
    for (size_t i = 0; i + sizeof(kKeyTag) - 1u <= len; i++) {
        if (memcmp(pem + i, kKeyTag, sizeof(kKeyTag) - 1u) == 0) return true;
    }
    return false;
}

esp_err_t cert_store_bundle_validate(const cert_bundle_t *bundle)
{
    if (bundle == NULL) return ESP_ERR_INVALID_ARG;

    if (bundle->ca_pem == NULL || bundle->ca_len == 0 ||
        bundle->cert_pem == NULL || bundle->cert_len == 0 ||
        bundle->key_pem == NULL || bundle->key_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 上限：不放宽（超上限时 mbedTLS 侧会在运行期才失败，那时已写进分区）。 */
    if (bundle->ca_len > CERT_PEM_MAX_BYTES ||
        bundle->cert_len > CERT_PEM_MAX_BYTES ||
        bundle->key_len > CERT_PEM_MAX_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    /* 内嵌 NUL 会让 mbedTLS 提前截断 ⇒ 整份材料静默作废。 */
    if (memchr(bundle->ca_pem, 0, bundle->ca_len) != NULL ||
        memchr(bundle->cert_pem, 0, bundle->cert_len) != NULL ||
        memchr(bundle->key_pem, 0, bundle->key_len) != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!pem_looks_like_cert(bundle->ca_pem, bundle->ca_len)) return ESP_ERR_INVALID_ARG;
    if (!pem_looks_like_cert(bundle->cert_pem, bundle->cert_len)) return ESP_ERR_INVALID_ARG;
    if (!pem_looks_like_key(bundle->key_pem, bundle->key_len)) return ESP_ERR_INVALID_ARG;

    return ESP_OK;
}

esp_err_t cert_store_bundle_encode(const cert_bundle_t *bundle,
                                   uint8_t *out, size_t cap, size_t *out_len,
                                   char sha_hex_out[65])
{
    esp_err_t err = cert_store_bundle_validate(bundle);
    if (err != ESP_OK) return err;
    if (out == NULL || out_len == NULL) return ESP_ERR_INVALID_ARG;

    const size_t need = CERT_BUNDLE_HEADER_BYTES + bundle->ca_len +
                        bundle->cert_len + bundle->key_len;
    if (cap < need) return ESP_ERR_INVALID_SIZE;

    put_u16(out + 0, (uint16_t)bundle->ca_len);
    put_u16(out + 2, (uint16_t)bundle->cert_len);
    put_u16(out + 4, (uint16_t)bundle->key_len);
    put_u16(out + 6, (uint16_t)(bundle->has_ble_auth_key ? CERT_BUNDLE_FLAG_BLE_AUTH_KEY : 0u));
    if (bundle->has_ble_auth_key) {
        memcpy(out + 8, bundle->ble_auth_key, CERT_BLE_AUTH_KEY_LEN);
    } else {
        memset(out + 8, 0, CERT_BLE_AUTH_KEY_LEN);
    }

    size_t pos = CERT_BUNDLE_HEADER_BYTES;
    memcpy(out + pos, bundle->ca_pem, bundle->ca_len);   pos += bundle->ca_len;
    memcpy(out + pos, bundle->cert_pem, bundle->cert_len); pos += bundle->cert_len;
    memcpy(out + pos, bundle->key_pem, bundle->key_len);  pos += bundle->key_len;

    if (sha_hex_out != NULL) {
        uint8_t digest[32];
        cert_store_sha256(out, pos, digest);
        cert_store_sha256_hex(digest, sha_hex_out);
    }

    *out_len = pos;
    return ESP_OK;
}

esp_err_t cert_store_bundle_decode(const uint8_t *raw, size_t len,
                                   cert_bundle_t *out)
{
    if (raw == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    if (len < CERT_BUNDLE_HEADER_BYTES) return ESP_ERR_INVALID_SIZE;

    const size_t ca_len   = get_u16(raw + 0);
    const size_t cert_len = get_u16(raw + 2);
    const size_t key_len  = get_u16(raw + 4);
    const uint16_t flags  = get_u16(raw + 6);

    if (ca_len == 0 || cert_len == 0 || key_len == 0) return ESP_ERR_INVALID_SIZE;
    if (ca_len > CERT_PEM_MAX_BYTES || cert_len > CERT_PEM_MAX_BYTES ||
        key_len > CERT_PEM_MAX_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    /* 严格相等：分区里多余字节只能是 4 字节对齐的填充（全 0）。 */
    const size_t need = CERT_BUNDLE_HEADER_BYTES + ca_len + cert_len + key_len;
    if (need > len) return ESP_ERR_INVALID_SIZE;
    if (cert_store_record_bytes(need) < len) return ESP_ERR_INVALID_SIZE;   /* 填充过多 */
    for (size_t i = need; i < len; i++) {
        if (raw[i] != 0) return ESP_ERR_INVALID_SIZE;   /* 填充必须是 0 */
    }

    cert_bundle_t b;
    memset(&b, 0, sizeof(b));
    b.ca_pem   = raw + CERT_BUNDLE_HEADER_BYTES;
    b.ca_len   = ca_len;
    b.cert_pem = b.ca_pem + ca_len;
    b.cert_len = cert_len;
    b.key_pem  = b.cert_pem + cert_len;
    b.key_len  = key_len;
    b.has_ble_auth_key = (flags & CERT_BUNDLE_FLAG_BLE_AUTH_KEY) != 0;
    if (b.has_ble_auth_key) {
        memcpy(b.ble_auth_key, raw + 8, CERT_BLE_AUTH_KEY_LEN);
    }

    esp_err_t err = cert_store_bundle_validate(&b);
    if (err != ESP_OK) return err;

    *out = b;
    return ESP_OK;
}

esp_err_t cert_store_ble_stream_parse(const uint8_t *stream, size_t len,
                                      cert_bundle_t *out)
{
    if (stream == NULL || out == NULL) return ESP_ERR_INVALID_ARG;

    size_t pos = 0;
    const uint8_t *parts[3] = { NULL, NULL, NULL };
    size_t lens[3] = { 0, 0, 0 };

    for (unsigned i = 0; i < 3; i++) {
        if (pos + 2u > len) return ESP_ERR_INVALID_SIZE;
        const size_t n = get_u16(stream + pos);
        pos += 2u;
        if (n == 0) return ESP_ERR_INVALID_SIZE;
        if (n > CERT_PEM_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
        if (pos + n > len) return ESP_ERR_INVALID_SIZE;
        parts[i] = stream + pos;
        lens[i] = n;
        pos += n;
    }
    if (pos != len) return ESP_ERR_INVALID_SIZE;   /* 尾部多余字节 */

    cert_bundle_t b;
    memset(&b, 0, sizeof(b));
    b.ca_pem = parts[0];   b.ca_len = lens[0];
    b.cert_pem = parts[1]; b.cert_len = lens[1];
    b.key_pem = parts[2];  b.key_len = lens[2];
    b.has_ble_auth_key = false;
    b.epoch = 0;

    esp_err_t err = cert_store_bundle_validate(&b);
    if (err != ESP_OK) return err;

    *out = b;
    return ESP_OK;
}

/* ══════════════════════════ 选槽 ══════════════════════════ */

cert_slot_t cert_store_select_slot(const cert_store_slot_info_t slots[CERT_SLOT_COUNT])
{
    if (slots == NULL) return (cert_slot_t)-1;

    /* ① 有 ACTIVE 就用它。两个都 ACTIVE 属于异常写入（正常只应一个），
     *    取 epoch 大的：那才是"最近一次激活"的槽。 */
    int active = -1;
    for (int i = 0; i < CERT_SLOT_COUNT; i++) {
        if (!slots[i].valid || slots[i].hdr.state != CERT_SLOT_ACTIVE) continue;
        if (active < 0 || slots[i].hdr.epoch > slots[active].hdr.epoch) active = i;
    }
    if (active >= 0) return (cert_slot_t)active;

    /* ② 无 ACTIVE：合法且 epoch 最大者（平局取 A —— 规则要确定，不能靠遍历顺序）。 */
    int best = -1;
    for (int i = 0; i < CERT_SLOT_COUNT; i++) {
        if (!slots[i].valid) continue;
        if (best < 0 || slots[i].hdr.epoch > slots[best].hdr.epoch) best = i;
    }
    return (best < 0) ? (cert_slot_t)-1 : (cert_slot_t)best;
}
