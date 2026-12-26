/* ota_url_scheme_tests.c —— OTA URL HTTP/HTTPS scheme 判定（纯逻辑） */
#include <stdio.h>

#include "ota_url.h"

static int s_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            s_failures++;                                                    \
        }                                                                    \
    } while (0)

int main(void)
{
    printf("=== OTA URL scheme (http + https) ===\n");
    CHECK(ota_url_scheme("http://ota.example.com/fw.ehfw") == OTA_URL_SCHEME_HTTP,
          "http:// must be accepted");
    CHECK(ota_url_scheme("https://ota.example.com/fw.ehfw") == OTA_URL_SCHEME_HTTPS,
          "https:// must be accepted");
    CHECK(ota_url_scheme("https://") == OTA_URL_SCHEME_HTTPS, "scheme-only https");
    CHECK(ota_url_scheme("http://") == OTA_URL_SCHEME_HTTP, "scheme-only http");
    CHECK(ota_url_scheme("ftp://ota.example.com/fw") == OTA_URL_SCHEME_INVALID,
          "ftp must be rejected");
    CHECK(ota_url_scheme("HTTP://ota.example.com/fw") == OTA_URL_SCHEME_INVALID,
          "scheme comparison is case-sensitive like the downloader");
    CHECK(ota_url_scheme("ota.example.com/fw") == OTA_URL_SCHEME_INVALID,
          "missing scheme must be rejected");
    CHECK(ota_url_scheme("") == OTA_URL_SCHEME_INVALID, "empty URL rejected");
    CHECK(ota_url_scheme(NULL) == OTA_URL_SCHEME_INVALID, "NULL URL rejected");
    printf("=== %s (failures=%d) ===\n", s_failures == 0 ? "PASS" : "FAIL", s_failures);
    return s_failures == 0 ? 0 : 1;
}
