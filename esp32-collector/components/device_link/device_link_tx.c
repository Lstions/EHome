/**
 * @file device_link_tx.c
 * @brief device_link 上行成帧/分类/编排（纯逻辑，无 IDF 依赖）
 */
#include "device_link_tx.h"

#include "wire.h"

const char *devlink_frame_err_name(int rc)
{
    switch (rc) {
    case DEVLINK_FRAME_OK:          return "OK";
    case DEVLINK_FRAME_ERR_BAD_ARG: return "BAD_ARG";
    case DEVLINK_FRAME_ERR_TOO_BIG: return "TOO_BIG";
    case DEVLINK_FRAME_ERR_CAP:     return "CAP";
    case DEVLINK_FRAME_ERR_HEADER:  return "HEADER";
    default:                        return "UNKNOWN";
    }
}

int devlink_encode_frame(uint8_t *out, size_t cap,
                         const uint8_t *payload, size_t payload_len,
                         uint32_t seq, size_t *out_len)
{
    if (out == NULL || out_len == NULL) return DEVLINK_FRAME_ERR_BAD_ARG;
    if (payload == NULL || payload_len == 0) return DEVLINK_FRAME_ERR_BAD_ARG;

    if (payload_len > (size_t)WIRE_PAYLOAD_MAX) return DEVLINK_FRAME_ERR_TOO_BIG;

    const size_t total = (size_t)WIRE_HEADER_BYTES + payload_len;
    if (cap < total) return DEVLINK_FRAME_ERR_CAP;

    wire_header_t h;
    h.ver         = (uint8_t)WIRE_VER;
    h.type        = payload[0];   /* 后端强校验 type == payload[0] */
    h.flags       = 0;            /* 不置 CRC32C 位：后端条件式校验 + 下行也不置 */
    h.seq         = seq;
    h.payload_len = (uint16_t)payload_len;

    if (wire_encode_header(out, cap, &h) != WIRE_OK) {
        return DEVLINK_FRAME_ERR_HEADER;
    }
    for (size_t i = 0; i < payload_len; i++) {
        out[WIRE_HEADER_BYTES + i] = payload[i];
    }
    *out_len = total;
    return DEVLINK_FRAME_OK;
}

const char *dl_tx_result_name(dl_tx_result_t c)
{
    switch (c) {
    case DL_TX_DONE:         return "DONE";
    case DL_TX_RETRY:        return "RETRY";
    case DL_TX_NOT_READY:    return "NOT_READY";
    case DL_TX_TOO_BIG:      return "TOO_BIG";
    case DL_TX_STREAM_DIRTY: return "STREAM_DIRTY";
    default:                 return "UNKNOWN";
    }
}

dl_tx_result_t dl_tx_classify(link_result_t r, size_t progress, size_t len)
{
    if (progress > len) return DL_TX_STREAM_DIRTY;
    if (len > 0 && progress == len) return DL_TX_DONE;

    /* 已写出部分：只有“可继续写”的结果才允许续写；任何不可续写的结果都会
     * 让 TCP 流里留下半帧 ⇒ STREAM_DIRTY（调用方必须失败/重建，绝不重发整帧）。 */
    if (progress > 0) {
        if (r == LINK_SENT_PARTIAL || r == LINK_BACKPRESSURE) return DL_TX_RETRY;
        return DL_TX_STREAM_DIRTY;
    }

    /* 一字节都未写出：整帧重试是安全的。 */
    switch (r) {
    case LINK_SENT_PARTIAL:
    case LINK_BACKPRESSURE:
        return DL_TX_RETRY;
    case LINK_SENT_FULL:
        return DL_TX_STREAM_DIRTY;   /* FULL 却未推进进度：驱动契约违约 */
    case LINK_PAYLOAD_TOO_BIG:
        return DL_TX_TOO_BIG;
    case LINK_NOT_READY:
    case LINK_FATAL:
    default:
        return DL_TX_NOT_READY;
    }
}

int dl_tx_to_esp_err(dl_tx_result_t c)
{
    switch (c) {
    case DL_TX_DONE:         return 0;       /* ESP_OK */
    case DL_TX_RETRY:        return 0x107;   /* ESP_ERR_TIMEOUT */
    case DL_TX_NOT_READY:    return 0x103;   /* ESP_ERR_INVALID_STATE */
    case DL_TX_TOO_BIG:      return 0x104;   /* ESP_ERR_INVALID_SIZE */
    case DL_TX_STREAM_DIRTY: return 0x101;   /* ESP_FAIL */
    default:                 return 0x101;   /* ESP_FAIL */
    }
}

bool device_link_uplink_ready(session_state_t st)
{
    return st == SESSION_READY;
}

int dl_tx_send_frame(dl_tx_t *tx, const uint8_t *payload, size_t len, uint32_t seq)
{
    if (tx == NULL || tx->write == NULL) return dl_tx_to_esp_err(DL_TX_NOT_READY);
    if (payload == NULL || len == 0) return dl_tx_to_esp_err(DL_TX_NOT_READY);
    if (len > DEV_LINK_TX_PAYLOAD_MAX) {
        tx->stats.too_big++;
        return dl_tx_to_esp_err(DL_TX_TOO_BIG);
    }
    if (tx->scratch == NULL || tx->scratch_cap < DEV_LINK_TX_FRAME_MAX) {
        tx->stats.too_big++;
        return dl_tx_to_esp_err(DL_TX_TOO_BIG);
    }

    size_t frame_len = 0;
    int frc = devlink_encode_frame(tx->scratch, tx->scratch_cap, payload, len, seq, &frame_len);
    if (frc != DEVLINK_FRAME_OK) {
        tx->stats.encode_failed++;
        return dl_tx_to_esp_err(DL_TX_TOO_BIG);
    }
    tx->stats.framed++;

    /* 成帧只做一次；progress 是累计写出量，PARTIAL 时继续从该位置写，
     * 绝不重新成帧、也不重置 progress（否则重复前缀会污染对端定界器）。
     * 总写入尝试次数受 DEV_LINK_TX_MAX_ATTEMPTS 约束。 */
    size_t progress = 0;
    int attempts = 0;
    while (attempts < DEV_LINK_TX_MAX_ATTEMPTS) {
        const size_t before = progress;
        link_result_t r = tx->write(tx->ctx, tx->scratch, frame_len, &progress);
        attempts++;

        if (progress > frame_len) {
            tx->stats.failed++;
            return dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
        }
        if (progress == frame_len) {
            return 0;   /* FULL 或 PARTIAL 恰好补齐整帧 */
        }

        if (r == LINK_SENT_PARTIAL) {
            /* 有进展 ⇒ 从新 progress 继续写；无进展 ⇒ 同位置重试（仍受总次数约束）。 */
            continue;
        }
        if (r == LINK_BACKPRESSURE) {
            if (progress == before) {
                tx->stats.retries++;
                continue;           /* 一字节未写出：整帧/剩余帧重试安全 */
            }
            /* 背压却推进了进度：不可信，且线上已有未完成帧 ⇒ 流已污染。 */
            tx->stats.failed++;
            return dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
        }
        if (r == LINK_SENT_FULL) {
            /* FULL 但 progress != frame_len：link 驱动契约违约。 */
            tx->stats.failed++;
            return dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
        }

        /* NOT_READY / FATAL / PAYLOAD_TOO_BIG / 未知：不可续写。 */
        tx->stats.failed++;
        if (progress > 0) return dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
        return dl_tx_to_esp_err(dl_tx_classify(r, progress, frame_len));
    }

    tx->stats.retries_exhausted++;
    if (progress > 0) {
        tx->stats.failed++;
        return dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
    }
    return dl_tx_to_esp_err(DL_TX_RETRY);
}
