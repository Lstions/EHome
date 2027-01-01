/* tls_esp_config_tests.c —— TLS 1.3 PSK 配置判定（纯逻辑） */
#include <stdio.h>
#include <string.h>

#include "tls_esp_config.h"
#include "tls_guard.h"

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

static void test_probe_failure_classification(void)
{
    /* DNS/socket/TCP 连接失败/超时 → server_unreachable */
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_CANNOT_RESOLVE_HOSTNAME, 0, 0) ==
              TLS_ESP_PROBE_UNREACHABLE, "DNS resolve failure -> unreachable");
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_FAILED_CONNECT_TO_HOST, 0, 0) ==
              TLS_ESP_PROBE_UNREACHABLE, "TCP connect failure -> unreachable");
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_CONNECTION_TIMEOUT, 0, 0) ==
              TLS_ESP_PROBE_UNREACHABLE, "connect timeout -> unreachable");

    /* TCP 已连通后的 TLS/PSK 失败 → server_tls_failed */
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_TCP_CLOSED_FIN, 0, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "TCP closed during handshake -> tls failed");
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_SERVER_HANDSHAKE_TIMEOUT, 0, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "server handshake timeout -> tls failed");
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 0, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "TLS handshake failed -> tls failed");
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_MBEDTLS_SSL_CONF_PSK_FAILED, 0, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "PSK conf failed -> tls failed");
    CHECK(tls_esp_probe_classify(0, TLS_MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "peer fatal alert -> tls failed");
    CHECK(tls_esp_probe_classify(0, TLS_MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "mbedtls handshake failure -> tls failed");
    CHECK(tls_esp_probe_classify(0, TLS_MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION, 0) ==
              TLS_ESP_PROBE_TLS_FAILED, "bad protocol version -> tls failed");
    CHECK(tls_esp_probe_classify(0, 0, TLS_CERTFLAG_NOT_TRUSTED) ==
              TLS_ESP_PROBE_TLS_FAILED, "cert flags -> tls failed");

    /* 其它 */
    CHECK(tls_esp_probe_classify(TLS_ESP_ERR_SE_FAILED, 0, 0) ==
              TLS_ESP_PROBE_LOCAL_CONFIG, "SE failure -> local config");
    CHECK(tls_esp_probe_classify(0, 0, 0) == TLS_ESP_PROBE_OTHER,
          "unknown error -> OTHER");
    CHECK(strcmp(tls_esp_probe_result_name(TLS_ESP_PROBE_OK), "OK") == 0 &&
          strcmp(tls_esp_probe_result_name(TLS_ESP_PROBE_UNREACHABLE), "UNREACHABLE") == 0 &&
          strcmp(tls_esp_probe_result_name(TLS_ESP_PROBE_TLS_FAILED), "TLS_FAILED") == 0,
          "probe result names");
}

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
    test_probe_failure_classification();
    printf("=== %s (failures=%d) ===\n", s_failures == 0 ? "PASS" : "FAIL", s_failures);
    return s_failures == 0 ? 0 : 1;
}
