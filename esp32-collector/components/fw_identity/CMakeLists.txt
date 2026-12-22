# 固件身份块组件（方案 §3.2 / §4.3）：纯解析/校验，不依赖 board_profile/RTOS。
#
# 72 字节身份块由 tools/gen_fw_identity.py 生成为构建目录下的 C 源文件
# （${CMAKE_BINARY_DIR}/generated/fw_identity_block.c），并作为普通源文件加入本组件
# 目标；fw_identity.c 的 fw_identity_running_block() 引用该数组，防止
# --gc-sections 丢弃。禁止任何构建后对 .bin 回写身份块。
set(_ehome_fw_identity_srcs "fw_identity.c")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set(_ehome_gen_dir "${CMAKE_BINARY_DIR}/generated")
    file(MAKE_DIRECTORY "${_ehome_gen_dir}")
    set(_ehome_gen_c "${_ehome_gen_dir}/fw_identity_block.c")
    # 输入戳：profile/version/档位事实任一变化都会改变内容并触发重新生成（陈旧生成物门禁）。
    set(_ehome_stamp "${_ehome_gen_dir}/fw_identity_inputs.txt")
    set(_ehome_stamp_content "profile=${EHOME_FW_PROFILE}\nversion=${EHOME_FW_VERSION}\nchip_id=${EHOME_FW_CHIP_ID}\nflash_mb=${EHOME_FW_FLASH_MB}\npsram=${EHOME_FW_PSRAM}\nota_slot_bytes=${EHOME_FW_OTA_SLOT_BYTES}\n")
    set(_ehome_old "")
    if(EXISTS "${_ehome_stamp}")
        file(READ "${_ehome_stamp}" _ehome_old)
    endif()
    if(NOT _ehome_old STREQUAL _ehome_stamp_content)
        file(WRITE "${_ehome_stamp}" "${_ehome_stamp_content}")
    endif()

    set(_ehome_py "${PYTHON}")
    if("${_ehome_py}" STREQUAL "")
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        set(_ehome_py "${Python3_EXECUTABLE}")
    endif()
    set(_ehome_script "${CMAKE_CURRENT_LIST_DIR}/../../tools/gen_fw_identity.py")
    set(_ehome_catalog_script "${CMAKE_CURRENT_LIST_DIR}/../../tools/profile_catalog.py")
    set(_ehome_catalog "${CMAKE_SOURCE_DIR}/../backend/internal/deviceprofile/profiles.json")
    set(_ehome_deps "${_ehome_script}" "${_ehome_catalog_script}" "${_ehome_stamp}")
    if(EXISTS "${_ehome_catalog}")
        list(APPEND _ehome_deps "${_ehome_catalog}")
    endif()

    add_custom_command(
        OUTPUT "${_ehome_gen_c}"
        COMMAND "${_ehome_py}" "${_ehome_script}"
            --profile "${EHOME_FW_PROFILE}"
            --version "${EHOME_FW_VERSION}"
            --chip-id "${EHOME_FW_CHIP_ID}"
            --flash-mb "${EHOME_FW_FLASH_MB}"
            --psram "${EHOME_FW_PSRAM}"
            --ota-slot-bytes "${EHOME_FW_OTA_SLOT_BYTES}"
            --catalog "${_ehome_catalog}"
            --out-c "${_ehome_gen_c}"
        DEPENDS ${_ehome_deps}
        COMMENT "Generating 72-byte EHOMEID1 firmware identity block (${EHOME_FW_PROFILE} ${EHOME_FW_VERSION})"
        VERBATIM)
    set_source_files_properties("${_ehome_gen_c}" PROPERTIES GENERATED TRUE)
    list(APPEND _ehome_fw_identity_srcs "${_ehome_gen_c}")
endif()

idf_component_register(SRCS ${_ehome_fw_identity_srcs}
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    target_compile_options(${COMPONENT_LIB} PRIVATE "-Wframe-larger-than=1024" "-Wall" "-Wextra")
endif()
