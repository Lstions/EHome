/**
 * @file ble_proto.c
 * @brief BLE 管理命令协议实现（分片重组 + 鉴权门控 + 命令分发）
 *
 * 设计约束（对应方案 §6.2/§6.3 与协调定稿）：
 * 1. **并发最多 1 条命令**：所有入口都在 NimBLE host 任务里同步执行，
 *    因此不做队列/锁；重组状态天然串行。
 * 2. **不申请整包大缓存**：重组缓冲 2 KB 是**请求消息**上限（§6.3「设置最大消息尺寸」）。
 * 3. **所有输入都校验**：长度/偏移/序号/总长/字段 wire type；任何不合规
 *    ⇒ 丢弃 + ERROR 响应（能定位 opcode 时），绝不「猜着执行」。
 * 4. **错误可诊断**：响应带短错误码（unauthorized / invalid_param / frag /
 *    unsupported / …），App 侧可直接显示，不需要抓串口。
 */

#include "ble_proto.h"

#include <stdlib.h>
#include <string.h>

#include "frame_codec.h"

struct ble_proto {
    ble_proto_config_t cfg;

    /* --- 接收分片重组 --- */
    uint8_t  rx_buf[BLE_PROTO_MAX_MSG];
    size_t   rx_len;
    uint16_t rx_total;
    uint8_t  rx_seq_next;
    uint8_t  rx_opcode;
    bool     rx_active;
    uint32_t rx_start_ms;

    /* --- 握手超时 --- */
    bool     auth_pending;
    uint32_t auth_hello_ms;

    /* --- 时钟（tick 注入；宿主测试用假时间）--- */
    uint32_t now_ms;

    /* --- 响应编码缓冲（emit 必须同步拷贝）--- */
    uint8_t  tx_buf[BLE_PROTO_MAX_TX];

    /* --- 配网会话：每连接 PROVISION 仅允许成功一次（断开/新连接清零；
     *     分片重组/握手超时只清 ECDH/重组状态，不清本标记）--- */
    bool     provision_succeeded;
};

/* ==================================================================== */
/* 小工具                                                                */
/* ==================================================================== */

static uint16_t rd_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void wr_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

/** esp_err_t → 线缆上的短错误码（App 直接展示，不依赖 esp_err_to_name）。 */
static const char *err_code(esp_err_t err)
{
    switch (err) {
    case ESP_OK:                return "ok";
    case ESP_ERR_INVALID_ARG:   return "invalid_param";
    case ESP_ERR_INVALID_STATE: return "invalid_state";
    case ESP_ERR_NOT_SUPPORTED: return "unsupported";
    case ESP_ERR_NO_MEM:        return "no_mem";
    case ESP_ERR_TIMEOUT:       return "timeout";
    default:                    return "error";
    }
}

/** 配网命令短错误码：crypto_fail / bad_tag / invalid_param / already_configured 等。 */
static const char *prov_err_code(esp_err_t err)
{
    switch (err) {
    case ESP_OK:                  return "ok";
    case ESP_ERR_INVALID_ARG:     return "invalid_param";
    case ESP_ERR_INVALID_CRC:     return "bad_tag";
    case ESP_ERR_INVALID_MAC:     return "crypto_fail";
    case ESP_ERR_INVALID_STATE:   return "invalid_state";
    case ESP_ERR_INVALID_SIZE:    return "invalid_param";
    case ESP_ERR_NOT_SUPPORTED:   return "unsupported";
    case ESP_ERR_NO_MEM:          return "no_mem";
    case ESP_ERR_TIMEOUT:         return "timeout";
    default:                      return "error";
    }
}

static uint32_t cfg_u32(uint32_t value, uint32_t fallback)
{
    return value != 0 ? value : fallback;
}

/** 未配置态判定：回调缺省一律按已配置（fail-closed）。 */
static bool device_is_unprovisioned(const ble_proto_t *p)
{
    if (p->cfg.device_unprovisioned == NULL) {
        return false;
    }
    return p->cfg.device_unprovisioned(p->cfg.device_unprovisioned_ctx);
}

/** 清配网会话状态（未配置态 ECDH 由 ops 清；已认证态由 ble_auth_reset 清）。 */
static void clear_provision_session(ble_proto_t *p)
{
    p->provision_succeeded = false;
    if (p->cfg.ops.prov_session_reset != NULL) {
        p->cfg.ops.prov_session_reset(p->cfg.ops.ctx);
    }
}

/** 仅清 ECDH/临时配网密钥：超时路径用，保留每连接 provision_succeeded。 */
static void clear_provision_ecdh(ble_proto_t *p)
{
    if (p->cfg.ops.prov_session_reset != NULL) {
        p->cfg.ops.prov_session_reset(p->cfg.ops.ctx);
    }
}

static uint32_t auth_timeout_ms(const ble_proto_t *p)
{
    return cfg_u32(p->cfg.auth_timeout_ms, BLE_PROTO_DEFAULT_AUTH_TIMEOUT_MS);
}

static uint32_t reassembly_timeout_ms(const ble_proto_t *p)
{
    return cfg_u32(p->cfg.reassembly_timeout_ms,
                   BLE_PROTO_DEFAULT_REASSEMBLY_TIMEOUT_MS);
}

/* ==================================================================== */
/* 响应编码                                                              */
/* ==================================================================== */

typedef struct {
    ble_proto_t    *proto;
    frame_encoder_t enc;
    uint8_t         op;
    uint32_t        req_id;
    uint8_t         err_field;
    bool            overflow;
} ble_resp_t;

/**
 * @brief 开始一条响应：写 field1=request_id、field2=status。
 * @param err_field ERROR 时 error 字符串放哪个字段（AUTH 用 4，其余用 3）
 */
static void resp_begin(ble_resp_t *r, ble_proto_t *p, uint8_t req_op, uint32_t req_id,
                       bool ok, uint8_t err_field)
{
    memset(r, 0, sizeof *r);
    r->proto = p;
    r->op = req_op;
    r->req_id = req_id;
    r->err_field = err_field;

    frame_encoder_init(&r->enc, p->tx_buf, sizeof p->tx_buf, BLE_RSP_OP(req_op));
    if (frame_encode_varint(&r->enc, BLE_F_REQ_ID, req_id) != FRAME_OK ||
        frame_encode_varint(&r->enc, BLE_F_STATUS,
                            ok ? BLE_PROTO_STATUS_OK : BLE_PROTO_STATUS_ERROR) != FRAME_OK) {
        r->overflow = true;
    }
}

/** 追加 error 字符串（只在 ERROR 路径调用）。 */
static void resp_error(ble_resp_t *r, const char *err)
{
    if (frame_encode_string(&r->enc, r->err_field, err) != FRAME_OK) {
        r->overflow = true;
    }
}

static void proto_emit(ble_proto_t *p, const uint8_t *frame, size_t len)
{
    if (p->cfg.emit != NULL) {
        p->cfg.emit(p->cfg.emit_ctx, frame, len);
    }
}

/**
 * @brief 发出响应。
 *
 * 编码溢出（payload 超过 BLE_PROTO_MAX_TX）时退化为一条最小 ERROR，
 * 而不是发半条帧 —— 半条帧在 App 侧表现为「解析失败」，比明确错误更难查。
 */
static void resp_send(ble_resp_t *r)
{
    ble_proto_t *p = r->proto;
    if (!r->overflow) {
        proto_emit(p, frame_encoder_data(&r->enc), frame_encoder_size(&r->enc));
        return;
    }

    frame_encoder_t e;
    frame_encoder_init(&e, p->tx_buf, sizeof p->tx_buf, BLE_RSP_OP(r->op));
    (void)frame_encode_varint(&e, BLE_F_REQ_ID, r->req_id);
    (void)frame_encode_varint(&e, BLE_F_STATUS, BLE_PROTO_STATUS_ERROR);
    (void)frame_encode_string(&e, BLE_F_ERROR, "resp_too_large");
    proto_emit(p, frame_encoder_data(&e), frame_encoder_size(&e));
}

/** 直接回一条 ERROR（分片/鉴权/未知命令等无 payload 的路径）。 */
static void reply_error(ble_proto_t *p, uint8_t req_op, uint32_t req_id, const char *err)
{
    uint8_t err_field = (req_op == BLE_OP_AUTH_HELLO || req_op == BLE_OP_AUTH_PROOF)
                            ? BLE_F_AUTH_ERROR
                            : BLE_F_ERROR;
    ble_resp_t r;
    resp_begin(&r, p, req_op, req_id, false, err_field);
    resp_error(&r, err);
    resp_send(&r);
}

/* ==================================================================== */
/* 请求字段解析                                                          */
/* ==================================================================== */

static bool find_varint(const uint8_t *frame, size_t len, uint8_t field, uint32_t *out)
{
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, frame, len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    frame_err_t err;
    while ((err = frame_decoder_next(&dec, &f)) == FRAME_OK) {
        if (f.field_num == field) {
            if (f.wire_type != WIRE_VARINT) {
                return false;
            }
            *out = (uint32_t)f.value.varint;
            return true;
        }
    }
    return false;
}

/** 读取 64 位 varint 字段（OTA_BEGIN total_size 用）。 */
static bool find_varint_u64(const uint8_t *frame, size_t len, uint8_t field,
                            uint64_t *out)
{
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, frame, len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    while (frame_decoder_next(&dec, &f) == FRAME_OK) {
        if (f.field_num == field) {
            if (f.wire_type != WIRE_VARINT) {
                return false;
            }
            *out = (uint64_t)f.value.varint;
            return true;
        }
    }
    return false;
}

/**
 * @brief 可选字符串字段：不存在时 out=""、*present=false 返回 true；
 * 存在但类型错误/超长返回 false（调用方回 invalid_param）。
 */
static bool find_optional_string(const uint8_t *frame, size_t len, uint8_t field,
                                 char *out, size_t out_size, bool *present)
{
    *present = false;
    if (out_size > 0) {
        out[0] = '\0';
    }
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, frame, len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    while (frame_decoder_next(&dec, &f) == FRAME_OK) {
        if (f.field_num != field) {
            continue;
        }
        if (f.wire_type != WIRE_LENGTH_DELIMITED || f.value.bytes.len >= out_size) {
            return false;
        }
        if (f.value.bytes.len > 0 && f.value.bytes.ptr != NULL) {
            memcpy(out, f.value.bytes.ptr, f.value.bytes.len);
        }
        out[f.value.bytes.len] = '\0';
        *present = true;
        return true;
    }
    return true;
}

/** 可选 bytes 字段：语义同 find_optional_string。 */
static bool find_optional_bytes(const uint8_t *frame, size_t len, uint8_t field,
                                const uint8_t **data, size_t *data_len, bool *present)
{
    *present = false;
    *data = NULL;
    *data_len = 0;
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, frame, len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    while (frame_decoder_next(&dec, &f) == FRAME_OK) {
        if (f.field_num != field) {
            continue;
        }
        if (f.wire_type != WIRE_LENGTH_DELIMITED) {
            return false;
        }
        *data = f.value.bytes.ptr;
        *data_len = f.value.bytes.len;
        *present = true;
        return true;
    }
    return true;
}

static bool find_bytes(const uint8_t *frame, size_t len, uint8_t field,
                       const uint8_t **data, size_t *data_len)
{
    frame_decoder_t dec;
    if (frame_decoder_init(&dec, frame, len) != FRAME_OK) {
        return false;
    }
    frame_field_t f;
    frame_err_t err;
    while ((err = frame_decoder_next(&dec, &f)) == FRAME_OK) {
        if (f.field_num == field) {
            if (f.wire_type != WIRE_LENGTH_DELIMITED) {
                return false;
            }
            *data = f.value.bytes.ptr;
            *data_len = f.value.bytes.len;
            return true;
        }
    }
    return false;
}

static bool find_string(const uint8_t *frame, size_t len, uint8_t field,
                        char *out, size_t out_size)
{
    const uint8_t *data = NULL;
    size_t data_len = 0;
    if (!find_bytes(frame, len, field, &data, &data_len)) {
        return false;
    }
    if (data_len >= out_size) {
        return false;  /* 超长：由调用方回 invalid_param，不静默截断 */
    }
    if (data_len > 0 && data != NULL) {
        memcpy(out, data, data_len);
    }
    out[data_len] = '\0';
    return true;
}

static int hex_nibble(uint8_t c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/** 解析 64 个 hex 字符 → 32 字节（OTA_BEGIN 的 sha256 字段）。 */
static bool parse_sha256_hex(const uint8_t *hex, size_t len, uint8_t out[32])
{
    if (len != 64 || hex == NULL) {
        return false;
    }
    for (size_t i = 0; i < 32; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/**
 * @brief host 合法性：IPv4 或域名（方案 §4.4：长度 ≤ 63）。
 *
 * 这里做**廉价**检查（字符集 + 首尾 + 长度），真正的语义校验仍由
 * `link_cfg_save()` 负责 —— 两处都拒绝，才不会被绕过。
 */
static bool link_host_valid(const char *host)
{
    size_t n = strlen(host);
    if (n == 0 || n > 63) {
        return false;
    }
    if (host[0] == '.' || host[0] == '-' || host[n - 1] == '.' || host[n - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = host[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* ==================================================================== */
/* 命令处理                                                              */
/* ==================================================================== */

/* --- 0x01 AUTH_HELLO --- */
static void cmd_auth_hello(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                           size_t len)
{
    const uint8_t *nonce = NULL;
    size_t nonce_len = 0;
    if (!find_bytes(frame, len, 2, &nonce, &nonce_len) ||
        nonce_len != BLE_AUTH_NONCE_LEN) {
        reply_error(p, BLE_OP_AUTH_HELLO, req_id, "invalid_param");
        return;
    }

    uint8_t server_nonce[BLE_AUTH_NONCE_LEN];
    size_t  server_nonce_len = sizeof server_nonce;
    esp_err_t err = ble_auth_begin(p->cfg.auth, nonce, nonce_len, server_nonce,
                                   &server_nonce_len);
    if (err != ESP_OK) {
        p->auth_pending = false;
        /* 无密钥用独立短码：App 据此提示「设备未完成产线流程」，而不是「密码错」。 */
        reply_error(p, BLE_OP_AUTH_HELLO, req_id,
                    err == ESP_ERR_INVALID_STATE ? "no_key" : err_code(err));
        memset(server_nonce, 0, sizeof server_nonce);
        return;
    }

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_AUTH_HELLO, req_id, true, BLE_F_AUTH_ERROR);
    if (frame_encode_bytes(&r.enc, BLE_F_AUTH_DATA, server_nonce, server_nonce_len)
        != FRAME_OK) {
        r.overflow = true;
    }
    memset(server_nonce, 0, sizeof server_nonce);
    resp_send(&r);

    p->auth_pending = true;
    p->auth_hello_ms = p->now_ms;
}

/* --- 0x02 AUTH_PROOF --- */
static void cmd_auth_proof(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                           size_t len)
{
    const uint8_t *proof = NULL;
    size_t proof_len = 0;
    if (!find_bytes(frame, len, 2, &proof, &proof_len) ||
        proof_len != BLE_AUTH_PROOF_LEN) {
        reply_error(p, BLE_OP_AUTH_PROOF, req_id, "invalid_param");
        return;
    }
    if (!p->auth_pending) {
        /* 没有打开的握手：必须先 HELLO（也挡住「跳过 HELLO 直接猜密钥」）。 */
        reply_error(p, BLE_OP_AUTH_PROOF, req_id, "auth_required");
        return;
    }
    if ((uint32_t)(p->now_ms - p->auth_hello_ms) > auth_timeout_ms(p)) {
        ble_auth_reset(p->cfg.auth);
        /* 握手超时只清 ECDH，不清每连接 provision_succeeded。 */
        clear_provision_ecdh(p);
        p->auth_pending = false;
        reply_error(p, BLE_OP_AUTH_PROOF, req_id, "auth_timeout");
        return;
    }

    uint8_t server_proof[BLE_AUTH_PROOF_LEN];
    size_t  server_proof_len = sizeof server_proof;
    esp_err_t err = ble_auth_verify_client(p->cfg.auth, proof, proof_len, server_proof,
                                           &server_proof_len);
    if (err != ESP_OK) {
        /* 失败即关握手（ble_auth_simple 已重置），App 必须重新 HELLO。 */
        p->auth_pending = false;
        reply_error(p, BLE_OP_AUTH_PROOF, req_id,
                    err == ESP_ERR_INVALID_STATE ? "auth_required" : "auth_failed");
        memset(server_proof, 0, sizeof server_proof);
        return;
    }
    p->auth_pending = false;

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_AUTH_PROOF, req_id, true, BLE_F_AUTH_ERROR);
    if (frame_encode_bytes(&r.enc, BLE_F_AUTH_DATA, server_proof, server_proof_len)
        != FRAME_OK) {
        r.overflow = true;
    }
    memset(server_proof, 0, sizeof server_proof);
    resp_send(&r);
}

/* --- 0x10 GET_INFO --- */
static void cmd_get_info(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                         size_t len)
{
    (void)frame;
    (void)len;
    ble_info_t info;
    memset(&info, 0, sizeof info);
    esp_err_t err = (p->cfg.ops.info_get != NULL)
                        ? p->cfg.ops.info_get(p->cfg.ops.ctx, &info)
                        : ESP_ERR_NOT_SUPPORTED;

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_GET_INFO, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }

    info.node_id[sizeof info.node_id - 1] = '\0';
    info.hw_model[sizeof info.hw_model - 1] = '\0';
    info.fw_version[sizeof info.fw_version - 1] = '\0';
    info.hw_profile[sizeof info.hw_profile - 1] = '\0';
    info.fw_elf_sha256[sizeof info.fw_elf_sha256 - 1] = '\0';
    if (frame_encode_string(&r.enc, 10, info.node_id) != FRAME_OK ||
        frame_encode_string(&r.enc, 11, info.hw_model) != FRAME_OK ||
        frame_encode_string(&r.enc, 12, info.fw_version) != FRAME_OK ||
        frame_encode_varint(&r.enc, 13, info.uptime_sec) != FRAME_OK ||
        frame_encode_varint(&r.enc, 14, info.wifi_state) != FRAME_OK ||
        frame_encode_varint(&r.enc, 15, info.link_state) != FRAME_OK ||
        frame_encode_varint(&r.enc, 18, info.nvs_free_entries) != FRAME_OK ||
        frame_encode_string(&r.enc, 19, info.hw_profile) != FRAME_OK ||
        frame_encode_string(&r.enc, 20, info.fw_elf_sha256) != FRAME_OK ||
        frame_encode_varint(&r.enc, 21, info.caps) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x11 GET_STATUS --- */
static void cmd_get_status(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                           size_t len)
{
    (void)frame;
    (void)len;
    ble_status_t st;
    memset(&st, 0, sizeof st);
    esp_err_t err = (p->cfg.ops.status_get != NULL)
                        ? p->cfg.ops.status_get(p->cfg.ops.ctx, &st)
                        : ESP_ERR_NOT_SUPPORTED;

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_GET_STATUS, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }

    /* rssi 是负数，按 int32 补码进 varint（App 侧按 int32 解）。 */
    if (frame_encode_varint(&r.enc, 10, st.free_heap) != FRAME_OK ||
        frame_encode_varint(&r.enc, 11, st.min_heap) != FRAME_OK ||
        frame_encode_varint(&r.enc, 12, st.last_error) != FRAME_OK ||
        frame_encode_varint(&r.enc, 13, (uint32_t)st.wifi_rssi) != FRAME_OK ||
        frame_encode_varint(&r.enc, 14, st.link_connected) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x12 WIFI_SCAN --- */
static void cmd_wifi_scan(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                          size_t len)
{
    (void)frame;
    (void)len;
    static ble_wifi_ap_t aps[BLE_PROTO_MAX_SCAN_APS];
    size_t count = 0;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (p->cfg.ops.wifi_scan != NULL) {
        memset(aps, 0, sizeof aps);
        err = p->cfg.ops.wifi_scan(p->cfg.ops.ctx, aps, BLE_PROTO_MAX_SCAN_APS, &count);
    }

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_WIFI_SCAN, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }
    if (count > BLE_PROTO_MAX_SCAN_APS) {
        count = BLE_PROTO_MAX_SCAN_APS;  /* 防御：provider 越界写入不算数 */
    }

    if (frame_encode_varint(&r.enc, 10, count) != FRAME_OK) {
        r.overflow = true;
    }
    for (size_t i = 0; i < count && !r.overflow; i++) {
        /* 每个 AP 一个子消息（field 11 重复出现）。子消息本身不带类型字节。 */
        uint8_t sub[64];
        frame_encoder_t e;
        frame_encoder_init_sub(&e, sub, sizeof sub);
        aps[i].ssid[sizeof aps[i].ssid - 1] = '\0';
        if (frame_encode_string(&e, 1, aps[i].ssid) != FRAME_OK ||
            frame_encode_varint(&e, 2, (uint32_t)aps[i].rssi) != FRAME_OK ||
            frame_encode_varint(&e, 3, aps[i].authmode) != FRAME_OK) {
            /* 单个 AP 编不下（SSID 超长）⇒ 跳过它，而不是整条响应失败。 */
            continue;
        }
        if (frame_encode_bytes(&r.enc, 11, sub, frame_encoder_size(&e)) != FRAME_OK) {
            r.overflow = true;
        }
    }
    resp_send(&r);
}

/* --- 0x13 WIFI_SET --- */
static void cmd_wifi_set(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                         size_t len)
{
    char ssid[33];
    char password[65];
    memset(ssid, 0, sizeof ssid);
    memset(password, 0, sizeof password);

    if (!find_string(frame, len, 2, ssid, sizeof ssid) || ssid[0] == '\0') {
        reply_error(p, BLE_OP_WIFI_SET, req_id, "invalid_param");
        return;
    }
    /* 密码可为空（开放网络），但字段缺失与非空长度超限都要拒绝。 */
    if (!find_string(frame, len, 3, password, sizeof password)) {
        reply_error(p, BLE_OP_WIFI_SET, req_id, "invalid_param");
        return;
    }

    esp_err_t err = (p->cfg.ops.wifi_set != NULL)
                        ? p->cfg.ops.wifi_set(p->cfg.ops.ctx, ssid, password)
                        : ESP_ERR_NOT_SUPPORTED;

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_WIFI_SET, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
    }
    resp_send(&r);
    memset(password, 0, sizeof password);
}

/* --- 0x14 GET_LINK_CFG --- */
static void cmd_get_link_cfg(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                             size_t len)
{
    (void)frame;
    (void)len;
    ble_link_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    esp_err_t err = (p->cfg.ops.link_cfg_get != NULL)
                        ? p->cfg.ops.link_cfg_get(p->cfg.ops.ctx, &cfg)
                        : ESP_ERR_NOT_SUPPORTED;

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_GET_LINK_CFG, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }

    cfg.host[sizeof cfg.host - 1] = '\0';
    if (frame_encode_string(&r.enc, 10, cfg.host) != FRAME_OK ||
        frame_encode_varint(&r.enc, 11, cfg.port) != FRAME_OK ||
        frame_encode_varint(&r.enc, 12, cfg.source) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x15 SET_LINK_CFG --- */
static void cmd_set_link_cfg(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                             size_t len)
{
    char host[64];
    uint32_t port = 0;
    memset(host, 0, sizeof host);

    if (!find_string(frame, len, 2, host, sizeof host) || !link_host_valid(host)) {
        reply_error(p, BLE_OP_SET_LINK_CFG, req_id, "invalid_param");
        return;
    }
    if (!find_varint(frame, len, 3, &port) || port == 0 || port > 65535u) {
        reply_error(p, BLE_OP_SET_LINK_CFG, req_id, "invalid_param");
        return;
    }

    bool applied = false;
    esp_err_t err = (p->cfg.ops.link_cfg_set != NULL)
                        ? p->cfg.ops.link_cfg_set(p->cfg.ops.ctx, host, (uint16_t)port,
                                                  &applied)
                        : ESP_ERR_NOT_SUPPORTED;

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_SET_LINK_CFG, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }
    /* applied=0 表示已保存但链路尚未重连成功（§6.3：连接失败不收回配置）。 */
    if (frame_encode_varint(&r.enc, 4, applied ? 1u : 0u) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x17 PROV_KEY_EXCHANGE --- */
static void cmd_prov_key_exchange(ble_proto_t *p, uint32_t req_id,
                                  const uint8_t *frame, size_t len)
{
    /* 仅未配置态可用；已配置态（经认证门控后到达这里）回 already_configured。 */
    if (!device_is_unprovisioned(p)) {
        reply_error(p, BLE_OP_PROV_KEY_EXCHANGE, req_id, "already_configured");
        return;
    }
    const uint8_t *client_pub = NULL;
    size_t client_pub_len = 0;
    if (!find_bytes(frame, len, 2, &client_pub, &client_pub_len) ||
        client_pub == NULL || client_pub_len != BLE_AUTH_PUBKEY_LEN) {
        reply_error(p, BLE_OP_PROV_KEY_EXCHANGE, req_id, "invalid_param");
        return;
    }
    if (p->cfg.ops.prov_key_exchange == NULL) {
        reply_error(p, BLE_OP_PROV_KEY_EXCHANGE, req_id, "unsupported");
        return;
    }

    uint8_t server_pub[BLE_AUTH_PUBKEY_LEN];
    memset(server_pub, 0, sizeof server_pub);
    size_t server_pub_len = sizeof server_pub;
    esp_err_t err = p->cfg.ops.prov_key_exchange(p->cfg.ops.ctx, client_pub,
                                                 client_pub_len, server_pub,
                                                 &server_pub_len);
    if (err != ESP_OK || server_pub_len != BLE_AUTH_PUBKEY_LEN) {
        memset(server_pub, 0, sizeof server_pub);
        reply_error(p, BLE_OP_PROV_KEY_EXCHANGE, req_id,
                    err != ESP_OK ? prov_err_code(err) : "crypto_fail");
        return;
    }

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_PROV_KEY_EXCHANGE, req_id, true, BLE_F_ERROR);
    /* 成功响应：field3 = server_pub（失败时 field3 = error string，按 status 分支）。 */
    if (frame_encode_bytes(&r.enc, 3, server_pub, server_pub_len) != FRAME_OK) {
        r.overflow = true;
    }
    memset(server_pub, 0, sizeof server_pub);
    resp_send(&r);
}

/* --- 0x16 PROVISION --- */
static void cmd_provision(ble_proto_t *p, uint32_t req_id,
                          const uint8_t *frame, size_t len)
{
    /* 每会话仅允许成功一次（成功后不再重复配网；失败可重试）。 */
    if (p->provision_succeeded) {
        reply_error(p, BLE_OP_PROVISION, req_id, "already_configured");
        return;
    }
    if (p->cfg.ops.provision == NULL) {
        reply_error(p, BLE_OP_PROVISION, req_id, "unsupported");
        return;
    }

    const uint8_t *iv = NULL;
    size_t iv_len = 0;
    if (!find_bytes(frame, len, 2, &iv, &iv_len) ||
        iv == NULL || iv_len != BLE_AUTH_GCM_IV_LEN) {
        reply_error(p, BLE_OP_PROVISION, req_id, "invalid_param");
        return;
    }
    const uint8_t *ciphertext = NULL;
    size_t ciphertext_len = 0;
    if (!find_bytes(frame, len, 3, &ciphertext, &ciphertext_len) ||
        ciphertext == NULL || ciphertext_len < BLE_AUTH_GCM_TAG_LEN) {
        reply_error(p, BLE_OP_PROVISION, req_id, "invalid_param");
        return;
    }

    /* 已认证态（已配置设备）：从 ble_auth 取 HMAC 会话密钥；
     * 未配置态：传 NULL，由 ops 使用 0x17 建立的 ECDH 会话密钥。 */
    const bool authenticated = ble_auth_is_authenticated(p->cfg.auth);
    uint8_t hmac_key[BLE_AUTH_SESSION_KEY_LEN];
    memset(hmac_key, 0, sizeof hmac_key);
    const uint8_t *hmac_ptr = NULL;
    if (authenticated) {
        esp_err_t sk_err = ble_auth_get_session_key(p->cfg.auth, hmac_key);
        if (sk_err != ESP_OK) {
            reply_error(p, BLE_OP_PROVISION, req_id,
                        sk_err == ESP_ERR_INVALID_STATE ? "invalid_state"
                                                        : prov_err_code(sk_err));
            return;
        }
        hmac_ptr = hmac_key;
    }

    bool applied = false;
    bool reboot_required = false;
    const char *custom_err = NULL;
    esp_err_t err = p->cfg.ops.provision(p->cfg.ops.ctx, req_id, iv,
                                         ciphertext, ciphertext_len,
                                         hmac_ptr, authenticated,
                                         &applied, &reboot_required,
                                         &custom_err);
    memset(hmac_key, 0, sizeof hmac_key);

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_PROVISION, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        /* §13：新错误短码（wifi_xxx/server_xxx/apply_failed）由 ops 精确输出；
         * 未提供时回落到通用 esp_err 映射（bad_tag/crypto_fail/invalid_param 等）。 */
        resp_error(&r, (custom_err != NULL && custom_err[0] != '\0')
                           ? custom_err
                           : prov_err_code(err));
        resp_send(&r);
        return;
    }
    /* 成功响应 0x96：field10 applied、field11 reboot_required（热生效为 0）。 */
    if (frame_encode_varint(&r.enc, 10, applied ? 1u : 0u) != FRAME_OK ||
        frame_encode_varint(&r.enc, 11, reboot_required ? 1u : 0u) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);

    p->provision_succeeded = true;
    /* 仅当实现明确要求重启时才触发（像 0x30 REBOOT：先回响应再触发）；热生效返回 false 不重启。 */
    if (reboot_required && p->cfg.ops.reboot != NULL) {
        p->cfg.ops.reboot(p->cfg.ops.ctx);
    }
}

/* --- 0x30 REBOOT --- */
/* ==================================================================== */
/* BLE OTA（0x40~0x43）                                                   */
/* ==================================================================== */

/* OTA 控制命令错误短码映射（与前端/协议契约一致）。 */
static const char *ota_begin_err_code(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_STATE: return "busy";
    case ESP_ERR_INVALID_SIZE:  return "too_large";
    case ESP_ERR_INVALID_ARG:   return "invalid_param";
    case ESP_ERR_NO_MEM:        return "no_mem";
    case ESP_ERR_NOT_SUPPORTED: return "unsupported";
    case ESP_ERR_TIMEOUT:       return "timeout";
    default:                    return "flash_error";
    }
}

/* OTA_STATUS.last_error -> 可读短码（12–18 与 OTA_LOCAL_ERR / BLE_OTA_ERR 数值对齐）。
 * OTA_END 失败时优先按 last_error 映射，前端按同一码表展示；返回 NULL 表示未知。 */
static const char *ota_last_error_code(uint32_t last_error)
{
    switch (last_error) {
    case 3:  return "too_large";
    case 5:  return "flash_error";
    case 6:  return "sha_mismatch";
    case 7:  return "image_invalid";
    case 11: return "incomplete";
    case 12: return "identity_missing";
    case 13: return "identity_invalid";
    case 14: return "identity_conflict";
    case 15: return "profile_mismatch";
    case 16: return "hardware_mismatch";
    case 17: return "version_mismatch";
    case 18: return "size_mismatch";
    default: return NULL;
    }
}

static const char *ota_end_err_code(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_STATE:  return "not_running";
    case ESP_ERR_INVALID_CRC:    return "sha_mismatch";
    case ESP_ERR_INVALID_RESPONSE: return "image_invalid";
    case ESP_ERR_INVALID_SIZE:   return "incomplete";
    case ESP_ERR_INVALID_ARG:    return "invalid_param";
    case ESP_ERR_NO_MEM:         return "no_mem";
    case ESP_ERR_NOT_SUPPORTED:  return "unsupported";
    case ESP_ERR_TIMEOUT:        return "timeout";
    default:                     return "flash_error";
    }
}

/* --- 0x40 OTA_BEGIN --- */
static void cmd_ota_begin(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                          size_t len)
{
    if (p->cfg.ops.ota_begin == NULL) {
        reply_error(p, BLE_OP_OTA_BEGIN, req_id, "unsupported");
        return;
    }
    uint64_t total_size = 0;
    if (!find_varint_u64(frame, len, 2, &total_size) || total_size == 0) {
        reply_error(p, BLE_OP_OTA_BEGIN, req_id, "invalid_param");
        return;
    }
    const uint8_t *sha_hex = NULL;
    size_t sha_hex_len = 0;
    if (!find_bytes(frame, len, 3, &sha_hex, &sha_hex_len)) {
        reply_error(p, BLE_OP_OTA_BEGIN, req_id, "invalid_param");
        return;
    }
    uint8_t sha256[32];
    if (!parse_sha256_hex(sha_hex, sha_hex_len, sha256)) {
        reply_error(p, BLE_OP_OTA_BEGIN, req_id, "invalid_param");
        return;
    }
    char version[32];
    bool has_version = false;
    if (!find_optional_string(frame, len, 4, version, sizeof version, &has_version)) {
        memset(sha256, 0, sizeof sha256);
        reply_error(p, BLE_OP_OTA_BEGIN, req_id, "invalid_param");
        return;
    }
    uint32_t confirm = 0;
    if (!find_varint(frame, len, 5, &confirm) || confirm != 1u) {
        memset(sha256, 0, sizeof sha256);
        reply_error(p, BLE_OP_OTA_BEGIN, req_id, "confirm_required");
        return;
    }
    ble_ota_begin_info_t info;
    memset(&info, 0, sizeof info);
    esp_err_t err = p->cfg.ops.ota_begin(p->cfg.ops.ctx, total_size, sha256,
                                         has_version ? version : NULL, &info);
    memset(sha256, 0, sizeof sha256);

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_OTA_BEGIN, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, ota_begin_err_code(err));
        resp_send(&r);
        return;
    }
    if (frame_encode_varint(&r.enc, 10, info.chunk_max) != FRAME_OK ||
        frame_encode_varint(&r.enc, 11, info.window_bytes) != FRAME_OK ||
        frame_encode_varint(&r.enc, 12, info.max_image_size) != FRAME_OK ||
        frame_encode_varint(&r.enc, 13, info.partition_size) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x41 OTA_STATUS --- */
static void cmd_ota_status(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                           size_t len)
{
    (void)frame;
    (void)len;
    if (p->cfg.ops.ota_status == NULL) {
        reply_error(p, BLE_OP_OTA_STATUS, req_id, "unsupported");
        return;
    }
    ble_ota_status_info_t st;
    memset(&st, 0, sizeof st);
    esp_err_t err = p->cfg.ops.ota_status(p->cfg.ops.ctx, &st);

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_OTA_STATUS, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }
    if (frame_encode_varint(&r.enc, 10, st.state) != FRAME_OK ||
        frame_encode_varint(&r.enc, 11, st.bytes_received) != FRAME_OK ||
        frame_encode_varint(&r.enc, 12, st.bytes_written) != FRAME_OK ||
        frame_encode_varint(&r.enc, 13, st.total_size) != FRAME_OK ||
        frame_encode_varint(&r.enc, 14, st.last_error) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x42 OTA_END --- */
static void cmd_ota_end(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                        size_t len)
{
    if (p->cfg.ops.ota_end == NULL) {
        reply_error(p, BLE_OP_OTA_END, req_id, "unsupported");
        return;
    }
    const uint8_t *sha_hex = NULL;
    size_t sha_hex_len = 0;
    bool has_sha = false;
    if (!find_optional_bytes(frame, len, 2, &sha_hex, &sha_hex_len, &has_sha)) {
        reply_error(p, BLE_OP_OTA_END, req_id, "invalid_param");
        return;
    }
    uint8_t sha_opt[32];
    const uint8_t *sha_ptr = NULL;
    if (has_sha) {
        if (!parse_sha256_hex(sha_hex, sha_hex_len, sha_opt)) {
            reply_error(p, BLE_OP_OTA_END, req_id, "invalid_param");
            return;
        }
        sha_ptr = sha_opt;
    }
    ble_ota_end_info_t info;
    memset(&info, 0, sizeof info);
    esp_err_t err = p->cfg.ops.ota_end(p->cfg.ops.ctx, sha_ptr, &info);
    memset(sha_opt, 0, sizeof sha_opt);

    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_OTA_END, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        const char *code = NULL;
        /* 失败原因透出：读 OTA_STATUS.last_error（已在失败前写入）映射新错误码短码 */
        if (p->cfg.ops.ota_status != NULL) {
            ble_ota_status_info_t st;
            memset(&st, 0, sizeof st);
            if (p->cfg.ops.ota_status(p->cfg.ops.ctx, &st) == ESP_OK) {
                code = ota_last_error_code(st.last_error);
            }
        }
        resp_error(&r, code != NULL ? code : ota_end_err_code(err));
        resp_send(&r);
        return;
    }
    info.version[sizeof info.version - 1] = '\0';
    if (frame_encode_varint(&r.enc, 10, info.verified ? 1u : 0u) != FRAME_OK ||
        frame_encode_varint(&r.enc, 11, info.bytes) != FRAME_OK ||
        frame_encode_string(&r.enc, 12, info.version) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x43 OTA_ABORT --- */
static void cmd_ota_abort(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                          size_t len)
{
    (void)frame;
    (void)len;
    if (p->cfg.ops.ota_abort == NULL) {
        reply_error(p, BLE_OP_OTA_ABORT, req_id, "unsupported");
        return;
    }
    bool aborted = false;
    esp_err_t err = p->cfg.ops.ota_abort(p->cfg.ops.ctx, &aborted);
    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_OTA_ABORT, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
        resp_send(&r);
        return;
    }
    if (frame_encode_varint(&r.enc, 10, aborted ? 1u : 0u) != FRAME_OK) {
        r.overflow = true;
    }
    resp_send(&r);
}

/* --- 0x30 REBOOT --- */
static void cmd_reboot(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                       size_t len)
{
    (void)frame;
    (void)len;
    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_REBOOT, req_id, true, BLE_F_ERROR);
    resp_send(&r);  /* 先回响应再重启：否则 App 永远不知道命令是否被接受 */
    if (p->cfg.ops.reboot != NULL) {
        p->cfg.ops.reboot(p->cfg.ops.ctx);
    }
}

/* --- 0x31 FACTORY_RESET --- */
static void cmd_factory_reset(ble_proto_t *p, uint32_t req_id, const uint8_t *frame,
                              size_t len)
{
    uint32_t confirm = 0;
    /* 二次确认是硬要求（方案 §6.3）：缺字段或值不是 1 一律拒绝。 */
    if (!find_varint(frame, len, 2, &confirm) || confirm != 1u) {
        reply_error(p, BLE_OP_FACTORY_RESET, req_id, "confirm_required");
        return;
    }

    esp_err_t err = (p->cfg.ops.factory_reset != NULL)
                        ? p->cfg.ops.factory_reset(p->cfg.ops.ctx)
                        : ESP_ERR_NOT_SUPPORTED;
    ble_resp_t r;
    resp_begin(&r, p, BLE_OP_FACTORY_RESET, req_id, err == ESP_OK, BLE_F_ERROR);
    if (err != ESP_OK) {
        resp_error(&r, err_code(err));
    }
    resp_send(&r);
}

/* ==================================================================== */
/* 分发                                                                  */
/* ==================================================================== */

static void handle_frame(ble_proto_t *p, const uint8_t *frame, size_t len)
{
    const uint8_t op = frame[0];

    uint32_t req_id = 0;
    if (!find_varint(frame, len, BLE_F_REQ_ID, &req_id)) {
        /* 没有 request_id 就无法关联响应；仍然回一条（req_id=0）让 App 能报错。 */
        reply_error(p, op, 0, "missing_request_id");
        return;
    }

    /* 鉴权/未配置态门控：
     *   - 0x01/0x02 握手命令始终免认证；
     *   - 未配置态：仅白名单 GET_INFO / WIFI_SCAN / PROVISION / PROV_KEY_EXCHANGE
     *     可在未认证时调用；
     *   - 已配置态：其余命令必须先通过 HMAC 握手。
     * 未知 opcode 未认证时同样回 unauthorized（不泄露「命令是否存在」）。 */
    const bool is_auth_op = (op == BLE_OP_AUTH_HELLO || op == BLE_OP_AUTH_PROOF);
    if (!is_auth_op) {
        bool allowed = false;
        if (device_is_unprovisioned(p)) {
            allowed = (op == BLE_OP_GET_INFO || op == BLE_OP_WIFI_SCAN ||
                       op == BLE_OP_PROVISION || op == BLE_OP_PROV_KEY_EXCHANGE);
        } else {
            allowed = ble_auth_is_authenticated(p->cfg.auth);
        }
        if (!allowed) {
            reply_error(p, op, req_id, "unauthorized");
            return;
        }
    }

    /* OTA 接收/收尾期间：除只读查询、OTA 命令与握手外，其它管理命令返回 busy。 */
    if (op != BLE_OP_OTA_BEGIN && op != BLE_OP_OTA_STATUS &&
        op != BLE_OP_OTA_END && op != BLE_OP_OTA_ABORT &&
        p->cfg.ops.ota_active != NULL &&
        p->cfg.ops.ota_active(p->cfg.ops.ctx)) {
        switch (op) {
        case BLE_OP_WIFI_SCAN:
        case BLE_OP_WIFI_SET:
        case BLE_OP_SET_LINK_CFG:
        case BLE_OP_PROVISION:
        case BLE_OP_PROV_KEY_EXCHANGE:
        case BLE_OP_REBOOT:
        case BLE_OP_FACTORY_RESET:
            reply_error(p, op, req_id, "busy");
            return;
        default:
            break;
        }
    }

    switch (op) {
    case BLE_OP_AUTH_HELLO:    cmd_auth_hello(p, req_id, frame, len); break;
    case BLE_OP_AUTH_PROOF:    cmd_auth_proof(p, req_id, frame, len); break;
    case BLE_OP_GET_INFO:      cmd_get_info(p, req_id, frame, len); break;
    case BLE_OP_GET_STATUS:    cmd_get_status(p, req_id, frame, len); break;
    case BLE_OP_WIFI_SCAN:     cmd_wifi_scan(p, req_id, frame, len); break;
    case BLE_OP_WIFI_SET:      cmd_wifi_set(p, req_id, frame, len); break;
    case BLE_OP_GET_LINK_CFG:  cmd_get_link_cfg(p, req_id, frame, len); break;
    case BLE_OP_SET_LINK_CFG:  cmd_set_link_cfg(p, req_id, frame, len); break;
    case BLE_OP_PROVISION:     cmd_provision(p, req_id, frame, len); break;
    case BLE_OP_PROV_KEY_EXCHANGE: cmd_prov_key_exchange(p, req_id, frame, len); break;
    case BLE_OP_REBOOT:        cmd_reboot(p, req_id, frame, len); break;
    case BLE_OP_FACTORY_RESET: cmd_factory_reset(p, req_id, frame, len); break;
    case BLE_OP_OTA_BEGIN:     cmd_ota_begin(p, req_id, frame, len); break;
    case BLE_OP_OTA_STATUS:    cmd_ota_status(p, req_id, frame, len); break;
    case BLE_OP_OTA_END:       cmd_ota_end(p, req_id, frame, len); break;
    case BLE_OP_OTA_ABORT:     cmd_ota_abort(p, req_id, frame, len); break;
    default:
        /* 首期不含 OTA（0x40~0x42）：明确回 unsupported，而不是静默丢弃。 */
        reply_error(p, op, req_id, "unsupported");
        break;
    }
}

/* ==================================================================== */
/* 分片重组                                                              */
/* ==================================================================== */

static void rx_reset(ble_proto_t *p)
{
    /* 清零重组缓冲：可能残留 PROVISION 密文 / WIFI_SET 明文密码等敏感载荷。
     * 2 KB memset 相对一条 BLE 管理命令的开销可忽略，安全优先于微优化。 */
    memset(p->rx_buf, 0, sizeof p->rx_buf);
    p->rx_len = 0;
    p->rx_total = 0;
    p->rx_active = false;
    p->rx_opcode = 0;
    p->rx_seq_next = 0;
}

esp_err_t ble_proto_on_write(ble_proto_t *p, const uint8_t *data, size_t len)
{
    if (p == NULL || data == NULL || len < BLE_PROTO_FRAG_HDR_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t ver = data[0];
    const uint8_t opcode = data[1];
    const uint8_t flags = data[2];
    const uint8_t seq = data[3];
    const uint16_t offset = rd_u16le(&data[4]);
    const uint16_t total = rd_u16le(&data[6]);
    const uint8_t *chunk = &data[BLE_PROTO_FRAG_HDR_LEN];
    const size_t chunk_len = len - BLE_PROTO_FRAG_HDR_LEN;
    const bool is_first = (flags & BLE_PROTO_FRAG_FLAG_FIRST) != 0;
    const bool is_last = (flags & BLE_PROTO_FRAG_FLAG_LAST) != 0;

    /* --- 1) 分片头自身校验 --- */
    if (ver != BLE_PROTO_FRAG_VER) {
        reply_error(p, opcode, 0, "bad_ver");
        rx_reset(p);
        return ESP_OK;
    }
    if (total == 0 || total > BLE_PROTO_MAX_MSG) {
        reply_error(p, opcode, 0, "msg_too_large");
        rx_reset(p);
        return ESP_OK;
    }
    if ((size_t)offset + chunk_len > (size_t)total) {
        reply_error(p, opcode, 0, "bad_offset");
        rx_reset(p);
        return ESP_OK;
    }

    /* --- 2) 顺序/连续性 --- */
    if (is_first) {
        /* 新消息：丢弃任何未完成的重组（App 重传时也会这样重来）。 */
        rx_reset(p);
        if (offset != 0) {
            reply_error(p, opcode, 0, "bad_offset");
            return ESP_OK;
        }
        p->rx_active = true;
        p->rx_opcode = opcode;
        p->rx_total = total;
        p->rx_start_ms = p->now_ms;
    } else {
        if (!p->rx_active || opcode != p->rx_opcode || total != p->rx_total ||
            offset != (uint16_t)p->rx_len || seq != p->rx_seq_next) {
            /* 乱序/超时后残留/中途换 opcode：丢弃整条消息并回 ERROR（§6.3）。 */
            reply_error(p, p->rx_active ? p->rx_opcode : opcode, 0, "frag");
            rx_reset(p);
            return ESP_OK;
        }
    }

    /* --- 3) 落缓冲 --- */
    if ((size_t)p->rx_len + chunk_len > BLE_PROTO_MAX_MSG) {
        reply_error(p, opcode, 0, "msg_too_large");
        rx_reset(p);
        return ESP_OK;
    }
    if (chunk_len > 0) {
        memcpy(&p->rx_buf[p->rx_len], chunk, chunk_len);
    }
    p->rx_len += chunk_len;
    p->rx_seq_next = (uint8_t)(seq + 1u);

    /* --- 4) 完成判据：LAST 且长度与 total 一致 --- */
    if (!is_last) {
        if (p->rx_len >= p->rx_total) {
            /* 已经收满却没有 LAST：协议违规（对端少置一位），丢弃。 */
            reply_error(p, p->rx_opcode, 0, "frag");
            rx_reset(p);
        }
        return ESP_OK;
    }
    if (p->rx_len != p->rx_total) {
        reply_error(p, p->rx_opcode, 0, "short_msg");
        rx_reset(p);
        return ESP_OK;
    }

    /* --- 5) 分发（首字节即 opcode；与分片头不一致即视为损坏）--- */
    if (p->rx_buf[0] != p->rx_opcode) {
        reply_error(p, p->rx_opcode, 0, "opcode_mismatch");
        rx_reset(p);
        return ESP_OK;
    }
    const size_t frame_len = p->rx_len;
    handle_frame(p, p->rx_buf, frame_len);
    rx_reset(p);
    return ESP_OK;
}

void ble_proto_on_disconnect(ble_proto_t *p)
{
    if (p == NULL) {
        return;
    }
    rx_reset(p);
    p->auth_pending = false;
    clear_provision_session(p);  /* 清 ECDH/配网会话状态（每会话一次性） */
    ble_auth_reset(p->cfg.auth);  /* 下一条连接必须重新握手（同时清 HMAC 会话密钥） */
}

void ble_proto_tick(ble_proto_t *p, uint32_t now_ms)
{
    if (p == NULL) {
        return;
    }
    p->now_ms = now_ms;

    if (p->rx_active && (uint32_t)(now_ms - p->rx_start_ms) > reassembly_timeout_ms(p)) {
        /* 超时：丢弃半条消息与配网会话（App 侧超时后重传/重配网）。
         * 清 ECDH 会话：超时半条消息不得继续沿用旧会话密钥；
         * 保留 provision_succeeded，避免已认证连接超时后被绕过“仅一次”约束。 */
        rx_reset(p);
        clear_provision_ecdh(p);
    }
    if (p->auth_pending && (uint32_t)(now_ms - p->auth_hello_ms) > auth_timeout_ms(p)) {
        /* 握手超时：作废 nonce（PROOF 再来会得到 auth_required）。 */
        ble_auth_reset(p->cfg.auth);
        clear_provision_ecdh(p);
        p->auth_pending = false;
    }
}

bool ble_proto_is_authenticated(const ble_proto_t *p)
{
    return p != NULL && ble_auth_is_authenticated(p->cfg.auth);
}

/* ==================================================================== */
/* 生命周期                                                              */
/* ==================================================================== */

ble_proto_t *ble_proto_create(const ble_proto_config_t *cfg)
{
    if (cfg == NULL) {
        return NULL;
    }
    ble_proto_t *p = (ble_proto_t *)calloc(1, sizeof *p);
    if (p == NULL) {
        return NULL;
    }
    p->cfg = *cfg;
    p->auth_pending = false;
    rx_reset(p);
    return p;
}

void ble_proto_destroy(ble_proto_t *p)
{
    if (p == NULL) {
        return;
    }
    /* 清掉可能残留的请求字节（证书分片可能含证书材料）。 */
    memset(p->rx_buf, 0, sizeof p->rx_buf);
    memset(p->tx_buf, 0, sizeof p->tx_buf);
    free(p);
}

/* ==================================================================== */
/* 发送分片                                                              */
/* ==================================================================== */

void ble_proto_frag_iter_init(ble_proto_frag_iter_t *it, const uint8_t *frame,
                              size_t frame_len, uint16_t att_payload)
{
    if (it == NULL) {
        return;
    }
    memset(it, 0, sizeof *it);
    it->frame = frame;
    it->frame_len = frame_len;
    if (att_payload > BLE_PROTO_FRAG_HDR_LEN) {
        it->max_frag = (uint16_t)(att_payload - BLE_PROTO_FRAG_HDR_LEN);
    } else {
        /* MTU 极小（异常对端）也至少推进 1 字节，否则发送侧会死循环。 */
        it->max_frag = 1;
    }
}

size_t ble_proto_frag_iter_next(ble_proto_frag_iter_t *it, uint8_t *out, size_t cap)
{
    if (it == NULL || out == NULL || it->frame == NULL || it->frame_len == 0 ||
        it->frame_len > 0xFFFFu) {
        return 0;
    }
    if (it->offset >= it->frame_len || cap <= BLE_PROTO_FRAG_HDR_LEN) {
        return 0;
    }

    size_t room = cap - BLE_PROTO_FRAG_HDR_LEN;
    size_t chunk = it->max_frag < room ? it->max_frag : room;
    size_t remain = it->frame_len - it->offset;
    if (chunk > remain) {
        chunk = remain;
    }

    uint8_t flags = 0;
    if (it->offset == 0) {
        flags |= BLE_PROTO_FRAG_FLAG_FIRST;
    }
    if (it->offset + chunk >= it->frame_len) {
        flags |= BLE_PROTO_FRAG_FLAG_LAST;
    }

    out[0] = BLE_PROTO_FRAG_VER;
    out[1] = it->frame[0];
    out[2] = flags;
    out[3] = it->seq;
    wr_u16le(&out[4], (uint16_t)it->offset);
    wr_u16le(&out[6], (uint16_t)it->frame_len);
    memcpy(&out[BLE_PROTO_FRAG_HDR_LEN], &it->frame[it->offset], chunk);

    it->offset = (uint16_t)(it->offset + chunk);
    it->seq = (uint8_t)(it->seq + 1u);
    return BLE_PROTO_FRAG_HDR_LEN + chunk;
}
