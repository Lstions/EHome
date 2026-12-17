idf_component_register(
    SRCS "link_cfg.c" "link_cfg_codec.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash
)

get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()