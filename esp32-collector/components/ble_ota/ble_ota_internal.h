/**
 * @file ble_ota_internal.h
 * @brief ble_ota 内部/宿主测试入口（不属于对外 API）。
 */
#ifndef EHOME_BLE_OTA_INTERNAL_H
#define EHOME_BLE_OTA_INTERNAL_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 处理一次待写队列、挂起的中止请求与 15 s 无数据超时。
 *
 * 写入任务周期性调用（有数据/中止信号或 250 ms 超时都会调用）。
 * 宿主测试在没有真实任务时直接调用它驱动队列排空与超时判定。
 * 调用前必须已 ble_ota_init()。
 */
void ble_ota_process_pending(void);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BLE_OTA_INTERNAL_H */