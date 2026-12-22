/**
 * @file fw_identity.c
 * @brief EHOMEID1 身份块解析/扫描 + 统一流式镜像校验（纯 C，可宿主编译）。
 */
#include "fw_identity.h"

#include <string.h>

/* 生成源码（CMake 构建目录 generated/fw_identity_block.c）定义的 72 字节只读数组。 */
extern const uint8_t ehome_fw_identity_block[FW_IDENTITY_BLOCK_SIZE];

/* 魔数字节不能以连续明文出现在 .rodata：扫描规则把任意出现魔数但不合法 72B 块的
 * 位置判为“身份块损坏”，若代码里保留魔数字符串常量，固件会被自己的字面量判坏。
 * 这里用 XOR 掩码表在运行时还原，避免固件镜像里出现第二个明文魔数。 */
static const uint8_t kMagicMasked[8] = {
    (uint8_t)('E' ^ 0x5A), (uint8_t)('H' ^ 0x5A), (uint8_t)('O' ^ 0x5A),
    (uint8_t)('M' ^ 0x5A), (uint8_t)('E' ^ 0x5A), (uint8_t)('I' ^ 0x5A),
    (uint8_t)('D' ^ 0x5A), (uint8_t)('1' ^ 0x5A),
};

static uint8_t magic_byte(size_t i)
{
    return (uint8_t)(kMagicMasked[i] ^ 0x5A);
}

static bool bytes_are_magic(const uint8_t *p)
{
    for (size_t i = 0; i < FW_IDENTITY_MAGIC_LEN; i++) {
        if (p[i] != magic_byte(i)) {
            return false;
        }
    }
    return true;
}

/* ========================================================================= */
/* CRC-32 IEEE 802.3（zlib crc32 同口径）                                     */
/* ========================================================================= */
static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint16_t rd_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ========================================================================= */
/* 字符串字段规则（§3.2）                                                     */
/* ========================================================================= */
static bool is_printable_ascii(uint8_t c)
{
    return c >= 0x20u && c <= 0x7Eu;
}

/* 设备编译档位必须是目录内合法的 profile id；裸构建的 unknown 占位不可用于 OTA。 */
static bool profile_id_valid_for_ota(const char *p)
{
    if (p == NULL) {
        return false;
    }
    size_t len = 0;
    while (len < 16u && p[len] != '\0') {
        len++;
    }
    if (len == 0u || len > 15u || strcmp(p, "unknown") == 0) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (i == 0u) {
            if (!alnum) {
                return false;
            }
        } else if (!alnum && c != '-') {
            return false;
        }
    }
    return true;
}

/**
 * @brief 解析定宽 C 字符串：必须有 NUL 终止；首个 NUL 之后必须全 0。
 * @param out 输出（容量 width，NUL 结尾）；可为 NULL
 * @return 字符串长度；-1 表示非法（无 NUL / NUL 后非零 / 非可打印 ASCII）
 */
static int parse_fixed_cstr(const uint8_t *field, size_t width, char *out)
{
    size_t len = 0;
    while (len < width && field[len] != 0u) {
        if (!is_printable_ascii(field[len])) {
            return -1;
        }
        len++;
    }
    if (len == width) {
        return -1; /* 无 NUL 终止 */
    }
    for (size_t i = len; i < width; i++) {
        if (field[i] != 0u) {
            return -1; /* 首个 NUL 之后必须全 0 */
        }
    }
    if (out != NULL) {
        memcpy(out, field, len);
        out[len] = '\0';
    }
    return (int)len;
}

static bool valid_profile_string(const uint8_t *field)
{
    char profile[FW_IDENTITY_PROFILE_FIELD];
    int len = parse_fixed_cstr(field, FW_IDENTITY_PROFILE_FIELD, profile);
    if (len < 1 || len > (int)FW_IDENTITY_PROFILE_MAX) {
        return false;
    }
    if (!((profile[0] >= 'a' && profile[0] <= 'z') ||
          (profile[0] >= '0' && profile[0] <= '9'))) {
        return false;
    }
    for (int i = 1; i < len; i++) {
        char c = profile[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

/** X.Y.Z：digits '.' digits '.' digits，总长 <= 31。 */
static bool valid_version_string(const uint8_t *field)
{
    char version[FW_IDENTITY_VERSION_FIELD];
    int len = parse_fixed_cstr(field, FW_IDENTITY_VERSION_FIELD, version);
    if (len < 5 || len > (int)FW_IDENTITY_VERSION_MAX) {
        return false;
    }
    int dots = 0;
    int digits_in_segment = 0;
    for (int i = 0; i < len; i++) {
        char c = version[i];
        if (c >= '0' && c <= '9') {
            digits_in_segment++;
        } else if (c == '.' && dots < 2 && digits_in_segment > 0) {
            dots++;
            digits_in_segment = 0;
        } else {
            return false;
        }
    }
    return dots == 2 && digits_in_segment > 0;
}

/* ========================================================================= */
/* 块级解析                                                                   */
/* ========================================================================= */
bool fw_identity_parse_block(const uint8_t *data, size_t len, fw_image_identity_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (data == NULL || len != FW_IDENTITY_BLOCK_SIZE) {
        return false;
    }
    if (!bytes_are_magic(data + FW_IDENTITY_OFF_MAGIC)) {
        return false;
    }
    if (data[FW_IDENTITY_OFF_FORMAT_VERSION] != FW_IDENTITY_FORMAT_VERSION) {
        return false;
    }
    if (data[FW_IDENTITY_OFF_FLAGS] != 0u) {
        return false;
    }
    uint8_t psram = data[FW_IDENTITY_OFF_PSRAM];
    if (psram > 1u) {
        return false;
    }
    if (data[FW_IDENTITY_OFF_RESERVED0] != 0u) {
        return false;
    }
    if (!valid_profile_string(data + FW_IDENTITY_OFF_PROFILE)) {
        return false;
    }
    if (!valid_version_string(data + FW_IDENTITY_OFF_VERSION)) {
        return false;
    }
    if (data[FW_IDENTITY_OFF_RESERVED4 + 0] != 0u ||
        data[FW_IDENTITY_OFF_RESERVED4 + 1] != 0u ||
        data[FW_IDENTITY_OFF_RESERVED4 + 2] != 0u ||
        data[FW_IDENTITY_OFF_RESERVED4 + 3] != 0u) {
        return false;
    }
    uint32_t expect_crc = rd_u32le(data + FW_IDENTITY_OFF_CRC32);
    if (crc32_ieee(data, FW_IDENTITY_OFF_CRC32) != expect_crc) {
        return false;
    }
    if (out != NULL) {
        (void)parse_fixed_cstr(data + FW_IDENTITY_OFF_PROFILE, FW_IDENTITY_PROFILE_FIELD,
                               out->profile);
        (void)parse_fixed_cstr(data + FW_IDENTITY_OFF_VERSION, FW_IDENTITY_VERSION_FIELD,
                               out->version);
        out->chip_id = rd_u16le(data + FW_IDENTITY_OFF_CHIP_ID);
        out->flash_mb = rd_u16le(data + FW_IDENTITY_OFF_FLASH_MB);
        out->psram = (psram != 0u);
    }
    return true;
}

/* ========================================================================= */
/* 流式扫描（71 字节重叠；逐字节匹配魔数）                                    */
/* ========================================================================= */
void fw_identity_scanner_init(fw_identity_scanner_t *s)
{
    if (s == NULL) {
        return;
    }
    memset(s, 0, sizeof(*s));
}

void fw_identity_scanner_feed(fw_identity_scanner_t *s, const uint8_t *data, size_t len)
{
    if (s == NULL || data == NULL || len == 0 || s->invalid != 0u) {
        if (s != NULL && s->invalid == 0u) {
            s->pos += len;
        }
        return;
    }
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        if (s->cand_len > 0u) {
            s->cand[s->cand_len++] = b;
            if (s->cand_len == FW_IDENTITY_BLOCK_SIZE) {
                fw_image_identity_t id;
                if (!fw_identity_parse_block(s->cand, FW_IDENTITY_BLOCK_SIZE, &id)) {
                    s->invalid = 1u;
                    s->pos++;
                    return;
                }
                s->valid_count++;
                if (s->valid_count == 1u) {
                    s->valid_offset = s->pos - (FW_IDENTITY_BLOCK_SIZE - 1u);
                    s->identity = id;
                } else {
                    /* 合法身份块多于一个 → 损坏（§3.2 扫描规则） */
                    s->invalid = 1u;
                    s->pos++;
                    return;
                }
                s->cand_len = 0u;
                s->match_len = 0u;
            }
        } else if (b == magic_byte(s->match_len)) {
            s->match_len++;
            if (s->match_len == FW_IDENTITY_MAGIC_LEN) {
                for (size_t k = 0; k < FW_IDENTITY_MAGIC_LEN; k++) {
                    s->cand[k] = magic_byte(k);
                }
                s->cand_len = FW_IDENTITY_MAGIC_LEN;
                s->match_len = 0u;
            }
        } else {
            /* "EHOMEID1" 没有自重叠前缀/后缀；失配后只需看当前字节是否重新开始 'E'。 */
            s->match_len = (b == (uint8_t)'E') ? 1u : 0u;
        }
        s->pos++;
    }
}

fw_identity_scan_result_t fw_identity_scanner_finish(fw_identity_scanner_t *s,
                                                     fw_image_identity_t *out,
                                                     uint32_t *offset)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (offset != NULL) {
        *offset = 0u;
    }
    if (s == NULL) {
        return FW_IDENTITY_SCAN_INVALID;
    }
    if (s->invalid != 0u || s->cand_len > 0u) {
        /* 魔数出现但后续字段非法，或魔数后不足 72 字节到 EOF（截断） */
        return FW_IDENTITY_SCAN_INVALID;
    }
    if (s->valid_count == 0u) {
        return FW_IDENTITY_SCAN_NO_IDENTITY;
    }
    if (s->valid_count > 1u) {
        return FW_IDENTITY_SCAN_INVALID;
    }
    if (out != NULL) {
        *out = s->identity;
    }
    if (offset != NULL) {
        *offset = (uint32_t)s->valid_offset;
    }
    return FW_IDENTITY_SCAN_OK;
}

fw_identity_scan_result_t fw_identity_scan_buffer(const uint8_t *data, size_t len,
                                                  fw_image_identity_t *out,
                                                  uint32_t *offset)
{
    fw_identity_scanner_t sc;
    fw_identity_scanner_init(&sc);
    if (data != NULL && len > 0) {
        fw_identity_scanner_feed(&sc, data, len);
    }
    return fw_identity_scanner_finish(&sc, out, offset);
}

/* ========================================================================= */
/* 自包含 SHA-256（避免 fw_identity 依赖 mbedtls/PSA，宿主可直接编译）        */
/* ========================================================================= */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} fw_sha256_ctx_t;

static const uint32_t kSha256K[64] = {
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

static uint32_t rotr32(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(fw_sha256_ctx_t *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + kSha256K[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(fw_sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->datalen = 0;
}

static void sha256_update(fw_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512u;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final(fw_sha256_ctx_t *ctx, uint8_t out[32])
{
    size_t i = ctx->datalen;
    ctx->data[i++] = 0x80u;
    if (i > 56) {
        while (i < 64) {
            ctx->data[i++] = 0u;
        }
        sha256_transform(ctx, ctx->data);
        i = 0;
    }
    while (i < 56) {
        ctx->data[i++] = 0u;
    }
    uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->datalen * 8u;
    for (int k = 0; k < 8; k++) {
        ctx->data[63 - k] = (uint8_t)((total_bits >> (8 * k)) & 0xFFu);
    }
    sha256_transform(ctx, ctx->data);
    for (int k = 0; k < 8; k++) {
        out[k * 4] = (uint8_t)(ctx->state[k] >> 24);
        out[k * 4 + 1] = (uint8_t)(ctx->state[k] >> 16);
        out[k * 4 + 2] = (uint8_t)(ctx->state[k] >> 8);
        out[k * 4 + 3] = (uint8_t)(ctx->state[k]);
    }
}

/* ========================================================================= */
/* 镜像头/app descriptor 解析                                                */
/* ========================================================================= */
static bool parse_image_header(const uint8_t header[FW_IMAGE_HEADER_SIZE],
                               uint16_t *chip_id, uint16_t *flash_mb,
                               char version[FW_IDENTITY_VERSION_FIELD])
{
    static const uint16_t kFlashBySpiSize[8] = { 1, 2, 4, 8, 16, 32, 64, 128 };

    if (header[0] != FW_IMAGE_MAGIC) {
        return false;
    }
    if (rd_u32le(header + 0x20) != FW_IMAGE_DESC_MAGIC) {
        return false;
    }
    int vlen = parse_fixed_cstr(header + 0x30, FW_IDENTITY_VERSION_FIELD, version);
    if (vlen < 1) {
        return false;
    }
    char project[32];
    int plen = parse_fixed_cstr(header + 0x50, sizeof(project), project);
    if (plen < 0 || strcmp(project, "ehome_collector") != 0) {
        return false;
    }
    uint8_t spi_size = (uint8_t)(header[0x03] >> 4);
    if (spi_size > 7u) {
        return false;
    }
    *chip_id = rd_u16le(header + 0x0C);
    *flash_mb = kFlashBySpiSize[spi_size];
    return true;
}

/* ========================================================================= */
/* 统一流式校验                                                               */
/* ========================================================================= */
fw_validate_result_t fw_validate_image(fw_image_read_fn read, void *ctx, uint64_t total_len,
                                       const fw_expected_t *expected,
                                       fw_validate_workspace_t *ws,
                                       fw_image_identity_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (read == NULL || expected == NULL || expected->device == NULL ||
        expected->expected_artifact_sha256 == NULL || expected->expected_size == 0u ||
        ws == NULL || ws->buf == NULL || ws->buf_len == 0u || total_len == 0u ||
        total_len > (uint64_t)UINT32_MAX) {
        return FW_VALIDATE_IMAGE_INVALID;
    }
    if (!profile_id_valid_for_ota(expected->device->profile)) {
        return FW_VALIDATE_PROFILE_MISMATCH;
    }
    if (expected->device->ota_slot_bytes == 0u) {
        return FW_VALIDATE_IMAGE_INVALID;
    }
    if (total_len < FW_IMAGE_HEADER_SIZE) {
        return FW_VALIDATE_IMAGE_INVALID;
    }

    const fw_device_profile_t *dev = expected->device;
    uint8_t header[FW_IMAGE_HEADER_SIZE];
    size_t header_len = 0;
    bool header_parsed = false;
    uint16_t image_chip_id = 0;
    uint16_t image_flash_mb = 0;
    char image_version[FW_IDENTITY_VERSION_FIELD];
    memset(image_version, 0, sizeof(image_version));

    fw_sha256_ctx_t sha;
    sha256_init(&sha);
    fw_identity_scanner_t sc;
    fw_identity_scanner_init(&sc);

    fw_validate_result_t result = FW_VALIDATE_OK;
    bool io_error = false;
    uint64_t offset = 0;

    while (offset < total_len) {
        size_t want = ws->buf_len;
        if ((uint64_t)want > total_len - offset) {
            want = (size_t)(total_len - offset);
        }
        size_t got = 0;
        esp_err_t rerr = read(ctx, (uint32_t)offset, ws->buf, want, &got);
        if (rerr != ESP_OK || got == 0u || got > want) {
            io_error = true;
            break;
        }
        if (header_len < FW_IMAGE_HEADER_SIZE) {
            size_t need = FW_IMAGE_HEADER_SIZE - header_len;
            size_t copy = (got < need) ? got : need;
            memcpy(header + header_len, ws->buf, copy);
            header_len += copy;
            if (header_len == FW_IMAGE_HEADER_SIZE) {
                header_parsed = true;
                if (!parse_image_header(header, &image_chip_id, &image_flash_mb,
                                        image_version)) {
                    result = FW_VALIDATE_IMAGE_INVALID;
                    goto done;
                }
                /* 镜像头芯片/Flash 与 expected.device 比对（新镜像与 legacy 都执行） */
                if (image_chip_id != dev->chip_id || image_flash_mb != dev->flash_mb) {
                    result = FW_VALIDATE_HARDWARE_MISMATCH;
                    goto done;
                }
            }
        }
        sha256_update(&sha, ws->buf, got);
        fw_identity_scanner_feed(&sc, ws->buf, got);
        offset += got;
        if (header_parsed && sc.invalid != 0u) {
            result = FW_VALIDATE_IDENTITY_INVALID;
            goto done;
        }
    }

    if (io_error || offset != total_len) {
        result = FW_VALIDATE_IO_ERROR;
        goto done;
    }
    if (!header_parsed) {
        result = FW_VALIDATE_IMAGE_INVALID;
        goto done;
    }

    fw_image_identity_t identity;
    uint32_t identity_offset = 0;
    fw_identity_scan_result_t sr = fw_identity_scanner_finish(&sc, &identity, &identity_offset);
    (void)identity_offset;
    if (sr == FW_IDENTITY_SCAN_INVALID) {
        result = FW_VALIDATE_IDENTITY_INVALID;
        goto done;
    }
    bool has_identity = (sr == FW_IDENTITY_SCAN_OK);
    if (!has_identity) {
        if (!expected->allow_legacy_no_identity) {
            result = FW_VALIDATE_NO_IDENTITY;
            goto done;
        }
        /* legacy 路径：跳过身份块字段比对与 profile 检查 */
    } else {
        /* 身份块与镜像头一致（chip_id/flash_mb/version） */
        if (identity.chip_id != image_chip_id || identity.flash_mb != image_flash_mb ||
            strcmp(identity.version, image_version) != 0) {
            result = FW_VALIDATE_IDENTITY_CONFLICT;
            goto done;
        }
        /* 身份块芯片/Flash/PSRAM 与编译档位事实一致 */
        if (identity.chip_id != dev->chip_id || identity.flash_mb != dev->flash_mb ||
            (identity.psram ? 1u : 0u) != (dev->psram ? 1u : 0u)) {
            result = FW_VALIDATE_HARDWARE_MISMATCH;
            goto done;
        }
        /* profile 与编译档位一致 */
        if (strcmp(identity.profile, dev->profile) != 0) {
            result = FW_VALIDATE_PROFILE_MISMATCH;
            goto done;
        }
    }
    /* 运行时 Flash/PSRAM 与编译档位事实一致 */
    if (expected->runtime_flash_mb != dev->flash_mb ||
        (expected->runtime_psram ? 1u : 0u) != (dev->psram ? 1u : 0u)) {
        result = FW_VALIDATE_HARDWARE_MISMATCH;
        goto done;
    }
    /* 大小/槽容量 */
    if (total_len != expected->expected_size) {
        result = FW_VALIDATE_SIZE_MISMATCH;
        goto done;
    }
    if (dev->ota_slot_bytes != 0u && total_len > (uint64_t)dev->ota_slot_bytes) {
        result = FW_VALIDATE_SLOT_EXCEEDED;
        goto done;
    }
    /* 整镜像 SHA-256 */
    uint8_t digest[32];
    sha256_final(&sha, digest);
    if (memcmp(digest, expected->expected_artifact_sha256, sizeof(digest)) != 0) {
        result = FW_VALIDATE_SHA_MISMATCH;
        goto done;
    }
    /* 期望版本（非空时）必须与镜像版本字节相等 */
    if (expected->expected_version != NULL && expected->expected_version[0] != '\0' &&
        strcmp(expected->expected_version, image_version) != 0) {
        result = FW_VALIDATE_VERSION_MISMATCH;
        goto done;
    }

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        if (has_identity) {
            *out = identity;
        } else {
            memcpy(out->version, image_version, sizeof(out->version));
            out->chip_id = image_chip_id;
            out->flash_mb = image_flash_mb;
            out->psram = false;
            out->profile[0] = '\0';
        }
    }
    result = FW_VALIDATE_OK;

done:
    if (out != NULL && result != FW_VALIDATE_OK) {
        memset(out, 0, sizeof(*out));
    }
    return result;
}

/* ========================================================================= */
/* 运行期身份块入口（确保生成数组被引用，避免 --gc-sections 丢弃）              */
/* ========================================================================= */
const uint8_t *fw_identity_running_block(void)
{
    return ehome_fw_identity_block;
}

bool fw_identity_running_identity(fw_image_identity_t *out)
{
    return fw_identity_parse_block(ehome_fw_identity_block, FW_IDENTITY_BLOCK_SIZE, out);
}

const char *fw_validate_result_name(fw_validate_result_t result)
{
    switch (result) {
    case FW_VALIDATE_OK:                 return "OK";
    case FW_VALIDATE_NO_IDENTITY:        return "NO_IDENTITY";
    case FW_VALIDATE_IDENTITY_INVALID:   return "IDENTITY_INVALID";
    case FW_VALIDATE_IDENTITY_CONFLICT:  return "IDENTITY_CONFLICT";
    case FW_VALIDATE_PROFILE_MISMATCH:   return "PROFILE_MISMATCH";
    case FW_VALIDATE_HARDWARE_MISMATCH:  return "HARDWARE_MISMATCH";
    case FW_VALIDATE_VERSION_MISMATCH:   return "VERSION_MISMATCH";
    case FW_VALIDATE_SIZE_MISMATCH:      return "SIZE_MISMATCH";
    case FW_VALIDATE_SHA_MISMATCH:       return "SHA_MISMATCH";
    case FW_VALIDATE_SLOT_EXCEEDED:      return "SLOT_EXCEEDED";
    case FW_VALIDATE_IMAGE_INVALID:      return "IMAGE_INVALID";
    case FW_VALIDATE_IO_ERROR:           return "IO_ERROR";
    default:                             return "UNKNOWN";
    }
}
