# 蓝牙本地管理鉴权（方案 v0.2 §6.2）
#
# 三个源文件的职责划分（宿主测试只编前两个）：
#   ble_auth.c        —— 抽象层通用入口（参数校验 + 转发，ops 未装即拒绝）
#   ble_auth_simple.c —— 首期 HMAC-SHA256 双向握手（纯逻辑，可宿主编译）
#   ble_auth_key.c    —— 编译期 BLE 鉴权密钥 hex 解析（纯逻辑，可宿主测试）
#   ble_auth_esp.c    —— 设备侧 provider（mbedtls SHA-256 + 硬件 RNG），宿主无此头
#
# CONFIG_EHOME_BLE_ENABLED=n 时只注册空头文件组件：SRCS 与 INCLUDE_DIRS 为空，
# 不编译三个源文件、不产出任何目标文件。
#
# IDF 6 的早展开阶段看不到 CONFIG_*，故 REQUIRES 无条件写死；SRCS/INCLUDE_DIRS
# 在真实阶段按开关求值，关闭时得到空头文件组件且不编译任何源文件。
if(CONFIG_EHOME_BLE_ENABLED)
    set(_ehome_ble_auth_srcs "ble_auth.c" "ble_auth_simple.c" "ble_auth_key.c" "ble_auth_esp.c")
    set(_ehome_ble_auth_inc ".")
else()
    set(_ehome_ble_auth_srcs "")
    set(_ehome_ble_auth_inc "")
endif()
idf_component_register(SRCS ${_ehome_ble_auth_srcs}
                       INCLUDE_DIRS ${_ehome_ble_auth_inc}
                       REQUIRES mbedtls esp_hw_support)

# EHOME_FRAME_GUARD: 组件级栈帧上限门禁（与 wifi_mgr 等同口径）。
# 本组件在 BLE host 任务里跑，而 host task 栈只有 4096 B（Kconfig
# BT_NIMBLE_HOST_TASK_STACK_SIZE）；HMAC 的 224 B 中间态必须留在预算内。
# 必须先判目标类型：header-only 组件注册出来是 INTERFACE 库，
# 对它设 PRIVATE 选项会被 CMake 拒收。
get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
