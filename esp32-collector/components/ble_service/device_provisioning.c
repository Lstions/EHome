/**
 * @file device_provisioning.c
 * @brief 蓝牙配网内层 TLV 解析 / 格式校验 / 逐环节候选校验 / 落盘+热生效（纯逻辑）
 */
#include "device_provisioning.h"

#include <string.h>

#include "frame_codec.h"

/* 解析/校验辅助：有界字符串长度（必须找到 NUL）。 */
static bool bounded_strlen(const char *s, size_t cap, size_t *out_len)
{
    for (size_t i = 0; i < cap; i++) {
        if (s[i] == '\0') {
            if (out_len != NULL) *out_len = i;
            return true;
        }
    }
    return false;
}

const char *device_provisioning_error_code(device_prov_error_t err)
{
    switch (err) {
    case DEVICE_PROV_OK:                    return "ok";
    case DEVICE_PROV_ERR_INVALID_PARAM:     return "invalid_param";
    case DEVICE_PROV_ERR_WIFI_AUTH_FAILED:  return "wifi_auth_failed";
    case DEVICE_PROV_ERR_WIFI_CONNECT_TIMEOUT: return "wifi_connect_timeout";
    case DEVICE_PROV_ERR_WIFI_NO_IP:        return "wifi_no_ip";
    case DEVICE_PROV_ERR_SERVER_UNREACHABLE: return "server_unreachable";
    case DEVICE_PROV_ERR_SERVER_TLS_FAILED: return "server_tls_failed";
    case DEVICE_PROV_ERR_APPLY_FAILED:      return "apply_failed";
    default:                                return "apply_failed";
    }
}

esp_err_t device_provisioning_parse_tlv(const uint8_t *tlv, size_t len,
                                        device_provisioning_request_t *out)
{
    if (tlv == NULL || out == NULL || len == 0) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof *out);

    frame_decoder_t dec;
    if (frame_decoder_init_sub(&dec, tlv, len) != FRAME_OK) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t seen = 0;
    frame_field_t f;
    frame_err_t ferr;
    while ((ferr = frame_decoder_next(&dec, &f)) == FRAME_OK) {
        const uint32_t bit = 1u << (f.field_num & 31u);
        switch (f.field_num) {
        case DEVICE_PROV_FIELD_WIFI_SSID:
            if (f.wire_type != WIRE_LENGTH_DELIMITED || (seen & bit) ||
                f.value.bytes.len == 0 ||
                f.value.bytes.len > DEVICE_PROVISIONING_SSID_MAX) {
                memset(out, 0, sizeof *out);
                return ESP_ERR_INVALID_ARG;
            }
            memcpy(out->wifi_ssid, f.value.bytes.ptr, f.value.bytes.len);
            out->wifi_ssid[f.value.bytes.len] = '\0';
            seen |= bit;
            break;

        case DEVICE_PROV_FIELD_WIFI_PASSWORD:
            if (f.wire_type != WIRE_LENGTH_DELIMITED || (seen & bit) ||
                f.value.bytes.len > DEVICE_PROVISIONING_PASSWORD_MAX) {
                memset(out, 0, sizeof *out);
                return ESP_ERR_INVALID_ARG;
            }
            if (f.value.bytes.len > 0) {
                memcpy(out->wifi_password, f.value.bytes.ptr, f.value.bytes.len);
            }
            out->wifi_password[f.value.bytes.len] = '\0';
            seen |= bit;
            break;

        case DEVICE_PROV_FIELD_LINK_HOST:
            if (f.wire_type != WIRE_LENGTH_DELIMITED || (seen & bit) ||
                f.value.bytes.len == 0 ||
                f.value.bytes.len >= LINK_CFG_HOST_MAX) {
                memset(out, 0, sizeof *out);
                return ESP_ERR_INVALID_ARG;
            }
            memcpy(out->link_host, f.value.bytes.ptr, f.value.bytes.len);
            out->link_host[f.value.bytes.len] = '\0';
            seen |= bit;
            break;

        case DEVICE_PROV_FIELD_LINK_PORT:
            if (f.wire_type != WIRE_VARINT || (seen & bit) ||
                f.value.varint == 0 || f.value.varint > 65535u) {
                memset(out, 0, sizeof *out);
                return ESP_ERR_INVALID_ARG;
            }
            out->link_port = (uint16_t)f.value.varint;
            seen |= bit;
            break;

        case DEVICE_PROV_FIELD_LINK_PSK:
            if (f.wire_type != WIRE_LENGTH_DELIMITED || (seen & bit) ||
                f.value.bytes.len != DEVICE_PROVISIONING_PSK_LEN) {
                memset(out, 0, sizeof *out);
                return ESP_ERR_INVALID_ARG;
            }
            memcpy(out->link_psk, f.value.bytes.ptr, DEVICE_PROVISIONING_PSK_LEN);
            seen |= bit;
            break;

        case DEVICE_PROV_FIELD_BLE_AUTH_KEY:
            if (f.wire_type != WIRE_LENGTH_DELIMITED || (seen & bit) ||
                f.value.bytes.len != DEVICE_PROVISIONING_BLE_KEY_LEN) {
                memset(out, 0, sizeof *out);
                return ESP_ERR_INVALID_ARG;
            }
            memcpy(out->ble_auth_key, f.value.bytes.ptr,
                   DEVICE_PROVISIONING_BLE_KEY_LEN);
            out->has_ble_auth_key = true;
            seen |= bit;
            break;

        default:
            /* 未知字段：拒绝，不静默忽略（避免未来字段被老固件半懂不懂地执行）。 */
            memset(out, 0, sizeof *out);
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (ferr != FRAME_DONE) {
        memset(out, 0, sizeof *out);
        return ESP_ERR_INVALID_ARG;
    }

    /* 字段 10..14 必填；字段 15 可选（由 validate 按未配置/已配置态判定）。 */
    const uint32_t required =
        (1u << DEVICE_PROV_FIELD_WIFI_SSID) |
        (1u << DEVICE_PROV_FIELD_WIFI_PASSWORD) |
        (1u << DEVICE_PROV_FIELD_LINK_HOST) |
        (1u << DEVICE_PROV_FIELD_LINK_PORT) |
        (1u << DEVICE_PROV_FIELD_LINK_PSK);
    if ((seen & required) != required) {
        memset(out, 0, sizeof *out);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t device_provisioning_validate(const device_provisioning_request_t *req,
                                       bool require_ble_auth_key)
{
    if (req == NULL) return ESP_ERR_INVALID_ARG;

    size_t ssid_len = 0;
    if (!bounded_strlen(req->wifi_ssid, sizeof req->wifi_ssid, &ssid_len) ||
        ssid_len == 0 || ssid_len > DEVICE_PROVISIONING_SSID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t pwd_len = 0;
    if (!bounded_strlen(req->wifi_password, sizeof req->wifi_password, &pwd_len) ||
        pwd_len > DEVICE_PROVISIONING_PASSWORD_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t host_len = 0;
    if (!bounded_strlen(req->link_host, sizeof req->link_host, &host_len) ||
        host_len == 0 || host_len >= LINK_CFG_HOST_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    link_cfg_t lc;
    memset(&lc, 0, sizeof lc);
    memcpy(lc.host, req->link_host, host_len);
    lc.host[host_len] = '\0';
    lc.port = req->link_port;
    if (!link_cfg_validate(&lc)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (require_ble_auth_key && !req->has_ble_auth_key) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

device_prov_error_t device_provisioning_validate_candidate(
    const device_provisioning_request_t *req,
    bool require_ble_auth_key,
    const char *node_id,
    const device_provisioning_probe_t *probe)
{
    if (req == NULL) {
        return DEVICE_PROV_ERR_INVALID_PARAM;
    }
    /* 环节 A：格式校验（不合法直接返回，不触碰任何外部回调/状态）。 */
    if (device_provisioning_validate(req, require_ble_auth_key) != ESP_OK) {
        return DEVICE_PROV_ERR_INVALID_PARAM;
    }
    if (probe == NULL || probe->wifi_validate == NULL || probe->server_probe == NULL ||
        node_id == NULL) {
        return DEVICE_PROV_ERR_APPLY_FAILED;
    }

    /* 环节 B：候选 WiFi 校验（失败即停，不进入探针、不写 NVS）。 */
    device_prov_error_t werr = probe->wifi_validate(probe->ctx, req->wifi_ssid,
                                                    req->wifi_password);
    if (werr != DEVICE_PROV_OK) {
        return werr;
    }

    /* 环节 C：服务器 TLS 1.3 PSK 握手探针（只握手，不发 Hello、不建 Node）。 */
    device_prov_error_t serr = probe->server_probe(probe->ctx, req->link_host,
                                                   req->link_port, req->link_psk,
                                                   node_id);
    if (serr != DEVICE_PROV_OK) {
        return serr;
    }
    return DEVICE_PROV_OK;
}

device_prov_error_t device_provisioning_apply_live(
    const device_provisioning_request_t *req,
    const device_provisioning_backend_t *backend,
    bool require_ble_auth_key,
    bool *applied, bool *reboot_required)
{
    if (applied != NULL) *applied = false;
    if (reboot_required != NULL) *reboot_required = false;
    if (req == NULL || backend == NULL || applied == NULL || reboot_required == NULL ||
        backend->wifi_save == NULL || backend->link_cfg_save == NULL ||
        backend->link_psk_store == NULL || backend->ble_auth_key_store == NULL ||
        backend->hot_apply == NULL) {
        return DEVICE_PROV_ERR_INVALID_PARAM;
    }
    if (device_provisioning_validate(req, require_ble_auth_key) != ESP_OK) {
        return DEVICE_PROV_ERR_INVALID_PARAM;
    }

    /* 顺序固定：wifi_cfg → link_cfg → link_psk → ble_auth（最后写）→ 热生效。 */
    esp_err_t err = backend->wifi_save(backend->ctx, req->wifi_ssid,
                                       req->wifi_password);
    if (err != ESP_OK) return DEVICE_PROV_ERR_APPLY_FAILED;

    link_cfg_t lc;
    memset(&lc, 0, sizeof lc);
    size_t host_len = 0;
    if (!bounded_strlen(req->link_host, sizeof req->link_host, &host_len) ||
        host_len == 0 || host_len >= LINK_CFG_HOST_MAX) {
        return DEVICE_PROV_ERR_INVALID_PARAM;
    }
    memcpy(lc.host, req->link_host, host_len);
    lc.host[host_len] = '\0';
    lc.port = req->link_port;
    err = backend->link_cfg_save(backend->ctx, &lc);
    if (err != ESP_OK) return DEVICE_PROV_ERR_APPLY_FAILED;

    err = backend->link_psk_store(backend->ctx, req->link_psk);
    if (err != ESP_OK) return DEVICE_PROV_ERR_APPLY_FAILED;

    if (req->has_ble_auth_key) {
        err = backend->ble_auth_key_store(backend->ctx, req->ble_auth_key);
        if (err != ESP_OK) return DEVICE_PROV_ERR_APPLY_FAILED;
    }

    err = backend->hot_apply(backend->ctx);
    if (err != ESP_OK) return DEVICE_PROV_ERR_APPLY_FAILED;

    *applied = true;
    /* §13：成功热生效、不重启；field11 保持兼容返回 0。 */
    *reboot_required = false;
    return DEVICE_PROV_OK;
}
