/**
 * @file ota_url.h
 * @brief OTA 下载 URL scheme 判定（纯逻辑，宿主可测）
 *
 * 支持两种 scheme：
 *   - http://  ：后端默认 firmwareBaseURL（后端自签证书时可走 HTTP OTA），
 *                是否允许由 CONFIG_COLLECTOR_OTA_ALLOW_HTTP 在下载路径控制；
 *   - https:// ：保留，使用 esp_crt_bundle（Mozilla 公共根证书）或配置的 CA 校验服务器。
 * 本函数只做 scheme 判定，不改变允许策略。
 */
#ifndef EHOME_OTA_URL_H
#define EHOME_OTA_URL_H

#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_URL_SCHEME_HTTP = 0,
    OTA_URL_SCHEME_HTTPS,
    OTA_URL_SCHEME_INVALID,
} ota_url_scheme_t;

static inline ota_url_scheme_t ota_url_scheme(const char *url)
{
    if (url == NULL) return OTA_URL_SCHEME_INVALID;
    if (strncmp(url, "https://", 8) == 0) return OTA_URL_SCHEME_HTTPS;
    if (strncmp(url, "http://", 7) == 0) return OTA_URL_SCHEME_HTTP;
    return OTA_URL_SCHEME_INVALID;
}

#ifdef __cplusplus
}
#endif

#endif /* EHOME_OTA_URL_H */
