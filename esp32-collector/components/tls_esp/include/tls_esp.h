/**
 * @file tls_esp.h
 * @brief 真 esp_tls 的薄适配：把 esp_tls 接成 link_tcp_io_t 的实现（TLS 1.3 external PSK）
 *
 * 设备链路认证为纯 TLS 1.3 external PSK：
 *   - 不加载 CA / 客户端证书 / 私钥，不回退 TLS 1.2；
 *   - PSK 与 identity（node_id）由调用方提供（main/device_link_wiring.c 从
 *     加密 NVS link_psk 读取，经蓝牙配网写入）；
 *   - PSK 配置缺失/非法 ⇒ 本地配置错误（hard_fatal=true），不发起握手；
 *   - 对端拒绝 PSK/identity/版本/套件 ⇒ TLS_FAIL_PSK_AUTH，可重试退避。
 *
 * ## 编译期护栏
 * 本文件在 IDF 未开启 CONFIG_ESP_TLS_PSK_VERIFICATION 或
 * CONFIG_MBEDTLS_SSL_PROTO_TLS1_3 时直接 #error：esp_tls 在缺少 TLS1.3 时
 * 只会告警后回退默认版本，绝不能让它静默回退 TLS 1.2。
 *
 * ## ⚠ 为什么"不做前置阻断"是有意的
 * tls_guard 的定位是失败【后】归因，不是前置闸门。PSK 握手是否成功仍由
 * esp_tls 尝试后按错误类别分级：网络/对端拒绝 PSK → 退避重试；
 * 本地配置缺失/PSK 非法 → FATAL（重试无用）。
 *
 * 本组件依赖 IDF（esp_tls / esp_log），**不参与宿主测试**；
 * 其纯配置判定在 tls_esp_config.c（可宿主测试）。
 */
#ifndef EHOME_TLS_ESP_H
#define EHOME_TLS_ESP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link_tcp.h"
#include "tls_esp_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 连接配置（纯 TLS 1.3 external PSK）。 */
typedef struct {
    const char *host;        /* 后端主机名（用于 SNI；无证书校验）*/
    uint16_t    port;        /* 设备端口，设计建议 8443 */
    int         timeout_ms;  /* 连接超时；<=0 表示用底层 socket 默认 */

    /* TLS 1.3 external PSK；指针/字符串生命周期由调用方保证到连接结束。 */
    const uint8_t *psk;
    size_t         psk_len;
    const char    *psk_identity;

    /** 时间源（注入）。返回 Unix 秒；**取不到返回 0**（= 不可信，不在此钳制）。
     *  PSK 认证本身不依赖墙上时间；保留该注入点用于既有 tls_guard 分级/日志。 */
    uint64_t (*now_epoch)(void);
} tls_esp_config_t;

/** 不透明连接句柄（内含 esp_tls_t*）。 */
typedef struct tls_esp_conn tls_esp_conn_t;

/** 取本模块用的 link_tcp_io_t 实现（无状态，可直接传给 link_tcp_config_t.io）。 */
const link_tcp_io_t *tls_esp_io(void);

/** 创建配置对象（复制 cfg；psk/identity 缓冲需在连接生命周期内保持有效）。 */
tls_esp_config_t *tls_esp_config_new(const tls_esp_config_t *cfg);
void tls_esp_config_free(tls_esp_config_t *cfg);

/**
 * 建立 TLS 1.3 PSK 连接（也是 link_tcp_io_t.connect 的实现）。
 * @param io_ctx     由 tls_esp_config_new 得到的配置
 * @param hard_fatal 输出：true = 重试无意义
 * @return 句柄；失败返回 NULL（此时 *hard_fatal 已按 tls_guard 的判定填好）
 *
 * 失败路径：
 *   - 本地配置缺失/PSK 长度非 32/identity 空或非法 -> hard_fatal = **true**
 *   - 对端拒绝 PSK/identity/版本/套件（TLS_FAIL_PSK_AUTH）-> hard_fatal = **false**
 *   - 网络 / 超时 / 未归类错误 -> hard_fatal = **false**（退避重试）
 */
void *tls_esp_connect(void *io_ctx, bool *hard_fatal);

/**
 * 与 tls_esp_connect 相同的连接实现，额外输出失败分类（供配网服务器探针区分
 * server_unreachable / server_tls_failed）。成功时 *fail_class=TLS_ESP_PROBE_OK。
 */
void *tls_esp_connect_ex(void *io_ctx, bool *hard_fatal,
                         tls_esp_probe_result_t *fail_class);

/**
 * 配网服务器探针：按 cfg（host/port/psk/identity/timeout）建立 TLS 1.3 PSK 会话，
 * 成功后立即 tls_esp_close（不读写业务数据、不发 Hello）；内部复用
 * tls_esp_config_new + tls_esp_connect_ex + tls_esp_close。失败返回分类。
 */
tls_esp_probe_result_t tls_esp_probe(const tls_esp_config_t *cfg);

/** 读（link_tcp_io_t.read 的实现）：四态由 tls_io + tls_link_adapt 决定。 */
int tls_esp_read(void *handle, uint8_t *buf, size_t cap);

/** 写（link_tcp_io_t.write 的实现）。 */
int tls_esp_write(void *handle, const uint8_t *data, size_t len);

/** 关闭（幂等）。 */
void tls_esp_close(void *handle);

/** 诊断计数。 */
typedef struct {
    uint32_t connects_ok;
    uint32_t connects_failed;
    uint32_t connects_hard_fatal;
    uint32_t connects_soft;        /* 失败但可重试 */
} tls_esp_stats_t;

void tls_esp_get_stats(tls_esp_stats_t *out);
void tls_esp_reset_stats(void);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_TLS_ESP_H */
