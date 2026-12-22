# 编译期档位 + 运行时 Flash/PSRAM 探测（方案 §3.4 / §4.3）。
# 编译事实（EHOME_FW_*）由顶层 CMake 从档位目录解析后以 cache 变量传入，
# 这里转成目标级编译定义 —— 不只留在 main 的缓存变量里。
idf_component_register(SRCS "board_profile.c"
                       INCLUDE_DIRS "include"
                       REQUIRES fw_identity spi_flash heap)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        EHOME_HW_PROFILE="${EHOME_FW_PROFILE}"
        EHOME_BOARD_CHIP_ID=${EHOME_FW_CHIP_ID}
        EHOME_BOARD_FLASH_MB=${EHOME_FW_FLASH_MB}
        EHOME_BOARD_PSRAM=${EHOME_FW_PSRAM}
        EHOME_BOARD_OTA_SLOT_BYTES=${EHOME_FW_OTA_SLOT_BYTES})
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024" "-Wall" "-Wextra")
endif()
