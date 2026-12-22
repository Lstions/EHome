/**
 * @file board_profile.h
 * @brief 编译期硬件档位 + 运行时 Flash/PSRAM 如实探测（方案 §3.4 / §4.3）。
 *
 * 编译档位来自构建期注入的 EHOME_HW_PROFILE / 目录事实（CMake 编译定义），与
 * fw_identity 生成的 72 字节身份块同源；运行时 Flash 用 esp_flash_get_size()
 * 如实上报（4/32MB 等目录外值也照实返回，不截断），PSRAM 在启用时用
 * heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0 探测，未启用为 false。
 *
 * 不依赖 msg_handler；启动位置在 Flash/NVS 初始化之后、Hello 启动之前调用
 * board_profile_init()。getter 在未 init 时会惰性探测，避免误报 0。
 */
#ifndef EHOME_BOARD_PROFILE_H
#define EHOME_BOARD_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

#include "fw_identity.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 探测运行时 Flash/PSRAM 并缓存；幂等。运行时与编译档位不一致会记录错误日志。 */
void board_profile_init(void);

/** 编译期档位 id（如 "s3p-n16"；裸构建为 "unknown"）。 */
const char *board_profile_compile_profile(void);
uint16_t board_profile_chip_id(void);
uint16_t board_profile_compile_flash_mb(void);
bool board_profile_compile_psram(void);
uint32_t board_profile_ota_slot_bytes(void);

/** 填 fw_device_profile_t（编译档位 + 目录事实 + 槽容量）。 */
void board_profile_device(fw_device_profile_t *out);

/** 运行时实际探测值（Flash 为 MB；探测失败为 0，不猜测）。 */
uint16_t board_profile_runtime_flash_mb(void);
bool board_profile_runtime_psram(void);

/** 运行时 Flash/PSRAM 是否与编译档位事实一致（OTA 校验要求一致）。 */
bool board_profile_hardware_matches_compile(void);

#ifdef __cplusplus
}
#endif

#endif /* EHOME_BOARD_PROFILE_H */
