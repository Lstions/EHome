# BLE 本地管理传输层（方案 v0.2 §6.2/§6.3；连接可靠性优化 2026-12-17）
#
# 唯一直接依赖 NimBLE 的 BLE 组件；只编译进固件（IDF），不参与 host_tests
# （host_tests/CMakeLists.txt 不引用本目录）。ble_mgr.c 在 NimBLE 未启用时
# 走 stub 分支，仍可编译但 init 返回 ESP_ERR_NOT_SUPPORTED。
#
# CONFIG_EHOME_BLE_ENABLED=n 时只注册空头文件组件：SRCS 与 INCLUDE_DIRS 都为空，
# 不编译源文件、不产出任何目标文件，也不会把 BLE 代码链接进固件。保留组件名
# 是因为 IDF 要求每个组件目录都调用 idf_component_register。
#
# 注意：IDF 6 的组件依赖在 sdkconfig 生成前的脚本早展开中收集，那里没有
# CONFIG_* 变量。因此 REQUIRES 必须保持无条件声明（否则开启 BLE 时依赖图
# 会静默丢掉 bt/ble_auth/ble_proto）；随开关变化的是 SRCS 与 INCLUDE_DIRS，
# 它们在真实处理阶段按已生成的 sdkconfig 求值。
if(CONFIG_EHOME_BLE_ENABLED)
    set(_ehome_ble_mgr_srcs "ble_mgr.c" "ble_worker.c")
    set(_ehome_ble_mgr_inc ".")
else()
    set(_ehome_ble_mgr_srcs "")
    set(_ehome_ble_mgr_inc "")
endif()
idf_component_register(SRCS ${_ehome_ble_mgr_srcs}
                       INCLUDE_DIRS ${_ehome_ble_mgr_inc}
                       REQUIRES bt ble_auth ble_proto)

get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
