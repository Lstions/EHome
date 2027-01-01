/**
 * @file ble_proto.h
 * @brief 蓝牙本地管理命令协议（方案 v0.2 §6.3 + 协调定稿契约）
 *
 * 本层是**纯逻辑**：不 include 任何 IDF 头（只用 esp_err_t），不碰 NimBLE、
 * 不碰 wifi_mgr / link_cfg —— 那些通过 `ble_proto_ops_t` 注入。
 * 于是：
 *   - 命令编解码、分片重组、鉴权门控、参数校验全部可宿主编译并测试；
 *   - 集成方（ble_mgr / main 接线）只负责把 ops 绑到真实组件；
 *   - 不会出现「协议层偷偷调 IDF，于是宿主测试只能测替身」的假绿。
 *
 * ## 帧格式
 * 外层是 8 字节小端分片头 + 本片数据；数据拼起来是一个**完整 TLV frame**
 * （复用 `components/frame` 的 frame_codec 风格，首字节即 opcode）。
 *
 * ```text
 *   0        1       2       3        4        6        8
 *   +--------+-------+-------+--------+--------+--------+===========+
 *   | ver=1  |opcode | flags | seq    | offset | total  | 本片数据  |
 *   +--------+-------+-------+--------+--------+--------+===========+
 *     flags: bit0=FIRST, bit1=LAST；offset/total 为 u16 小端。
 * ```
 * 单包 MTU 只有 20 B 也能工作（数据区 20-3-8 = 9 B）；重组上限 2048 B。
 *
 * ## 响应
 * 响应 opcode = 请求 opcode | 0x80。字段固定：
 *   field 1 = request_id(varint)，field 2 = status(varint, 0=OK/1=ERROR)，
 *   field 3 = error(str，仅 ERROR 且非 AUTH 响应)，
 *   AUTH 响应把 error 放在 field 4（field 3 留给 nonce/proof）。
 * 其余 payload 字段号见下（10 起，与既有 message 表不冲突）。
 *
 * ## 命令表（含 BLE OTA 0x40~0x43）
 * | op | 请求字段 | 响应 payload |
 * |----|----------|--------------|
 * | 0x01 AUTH_HELLO | 2:client_nonce(16B) | 3:device_nonce(16B) |
 * | 0x02 AUTH_PROOF | 2:client_proof(16B) | 3:server_proof(16B) |
 * | 0x10 GET_INFO    | — | 10 node_id,11 hw_model,12 fw_version,13 uptime_sec,
 * |                 |   | 14 wifi_state,15 link_state,18 nvs_free_entries,
 * |                 |   | 19 hw_profile,20 fw_elf_sha256（64 位小写 hex；旧固件缺失）|
 * | 0x11 GET_STATUS | — | 10 free_heap,11 min_heap,12 last_error,13 wifi_rssi,14 link_connected |
 * | 0x12 WIFI_SCAN  | — | 10 count, 11×{1:ssid,2:rssi,3:authmode} |
 * | 0x13 WIFI_SET   | 2:ssid, 3:password | — |
 * | 0x14 GET_LINK_CFG | — | 10 host,11 port,12 source(0=编译默认,1=NVS) |
 * | 0x15 SET_LINK_CFG | 2:host, 3:port | 4:applied |
 * | 0x16 PROVISION  | 2:iv(12B), 3:ciphertext(内层TLV+16B tag) | 成功: 10:applied, 11:reboot_required；失败 field3 error |
 * | 0x17 PROV_KEY_EXCHANGE | 2:client_pub(65B P-256 未压缩) | 成功 field3=server_pub(65B)；失败 field3=error |
 * | 0x30 REBOOT     | — | — （先回响应再重启） |
 * | 0x31 FACTORY_RESET | 2:confirm(必须=1) | — |
 * | 0x40 OTA_BEGIN  | 2:total_size(varint), 3:sha256(hex64), 4:version(可选), 5:confirm(必须=1) | 10:chunk_max, 11:window_bytes, 12:max_image_size, 13:partition_size |
 * | 0x41 OTA_STATUS | — | 10:state, 11:bytes_received, 12:bytes_written, 13:total_size, 14:last_error |
 * | 0x42 OTA_END    | 2:sha256(hex64, 可选；与 BEGIN 一致) | 10:verified(1), 11:bytes, 12:version |
 * | 0x43 OTA_ABORT  | — | 10:aborted(1/0) |
 *
 * OTA 期间（ops.ota_active()==true，即接收/校验态）除只读查询、OTA_STATUS、
 * OTA_ABORT、AUTH 外，其它管理命令（WIFI_SCAN/WIFI_SET/SET_LINK_CFG/
 * FACTORY_RESET/REBOOT/PROVISION/PROV_KEY_EXCHANGE）一律返回 `busy`。
 *
 * 鉴权/门控：
 *   - 已配置态：除 0x01/0x02 外，任何命令在鉴权成功前一律回
 *     `status=1, error="unauthorized"`，且**不会调用任何 ops**；0x16/0x17 仍只在
 *     已配置态 HMAC 认证后可用（0x17 在已配置态回 already_configured）。
 *   - 未配置态（device_unprovisioned 回调返回 true）：仅白名单
 *     GET_INFO(0x10)、WIFI_SCAN(0x12)、PROVISION(0x16)、PROV_KEY_EXCHANGE(0x17)
 *     可在未认证时调用；其余命令仍回 unauthorized 且不调用 ops。
 *     device_unprovisioned 为 NULL 时默认按已配置态处理（fail-closed）。
 *
 */
#ifndef EHOME_BLE_PROTO_H
#define EHOME_BLE_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "ble_auth.h"

#ifdef __cplusplus
extern "C" {
#endif

/* === 分片层 === */
#define BLE_PROTO_FRAG_VER      1u   /* 分片头版本 */
#define BLE_PROTO_FRAG_HDR_LEN  8u   /* ver/opcode/flags/seq/offset(u16)/total(u16) */
#define BLE_PROTO_FRAG_FLAG_FIRST 0x01u
#define BLE_PROTO_FRAG_FLAG_LAST  0x02u
/** 单条消息（重组后）上限。超过即丢弃并回 ERROR（§6.3「设置最大消息尺寸」）。 */
#define BLE_PROTO_MAX_MSG       2048u
/** 响应编码缓冲（扫描结果最大 12 个 AP × ~40 B + 头部）。 */
#define BLE_PROTO_MAX_TX        1024u
#define BLE_PROTO_MAX_SCAN_APS  12u
/* 超时（毫秒，可由 ble_proto_config_t 覆盖）。 */
#define BLE_PROTO_DEFAULT_AUTH_TIMEOUT_MS        30000u  /* HELLO → PROOF 窗口 */
#define BLE_PROTO_DEFAULT_REASSEMBLY_TIMEOUT_MS  15000u  /* 分片重组窗口 */

/* === opcode（上网线路，只增不改）=== */
#define BLE_OP_AUTH_HELLO      0x01u
#define BLE_OP_AUTH_PROOF      0x02u
#define BLE_OP_GET_INFO        0x10u
#define BLE_OP_GET_STATUS      0x11u
#define BLE_OP_WIFI_SCAN       0x12u
#define BLE_OP_WIFI_SET        0x13u
#define BLE_OP_GET_LINK_CFG    0x14u
#define BLE_OP_SET_LINK_CFG    0x15u
#define BLE_OP_PROVISION       0x16u
#define BLE_OP_PROV_KEY_EXCHANGE 0x17u
#define BLE_OP_REBOOT          0x30u
#define BLE_OP_FACTORY_RESET   0x31u
#define BLE_OP_OTA_BEGIN       0x40u
#define BLE_OP_OTA_STATUS      0x41u
#define BLE_OP_OTA_END         0x42u
#define BLE_OP_OTA_ABORT       0x43u
/** 响应 opcode = 请求 | 0x80。 */
#define BLE_RSP_OP(op)         ((uint8_t)((op) | 0x80u))

/* === 请求字段号 === */
#define BLE_F_REQ_ID           1u
#define BLE_F_STATUS           2u
#define BLE_F_ERROR            3u
#define BLE_F_AUTH_DATA        3u   /* AUTH 响应的 nonce/proof */
#define BLE_F_AUTH_ERROR       4u   /* AUTH 响应的 error（避开 3） */

/* === 状态码 === */
typedef enum {
    BLE_PROTO_STATUS_OK    = 0,
    BLE_PROTO_STATUS_ERROR = 1,
} ble_proto_status_t;

/* === 集成交付需要填充的结构（payload 字段）=== */

/** GET_INFO(0x10) 的 payload 来源。字符串按 NUL 结尾拷贝，超长截断。 */
typedef struct {
    char     node_id[33];
    char     hw_model[32];
    char     fw_version[32];
    char     hw_profile[16];       /* 19: 编译档位（如 s3p-n16）；旧固件缺失 */
    char     fw_elf_sha256[65];    /* 20: 64 位小写 hex ELF 摘要；旧固件缺失 */
    uint32_t uptime_sec;
    uint8_t  wifi_state;        /* 0 断开 / 1 连接中 / 2 已连接 / 3 失败（wifi_mgr_state_t） */
    uint8_t  link_state;        /* device_link 会话状态 */
    uint32_t nvs_free_entries;
    /* 21: caps（bit0=支持加密 PROVISION；bit1=当前未配置/可蓝牙配网）。旧固件缺失 */
    uint32_t caps;
} ble_info_t;

/** GET_STATUS(0x11) 的 payload 来源。 */
typedef struct {
    uint32_t free_heap;
    uint32_t min_heap;
    uint32_t last_error;   /* 最近一次错误码（0 = 无） */
    int32_t  wifi_rssi;    /* dBm，负数；未连接给 0 */
    uint8_t  link_connected;
} ble_status_t;

/** WIFI_SCAN(0x12) 的单个 AP。 */
typedef struct {
    char    ssid[33];
    int32_t rssi;
    uint8_t authmode;
} ble_wifi_ap_t;

/** GET_LINK_CFG(0x14) 的 payload 来源。 */
typedef struct {
    char     host[64];
    uint16_t port;
    uint8_t  source;   /* 0 = 编译期默认；1 = NVS 覆盖（link_cfg 语义） */
} ble_link_cfg_t;

/** OTA_BEGIN(0x40) 成功响应 payload（10~13）。 */
typedef struct {
    uint32_t chunk_max;      /* 10: BULK data 上限（不含 4B offset） */
    uint32_t window_bytes;   /* 11: 流控窗口 */
    uint32_t max_image_size; /* 12: 可接受镜像上限 */
    uint32_t partition_size; /* 13: 升级分区容量 */
} ble_ota_begin_info_t;

/** OTA_STATUS(0x41) 响应 payload（10~14）。state 取值 0~5，last_error 数值短码。 */
typedef struct {
    uint8_t  state;
    uint32_t bytes_received;
    uint32_t bytes_written;
    uint32_t total_size;
    uint32_t last_error;
} ble_ota_status_info_t;

/** OTA_END(0x42) 成功响应 payload（10~12）。 */
typedef struct {
    uint32_t bytes;
    char     version[32];
    uint8_t  verified;   /* 1 = 校验通过 */
} ble_ota_end_info_t;

/* === 集成交付注入的操作表 === */
/**
 * @brief 设备能力回调（全部可为 NULL：未接线时对应命令回 `unsupported`）。
 *
 * 为什么用回调而不是直接 include 目标组件：
 *   - ble_proto 必须能宿主编译（协议 bug 只有宿主测试抓得住）；
 *   - link_cfg 当前尚在并行落地，硬依赖会让本组件无法独立交付；
 *   - 回调是**强类型**的编译期契约（签名不一致直接编译失败），不是弱符号，
 *     因此不会重演本仓「弱默认实现 ⇒ 功能静默消失」的历史缺陷
 *     （tools/check_no_weak_symbols.py 明确禁止弱符号钩子）。
 *
 * 所有 `ctx` 都是 `ble_proto_ops_t.ctx`（集成方放自己的句柄）。
 * 返回值语义：ESP_OK 成功；其它映射为 `status=ERROR + error=<短码>`。
 */
typedef struct {
    void *ctx;

    /** 返回可见 AP 列表；`*count` 不得超过 `max_aps`（超过会被截断）。 */
    esp_err_t (*wifi_scan)(void *ctx, ble_wifi_ap_t *out, size_t max_aps, size_t *count);
    /** 写入 wifi_cfg 并触发重连（集成侧调 wifi_mgr_save_credentials + 重连）。 */
    esp_err_t (*wifi_set)(void *ctx, const char *ssid, const char *password);

    /** 读取当前服务器 host/port 与来源（link_cfg_load + 默认值回退）。 */
    esp_err_t (*link_cfg_get)(void *ctx, ble_link_cfg_t *out);
    /** 校验并持久化，再调 device_link_apply_cfg() 重连；applied 表示是否已生效。 */
    esp_err_t (*link_cfg_set)(void *ctx, const char *host, uint16_t port, bool *applied);

    /** 运行信息（uptime/版本/WiFi 状态/NVS 余量）。 */
    esp_err_t (*info_get)(void *ctx, ble_info_t *out);
    /** 运行状态（堆/错误码/RSSI/链路连接）。 */
    esp_err_t (*status_get)(void *ctx, ble_status_t *out);

    /**
     * BLE OTA（0x40~0x43）。由集成交付绑定 ble_ota_*；未接线时相关命令回
     * unsupported。错误语义见各命令映射（busy/too_large/not_running/
     * sha_mismatch/image_invalid/incomplete/flash_error…）。
     */
    esp_err_t (*ota_begin)(void *ctx, uint64_t total_size,
                           const uint8_t sha256[32], const char *version,
                           ble_ota_begin_info_t *out);
    esp_err_t (*ota_status)(void *ctx, ble_ota_status_info_t *out);
    /** sha256_opt = NULL 表示 OTA_END 未带 field 2；非 NULL 时必须与 BEGIN 一致。 */
    esp_err_t (*ota_end)(void *ctx, const uint8_t *sha256_opt,
                         ble_ota_end_info_t *out);
    esp_err_t (*ota_abort)(void *ctx, bool *aborted);
    /** true = 接收/校验中；用于它管理命令返回 busy 与 REBOOT 门控。 */
    bool (*ota_active)(void *ctx);

    /**
     * 重启。**不得同步阻塞/立即 esp_restart**：响应在回调返回后才真正发出，
     * 实现方应异步延迟触发（例如创建任务或 esp_timer 200~500 ms 后 esp_restart）。
     */
    void (*reboot)(void *ctx);
    /**
     * 恢复出厂（二次确认已在本层校验；实现方走 factory_reset_trigger）。
     * ⚠ 同样**不得在回调内同步调用/阻塞**：factory_reset_trigger() 会 vTaskDelay
     *   2s 后 esp_restart，若在 NimBLE host 任务里同步调用，响应永远发不出去。
     *   实现方应创建任务/定时器异步触发并立即返回 ESP_OK。
     */
    esp_err_t (*factory_reset)(void *ctx);

    /**
     * PROV_KEY_EXCHANGE(0x17)：未配置态 ECDH P-256 会话建立。
     * 实现方生成临时密钥对、与 client_pub(65B) 做 ECDH、派生并保存会话密钥，
     * 写回 server_pub(65B) 与 *server_pub_len；未配置态才调用（调用方已门控）。
     */
    esp_err_t (*prov_key_exchange)(void *ctx, const uint8_t *client_pub,
                                   size_t client_pub_len,
                                   uint8_t *server_pub, size_t *server_pub_len);

    /**
     * PROVISION(0x16)：按会话密钥解密内层 TLV、校验并顺序落盘。
     *
     * @param request_id    请求 request_id（参与 AAD 的 little-endian 32 位）
     * @param iv            GCM IV（12 B）
     * @param ciphertext    内层 TLV 密文 + 16 B tag
     * @param hmac_session_key 已认证态（authenticated=true）的 HMAC 会话密钥（32 B）；
     *                     未配置态为 NULL，实现方使用 0x17 建立的 ECDH 会话密钥。
     * @param authenticated true=已配置态 HMAC 会话；false=未配置态 ECDH 会话
     * @param applied / reboot_required 成功时回写（失败不重启、可重试）
     * @param error_code 失败时可选输出协议短码字符串（如 wifi_auth_failed /
     *        server_tls_failed / apply_failed）；调用方初始化为 NULL，若实现设置
     *        非 NULL 则响应 field3 直接使用该字符串，否则回落到通用 esp_err 映射。
     */
    esp_err_t (*provision)(void *ctx, uint32_t request_id,
                           const uint8_t iv[12],
                           const uint8_t *ciphertext, size_t ciphertext_len,
                           const uint8_t *hmac_session_key, bool authenticated,
                           bool *applied, bool *reboot_required,
                           const char **error_code);

    /**
     * 清除未配置态 ECDH 会话（断开/超时/连接重置时调用）。可 NULL。
     * 已认证态 HMAC 会话密钥由 ble_auth_reset() 清除。
     */
    void (*prov_session_reset)(void *ctx);
} ble_proto_ops_t;

/* === 响应发送 === */
/**
 * @brief 发送一条完整响应帧（不含分片头）。
 *
 * ble_mgr 的实现按 MTU 用 `ble_proto_frag_iter_*` 切片后 Notify；
 * 宿主测试直接抓字节。**必须同步完成拷贝**（帧缓冲在 ble_proto 实例内复用）。
 */
typedef void (*ble_proto_emit_fn)(void *ctx, const uint8_t *frame, size_t len);

typedef struct {
    ble_proto_ops_t ops;
    /** 鉴权实例（由集成交付创建；NULL ⇒ 所有命令回 unauthorized）。 */
    ble_auth_t *auth;
    ble_proto_emit_fn emit;
    void *emit_ctx;
    uint32_t auth_timeout_ms;        /* 0 = BLE_PROTO_DEFAULT_AUTH_TIMEOUT_MS */
    uint32_t reassembly_timeout_ms;  /* 0 = BLE_PROTO_DEFAULT_REASSEMBLY_TIMEOUT_MS */
    /**
     * 未配置态判定回调：true = 设备尚无有效 ble_auth_key（待蓝牙配网）。
     * NULL 一律视为 false（已配置态，fail-closed）；ble_mgr_config_t 透传。
     */
    bool (*device_unprovisioned)(void *ctx);
    void *device_unprovisioned_ctx;
} ble_proto_config_t;

/** 不透明实例（内部含 2 KB 重组缓冲 + 1 KB 发送缓冲）。 */
typedef struct ble_proto ble_proto_t;

/* === 生命周期 === */

/** @return 实例；参数非法/内存不足返回 NULL。`cfg` 会被复制。 */
ble_proto_t *ble_proto_create(const ble_proto_config_t *cfg);
/** 释放实例（会清零重组缓冲里的请求字节）。 */
void ble_proto_destroy(ble_proto_t *proto);

/* === 事件入口（由 GATT 层调用）=== */

/**
 * @brief 喂入一次 GATT 写入（**一个分片**）。
 *
 * 行为：
 *   - 校验分片头（版本/长度/顺序/偏移）与重组上限；
 *   - 重组完成后分发命令，并把响应交给 `emit`；
 *   - 协议错误（乱序/超限/非法字段）同样产生一条 ERROR 响应（能定位到 opcode 时）。
 *
 * @return ESP_OK 表示已处理（无论命令结果）；ESP_ERR_INVALID_ARG 表示入参本身非法。
 */
esp_err_t ble_proto_on_write(ble_proto_t *proto, const uint8_t *data, size_t len);

/** 断开连接：清空重组缓冲与鉴权状态（下次连接必须重新握手）。 */
void ble_proto_on_disconnect(ble_proto_t *proto);

/**
 * @brief 推进超时（每次 on_write 前由 ble_mgr 用 `esp_timer_get_time()/1000` 调用）。
 *
 * 为什么单独一个入口：超时语义要可测 —— 宿主测试传假时间即可穷举
 * 「刚好到点 / 超时 1 ms」两个边界，不需要 sleep。
 */
void ble_proto_tick(ble_proto_t *proto, uint32_t now_ms);

/** @return true 表示当前连接已通过握手。 */
bool ble_proto_is_authenticated(const ble_proto_t *proto);

/* === 发送分片工具（ble_mgr 与宿主测试共用同一实现）=== */

typedef struct {
    const uint8_t *frame;      /* 完整响应帧（首字节 opcode） */
    size_t         frame_len;
    uint16_t       offset;     /* 下一片的 offset */
    uint8_t        seq;        /* 下一片的 seq */
    uint16_t       max_frag;   /* 每片数据区上限 = att_payload - 8 */
} ble_proto_frag_iter_t;

/**
 * @brief 初始化发送分片迭代器。
 * @param att_payload 单次 ATT 通知的有效载荷上限（= MTU - 3，最小 20-3）。
 */
void ble_proto_frag_iter_init(ble_proto_frag_iter_t *it, const uint8_t *frame,
                              size_t frame_len, uint16_t att_payload);

/**
 * @brief 取下一片（写入 8 B 头 + 数据）。
 * @return 写入的字节数；0 表示没有更多（或参数非法）。
 *
 * 保证：第一片带 FIRST、最后一片带 LAST、offset/seq 单调、total 恒为 frame_len；
 * 即使整个消息放得下一片，也**总是**带分片头（对端无需分支）。
 */
size_t ble_proto_frag_iter_next(ble_proto_frag_iter_t *it, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_PROTO_H */
