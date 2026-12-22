/**
 * @file handler_hello.c
 * @brief Hello/HelloAck message handler
 *
 * Receives: MSG_HELLO_ACK (0x12)
 * Sends:    Hello (0x01), Pong (0x09)
 */

#include "msg_handler.h"
#include "msg_handler_internal.h"
#include "handler_hello.h"
#include "frame_codec.h"
#include "config_mgr.h"
#include "sync_manager.h"
#include "hello_builder.h"
#include "board_profile.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <string.h>

#define TAG "HELLO_H"

/* The main component owns the connection-generation handshake supervisor. */
extern bool hello_handshake_notify_ack(uint32_t nonce);

/* HelloAck state */
static volatile bool s_hello_ack_received = false;
static volatile uint64_t s_server_time_ms = 0;
static volatile int64_t s_server_time_received_us = 0;

/* V3-2a: HelloAck features(field 2) 服务端能力位图（契约 §1）。
 *
 * 语义：**能力位协商，而非版本号协商**。固件继续上报 proto_ver="2.6"，
 * 旧后端严格相等检查因此不受影响；DataBatch 是否启用完全由这里决定。
 * 未收到 HelloAck 时为 0 —— 此时 report_tx 走与 V3-2a 之前逐字节一致的
 * 0x03 路径（这是兼容性红线）。 */
static volatile uint64_t s_server_caps = 0;

uint64_t hello_get_server_caps(void)
{
    return s_server_caps;
}

/* === HelloAck state accessors === */

bool msg_handler_is_hello_ack_received(void)
{
    return s_hello_ack_received;
}

uint64_t msg_handler_get_server_time(void)
{
    return s_server_time_ms;
}

uint64_t msg_handler_get_current_server_time_ms(void)
{
    uint64_t base = s_server_time_ms;
    int64_t received = s_server_time_received_us;
    if (base == 0 || received <= 0) return 0;
    int64_t elapsed = esp_timer_get_time() - received;
    if (elapsed < 0) return 0;
    return base + (uint64_t)(elapsed / 1000);
}

void msg_handler_reset_hello_ack(void)
{
    s_hello_ack_received = false;
    s_server_time_ms = 0;
    s_server_time_received_us = 0;
    /* 能力位与 ACK 状态同生命周期：旧连接的能力位泄漏到新连接会让固件
     * 对着不认识 0x20 的后端发 DataBatch。 */
    s_server_caps = 0;
}

/* === Receive: HelloAck (0x12) === */

void handler_hello_process_ack(frame_decoder_t *dec)
{
    uint64_t server_time = 0;
    uint32_t features = 0;
    uint32_t handshake_nonce = 0;
    bool seen_server_time = false;
    bool seen_features = false;
    bool seen_nonce = false;
    frame_err_t err;
    frame_field_t field;
    while ((err = frame_decoder_next(dec, &field)) == FRAME_OK) {
        switch (field.field_num) {
        case HELLO_ACK_F_SERVER_TIME:
            if (seen_server_time || field.wire_type != WIRE_VARINT) {
                ESP_LOGW(TAG, "Rejecting HelloAck: invalid/duplicate server_time");
                return;
            }
            seen_server_time = true;
            server_time = field.value.varint;
            break;
        case HELLO_ACK_F_FEATURES:
            if (seen_features || field.wire_type != WIRE_VARINT ||
                field.value.varint > UINT32_MAX) {
                ESP_LOGW(TAG, "Rejecting HelloAck: invalid/duplicate features");
                return;
            }
            seen_features = true;
            features = (uint32_t)field.value.varint;
            break;
        case HELLO_ACK_F_HANDSHAKE_NONCE:
            if (seen_nonce || field.wire_type != WIRE_VARINT ||
                field.value.varint > UINT32_MAX) {
                ESP_LOGW(TAG, "Rejecting HelloAck: invalid/duplicate handshake_nonce");
                return;
            }
            seen_nonce = true;
            handshake_nonce = (uint32_t)field.value.varint;
            break;
        default:
            ESP_LOGW(TAG, "Rejecting HelloAck: unknown field %u",
                     (unsigned)field.field_num);
            return;
        }
    }
    if (err != FRAME_DONE) {
        ESP_LOGW(TAG, "Rejecting malformed HelloAck: frame_err=%d", (int)err);
        return;
    }

    if (!seen_server_time || !seen_features || !seen_nonce || handshake_nonce == 0) {
        ESP_LOGW(TAG, "Rejecting HelloAck: required fields or nonce missing");
        return;
    }
    bool accepted = hello_handshake_notify_ack(handshake_nonce);
    if (!accepted) {
        ESP_LOGW(TAG, "Rejecting HelloAck: stale nonce=%u", (unsigned)handshake_nonce);
        /* task-5（缺陷 C = 缺陷 A 的第二条入口）：拒绝一条 HelloAck 等于
         * "这一轮没成功"，而旧代码在这里直接 return —— 不回 0x12 分支、也不
         * 通知 sync_manager ⇒ s_sync_enum 静默留在 SYNCING，零超时零重试。
         * ⇒ 必须显式告诉 sync_manager 本轮作废。
         * 注意：**不**调用 sync_manager_on_downlink_received() —— 那条入口的
         * 语义是 "这条下行被接受了"，用在这里等于把拒收说成收妥。 */
        sync_manager_on_round_failed();
        return;
    }
    s_server_time_ms = server_time;
    s_server_time_received_us = esp_timer_get_time();
    s_hello_ack_received = accepted;
    /* 只在 ACK 被接受（nonce 未过期）后写入能力位：一个陈旧的 ACK 不得
     * 改变当前连接的能力协商结果。 */
    s_server_caps = features;
    ESP_LOGI(TAG, "HelloAck: server_time=%llu features=%u nonce=%u accepted=%d",
             (unsigned long long)server_time, (unsigned)features,
             (unsigned)handshake_nonce, accepted);
    sync_manager_on_downlink_received(MSG_HELLO_ACK);
}

/* === Receive: Ping (0x08) === */

void handler_hello_process_ping(frame_decoder_t *dec)
{
    uint64_t timestamp_us = 0;
    frame_err_t err;
    frame_field_t field;
    while ((err = frame_decoder_next(dec, &field)) == FRAME_OK) {
        if (field.field_num == 1) {
            timestamp_us = field.value.varint;
        }
    }
    ESP_LOGI(TAG, "Ping: ts=%llu", (unsigned long long)timestamp_us);
    msg_handler_send_pong(timestamp_us);
}

/* === Send: Hello (0x01) === */

void msg_handler_send_hello(const char *node_id, const char *fw_version,
                            const char *model, uint8_t channel_count,
                            uint32_t handshake_nonce)
{
    if (handshake_nonce == 0) {
        ESP_LOGE(TAG, "Refusing to send Hello without handshake nonce");
        return;
    }
    uint8_t buf[384];
    const char *mid = config_mgr_get_last_known_manifest_id();
    /* 运行期身份事实（字段 10–13）：与 3.0 的 devlink_build_hello 共用同一收集/编码路径。 */
    hello_identity_t ident;
    hello_identity_collect(&ident);
    if (ident.profile[0] == '\0') {
        ESP_LOGE(TAG, "Refusing to send Hello: empty compile hw_profile");
        return;
    }
    hello_fields_t fields;
    memset(&fields, 0, sizeof(fields));
    fields.node_id = node_id;
    fields.fw_version = fw_version;
    fields.model = model;
    fields.channel_count = channel_count;
    fields.config_epoch = config_mgr_get_epoch();
    /* field 6: in-memory applied state, NOT NVS last_known.
     * After reboot, in-memory is empty even if NVS has old manifest_id.
     * Reporting 1 when in-memory is empty causes backend to skip push. */
    fields.has_manifest = config_mgr_has_manifest();
    fields.last_manifest_id = mid;
    fields.handshake_nonce = handshake_nonce;
    fields.hw_profile = ident.profile;
    fields.flash_mb = ident.flash_mb;
    fields.psram = ident.psram;
    fields.elf_sha256 = ident.elf_sha256;

    size_t frame_len = 0;
    frame_err_t ferr = hello_encode_fields(buf, sizeof(buf), &fields, &frame_len);
    if (ferr != FRAME_OK || frame_len == 0) {
        /* 任一字段写不下：整条不发（禁止发出半组字段或截断帧）。 */
        ESP_LOGE(TAG, "Hello encode failed (%d, len=%u) —— not publishing partial frame",
                 (int)ferr, (unsigned)frame_len);
        return;
    }

    /* v2.4: log the SAME value that field 6 encodes (in-memory, not NVS) */
    ESP_LOGI(TAG, "Sending Hello: %s, %s, %s, %d ch, epoch=%llu, nvs_has=%d, last_manifest=%s, proto_ver=2.6 nonce=%u, profile=%s, flash=%uMB, psram=%d",
             node_id, fw_version, model, channel_count,
             (unsigned long long)config_mgr_get_epoch(),
             config_mgr_has_manifest(),
             (mid && mid[0] != '\0') ? mid : "(none)",
             (unsigned)handshake_nonce, ident.profile,
             (unsigned)ident.flash_mb, ident.psram ? 1 : 0);
    msg_handler_publish(buf, frame_len);
}

/* === Send: Pong (0x09) === */

void msg_handler_send_pong(uint64_t timestamp_us)
{
    uint8_t buf[32];
    frame_encoder_t enc;
    frame_encoder_init(&enc, buf, sizeof(buf), MSG_PONG);
    frame_encode_varint(&enc, 1, timestamp_us);
    ESP_LOGI(TAG, "Sending Pong: ts=%llu", (unsigned long long)timestamp_us);
    msg_handler_publish(frame_encoder_data(&enc), frame_encoder_size(&enc));
}
