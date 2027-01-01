idf_component_register(
    SRCS "device_provisioning.c"
    INCLUDE_DIRS "include"
    REQUIRES link_cfg frame
)

# 组件级栈帧上限门禁（纯逻辑、宿主测试同样编译本组件）。
get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()
