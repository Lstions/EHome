idf_component_register(
    SRCS "cert_store.c" "cert_store_codec.c" "cert_store_idf.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    REQUIRES esp_partition nvs_flash
)

# EHOME_FRAME_GUARD: 组件级栈帧上限门禁（见 components/frame/CMakeLists.txt 的说明）。
# 本组件刻意**不用栈缓冲**装证书材料（最大 12 KB）：全部走堆，帧只放槽头/摘要。
get_target_property(_ehome_guard_type ${COMPONENT_LIB} TYPE)
if(NOT _ehome_guard_type STREQUAL "INTERFACE_LIBRARY")
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024")
endif()