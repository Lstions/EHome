/**
 * @file wifi_mgr.h
 * @brief WiFi Manager - STA only, auto-reconnect + encrypted NVS persistence.
 *
 * 仅 STA：无 SoftAP/配网页、无编译期 WiFi 凭据回退。凭据由蓝牙配网
 * PROVISION 写入 NVS wifi_cfg；无凭据时 wifi_mgr_start() 只启动 STA 射频
 * （供 BLE WIFI_SCAN 使用）但不连接，等待配网热生效后连接。
 */

#ifndef WIFI_MGR_H
#define WIFI_MGR_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* === WiFi state callback === */
typedef enum {
    WIFI_MGR_DISCONNECTED,
    WIFI_MGR_CONNECTING,
    WIFI_MGR_CONNECTED,
    WIFI_MGR_FAILED,
} wifi_mgr_state_t;

typedef void (*wifi_mgr_state_cb_t)(wifi_mgr_state_t state, void *ctx);

/* === Init / Start === */
void wifi_mgr_init(void);
void wifi_mgr_start(void);
void wifi_mgr_stop(void);

/* === State query === */
wifi_mgr_state_t wifi_mgr_get_state(void);
bool wifi_mgr_is_connected(void);

/* === Liveness check（2026-10-05）===
 *
 * 为什么需要它：本固件遇到过一次"驱动以为还连着、实际已经掉线"的静默失联。
 * 现场证据：
 *   - 设备 uptime 525s 持续增长，固件完全正常；
 *   - 但服务端 ping 100% 丢包、ARP 表里**一条表项都没有**（L2 都不在）；
 *   - 串口里**没有任何 WiFi 日志**（0 条 Reconnecting / 0 条 disconnected）——
 *     即 `WIFI_EVENT_STA_DISCONNECTED` **从未触发**。
 *
 * 所以事件驱动的重连阶梯（wifi_event_handler 里的快速/慢速重试）永远不会启动：
 * 没有事件，就没有重试。MQTT 那边只能反复 esp-tls select() timeout，极具误导性。
 *
 * 本函数用一个**主动探针**补上这个缺口。判据必须来自链路之外，因为
 * `esp_wifi_sta_get_ap_info()` 读的是**驱动自己缓存的 AP 记录** ——
 * 驱动认为还连着时它会照常成功返回陈旧数据，发现不了问题（第一版就栽在这里）。
 *
 * 因此同时看两个信号：
 *   (a) 驱动层：`esp_wifi_sta_get_ap_info()` 是否还能返回 AP 信息；
 *   (b) 应用层：调用方传入的 `app_network_ok`（main.c 传 MQTT 连接状态）。
 * 二者任一持续失败超过阈值（60s）即强制重新关联。
 *
 * @param app_network_ok 应用层网络是否真的通（例如 MQTT 已连接）。
 * @return true = 链路正常或无需处理；false = 刚刚执行了一次强制恢复。
 */
bool wifi_mgr_check_liveness(bool app_network_ok);

/* === RSSI query === */
/**
 * @brief Get current WiFi RSSI in dBm.
 * @return Negative dBm value (e.g. -55) when connected;
 *         0 when disconnected or query fails.
 */
int wifi_mgr_get_rssi_dbm(void);

/* === Credentials (NVS) === */
bool wifi_mgr_save_credentials(const char *ssid, const char *password);
bool wifi_mgr_load_credentials(char *ssid, size_t ssid_len, char *password, size_t pwd_len);
/** 清空 WiFi 凭据并取消挂起的自动重连；返回是否确实擦除/提交成功。 */
bool wifi_mgr_clear_credentials(void);
bool wifi_mgr_has_credentials(void);

/* === 蓝牙配网候选 WiFi 校验（§13，不先写 NVS） ===
 *
 * 用候选 SSID/密码尝试 STA 关联并等待获取 IP（等待上限 20s）。候选与 NVS 当前凭据
 * 完全相同且当前已连接时直接复用当前连接；失败时若已有旧 NVS 凭据则自动恢复旧
 * 凭据并重新连接（已配置设备），无旧凭据则断开回待配网态；成功时保留候选连接，
 * 由 apply 阶段写 NVS 后调用 wifi_mgr_candidate_commit() 提交，或失败时调用
 * wifi_mgr_candidate_abort() 回滚。NVS 写入始终在 apply 阶段完成。 */
#define WIFI_MGR_CANDIDATE_TIMEOUT_MS 20000u

typedef enum {
    WIFI_MGR_CAND_OK = 0,
    WIFI_MGR_CAND_INVALID_PARAM,   /* SSID 空/超长或密码超长（格式校验应已拦截） */
    WIFI_MGR_CAND_AUTH_FAILED,     /* 认证/4-way 握手失败 → wifi_auth_failed */
    WIFI_MGR_CAND_CONNECT_TIMEOUT, /* 未关联/未找到 AP/超时 → wifi_connect_timeout */
    WIFI_MGR_CAND_NO_IP,           /* 已关联但未获取 IP → wifi_no_ip */
    WIFI_MGR_CAND_STORAGE_UNSAFE,  /* WiFi 存储未能锁定 RAM（init 切入 RAM 失败）→ fail-closed，不写配置 */
} wifi_mgr_candidate_result_t;

/** 断开原因是否属于认证/握手失败（供候选分类与宿主测试）。 */
bool wifi_mgr_reason_is_auth_failure(uint8_t reason);

/**
 * @brief 候选 WiFi 连接校验（不写 NVS）。
 * @return WIFI_MGR_CAND_OK 或具体失败分类；失败时已自动恢复旧凭据/待配网态。
 */
wifi_mgr_candidate_result_t wifi_mgr_candidate_connect(const char *ssid, const char *password);

/** 应用成功后提交候选连接（保持候选连接，恢复普通自动重连与事件处理）。 */
void wifi_mgr_candidate_commit(void);

/** 校验/应用失败回滚：恢复旧 NVS 凭据并重连；无旧凭据则断开回待配网态。 */
void wifi_mgr_candidate_abort(void);

/* === Callbacks === */
void wifi_mgr_register_state_cb(wifi_mgr_state_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_MGR_H */
