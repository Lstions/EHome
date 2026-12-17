# 蓝牙本地管理鉴权（方案 v0.2 §6.2）
#
# 三个源文件的职责划分（宿主测试只编前两个）：
#   ble_auth.c        —— 抽象层通用入口（参数校验 + 转发，ops 未装即拒绝）
#   ble_auth_simple.c —— 首期 HMAC-SHA256 双向握手（纯逻辑，可宿主编译）
#   ble_auth_esp.c    —— 设备侧 provider（mbedtls SHA-256 + 硬件 RNG），宿主无此头
idf_component_register(SRCS "ble_auth.c" "ble_auth_simple.c" "ble_auth_esp.c"
                       INCLUDE_DIRS "."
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
