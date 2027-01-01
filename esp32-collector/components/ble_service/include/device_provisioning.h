/**
 * @file device_provisioning.h
 * @brief 蓝牙配网内层 TLV 解析 / 格式校验 / 逐环节候选校验 / 顺序落盘+热生效
 *
 * 设计文档 §5.4/§10 与 §13（2027-01-01 逐环节校验、失败可重试、无需重启）：
 *   - 内层 TLV（frame_decoder_init_sub 解析，无类型字节）字段：
 *     10 wifi_ssid(1..32)、11 wifi_password(0..64)、12 link_host(1..63)、
 *     13 link_port(varint 1..65535)、14 link_psk(32B raw)、
 *     15 ble_auth_key(16B；未配置态必填，已配置态可选用于轮换)。
 *   - PROVISION 语义 = 先校验、后落盘：
 *       1) 格式校验（invalid_param）
 *       2) WiFi 候选连接/等待 IP 校验（wifi_auth_failed / wifi_connect_timeout / wifi_no_ip）
 *       3) 服务器 TLS 1.3 PSK 握手探针（server_unreachable / server_tls_failed）
 *       4) 全部通过后按顺序落盘 wifi_cfg → link_cfg → link_psk → ble_auth → 热生效
 *    校验失败不写 NVS、不重启、原配置不变；落盘/热生效失败返回 apply_failed。
 *   - 成功时 applied=true、reboot_required=false（保持 field11 兼容，热生效不重启）。
 *
 * 本组件不碰加密/NVS/TLS：WiFi/探针/落盘/热生效全部通过注入回调完成，宿主测试可
 * 直接验证顺序、失败不落盘与回调参数。本头文件不依赖 IDF（esp_err.h / link_cfg.h /
 * frame_codec.h 均可宿主编译）。
 */
#ifndef EHOME_DEVICE_PROVISIONING_H
#define EHOME_DEVICE_PROVISIONING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "link_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_PROVISIONING_SSID_MAX     32u
#define DEVICE_PROVISIONING_PASSWORD_MAX 64u
#define DEVICE_PROVISIONING_PSK_LEN      32u
#define DEVICE_PROVISIONING_BLE_KEY_LEN  16u

/* 内层 TLV 字段号（与前端 services/ble/provisioning.ts 对齐，冻结） */
#define DEVICE_PROV_FIELD_WIFI_SSID      10u
#define DEVICE_PROV_FIELD_WIFI_PASSWORD  11u
#define DEVICE_PROV_FIELD_LINK_HOST      12u
#define DEVICE_PROV_FIELD_LINK_PORT      13u
#define DEVICE_PROV_FIELD_LINK_PSK       14u
#define DEVICE_PROV_FIELD_BLE_AUTH_KEY   15u

/** 配网请求（已解析的内层 TLV）。 */
typedef struct {
    char     wifi_ssid[DEVICE_PROVISIONING_SSID_MAX + 1u];
    char     wifi_password[DEVICE_PROVISIONING_PASSWORD_MAX + 1u];
    char     link_host[LINK_CFG_HOST_MAX];
    uint16_t link_port;
    uint8_t  link_psk[DEVICE_PROVISIONING_PSK_LEN];
    uint8_t  ble_auth_key[DEVICE_PROVISIONING_BLE_KEY_LEN];
    bool     has_ble_auth_key;   /* 已配置态可省略（不轮换 key） */
} device_provisioning_request_t;

/** 逐环节校验结果（映射到 BLE PROVISION 响应 field3 短码）。 */
typedef enum {
    DEVICE_PROV_OK = 0,
    DEVICE_PROV_ERR_INVALID_PARAM,        /* 格式校验失败 → invalid_param */
    DEVICE_PROV_ERR_WIFI_AUTH_FAILED,     /* WiFi 认证/握手失败 → wifi_auth_failed */
    DEVICE_PROV_ERR_WIFI_CONNECT_TIMEOUT, /* 未连上 AP / 等待超时 → wifi_connect_timeout */
    DEVICE_PROV_ERR_WIFI_NO_IP,           /* 已关联但未获得 IP → wifi_no_ip */
    DEVICE_PROV_ERR_SERVER_UNREACHABLE,   /* DNS/TCP 不可达 → server_unreachable */
    DEVICE_PROV_ERR_SERVER_TLS_FAILED,    /* TLS/PSK 握手失败 → server_tls_failed */
    DEVICE_PROV_ERR_APPLY_FAILED,         /* NVS 写入/热生效失败 → apply_failed */
} device_prov_error_t;

/** 错误枚举 → 协议短码字符串（invalid_param 等；OK → "ok"）。 */
const char *device_provisioning_error_code(device_prov_error_t err);

/** 候选校验回调（main 绑定 wifi_mgr / TLS 探针；宿主测试用桩）。 */
typedef struct {
    void *ctx;
    /** 候选 WiFi 校验：返回 DEVICE_PROV_OK 或 wifi_* 错误码。 */
    device_prov_error_t (*wifi_validate)(void *ctx, const char *ssid, const char *password);
    /** 服务器探针：仅 TLS 1.3 PSK 握手；返回 OK 或 server_* 错误码。 */
    device_prov_error_t (*server_probe)(void *ctx, const char *host, uint16_t port,
                                        const uint8_t psk[DEVICE_PROVISIONING_PSK_LEN],
                                        const char *node_id);
} device_provisioning_probe_t;

/** 落盘 + 热生效后端（main 绑定真实组件；宿主测试用桩记录调用顺序）。 */
typedef struct {
    void *ctx;
    /** 写 wifi_cfg（wifi_mgr_save_credentials）。 */
    esp_err_t (*wifi_save)(void *ctx, const char *ssid, const char *password);
    /** 校验并写 link_cfg（link_cfg_save）。 */
    esp_err_t (*link_cfg_save)(void *ctx, const link_cfg_t *cfg);
    /** 写 link_psk 加密 NVS（link_psk_store）。 */
    esp_err_t (*link_psk_store)(void *ctx, const uint8_t key[DEVICE_PROVISIONING_PSK_LEN]);
    /** 写 ble_auth 加密 NVS（ble_auth_key_store，必须最后写）。 */
    esp_err_t (*ble_auth_key_store)(void *ctx,
                                    const uint8_t key[DEVICE_PROVISIONING_BLE_KEY_LEN]);
    /** 热生效：WiFi 候选提交 + 设备链路会话热重建（不重启）。失败 → apply_failed。 */
    esp_err_t (*hot_apply)(void *ctx);
} device_provisioning_backend_t;

/**
 * @brief 解析内层 TLV（fields 10..15）。
 *
 * 严格校验：字段类型/长度/port 范围；缺必需字段、重复字段、未知字段、错 wire type
 * 一律返回 ESP_ERR_INVALID_ARG；不产生半份输出（失败时 out 清零）。
 * 可选字段 15 是否存在通过 out->has_ble_auth_key 报告；是否必填由 validate 判断。
 */
esp_err_t device_provisioning_parse_tlv(const uint8_t *tlv, size_t len,
                                        device_provisioning_request_t *out);

/**
 * @brief 格式校验全部字段（不触网、不写 NVS）。
 * - SSID 1..32、password 0..64、host/port 复用 link_cfg_validate；
 * - require_ble_auth_key=true（未配置态）时要求存在 16B ble_auth_key。
 * @return ESP_OK 或 ESP_ERR_INVALID_ARG。
 */
esp_err_t device_provisioning_validate(const device_provisioning_request_t *req,
                                       bool require_ble_auth_key);

/**
 * @brief 候选校验（只读）：格式校验 → WiFi 候选校验 → 服务器 TLS-PSK 探针。
 *
 * 任一环节失败立即停止（不再调用后续回调），不写 NVS、不重启。
 * @return DEVICE_PROV_OK 或对应错误码（格式失败 INVALID_PARAM；回调返回 wifi_xxx/server_xxx）。
 */
device_prov_error_t device_provisioning_validate_candidate(
    const device_provisioning_request_t *req,
    bool require_ble_auth_key,
    const char *node_id,
    const device_provisioning_probe_t *probe);

/**
 * @brief 落盘 + 热生效：校验格式后按顺序写 wifi → link_cfg → link_psk → ble_auth →
 *        调用 hot_apply（热切换 WiFi 与设备链路，不重启）。
 *
 * 全部成功：*applied=true、*reboot_required=false；任一失败：*applied=false、
 * *reboot_required=false，返回 DEVICE_PROV_ERR_APPLY_FAILED（格式非法则 INVALID_PARAM）。
 * 本函数不负责回滚 NVS；调用方（main）在失败后按快照恢复原配置。
 */
device_prov_error_t device_provisioning_apply_live(
    const device_provisioning_request_t *req,
    const device_provisioning_backend_t *backend,
    bool require_ble_auth_key,
    bool *applied, bool *reboot_required);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_DEVICE_PROVISIONING_H */
