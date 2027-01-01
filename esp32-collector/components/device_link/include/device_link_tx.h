/**
 * @file device_link_tx.h
 * @brief device_link 上行发送：成帧、结果分类与 progress 编排（纯逻辑，宿主可测）
 *
 * 原 session_transport 适配层的纯判定段与 device_link_wiring 的成帧函数合并到
 * device_link 组件。设备 I/O 由调用方通过 write 回调注入，tx_lock / 静态 scratch
 * 归 device_link.c 的胶水层所有。PARTIAL 必须从 progress 续写，不重新成帧。
 */
#ifndef EHOME_DEVICE_LINK_TX_H
#define EHOME_DEVICE_LINK_TX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link.h"
#include "session.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一次上行载荷的上界（按全仓最大生产者 handler_data 的 1400 B 定）。 */
#define DEV_LINK_TX_PAYLOAD_MAX 1400u
/** 成帧后最大字节数 = 上界 + 12 B 头（生产不置 CRC 位）。 */
#define DEV_LINK_TX_FRAME_MAX ((size_t)DEV_LINK_TX_PAYLOAD_MAX + 12u)
/** 单次发送的总写入尝试上限（含背压重试与 PARTIAL 续写轮次）。 */
#define DEV_LINK_TX_MAX_ATTEMPTS 64

/** 3.0 线协议成帧结果（与 wire_result_t 分开：含“载荷为空/放不下”）。 */
enum {
    DEVLINK_FRAME_OK            = 0,
    DEVLINK_FRAME_ERR_BAD_ARG   = -1,
    DEVLINK_FRAME_ERR_TOO_BIG   = -2,
    DEVLINK_FRAME_ERR_CAP       = -3,
    DEVLINK_FRAME_ERR_HEADER    = -4
};

const char *devlink_frame_err_name(int rc);

/**
 * 把 payload 编码成 3.0 帧（12 B 头 + 载荷；type = payload[0]，flags = 0）。
 * 生产上行与对锚客户端共用此唯一成帧点；失败绝不产出半条帧。
 */
int devlink_encode_frame(uint8_t *out, size_t cap,
                         const uint8_t *payload, size_t payload_len,
                         uint32_t seq, size_t *out_len);

/** 发送结果分类；每个取值对应调用方一个明确分支。 */
typedef enum {
    DL_TX_DONE = 0,         /* 整帧写出 */
    DL_TX_RETRY,            /* 可重试/可续写：progress>0 时必须从 progress 续写，绝不重发整帧 */
    DL_TX_NOT_READY,        /* 链路未就绪/不可用 */
    DL_TX_TOO_BIG,          /* 超 MTU 或成帧/缓冲不足 */
    DL_TX_STREAM_DIRTY,     /* 部分写出后失败：流已污染，需重建 */
} dl_tx_result_t;

const char *dl_tx_result_name(dl_tx_result_t c);

/**
 * 把一次 link 发送结果分类；progress 为累计写出字节数。
 * 语义：
 *   - PARTIAL/BACKPRESSURE 且 progress < len => RETRY（可续写/重试；progress>0 时
 *     调用方必须从 progress 续写，不得重发整帧）；
 *   - 已写出部分后遇到不可续写错误（NOT_READY/FATAL/TOO_BIG/未知）=> STREAM_DIRTY；
 *   - 一字节未写出时按错误类型返回 NOT_READY/TOO_BIG；
 *   - progress == len 且 len > 0 => DONE；progress > len => STREAM_DIRTY。
 */
dl_tx_result_t dl_tx_classify(link_result_t r, size_t progress, size_t len);

/** 分类 → esp_err_t 数值。单一来源；调用方按 esp_err_t 语义使用。 */
int dl_tx_to_esp_err(dl_tx_result_t c);

/** 普通上行是否允许发送：只有应用层握手完成（SESSION_READY）才允许。 */
bool device_link_uplink_ready(session_state_t st);

/** 写入回调：把 n 字节交给真实链路（语义与 session_send 一致）。 */
typedef link_result_t (*dl_tx_write_fn)(void *ctx, const uint8_t *data, size_t len,
                                        size_t *progress);

/** 上行发送统计（超界/成帧失败/背压可观测，不静默）。 */
typedef struct {
    uint32_t framed;
    uint32_t too_big;
    uint32_t encode_failed;
    uint32_t retries;
    uint32_t failed;
    uint32_t retries_exhausted;
} dl_tx_stats_t;

/** 成帧 + 发送编排；不睡眠（睡眠策略归调用方）。 */
typedef struct {
    dl_tx_write_fn write;
    void          *ctx;
    uint8_t       *scratch;
    size_t         scratch_cap;
    dl_tx_stats_t  stats;
} dl_tx_t;

/**
 * 成帧一次并通过 write 回调发送整帧：PARTIAL 保留 progress 续写、BACKPRESSURE 仅在
 * progress 未推进时重试（总尝试次数有界）。已写出部分后遇不可续写错误返回
 * STREAM_DIRTY（调用方必须失败/重建，不得继续发送或重发整帧）。
 * 返回 0（ESP_OK）或 esp_err_t 数值。
 */
int dl_tx_send_frame(dl_tx_t *tx, const uint8_t *payload, size_t len, uint32_t seq);

#ifdef __cplusplus
}
#endif
#endif /* EHOME_DEVICE_LINK_TX_H */
