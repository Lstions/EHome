/* tls_esp_config_tests.c —— TLS 1.3 PSK 配置判定（纯逻辑） */
#include <stdio.h>
#include <string.h>

#include "tls_esp_config.h"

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
    printf("=== tls_esp PSK config validation ===\n");
    uint8_t key[32];
    memset(key, 0x5a, sizeof(key));
    CHECK(tls_esp_psk_config_valid(key, sizeof(key), "DD84"), "valid 32B PSK + identity");
    CHECK(!tls_esp_psk_config_valid(NULL, sizeof(key), "DD84"), "NULL PSK rejected");
    CHECK(!tls_esp_psk_config_valid(key, 31, "DD84"), "short PSK rejected");
    CHECK(!tls_esp_psk_config_valid(key, 33, "DD84"), "long PSK rejected");
    CHECK(!tls_esp_psk_config_valid(key, 0, "DD84"), "zero-length PSK rejected");
    CHECK(!tls_esp_psk_config_valid(key, sizeof(key), NULL), "NULL identity rejected");
    CHECK(!tls_esp_psk_config_valid(key, sizeof(key), ""), "empty identity rejected");
    CHECK(!tls_esp_psk_config_valid(key, sizeof(key), "node id"), "whitespace identity rejected");
    CHECK(!tls_esp_psk_config_valid(key, sizeof(key), "node\t"), "control identity rejected");
    char maxid[65];
    memset(maxid, 'a', 64);
    maxid[64] = '\0';
    CHECK(tls_esp_psk_config_valid(key, sizeof(key), maxid), "64-char identity accepted");
    char toolong[66];
    memset(toolong, 'a', 65);
    toolong[65] = '\0';
    CHECK(!tls_esp_psk_config_valid(key, sizeof(key), toolong), "65-char identity rejected");
    printf("=== %s (failures=%d) ===\n", s_failures == 0 ? "PASS" : "FAIL", s_failures);
    return s_failures == 0 ? 0 : 1;
}
