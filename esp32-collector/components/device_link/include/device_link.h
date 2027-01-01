/**
 * @file device_link.h
 * @brief 3.0 设备侧链路（TCP + TLS 1.3 PSK）组件公共接口
 *
 * 由原 link/link_tcp/link_rx_adapt/tls_link_adapt/wire/rx_pump/session/tls_io 与
 * 原 device_link_wiring、device_link_handshake、session_transport 的纯判定/胶水合并而来。
 * link_cfg / link_psk / tls_guard / tls_esp 作为安全边界保留独立组件。
 *
 * 设计要点：
 *   - 上行入口 device_link_send 只对 proto_core 暴露；READY 门控；成帧+串行；
 *   - Hello 由链路任务用内部 raw 路径发送（绕过 READY 门控，但共用同一 tx_lock/scratch）；
 *   - 依赖全部经 device_link_config_t 注入（下行分发、Hello、身份、网络、时间、TLS I/O）；
 *   - 本头文件不依赖 IDF，可被宿主测试直接包含；返回 esp_err_t 的接口用 int 声明同型。
 */
#ifndef EHOME_DEVICE_LINK_H
#define EHOME_DEVICE_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link_tcp.h"
#include "device_link_tx.h"
#include "variant.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_LINK_HELLO_MAX_BYTES 256u

struct link_cfg;   /* = link_cfg.h 的 link_cfg_t（宿主测试可不引 esp_err.h） */

/* ── 运行期配置/回调注入（组合根 main 填充）── */

/** TLS I/O 上下文创建参数（主程序用 tls_esp_config_new 实现）。 */
typedef struct {
    const char *host;
    uint16_t    port;
    int         timeout_ms;
    const uint8_t *psk;
    size_t      psk_len;
    const char *psk_identity;
    uint64_t  (*now_epoch)(void);
} device_link_tls_params_t;

/**
 * TLS I/O 注入。tls_esp 组件依赖 device_link 的头文件（link_tcp_io_t/tls_io 等），
 * 为避免组件环，device_link 不直接链接 tls_esp，而由 main 注入 tls_esp_io() 与
 * tls_esp_config_new/free 的薄包装。
 */
typedef struct {
    const link_tcp_io_t *io;
    void *(*ctx_new)(void *user, const device_link_tls_params_t *params);
    void  (*ctx_free)(void *user, void *tls_ctx);
    void  *user;
} device_link_tls_ops_t;

typedef struct {
    /* 下行：完整消息 payload（含首字节），同步调用；回调返回后指针失效。 */
    void (*on_message)(void *ctx, const uint8_t *payload, size_t len);
    void *on_message_ctx;

    /* 应用层握手：nonce 单一来源（hello_handshake）与 HelloAck 接受判定。 */
    bool   (*arm_hello_nonce)(void *ctx, uint32_t *nonce);
    void   (*clear_hello_nonce)(void *ctx);
    bool   (*hello_ack_accepted)(void *ctx);
    size_t (*encode_hello)(void *ctx, uint8_t *out, size_t cap, uint32_t nonce);
    void  *hello_ctx;

    /* 身份/网络/时间（时间源 sntp_mgr 归 main）。 */
    const char *(*get_node_id)(void *ctx);
    void *identity_ctx;
    bool (*network_up)(void *ctx);
    void *network_ctx;
    uint64_t (*now_epoch)(void);
    uint64_t (*now_ms)(void);
    uint32_t (*rand_permille)(void);

    /* 进入 READY 的副作用（每次握手成功进入 READY 时触发；恢复 crash_diag_report_pending 等）。 */
    void (*on_ready)(void *ctx);
    void *on_ready_ctx;

    /* TLS I/O（由 main 用 tls_esp 实现）。 */
    device_link_tls_ops_t tls;
} device_link_config_t;

/* ── 公开 API（返回 int 即 esp_err_t；0=ESP_OK）── */

/**
 * 初始化：保存配置、读取身份/PSK/link_cfg、放置判定、分配缓冲、创建初始会话与锁。
 * 不创建任务；未启用（CONFIG_EHOME_DEVICE_LINK_ENABLED=n）时幂等成功且无副作用。
 * 重复调用幂等。
 */
int device_link_init(const device_link_config_t *cfg);

/** 创建 dev_link 任务（6144 B，prio 5）。未启用时 no-op；未 init 返回 INVALID_STATE。 */
int device_link_start(void);

/** 停止任务并释放会话/TLS 上下文/缓冲；未启动时 no-op。 */
void device_link_stop(void);

/**
 * 普通上行入口（注入给 proto_core/msg_handler）：READY 门控 + 成帧 + 单 tx_lock 串行。
 * 返回 esp_err_t 数值：0=整帧写出；0x107=背压可重试；0x103=未就绪；
 * 0x104=超上界/成帧缓冲不足；0x101=流污染等其余失败。
 */
int device_link_send(const uint8_t *payload, size_t len);

/** 当前会话是否 READY（等价于原 transport_any_connected 的唯一上行判据）。 */
bool device_link_is_ready(void);

/** 状态名："DISABLED"/"NONE"/"DOWN"/"WAIT_HANDSHAKE"/"READY"/"BACKOFF"/"FATAL"。 */
const char *device_link_state_name(void);

/** 重新加载加密 NVS 的 PSK/link_cfg 并在链路任务安全点重建会话（阻塞等待 ack）。 */
int device_link_reload_psk(void);

/** 登记新的 host/port 配置，由链路任务安全点重建会话；返回 0 表示已接受。 */
int device_link_apply_cfg(const struct link_cfg *cfg);

/* ══════════════ 宿主可测的纯判定（原 device_link_wiring.h 保留）══════════════ */

typedef enum {
    DEVLINK_PLACE_OK = 0,
    DEVLINK_PLACE_NO_VARIANT,
    DEVLINK_PLACE_EXCEEDS_CONTIGUOUS,
    DEVLINK_PLACE_EXCEEDS_COEXIST,
} devlink_place_t;

const char *devlink_place_name(devlink_place_t v);

bool devlink_psk_hex_decode(const char *hex, uint8_t out[32]);
bool devlink_psk_identity_valid(const char *identity);
uint32_t device_link_delim_bytes(uint32_t max_payload);
devlink_place_t device_link_check_placement(uint32_t max_payload,
                                            uint32_t tls_in_bytes,
                                            const variant_caps_t *caps);

typedef enum {
    DEVLINK_BUF_PLACE_INTERNAL = 0,
    DEVLINK_BUF_PLACE_PSRAM,
} devlink_buf_place_t;

devlink_buf_place_t devlink_buf_place(bool psram_available);
const char *devlink_buf_place_name(devlink_buf_place_t p);

typedef enum {
    DEVLINK_NET_EDGE_NONE = 0,
    DEVLINK_NET_EDGE_UP,
    DEVLINK_NET_EDGE_DOWN,
} devlink_net_edge_t;

devlink_net_edge_t devlink_net_edge(bool was_up, bool is_up);
uint64_t devlink_now_epoch_value(bool have_epoch, uint64_t epoch);

typedef enum {
    DEVLINK_RX_DISPATCH = 0,
    DEVLINK_RX_DROP_EMPTY,
    DEVLINK_RX_DROP_TYPE_MISMATCH,
} devlink_rx_verdict_t;

const char *devlink_rx_verdict_name(devlink_rx_verdict_t v);

typedef struct {
    uint32_t dispatched;
    uint32_t dropped_empty;
    uint32_t dropped_type_mismatch;
} devlink_rx_stats_t;

typedef void (*devlink_dispatch_fn)(const uint8_t *data, size_t len);

devlink_rx_verdict_t devlink_rx_verdict(uint8_t header_type, uint16_t payload_len,
                                        const uint8_t *payload);
devlink_rx_verdict_t devlink_rx_handle(uint8_t header_type, uint16_t payload_len,
                                       const uint8_t *payload,
                                       devlink_dispatch_fn dispatch,
                                       devlink_rx_stats_t *stats);

typedef enum {
    DEVLINK_RELOAD_ACTION_NONE = 0,
    DEVLINK_RELOAD_ACTION_RELOAD_NVS,
    DEVLINK_RELOAD_ACTION_REBUILD_CFG,
    DEVLINK_RELOAD_ACTION_CLEAR_SESSION,
} devlink_reload_action_t;

devlink_reload_action_t devlink_reload_action_decide(bool reload_nvs_pending,
                                                     bool pending_cfg_valid,
                                                     bool rebuild_pending,
                                                     bool psk_valid);

typedef enum {
    DEVLINK_RELOAD_GATE_OK_NOOP = 0,
    DEVLINK_RELOAD_GATE_RUN,
    DEVLINK_RELOAD_GATE_INVALID_STATE,
} devlink_reload_gate_t;

devlink_reload_gate_t devlink_reload_gate(bool wanted, bool link_inited,
                                          bool task_started, bool sem_ready);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_DEVICE_LINK_H */
