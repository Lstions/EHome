/**
 * @file ble_mgr.h
 * @brief BLE 本地管理传输层：NimBLE 初始化 / 低占空比广播 / GATT 服务 / 分片 Notify
 *
 * 方案 v0.2 §6.2 / §6.3。本组件是**唯一**直接依赖 NimBLE 的 BLE 组件：
 *   - ble_auth：鉴权抽象（可替换实现）
 *   - ble_proto：纯逻辑命令协议（分片重组 + 鉴权门控 + 命令分发）
 *   - ble_mgr（本组件）：GATT 服务、广播策略、MTU/分片 Notify、事件处理
 *
 * ## GATT 服务（固定 UUID，见方案 §6.2）
 *   e0a00001-7b5a-4c4e-9a00-000000000001  Service
 *   e0a00002-7b5a-4c4e-9a00-000000000002  Read    设备信息/状态静态描述
 *   e0a00003-7b5a-4c4e-9a00-000000000003  Write   管理命令请求（分片）
 *   e0a00004-7b5a-4c4e-9a00-000000000004  Notify  响应/事件（按 MTU 分片）
 *   e0a00005-7b5a-4c4e-9a00-000000000005  WriteNoRsp/Notify 批量数据通道
 *
 * ## 广播策略（方案 §6.2 + 连接可靠性优化 §4.4）
 * 上电无连接即广播设备名 `EHome-<node_id>`（默认 100~150 ms 间隔），
 * 连接建立后由 controller 自动停止广播；断开/连接失败/广播结束后立即恢复。
 * 无需按键、PIN、二维码或系统配对。
 *
 * ## 鉴权/业务接线（全部通过回调，不直接依赖 link_cfg/device_link）
 *   - `ops`：ble_proto_ops_t，由集成交付绑定 wifi_mgr / link_cfg /
 *     device_link_apply_cfg / factory_reset_trigger / esp_restart 等真实实现。
 *   - `auth`：可注入外部创建的 ble_auth_t（替换鉴权实现时使用）；
 *     为 NULL 时本组件用 `key_provider` + ble_auth_esp 的 HMAC/RNG 创建
 *     ble_auth_simple（首期实现）。key_provider 由 main.c 每次从加密 NVS
 *     （ble_auth_key_store）读取提供（见 ble_auth.h 的 provider 契约）；
 *     未配置时 has_key=false，设备处于蓝牙待配网态（不跳过 auth 实例创建）。
 *
 * ## 集成顺序（见 main.c 集成说明）
 *   1. nvs_flash_init() 成功（NimBLE controller/PHY 校准依赖 NVS 可用）
 *   2. ble_mgr_init(&cfg) —— 创建 ble_proto/鉴权实例、nimble_port_init()、
 *      注册 GATT 服务、设置设备名与首选 MTU（**不**启动 host 任务）
 *   3. ble_mgr_start() —— 启动 NimBLE host 任务；sync 后自动开始广播
 *
 * ## 线程模型（连接可靠性优化 2026-12-17）
 *  - NimBLE 回调（GAP/GATT/同步）仍在 NimBLE host 任务执行；GATT 写回调只把
 *    分片拷入 ble_worker 队列并立即返回（不阻塞 host、不执行 ble_proto）；
 *  - 所有 ble_proto_* 运行时调用集中在新加的 ble_worker 任务（单队列顺序处理
 *    FRAGMENT/CONNECT/DISCONNECT/RESET）；
 *  - worker 的响应帧入 TX 队列，经 ble_npl_event 投递到 NimBLE host 事件队列，
 *    由 host 任务在 ATT 写响应之后按 MTU 分片 Notify；ENOMEM/EBUSY 用
 *    ble_npl_callout 重试，断连/连接代号变化丢弃；
 *  - 连接代号（generation）随事件与响应帧传递，旧连接响应不会串到新连接。
 * `ble_mgr_init/start` 只能在初始化阶段（单线程）调用。
 *
 * ## 配置开关
 * 需要 IDF Kconfig（由集成方在 sdkconfig.defaults 中设置，详见 task-3 报告）：
 *   CONFIG_BT_ENABLED=y / CONFIG_BT_NIMBLE_ENABLED=y / CONFIG_BT_CONTROLLER_ENABLED=y
 *   CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y / ROLE_BROADCASTER=y
 *   CONFIG_BT_NIMBLE_ROLE_CENTRAL=n / ROLE_OBSERVER=n   （启用 GATT_CLIENT 协商 MTU 时 CENTRAL=y，见下）
 *   CONFIG_BT_NIMBLE_GATT_SERVER=y / CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1
 *   CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=256
 *   CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL=y
 *   CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=4096
 *   # 可选（连接后设备侧发起 ATT MTU exchange；Kconfig 依赖 ROLE_CENTRAL）：
 *   CONFIG_BT_NIMBLE_ROLE_CENTRAL=y / CONFIG_BT_NIMBLE_GATT_CLIENT=y
 *   # 本组件 Kconfig（默认值）：广播 100~150 ms、worker 栈 8192/队列 4、
 *   # TX 队列 4、preferred MTU 256（栈 8192 用于配网 PSA/NVS 路径）。
 * 未开启这些开关时本组件仍可编译（stub 分支：init 返回 ESP_ERR_NOT_SUPPORTED）。
 */
#ifndef EHOME_BLE_MGR_H
#define EHOME_BLE_MGR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "ble_auth.h"
#include "ble_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 配置：所有业务能力经 ops 注入；鉴权可注入外部实例或由 key_provider 构造。 */
typedef struct {
    /** 设备 node_id（必填，1..32 字节）：广播名 = 前缀 + node_id。 */
    const char *node_id;

    /** 业务回调（wifi/链路/证书/重启/恢复出厂/信息查询）。 */
    ble_proto_ops_t ops;

    /**
     * 可选：外部创建的鉴权实例（用于替换 ble_auth_simple 实现）。
     * 非 NULL 时本组件只借用、不释放；为 NULL 时必须提供 key_provider。
     */
    ble_auth_t *auth;

    /**
     * 可选：16 字节 ble_auth_key 提供者（main.c 每次从加密 NVS 读取）。
     * 仅当 auth == NULL 时使用：本组件用 ble_auth_esp_hmac_sha256 /
     * ble_auth_esp_random 创建 ble_auth_simple。NULL 且 auth == NULL ⇒ 初始化失败
     * （fail closed，不会退化为免鉴权）。
     */
    ble_auth_key_provider_t key_provider;
    void *key_provider_ctx;

    /** 握手超时（ms）；0 = 协议默认 30000。 */
    uint32_t auth_timeout_ms;
    /** 分片重组超时（ms）；0 = 协议默认 15000。 */
    uint32_t reassembly_timeout_ms;

    /**
     * 可选 BULK(0x0005) 写回调：由集成交付注入 ble_ota_push 适配函数，本组件
     * 不直接依赖 ble_ota。只在已鉴权且当前连接时调用，回调在 NimBLE host 任务
     * 执行，必须只做校验 + 非阻塞入队并立即返回。payload = 4B LE offset + data。
     * NULL = 忽略 BULK 写入（不报错）。
     */
    void (*bulk_write)(void *ctx, const uint8_t *data, size_t len);
    void *bulk_write_ctx;

    /**
     * 可选连接状态回调：connected=true 新连接建立；false 断开/主机复位。
     * 在 NimBLE host 任务调用，必须非阻塞；集成方用于中止 BLE OTA 会话。
     */
    void (*link_state_changed)(void *ctx, bool connected);
    void *link_state_ctx;

    /**
     * 未配置态判定回调（透传给 ble_proto_config_t）：true = 设备没有有效
     * ble_auth_key（待蓝牙配网），ble_proto 仅开放配网白名单命令。
     * NULL 一律按已配置态处理（fail-closed）。
     */
    bool (*device_unprovisioned)(void *ctx);
    void *device_unprovisioned_ctx;
} ble_mgr_config_t;

/**
 * @brief 初始化 BLE 传输层（不启动 host 任务，不开始广播）。
 *
 * 前置：NVS 已初始化；key_provider 就绪（main.c 从加密 NVS 读取 ble_auth_key）。
 * 幂等性：重复调用返回 ESP_ERR_INVALID_STATE。
 *
 * @return ESP_OK；ESP_ERR_INVALID_ARG（cfg/node_id 非法/缺鉴权来源）；
 *         ESP_ERR_NO_MEM；ESP_ERR_NOT_SUPPORTED（BT/NimBLE 未启用或角色配置不足）；
 *         其它为 nimble_port_init/GATT 注册错误。
 */
esp_err_t ble_mgr_init(const ble_mgr_config_t *cfg);

/**
 * @brief 启动 NimBLE host 任务；host/controller 同步完成后自动开始低占空比广播。
 *
 * 必须在 ble_mgr_init() 之后调用。广播/连接/断开恢复全部在 host 任务内完成。
 */
esp_err_t ble_mgr_start(void);

/** @return true = 当前有连接（单连接）。 */
bool ble_mgr_is_connected(void);

/** @return true = 当前正在广播。 */
bool ble_mgr_is_advertising(void);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_MGR_H */
