# BLE 本地管理传输层（方案 v0.2 §6.2/§6.3；连接可靠性优化 2026-12-17）
#
# 唯一直接依赖 NimBLE 的 BLE 组件；只编译进固件（IDF），不参与 host_tests
# （host_tests/CMakeLists.txt 不引用本目录）。ble_mgr.c 在 NimBLE 未启用时
# 走 stub 分支，仍可编译但 init 返回 ESP_ERR_NOT_SUPPORTED。
idf_component_register(SRCS "ble_mgr.c" "ble_worker.c"
                       INCLUDE_DIRS "."
                       REQUIRES bt ble_auth ble_proto)

get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()