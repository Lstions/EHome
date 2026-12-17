/**
 * @file link_cfg_codec.c
 * @brief link_cfg 的纯校验与单 blob 编解码（宿主可测）
 */
#include "link_cfg.h"

#include <string.h>

/* Kconfig 兜底在 link_cfg.h（单一来源），本文件不再重抄。 */

/* ============================ 小工具 ============================ */

static uint32_t link_cfg_crc32(const uint8_t *data, size_t len)
{
    static const uint32_t table[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc = (crc >> 4) ^ table[(crc ^ data[i]) & 0x0Fu];
        crc = (crc >> 4) ^ table[(crc ^ (data[i] >> 4)) & 0x0Fu];
    }
    return crc ^ 0xFFFFFFFFu;
}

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

/* ============================ 校验 ============================ */

const char *link_cfg_source_name(link_cfg_source_t src)
{
    switch (src) {
    case LINK_CFG_SOURCE_DEFAULT: return "DEFAULT";
    case LINK_CFG_SOURCE_NVS:     return "NVS";
    default:                      return "UNKNOWN";
    }
}

/** 严格 IPv4 点分十进制（4 段，每段 1..3 位数字且 <= 255）。 */
static bool is_ipv4(const char *s)
{
    unsigned parts = 0;
    const char *p = s;

    while (*p != 0) {
        unsigned value = 0;
        unsigned digits = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10u + (unsigned)(*p - '0');
            if (++digits > 3u) return false;
            p++;
        }
        if (digits == 0 || value > 255u) return false;
        parts++;
        if (*p == 0) break;
        if (*p != '.') return false;
        p++;
        if (*p == 0) return false;   /* 尾随点 */
    }
    return parts == 4u;
}

/** 只看字符集："纯数字与点"的输入必须是合法 IPv4（否则 1.2.3 会被当域名放行）。 */
static bool looks_numeric(const char *s)
{
    for (const char *p = s; *p != 0; p++) {
        if ((*p < '0' || *p > '9') && *p != '.') return false;
    }
    return true;
}

/** 域名：labels 以 . 分隔，每段 1..63，[A-Za-z0-9_-]，不以 - 开头/结尾。 */
static bool is_domain(const char *s)
{
    const size_t len = strlen(s);
    if (len == 0 || len > (LINK_CFG_HOST_MAX - 1)) return false;
    if (s[0] == '.' || s[len - 1] == '.') return false;

    size_t label = 0;
    char prev = 0;
    for (size_t i = 0; i < len; i++) {
        const char c = s[i];
        if (c == '.') {
            if (label == 0) return false;          /* 空段 */
            if (prev == '-') return false;         /* 段尾不能是 - */
            label = 0;
            prev = 0;
            continue;
        }
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return false;
        if (c == '-' && label == 0) return false;   /* 段首不能是 - */
        label++;
        prev = c;
        if (label > 63u) return false;
    }
    /* 最后一段的段尾不能是 - */
    if (s[len - 1] == '-') return false;
    return true;
}

bool link_cfg_validate(const link_cfg_t *cfg)
{
    if (cfg == NULL) return false;

    /* host 必须是 NUL 结尾的字符串：不检查会在 strlen 时越界读（blob 里的旧值
     * 不能假设合法）。 */
    size_t host_len = 0;
    while (host_len < LINK_CFG_HOST_MAX && cfg->host[host_len] != 0) host_len++;
    if (host_len == 0 || host_len >= LINK_CFG_HOST_MAX) return false;

    if (cfg->port == 0) return false;                /* 0 不是合法端口 */

    if (looks_numeric(cfg->host)) return is_ipv4(cfg->host);
    return is_domain(cfg->host);
}

/* ============================ 默认值 ============================ */

esp_err_t link_cfg_load_defaults(link_cfg_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;

    memset(out, 0, sizeof(*out));
    const char *host = CONFIG_EHOME_DEVICE_LINK_HOST;
    const size_t host_len = strlen(host);
    if (host_len == 0 || host_len >= LINK_CFG_HOST_MAX) return ESP_ERR_INVALID_SIZE;
    memcpy(out->host, host, host_len);
    out->host[host_len] = 0;

    const int port = (int)CONFIG_EHOME_DEVICE_LINK_PORT;
    if (port <= 0 || port > 65535) return ESP_ERR_INVALID_ARG;
    out->port = (uint16_t)port;

    /* 默认值本身也必须过校验：否则配置错误会以"链路连不上"的形式出现，
     * 而不是在宿主测试/启动日志里。 */
    return link_cfg_validate(out) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

/* ============================ 单 blob ============================ */

void link_cfg_blob_encode(const link_cfg_t *cfg, uint8_t out[LINK_CFG_BLOB_BYTES])
{
    if (out == NULL) return;
    memset(out, 0, LINK_CFG_BLOB_BYTES);
    if (cfg == NULL) return;

    put_u32(out + 0, LINK_CFG_MAGIC);
    put_u16(out + 4, LINK_CFG_VERSION);
    /* 6..7 保留 */
    size_t n = 0;
    while (n + 1u < LINK_CFG_HOST_MAX && cfg->host[n] != 0) n++;
    memcpy(out + 8, cfg->host, n);
    put_u16(out + 8 + LINK_CFG_HOST_MAX, cfg->port);
    /* 74..75 保留 */
    put_u32(out + LINK_CFG_BLOB_BYTES - 4u,
            link_cfg_crc32(out, LINK_CFG_BLOB_BYTES - 4u));
}

esp_err_t link_cfg_blob_decode(const uint8_t *blob, size_t len, link_cfg_t *out)
{
    if (blob == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    if (len != LINK_CFG_BLOB_BYTES) return ESP_ERR_INVALID_SIZE;
    if (get_u32(blob + 0) != LINK_CFG_MAGIC) return ESP_ERR_INVALID_CRC;
    if (get_u16(blob + 4) != LINK_CFG_VERSION) return ESP_ERR_INVALID_CRC;
    if (get_u32(blob + LINK_CFG_BLOB_BYTES - 4u) !=
        link_cfg_crc32(blob, LINK_CFG_BLOB_BYTES - 4u)) {
        return ESP_ERR_INVALID_CRC;
    }

    link_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    memcpy(cfg.host, blob + 8, LINK_CFG_HOST_MAX);
    cfg.host[LINK_CFG_HOST_MAX - 1] = 0;   /* 防越界：blob 里可能没有 NUL */
    cfg.port = get_u16(blob + 8 + LINK_CFG_HOST_MAX);

    if (!link_cfg_validate(&cfg)) return ESP_ERR_INVALID_ARG;
    *out = cfg;
    return ESP_OK;
}
