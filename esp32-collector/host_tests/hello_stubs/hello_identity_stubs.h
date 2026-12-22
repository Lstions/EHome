#ifndef HELLO_HOST_IDENTITY_STUBS_H
#define HELLO_HOST_IDENTITY_STUBS_H
#include <stdint.h>
/* 宿主测试固定的运行期身份事实（hello_identity_stubs.c 与断言共用） */
#define HELLO_STUB_PROFILE "s3p-n16"
#define HELLO_STUB_FLASH_MB 16u
#define HELLO_STUB_PSRAM 1
#define HELLO_STUB_ELF_BYTE(i) ((uint8_t)(0xA0u + (i)))
#endif
