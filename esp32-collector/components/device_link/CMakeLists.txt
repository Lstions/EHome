idf_component_register(
    SRCS "device_link.c"
         "device_link_tx.c"
         "device_link_handshake.c"
         "link.c"
         "link_tcp.c"
         "link_rx_adapt.c"
         "rx_pump.c"
         "wire.c"
         "session.c"
         "tls_io.c"
         "tls_link_adapt.c"
    INCLUDE_DIRS "include"
    # link_cfg/link_psk/tls_guard/tls_esp 保持独立安全边界组件；本组件不依赖
    # tls_esp（由 main 注入 TLS I/O 回调），避免 tls_esp 反向依赖本组件头文件形成环。
    REQUIRES link_cfg link_psk variant frame config_mgr freertos esp_hw_support esp_common
)

# 组件级栈帧上限门禁（继承原 link_cfg/link_psk/transport/ehome_tcp 的口径）。
get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
