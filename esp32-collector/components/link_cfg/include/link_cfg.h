/**
 * @file link_cfg.h
 * @brief 设备链路（3.0）服务器 host/port 的运行期配置（方案 §4.4）
 *
 * ## 为什么需要
 * 现在 host/port 只来自编译期 CONFIG_EHOME_DEVICE_LINK_HOST / _PORT。
 * 现场要换服务器地址只能重发固件 —— 而"设备连到错误服务器"正是最需要
 * 本地（BLE）就能改的一项。本组件把它变成运行期可读可写：
 *
 *   - 缺省 = 编译期默认值（保证升级后无需配置即可连默认生产服务器）；
 *   - 通过 BLE 修改后写入 NVS 单 blob（magic/version/host/port/crc32）；
 *   - 保存前校验：host 为合法 IPv4 或域名（<= 63 字节），port 1..65535；
 *   - NVS 不可用 => 回退编译期默认值（**不因为 NVS 坏了就拒绝启动链路**）。
 *
 * ## 为什么是**单 blob**
 * 与 OTA 元数据同一条教训（方案 §4.2）：多个 key 各写一次，写一半失败会留下
 * "新 host + 旧 port"的混合状态，而这种状态没有任何一处会报错。
 * 一个 blob + CRC => 要么整份生效，要么整份回退默认值。
 *
 * ## 与证书的关系
 * **独立**（方案 §10 决策 7）：证书在 certs 分区（cert_store），连接信息在
 * NVS link_cfg 命名空间。两者的失败互不牵连。
 *
 * 本头文件【不依赖 IDF】（只 include esp_err.h，宿主有桩）。
 */
#ifndef EHOME_LINK_CFG_H
#define EHOME_LINK_CFG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Kconfig 兜底（唯一来源）：IDF 对 string 选项在 depends 不满足时不生成
 * #define，宿主构建更是没有任何 Kconfig ⇒ 两处都必须落到一个确定的默认值。
 * 放在头文件里，是为了让**所有**使用方（link_cfg.c / device_link_wiring.c /
 * 宿主测试）看到同一份兜底，而不是各自重抄一遍字面量。 */
#ifndef CONFIG_EHOME_DEVICE_LINK_HOST
#define CONFIG_EHOME_DEVICE_LINK_HOST "192.0.2.1"
#endif
#ifndef CONFIG_EHOME_DEVICE_LINK_PORT
#define CONFIG_EHOME_DEVICE_LINK_PORT 8443
#endif

/** host 缓冲大小（含 NUL）：方案 §4.4 规定域名长度上限 63 字节。 */
#define LINK_CFG_HOST_MAX 64

/* 命名结构体：device_link_wiring.h 用 `struct link_cfg` 前置声明，
 * 与 `link_cfg_t` 必须是同一个类型（C 的 tag 与 typedef 不共享名字）。 */
typedef struct link_cfg {
    char     host[LINK_CFG_HOST_MAX];   /* IPv4 点分十进制，或域名（<= 63）*/
    uint16_t port;
} link_cfg_t;

/** 当前值的来源（GET_LINK_CFG 要如实回答，方案 §6.3）。 */
typedef enum {
    LINK_CFG_SOURCE_DEFAULT = 0,   /* 编译期默认（CONFIG_*）*/
    LINK_CFG_SOURCE_NVS     = 1,   /* NVS 覆盖值 */
} link_cfg_source_t;

const char *link_cfg_source_name(link_cfg_source_t src);

/** 读取编译期默认值（CONFIG_EHOME_DEVICE_LINK_HOST / _PORT）。 */
esp_err_t link_cfg_load_defaults(link_cfg_t *out);

/**
 * 读取生效值：NVS 覆盖值（CRC 合法）优先，否则编译期默认值。
 *
 * NVS 不可用/未写入/CRC 坏都**不是错误**：返回 ESP_OK + 默认值，
 * 并通过 link_cfg_get_source() 如实报告来源。
 * （若这里返回错误，main 会得到一个"配置不可用"的链路 —— 而默认值本来就能连。）
 */
esp_err_t link_cfg_load(link_cfg_t *out);

/** 最近一次 load 的来源（未 load 过 => DEFAULT）。 */
link_cfg_source_t link_cfg_get_source(void);

/** 校验（IPv4 或域名 <= 63 / port 1..65535 / host 必须 NUL 结尾）。 */
bool link_cfg_validate(const link_cfg_t *cfg);

/** 校验并持久化到 NVS（单 blob）。校验失败 => ESP_ERR_INVALID_ARG，不写。 */
esp_err_t link_cfg_save(const link_cfg_t *cfg);

/** 清除 NVS 覆盖值（回到编译期默认）。 */
esp_err_t link_cfg_clear(void);

/* ── 纯编解码（宿主可测；link_cfg_codec.c） ── */

/** blob 布局：magic u32 / version u16 / rsv u16 / host[64] / port u16 / rsv u16 / crc32。 */
#define LINK_CFG_BLOB_BYTES 80u
#define LINK_CFG_MAGIC      0x4746434Cu   /* "LCFG" 小端 */
#define LINK_CFG_VERSION    1u

/** 编码（写满 LINK_CFG_BLOB_BYTES）。 */
void link_cfg_blob_encode(const link_cfg_t *cfg, uint8_t out[LINK_CFG_BLOB_BYTES]);

/** 解码 + 校验（magic/version/CRC/host/port）。 */
esp_err_t link_cfg_blob_decode(const uint8_t *blob, size_t len, link_cfg_t *out);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_LINK_CFG_H */
