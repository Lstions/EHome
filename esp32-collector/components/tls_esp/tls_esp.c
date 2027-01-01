/**
 * @file tls_esp.c
 * @brief 真 esp_tls 的薄适配实现（纯 TLS 1.3 external PSK）
 */
#include "tls_esp.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_tls.h"
#include "esp_tls_errors.h"
#include "esp_heap_caps.h"   /* 仅 EHOME_MEM_DIAG 下的 [tlsheap] 探针 */

/* 编译期护栏：设备链路只有 TLS 1.3 external PSK。esp_tls 在未启 TLS1.3 时
 * 会仅告警并回退默认版本（可能是 TLS1.2），这里直接拒绝构建。 */
#if !defined(CONFIG_MBEDTLS_SSL_PROTO_TLS1_3) || !defined(CONFIG_ESP_TLS_PSK_VERIFICATION)
#error "tls_esp requires CONFIG_ESP_TLS_PSK_VERIFICATION and CONFIG_MBEDTLS_SSL_PROTO_TLS1_3 (TLS 1.3 external PSK); refusing a silent fallback to TLS 1.2"
#endif

#include "tls_guard.h"
#include "tls_io.h"
#include "tls_link_adapt.h"
/* task-34：把"谁吃掉了 internal 连续块"从**猜**变成**点名**。
 * 未开 EHOME_HEAP_TRACE 时全部是空实现 ⇒ 交付态零影响。 */
#include "heap_trace_diag.h"

static const char *TAG = "tls_esp";

struct tls_esp_conn {
    esp_tls_t *tls;
    tls_esp_config_t cfg;   /* 复制；psk/identity 指针由调用方保证生命周期 */
};

static tls_esp_stats_t s_stats;

void tls_esp_get_stats(tls_esp_stats_t *out)
{
    if (out == NULL) return;
    *out = s_stats;
}

void tls_esp_reset_stats(void)
{
    memset(&s_stats, 0, sizeof(s_stats));
}

tls_esp_config_t *tls_esp_config_new(const tls_esp_config_t *cfg)
{
    if (cfg == NULL || cfg->host == NULL) return NULL;
    tls_esp_config_t *c = (tls_esp_config_t *)calloc(1, sizeof(*c));
    if (c == NULL) return NULL;
    *c = *cfg;      /* 浅拷贝：psk/identity/now_epoch 由调用方保证生命周期 */
    return c;
}

void tls_esp_config_free(tls_esp_config_t *cfg)
{
    free(cfg);
}

/**
 * ⭐ 把 tls_guard 的动作映射成 link_tcp 要的 hard_fatal。
 *
 * 这张表是本文件最关键的三行 —— 尤其第二行：
 *   SYNC_TIME_FIRST -> hard_fatal = **false**
 * 若这里写成 true，就是 K11：设备把"没校时"当成"证书永久失效"而永远放弃。
 */
static bool action_is_hard_fatal(tls_action_t a)
{
    switch (a) {
    case TLS_ACTION_FATAL:           return true;   /* 本地配置缺失 / 不可恢复 */
    case TLS_ACTION_SYNC_TIME_FIRST: return false;  /* 可自愈 */
    case TLS_ACTION_RETRY_BACKOFF:   return false;  /* 网络/PSK 认证失败：退避重试 */
    case TLS_ACTION_PROCEED:         return false;
    default:                         return false;  /* 认不出就当可重试（可逆优先）*/
    }
}

static void *tls_esp_connect_impl(void *io_ctx, bool *hard_fatal,
                                  tls_esp_probe_result_t *fail_class)
{
    if (fail_class != NULL) *fail_class = TLS_ESP_PROBE_OK;
    if (hard_fatal != NULL) *hard_fatal = false;

    tls_esp_config_t *cfg = (tls_esp_config_t *)io_ctx;
    if (cfg == NULL) {
        s_stats.connects_failed++;
        s_stats.connects_hard_fatal++;
        if (hard_fatal != NULL) *hard_fatal = true;
        if (fail_class != NULL) *fail_class = TLS_ESP_PROBE_LOCAL_CONFIG;
        return NULL;
    }

    /* 1) 本地 PSK 配置缺失/非法：重试不会长出一把合法 PSK => 硬失败、不握手。 */
    if (!tls_esp_psk_config_valid(cfg->psk, cfg->psk_len, cfg->psk_identity)) {
        tls_failure_t f = TLS_FAIL_CONFIG;
        tls_action_t a = tls_guard_note(true, f);
        s_stats.connects_failed++;
        s_stats.connects_hard_fatal++;
        ESP_LOGE(TAG, "PSK 配置缺失/非法（需 32 字节 PSK + 非空 identity）-> %s（不发起握手）",
                 tls_action_name(a));
        if (hard_fatal != NULL) *hard_fatal = action_is_hard_fatal(a);
        if (fail_class != NULL) *fail_class = TLS_ESP_PROBE_LOCAL_CONFIG;
        return NULL;
    }

    /* 2) 建 TLS 上下文 */
    esp_tls_t *tls = esp_tls_init();
    if (tls == NULL) {
        s_stats.connects_failed++;
        s_stats.connects_soft++;
        ESP_LOGE(TAG, "esp_tls_init 失败（内存？）");
        if (fail_class != NULL) *fail_class = TLS_ESP_PROBE_OTHER;
        return NULL;   /* 内存类 -> 可重试 */
    }

    psk_hint_key_t hint;
    memset(&hint, 0, sizeof(hint));
    hint.key = cfg->psk;
    hint.key_size = cfg->psk_len;
    hint.hint = cfg->psk_identity;

    esp_tls_cfg_t ecfg = { 0 };
    ecfg.psk_hint_key = &hint;
    ecfg.tls_version  = ESP_TLS_VER_TLS_1_3;
    ecfg.timeout_ms   = cfg->timeout_ms;

    /* ⚠ esp_tls_cfg_t 在 IDF 6.1 **没有** error_handle 字段（那是旧版写法）。
     * 正确途径是从 tls 上下文取：esp_tls_get_error_handle(tls, &h)。
     * 必须在 connect **之前**取 —— 该调用只依赖 tls 上下文，先取同样有效。 */
    esp_tls_error_handle_t err_handle = NULL;
    if (esp_tls_get_error_handle(tls, &err_handle) != ESP_OK) {
        err_handle = NULL;   /* 取不到就退化为 UNCLASSIFIED（可重试），不猜 */
    }

#ifdef EHOME_MEM_DIAG
    ESP_LOGI(TAG, "[tlsheap] before_connect free=%-6u largest=%-6u (internal)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif

    heap_trace_diag_start("tls_connect");

    /* 3) 连接（同步）。返回 1 成功，-1 失败（含超时）。 */
    int ret = esp_tls_conn_new_sync(cfg->host, (int)strlen(cfg->host),
                                    (int)cfg->port, &ecfg, tls);

#ifdef EHOME_MEM_DIAG
    ESP_LOGI(TAG, "[tlsheap] after_connect(%d) free=%-6u largest=%-6u (internal)", ret,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif

    heap_trace_diag_stop_and_dump("tls_connect");
    if (ret != 1) {
        /* 4) 取失败信息并归约，再按 (时间可信, 失败类别) 分类。
         * esp_tls_get_and_clear_last_error() 会 memset 整个 handle，必须最后调。 */
        int esp_tls_code = 0, esp_tls_flags = 0;
        unsigned last_error = 0;
        if (err_handle != NULL) {
            last_error = (unsigned)esp_tls_get_and_clear_last_error(
                             err_handle, &esp_tls_code, &esp_tls_flags);
        }

        tls_failure_t f = tls_guard_reduce_esp_error(last_error, esp_tls_code,
                                                    esp_tls_flags);

        uint64_t now = (cfg->now_epoch != NULL) ? cfg->now_epoch() : 0;
        bool time_trusted = tls_guard_time_is_trusted(now);

        tls_action_t action = tls_guard_note(time_trusted, f);
        bool hard = action_is_hard_fatal(action);
        if (fail_class != NULL) {
            *fail_class = tls_esp_probe_classify(last_error, esp_tls_code,
                                                 esp_tls_flags);
        }

        s_stats.connects_failed++;
        if (hard) s_stats.connects_hard_fatal++; else s_stats.connects_soft++;

        ESP_LOGW(TAG, "连接失败: last_error=0x%X code=%d cert_flags=0x%X -> %s；"
                      "now=%llu time_trusted=%d -> %s (hard_fatal=%d)",
                 last_error, esp_tls_code, esp_tls_flags, tls_failure_name(f),
                 (unsigned long long)now, (int)time_trusted,
                 tls_action_name(action), (int)hard);

        esp_tls_conn_destroy(tls);
        if (hard_fatal != NULL) *hard_fatal = hard;
        return NULL;
    }

    tls_esp_conn_t *conn = (tls_esp_conn_t *)calloc(1, sizeof(*conn));
    if (conn == NULL) {
        esp_tls_conn_destroy(tls);
        s_stats.connects_failed++;
        s_stats.connects_soft++;
        if (fail_class != NULL) *fail_class = TLS_ESP_PROBE_OTHER;
        return NULL;
    }
    conn->tls = tls;
    conn->cfg = *cfg;
    s_stats.connects_ok++;
    ESP_LOGI(TAG, "TLS 1.3 PSK 连接建立 -> %s:%u (identity=%s)",
             cfg->host, (unsigned)cfg->port, cfg->psk_identity);
    return conn;
}

void *tls_esp_connect(void *io_ctx, bool *hard_fatal)
{
    return tls_esp_connect_impl(io_ctx, hard_fatal, NULL);
}

void *tls_esp_connect_ex(void *io_ctx, bool *hard_fatal,
                         tls_esp_probe_result_t *fail_class)
{
    return tls_esp_connect_impl(io_ctx, hard_fatal, fail_class);
}

tls_esp_probe_result_t tls_esp_probe(const tls_esp_config_t *cfg)
{
    if (cfg == NULL || cfg->host == NULL) {
        return TLS_ESP_PROBE_LOCAL_CONFIG;
    }
    tls_esp_config_t *c = tls_esp_config_new(cfg);
    if (c == NULL) {
        return TLS_ESP_PROBE_OTHER;
    }
    bool hard_fatal = false;
    tls_esp_probe_result_t fail_class = TLS_ESP_PROBE_OTHER;
    void *conn = tls_esp_connect_ex(c, &hard_fatal, &fail_class);
    tls_esp_probe_result_t result;
    if (conn != NULL) {
        /* 只握手，不读写业务数据；成功后立即关闭。 */
        tls_esp_close(conn);
        result = TLS_ESP_PROBE_OK;
    } else if (fail_class == TLS_ESP_PROBE_OK) {
        result = TLS_ESP_PROBE_OTHER;
    } else {
        result = fail_class;
    }
    tls_esp_config_free(c);
    return result;
}

int tls_esp_read(void *handle, uint8_t *buf, size_t cap)
{
    tls_esp_conn_t *c = (tls_esp_conn_t *)handle;
    if (c == NULL || c->tls == NULL || buf == NULL || cap == 0) return LINK_TCP_IO_ERROR;

    long raw = (long)esp_tls_conn_read(c->tls, buf, cap);

    /* 裸值 -> 四态（§56）-> link 的 int 约定（§58）。两跳都不在这里判断。 */
    size_t n = 0;
    tls_io_read_t r = tls_io_note_read(raw, &n);
    return tls_link_adapt_read_result(r, n);
}

int tls_esp_write(void *handle, const uint8_t *data, size_t len)
{
    tls_esp_conn_t *c = (tls_esp_conn_t *)handle;
    if (c == NULL || c->tls == NULL || data == NULL || len == 0) return -2;

    long raw = (long)esp_tls_conn_write(c->tls, data, len);

    size_t n = 0;
    tls_io_write_t r = tls_io_note_write(raw, &n);
    return tls_link_adapt_write_result(r, n);
}

void tls_esp_close(void *handle)
{
    tls_esp_conn_t *c = (tls_esp_conn_t *)handle;
    if (c == NULL) return;
    if (c->tls != NULL) {
        esp_tls_conn_destroy(c->tls);   /* 同时关闭底层 socket */
        c->tls = NULL;
    }
    free(c);
}

static const link_tcp_io_t s_tls_io = {
    .connect = tls_esp_connect,
    .write   = tls_esp_write,
    .read    = tls_esp_read,
    .close   = tls_esp_close,
};

const link_tcp_io_t *tls_esp_io(void)
{
    return &s_tls_io;
}
