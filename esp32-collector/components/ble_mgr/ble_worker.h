/**
 * @file ble_worker.h
 * @brief BLE 管理命令 worker：单队列顺序处理 GATT 分片 + 连接/断开/复位事件
 *
 * 设计（方案 docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md §6.7）：
 *  - NimBLE GATT 写回调只把一次 ATT 写入拷进队列并立即返回，让 host 任务尽快
 *    发出 ATT Write Response；
 *  - 所有 ble_proto_* 运行时操作（tick/on_write/on_disconnect）只在 worker 任务里
 *    调用；
 *  - CONNECT / DISCONNECT / RESET 与 FRAGMENT 共用同一个 FIFO 队列，严格按 host
 *    任务入队顺序处理；事件带 generation（连接代号），worker 丢弃不属于当前连接
 *    的旧分片，ble_mgr 丢弃旧 generation 的响应帧，避免响应串到新连接；
 *  - queue 满时 FRAGMENT 返回 false（GATT 层回 BLE_ATT_ERR_INSUFFICIENT_RES）；
 *    控制事件不允许丢：必要时丢弃队列中最新的 FRAGMENT 腾位置。
 */
#ifndef EHOME_BLE_WORKER_H
#define EHOME_BLE_WORKER_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "ble_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 单次 ATT 写入/分片事件的最大长度（MTU 256 -> 253 字节，留余量）。 */
#define BLE_MGR_MAX_WRITE 260u
/* 无效连接句柄（与 NimBLE BLE_HS_CONN_HANDLE_NONE 一致）。 */
#define BLE_WORKER_CONN_HANDLE_NONE 0xFFFFu

typedef enum {
    BLE_WORKER_EVT_FRAGMENT = 0,  /* GATT 写入的一帧 */
    BLE_WORKER_EVT_CONNECT,       /* 连接建立 */
    BLE_WORKER_EVT_DISCONNECT,    /* 连接断开 */
    BLE_WORKER_EVT_RESET,         /* NimBLE host reset */
} ble_worker_evt_type_t;

typedef struct {
    ble_worker_evt_type_t type;
    uint32_t generation;      /* 连接代号，防止旧连接响应串到新连接 */
    uint16_t conn_handle;
    uint16_t len;
    uint8_t data[BLE_MGR_MAX_WRITE];
} ble_worker_evt_t;

/**
 * @brief 创建队列与 worker 任务；proto 由 ble_mgr 创建并持有（本组件只借用）。
 * @return ESP_OK / ESP_ERR_INVALID_STATE（已初始化）/ ESP_ERR_NO_MEM / ESP_FAIL
 */
esp_err_t ble_worker_init(ble_proto_t *proto);

/** @brief 停止并释放 worker（等待任务退出；未初始化时 no-op）。 */
void ble_worker_deinit(void);

/**
 * @brief 设置后续 post 事件携带的连接代号与句柄（由 host 任务在连接变化时调用）。
 *
 * post_fragment / post_event 在 host 任务调用时读取这里保存的 generation/handle，
 * 因此每个事件都带着入队时刻的连接代号。
 */
void ble_worker_set_connection(uint32_t generation, uint16_t conn_handle);

/**
 * @brief 非阻塞投递一个 GATT 写入分片。
 * @return true 已入队；false 参数非法/未初始化/队列满（调用方回 INSUFFICIENT_RES）。
 */
bool ble_worker_post_fragment(const uint8_t *data, uint16_t len);

/**
 * @brief 投递控制事件（CONNECT/DISCONNECT/RESET），不会因为队列满而丢失。
 */
void ble_worker_post_event(ble_worker_evt_type_t type, uint16_t conn_handle);

/** @return 正在处理（或最近一次）事件所属连接的代号；0 = 当前无有效连接。 */
uint32_t ble_worker_active_generation(void);

/** @return 当前 worker 认为的活动连接句柄；无连接为 BLE_WORKER_CONN_HANDLE_NONE。 */
uint16_t ble_worker_active_conn_handle(void);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_WORKER_H */