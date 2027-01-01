#ifndef EHOME_BLE_SERVICE_H
#define EHOME_BLE_SERVICE_H
/**
 * @file ble_service.h
 * @brief Public minimal interface of the merged BLE service component (R4.3).
 *
 * The legacy ble_mgr.h API remains the implementation-facing compatibility
 * header (ble_mgr_init/start/is_connected/is_advertising) and is unchanged;
 * this header exposes the R4.3 names as thin aliases for new callers.
 */
#include "ble_mgr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef ble_mgr_config_t ble_service_config_t;

esp_err_t ble_service_init(const ble_service_config_t *cfg);
esp_err_t ble_service_start(void);
bool ble_service_is_connected(void);
bool ble_service_is_advertising(void);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_BLE_SERVICE_H */