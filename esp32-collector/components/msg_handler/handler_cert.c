/**
 * @file handler_cert.c
 * @brief MSG_CERT_PUSH (0x24) 处理：写非激活槽 -> 校验 -> 试连 -> 激活 -> ACK(0x25)
 *
 * 协议与"为什么试连是唯一激活条件"见 handler_cert.h。
 *
 * ## 本文件不碰 NVS / 分区 / TLS 的实现细节
 * 落盘走 cert_store（同一套接口 BLE 侧也在用），试连与 ACK 由 main 注入。
 * 这样"证书包能不能用"只有一个判据（cert_store + device_link_try_connect_with），
 * 不会出现"mTLS 一条、BLE 一条"两套校验（方案 §5.1）。
 *
 * ## 失败面的处置（每一条都**不碰在役槽**）
 *   - 帧畸形 / sha256 不符 / epoch 过旧       -> status=1 REJECT
 *   - 写入失败                                -> status=1 REJECT
 *   - 读回校验（CRC/SHA/PEM）不通过            -> status=2 VERIFY_FAILED，擦 provisional
 *   - 校验通过但试连失败                       -> status=3 TRIAL_FAILED，擦 provisional
 * 三种失败都不动 ACTIVE 槽 ⇒ 设备仍在线上，服务端可重试。
 */
#include "handler_cert.h"

#include <string.h>

#include "esp_log.h"

static const char *TAG = "CERT";

/* 消息号必须与 frame_codec.h（权威表）一致：只改一边直接编不过。 */
_Static_assert(MSG_CERT_PUSH == 0x24u, "MSG_CERT_PUSH must stay 0x24");
_Static_assert(MSG_CERT_PUSH_ACK == 0x25u, "MSG_CERT_PUSH_ACK must stay 0x25");

/** ACK 缓冲：类型 1 B + 5 个字段的头 + 最多 96 B 原因。 */
#define CERT_ACK_BUF_BYTES 192u
#define CERT_ACK_REASON_MAX 96u

static handler_cert_hooks_t s_hooks;
static bool s_hooks_set;

void handler_cert_set_hooks(const handler_cert_hooks_t *hooks)
{
    if (hooks == NULL) {
        memset(&s_hooks, 0, sizeof(s_hooks));
        s_hooks_set = false;
        return;
    }
    s_hooks = *hooks;
    s_hooks_set = true;
}

/* ============================ 解析 ============================ */

static bool take_pem(const frame_field_t *f, const uint8_t **out, size_t *out_len)
{
    if (f->wire_type != WIRE_LENGTH_DELIMITED) return false;
    if (f->value.bytes.len == 0 || f->value.bytes.len > CERT_PEM_MAX_BYTES) return false;
    *out = f->value.bytes.ptr;
    *out_len = f->value.bytes.len;
    return true;
}

bool handler_cert_parse_push(frame_decoder_t *dec, cert_push_fields_t *out)
{
    if (dec == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));

    frame_field_t f;
    frame_err_t err;
    while ((err = frame_decoder_next(dec, &f)) == FRAME_OK) {
        switch (f.field_num) {
        case 1:   /* epoch */
            if (f.wire_type != WIRE_VARINT) return false;
            if (f.value.varint > 0xFFFFFFFFu) return false;
            out->epoch = (uint32_t)f.value.varint;
            break;
        case 2: { /* sha256 hex（64 字符）*/
            if (f.wire_type != WIRE_LENGTH_DELIMITED) return false;
            if (f.value.bytes.len != 64u) return false;
            char hex[65];
            memcpy(hex, f.value.bytes.ptr, 64);
            hex[64] = 0;
            if (!cert_store_sha256_hex_parse(hex, out->sha256)) return false;
            out->has_sha256 = true;
            break;
        }
        case 3:
            if (!take_pem(&f, &out->ca_pem, &out->ca_len)) return false;
            break;
        case 4:
            if (!take_pem(&f, &out->cert_pem, &out->cert_len)) return false;
            break;
        case 5:
            if (!take_pem(&f, &out->key_pem, &out->key_len)) return false;
            break;
        case 6:   /* ble_auth_key（可选，恰好 16 B）*/
            if (f.wire_type != WIRE_LENGTH_DELIMITED) return false;
            if (f.value.bytes.len != CERT_BLE_AUTH_KEY_LEN) return false;
            memcpy(out->ble_auth_key, f.value.bytes.ptr, CERT_BLE_AUTH_KEY_LEN);
            out->has_ble_auth_key = true;
            break;
        case 7:   /* slot_hint（可选 0/1）*/
            if (f.wire_type != WIRE_VARINT) return false;
            if (f.value.varint > 1u) return false;
            out->slot_hint = (uint8_t)f.value.varint;
            out->has_slot_hint = true;
            break;
        default:
            /* 未知字段跳过（前向兼容）：丢弃会让"加一个可选字段"变成
             * 跨版本不兼容，而忽略未知字段是 TLV 的既定语义。 */
            break;
        }
    }
    if (err != FRAME_DONE) return false;

    /* 必填项：缺任何一个都**不能**继续（拿不到 epoch 就无法防重放；
     * 缺 sha256 就无法证明"这三段是一起的"）。 */
    if (!out->has_sha256) return false;
    if (out->ca_pem == NULL || out->cert_pem == NULL || out->key_pem == NULL) return false;
    return true;
}

/* ============================ ACK ============================ */

bool handler_cert_encode_ack(uint8_t *out, size_t cap,
                             uint32_t epoch, cert_push_status_t status,
                             const char *error_msg,
                             cert_slot_t active_slot, uint32_t active_epoch,
                             size_t *out_len)
{
    if (out == NULL || out_len == NULL) return false;

    frame_encoder_t enc;
    frame_encoder_init(&enc, out, cap, MSG_CERT_PUSH_ACK);

    if (frame_encode_varint(&enc, 1, epoch) != FRAME_OK) return false;
    if (frame_encode_varint(&enc, 2, (uint64_t)status) != FRAME_OK) return false;
    if (error_msg != NULL && error_msg[0] != 0) {
        char reason[CERT_ACK_REASON_MAX];
        /* 截断而不是失败：原因串只是给人看的，**丢掉它**会让 ACK 变成
         * "设备没反应"，那比少几个字符严重得多。 */
        size_t n = strlen(error_msg);
        if (n >= sizeof(reason)) n = sizeof(reason) - 1u;
        memcpy(reason, error_msg, n);
        reason[n] = 0;
        if (frame_encode_string(&enc, 3, reason) != FRAME_OK) return false;
    }
    if (frame_encode_varint(&enc, 4, (uint64_t)(int)active_slot) != FRAME_OK) return false;
    if (frame_encode_varint(&enc, 5, active_epoch) != FRAME_OK) return false;

    *out_len = frame_encoder_size(&enc);
    return true;
}

/** 发 ACK；返回 false 表示没发出去（已如实打日志 —— 静默是最难查的形态）。 */
static bool send_ack(uint32_t epoch, cert_push_status_t status, const char *reason,
                    cert_slot_t active_slot, uint32_t active_epoch)
{
    uint8_t buf[CERT_ACK_BUF_BYTES];
    size_t len = 0;
    if (!handler_cert_encode_ack(buf, sizeof(buf), epoch, status, reason,
                                 active_slot, active_epoch, &len)) {
        ESP_LOGE(TAG, "CERT_PUSH_ACK 编码失败（epoch=%u status=%d）—— 服务端将等到超时",
                 (unsigned)epoch, (int)status);
        return false;
    }
    if (!s_hooks_set || s_hooks.send_ack == NULL) {
        ESP_LOGE(TAG, "未注入 ACK 发送通道 —— 结果无法回传（status=%d）", (int)status);
        return false;
    }
    return s_hooks.send_ack(buf, len);
}

/* ============================ 处理 ============================ */

/** 一次 CERT_PUSH 处理的结果（锁内计算，锁外发 ACK / 触发重载）。 */
typedef struct {
    cert_push_status_t status;
    const char *reason;
    cert_slot_t active;
    uint32_t active_epoch;
    bool apply;
} cert_process_result_t;

static void reject(cert_process_result_t *res, const char *reason)
{
    res->status = CERT_PUSH_STATUS_REJECT;
    res->reason = reason;
    res->apply = false;
}

/** 锁内主流程：stage → verify → trial → activate。调用方必须已持事务锁。 */
static void process_push_locked(const cert_push_fields_t *f,
                                cert_process_result_t *res)
{
    res->status = CERT_PUSH_STATUS_REJECT;
    res->reason = "rejected";
    res->active = CERT_SLOT_A;
    res->active_epoch = 0;
    res->apply = false;

    /* (0) 把设备侧现状读出来：后面的每一条判断都以它为基准。 */
    cert_store_status_t st;
    memset(&st, 0, sizeof(st));
    esp_err_t err = cert_store_status_get(&st);
    res->active = st.active;
    res->active_epoch = st.epoch;
    if (err != ESP_OK || !st.partition_ready) {
        ESP_LOGE(TAG, "certs 分区不可用（旧布局设备？）—— 无法接收证书：%s",
                 esp_err_to_name(err));
        reject(res, "certs partition unavailable");
        return;
    }

    /* 当前是否存在**生效槽**（select_slot 选中的有效记录）。两槽全空/全坏时
     * status 的 active/epoch 只是占位值（A/0），不能当成『A 是在役槽』。 */
    const bool has_effective = (st.epoch != 0);
    const bool has_active = has_effective &&
                            st.slot_state[st.active] == CERT_SLOT_ACTIVE;

    /* (1) 防重放/降级：epoch 必须严格大于设备当前值；但同一 epoch 的**重试**
     *     （服务端没收到 ACK、重发同一笔推送）必须幂等：若材料完全一致，
     *     回 OK ACK 报告当前 ACTIVE，不重复 stage/trial/activate。 */
    if (f->epoch == 0) {
        ESP_LOGW(TAG, "CERT_PUSH epoch=0 —— 拒绝");
        reject(res, "epoch must be >= 1");
        return;
    }
    if (f->epoch < st.epoch) {
        ESP_LOGW(TAG, "CERT_PUSH epoch=%u 小于设备当前 %u —— 拒绝（防重放/降级）",
                 (unsigned)f->epoch, (unsigned)st.epoch);
        reject(res, "epoch not newer");
        return;
    }
    if (f->epoch == st.epoch) {
        if (!has_active) {
            ESP_LOGW(TAG, "CERT_PUSH epoch=%u 等于当前取值但并无 ACTIVE 槽 —— 拒绝",
                     (unsigned)f->epoch);
            reject(res, "epoch not newer");
            return;
        }
        cert_bundle_t current;
        memset(&current, 0, sizeof(current));
        if (cert_store_load_slot(st.active, &current) != ESP_OK) {
            ESP_LOGE(TAG, "CERT_PUSH epoch=%u 已是 ACTIVE，但读取在役槽 %s 失败",
                     (unsigned)f->epoch, cert_store_slot_name(st.active));
            reject(res, "active slot unreadable");
            return;
        }
        uint8_t digest[32];
        cert_store_sha256_parts(current.ca_pem, current.ca_len,
                                current.cert_pem, current.cert_len,
                                current.key_pem, current.key_len, digest);
        bool same = (memcmp(digest, f->sha256, sizeof(digest)) == 0);
        /* SHA 只覆盖三段 PEM；若本次显式带了 BLE 密钥，也必须是同一把。 */
        if (same && f->has_ble_auth_key) {
            same = current.has_ble_auth_key &&
                   memcmp(current.ble_auth_key, f->ble_auth_key,
                          CERT_BLE_AUTH_KEY_LEN) == 0;
        }
        cert_store_bundle_free(&current);
        if (!same) {
            ESP_LOGW(TAG, "CERT_PUSH epoch=%u 与当前 ACTIVE 槽 %s 材料不一致 —— 拒绝",
                     (unsigned)f->epoch, cert_store_slot_name(st.active));
            reject(res, "epoch reused with different material");
            return;
        }
        ESP_LOGI(TAG, "CERT_PUSH epoch=%u 已是当前 ACTIVE（slot=%s）且材料一致 —— "
                 "幂等回 OK（ACK 丢失后的重试，不重复激活）",
                 (unsigned)f->epoch, cert_store_slot_name(st.active));
        res->status = CERT_PUSH_STATUS_OK;
        res->reason = NULL;
        res->active = st.active;
        res->active_epoch = st.epoch;
        res->apply = false;
        return;
    }

    /* (2) 目标槽：提示值或"非激活槽"。绝不写在役（生效）槽。
     *     两槽全空/全坏时 active=A 只是占位，slot_hint=0(A) 是合法目标。 */
    const cert_slot_t active = st.active;
    const cert_slot_t target = f->has_slot_hint ? (cert_slot_t)f->slot_hint
                                               : cert_store_other_slot(active);
    if (has_effective && target == active) {
        ESP_LOGW(TAG, "CERT_PUSH 目标槽 %s 就是当前生效槽 —— 拒绝",
                 cert_store_slot_name(target));
        reject(res, "target slot is active");
        return;
    }

    /* (3) sha256 必须覆盖三段 PEM 的拼接（服务端与设备侧算的是同一件事）。 */
    uint8_t digest[32];
    cert_store_sha256_parts(f->ca_pem, f->ca_len, f->cert_pem, f->cert_len,
                            f->key_pem, f->key_len, digest);
    if (memcmp(digest, f->sha256, sizeof(digest)) != 0) {
        ESP_LOGW(TAG, "CERT_PUSH sha256 不匹配 —— 拒绝（分区一个字节都没写）");
        reject(res, "sha256 mismatch");
        return;
    }

    /* (4) 写目标槽（PROVISIONAL）。 */
    cert_bundle_t b;
    memset(&b, 0, sizeof(b));
    b.ca_pem = f->ca_pem;   b.ca_len = f->ca_len;
    b.cert_pem = f->cert_pem; b.cert_len = f->cert_len;
    b.key_pem = f->key_pem;  b.key_len = f->key_len;
    b.has_ble_auth_key = f->has_ble_auth_key;
    if (f->has_ble_auth_key) {
        memcpy(b.ble_auth_key, f->ble_auth_key, CERT_BLE_AUTH_KEY_LEN);
    }
    b.epoch = f->epoch;

    err = cert_store_stage(target, &b);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写槽 %s 失败：%s（在役槽 %s 未被动过）",
                 cert_store_slot_name(target), esp_err_to_name(err),
                 cert_store_slot_name(active));
        (void)cert_store_discard(target);
        reject(res, "stage failed");
        return;
    }

    /* (5) 读回校验（CRC/SHA/PEM 形状）。 */
    err = cert_store_verify(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "槽 %s 读回校验失败：%s", cert_store_slot_name(target),
                 esp_err_to_name(err));
        (void)cert_store_discard(target);
        res->status = CERT_PUSH_STATUS_VERIFY_FAILED;
        res->reason = "verify failed";
        return;
    }

    /* (6) 试连：唯一能证明"这套材料能用"的证据。 */
    if (!s_hooks_set || s_hooks.trial_connect == NULL) {
        ESP_LOGE(TAG, "未注入试连通道 —— 无法证明材料可用，**不激活**");
        (void)cert_store_discard(target);
        reject(res, "trial connect unavailable");
        return;
    }

    cert_bundle_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    err = cert_store_load_slot(target, &candidate);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读取槽 %s 的候选材料失败：%s", cert_store_slot_name(target),
                 esp_err_to_name(err));
        (void)cert_store_discard(target);
        res->status = CERT_PUSH_STATUS_VERIFY_FAILED;
        res->reason = "candidate load failed";
        return;
    }
    const esp_err_t trial = s_hooks.trial_connect(&candidate);
    cert_store_bundle_free(&candidate);
    if (trial != ESP_OK) {
        ESP_LOGE(TAG, "试连失败（%s）—— 丢弃 provisional 槽 %s，继续用旧证书",
                 esp_err_to_name(trial), cert_store_slot_name(target));
        (void)cert_store_discard(target);
        res->status = CERT_PUSH_STATUS_TRIAL_FAILED;
        res->reason = "trial connect failed";
        return;
    }

    /* (7) 激活（旧 ACTIVE => STANDBY，保留回滚能力）。 */
    err = cert_store_activate(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "激活槽 %s 失败：%s", cert_store_slot_name(target),
                 esp_err_to_name(err));
        reject(res, "activate failed");
        return;
    }

    cert_store_status_t after;
    memset(&after, 0, sizeof(after));
    if (cert_store_status_get(&after) == ESP_OK) {
        res->active = after.active;
        res->active_epoch = after.epoch;
    } else {
        res->active = target;
        res->active_epoch = f->epoch;
    }

    ESP_LOGI(TAG, "证书已激活：slot=%s epoch=%u（旧槽 %s 保持 STANDBY 可回滚）",
             cert_store_slot_name(res->active), (unsigned)res->active_epoch,
             cert_store_slot_name(cert_store_other_slot(res->active)));

    res->status = CERT_PUSH_STATUS_OK;
    res->reason = NULL;
    res->apply = true;
}

/** 畸形帧 ACK 的 epoch 下限：后端 DecodeCertPushAck 拒绝 epoch=0。 */
#define CERT_ACK_FALLBACK_EPOCH 1u

void handler_cert_process(frame_decoder_t *dec)
{
    cert_push_fields_t f;
    if (!handler_cert_parse_push(dec, &f)) {
        ESP_LOGW(TAG, "CERT_PUSH 帧畸形（字段类型/长度/必填项）—— 拒绝，不动分区");
        /* 畸形帧也要回一条后端**能收下**的 ACK：后端契约要求 epoch>=1。
         * 优先回显已解析出的 epoch，其次回当前生效 epoch，最后用 1 占位
         * （status=REJECT 已足以让服务端判定这笔推送失败）。 */
        cert_store_status_t st;
        memset(&st, 0, sizeof(st));
        cert_store_lock();
        (void)cert_store_status_get(&st);
        cert_store_unlock();
        uint32_t ack_epoch = (f.epoch != 0) ? f.epoch
                          : (st.epoch != 0 ? st.epoch : CERT_ACK_FALLBACK_EPOCH);
        (void)send_ack(ack_epoch, CERT_PUSH_STATUS_REJECT, "malformed cert push",
                       st.active, st.epoch);
        return;
    }

    cert_process_result_t res;
    memset(&res, 0, sizeof(res));
    cert_store_lock();
    process_push_locked(&f, &res);
    cert_store_unlock();

    /* ACK 必须在重连**之前**送出：重连会拆掉承载这条 ACK 的会话。
     * 锁在 ACK 之前释放：发送与重载都不再改槽，且不阻塞另一入口的换证。 */
    (void)send_ack(f.epoch, res.status, res.reason, res.active, res.active_epoch);

    /* (8) 让新证书生效（仅真正完成激活时）。 */
    if (res.apply && s_hooks_set && s_hooks.apply != NULL) s_hooks.apply();
}
