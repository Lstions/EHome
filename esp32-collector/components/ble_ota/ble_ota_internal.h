/**
 * @file ble_ota_internal.h
 * @brief ble_ota 内部/宿主测试入口（不属于对外 API）。
 */
#ifndef EHOME_BLE_OTA_INTERNAL_H
#define EHOME_BLE_OTA_INTERNAL_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 处理一次待写队列、挂起的中止请求与 15 s 无数据超时。
 *
 * 由共享 OTA worker（ota_task）通过 ble_ota_worker_poll() 周期性调用；
 * 宿主测试可直接调用它驱动队列排空与超时判定。
 * 调用前必须已 ble_ota_init()。
 */
void ble_ota_process_pending(void);

/**
 * @brief 共享 OTA worker 的 BLE 轮询钩子。
 *
 * 由 ota.c 的静态 ota_task worker 调用：先处理待写队列/中止/超时，再返回
 * 当前 BLE 会话是否仍需要周期轮询（接收中或校验中，直到终态）。
 */
bool ble_ota_worker_poll(void);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_OTA_INTERNAL_H */
