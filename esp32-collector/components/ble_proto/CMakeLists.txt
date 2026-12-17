# BLE 管理命令协议（方案 v0.2 §6.3 / 协调定稿契约）
#
# ⚠ 本组件**刻意不 REQUIRES 任何 IDF 组件**（除 frame/ble_auth 两个纯逻辑组件）：
#   它必须能在宿主编译，否则「分片/鉴权门控/参数校验」这些真正的缺陷面只能靠
#   真机验证。wifi_mgr / cert_store / link_cfg / device_op 全部通过
#   ble_proto_ops_t 注入（集成交付在 ble_mgr 或 main 里绑定）。
idf_component_register(SRCS "ble_proto.c"
                       INCLUDE_DIRS "."
                       REQUIRES frame ble_auth)

# EHOME_FRAME_GUARD: 组件级栈帧上限门禁（与 wifi_mgr 等同口径）。
# 本组件在 NimBLE host 任务（栈 4096 B）里执行；扫描子消息缓冲等
# 局部数组必须留在 1 KiB 以内。
get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
