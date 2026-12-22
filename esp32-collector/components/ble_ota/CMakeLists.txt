# BLE 本地固件升级（BLE OTA，方案 §6.6）：数据环形队列 + 独立
# Flash 写入任务。依赖 ota 组件（ota_local_*）；不依赖 NimBLE/ble_mgr，BULK
# 回调由 main.c 注入到 ble_mgr。
#
# CONFIG_EHOME_BLE_ENABLED=n 时只注册空头文件组件：SRCS 与 INCLUDE_DIRS 为空，
# 不编译 ble_ota.c、不产出任何目标文件。
#
# IDF 6 的早展开阶段看不到 CONFIG_*，故 PRIV_REQUIRES 无条件写死；SRCS/
# INCLUDE_DIRS 在真实阶段按开关求值，关闭时得到空头文件组件且不编译任何源文件。
if(CONFIG_EHOME_BLE_ENABLED)
    set(_ehome_ble_ota_srcs "ble_ota.c")
    set(_ehome_ble_ota_inc ".")
else()
    set(_ehome_ble_ota_srcs "")
    set(_ehome_ble_ota_inc "")
endif()
idf_component_register(SRCS ${_ehome_ble_ota_srcs}
                       INCLUDE_DIRS ${_ehome_ble_ota_inc}
                       PRIV_REQUIRES ota esp_timer fw_identity)

get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
