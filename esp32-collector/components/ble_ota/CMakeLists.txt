# BLE 本地固件升级（BLE OTA，方案 §6.6）：数据环形队列 + 独立
# Flash 写入任务。依赖 ota 组件（ota_local_*）；不依赖 NimBLE/ble_mgr，BULK
# 回调由 main.c 注入到 ble_mgr。
idf_component_register(SRCS "ble_ota.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES ota esp_timer)

get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
