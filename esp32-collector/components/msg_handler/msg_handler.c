/**
 * @file msg_handler.c
 * @brief Message Dispatcher Core — routes incoming frames to handler modules
 *
 * This is the routing layer only. Actual message processing lives in:
 *   handler_hello.c    — Hello/HelloAck/Ping/Pong
 *   handler_config.c   — ConfigManifest/ConfigQuery/QueryResources
 *   handler_writecmd.c — WriteCmd/ScanReq/QueryReq
 *   handler_data.c     — DataReport/StatusReport/OtaProg/OtaCmd
 */

#include "msg_handler.h"
#include "msg_handler_internal.h"
#include "frame_codec.h"
#include "dispatch.h"   /* 2026-11-19：消息路由改为数据表（见文件末尾 msg_handler_process） */
#include "config_mgr.h"
#include "dma_pool.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "MSG"

/* === State === */
static dma_pool_t *s_dma_pool = NULL;
static msg_handler_uplink_send_fn s_uplink_send = NULL;

/* === Forward declarations for handler functions === */
extern void handler_hello_process_ack(frame_decoder_t *dec);
extern void handler_hello_process_ping(frame_decoder_t *dec);
extern void handler_config_process_manifest(frame_decoder_t *dec);
extern void handler_config_process_query(frame_decoder_t *dec);
extern void handler_config_process_query_resources(frame_decoder_t *dec);
extern void handler_writecmd_process(frame_decoder_t *dec);
extern void handler_writecmd_process_scan(frame_decoder_t *dec);
extern void handler_writecmd_process_query(frame_decoder_t *dec);
extern void handler_data_process_ota(frame_decoder_t *dec);

/* === DMA pool injection === */

void msg_handler_set_dma_pool(dma_pool_t *pool)
{
    s_dma_pool = pool;
}

dma_pool_t *msg_handler_get_dma_pool(void)
{
    return s_dma_pool;
}

/* === Publish === */

esp_err_t msg_handler_publish_checked(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) return ESP_ERR_INVALID_ARG;

    /* R4.4：transport 多传输仲裁已删除；上行只经组合根注入的 device_link_send。
     * 不重试、不兜底：失败如实返回调用方。 */
    msg_handler_uplink_send_fn send = s_uplink_send;
    if (send == NULL) {
        ESP_LOGW(TAG, "No uplink callback injected; dropping frame (len=%u)", (unsigned)len);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = send(data, len);
    if (ret == ESP_OK) {
        ESP_LOGD(TAG, "Sent response via uplink (%d bytes)", (int)len);
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Uplink send failed rc=0x%x (len=%u)", (unsigned)ret, (unsigned)len);
    return ret;
}

void msg_handler_publish(const uint8_t *data, size_t len)
{
    (void)msg_handler_publish_checked(data, len);
}

/* === Init / Deinit === */

void msg_handler_init(void)
{
    ESP_LOGI(TAG, "Message handler initialized");
}

void msg_handler_deinit(void)
{
    s_uplink_send = NULL;
    ESP_LOGI(TAG, "Message handler deinitialized");
}

/* === Uplink injection === */

void msg_handler_set_uplink_send(msg_handler_uplink_send_fn fn)
{
    s_uplink_send = fn;
}

/* === v2.6 crash diagnostics: injected ack callback (DIP, avoids component cycle) === */

static diag_ack_cb_t s_diag_ack_cb = NULL;

void msg_handler_set_diag_ack_cb(diag_ack_cb_t cb)
{
    s_diag_ack_cb = cb;
}

diag_ack_cb_t msg_handler_get_diag_ack_cb(void)
{
    return s_diag_ack_cb;
}

/* === Message dispatch ===
 *
 * 2026-11-19：路由从 switch 改为 dispatch 组件的**数据表**（设计 §2.5 / P4）。
 * 新增消息类型 = 表里加一行；"有哪些类型"只有本文件这一处定义。
 *
 * 集成边界：帧定界/解析仍由 frame 组件完成（frame_decoder_init），
 * 各 handler 消费的是 frame_decoder_t ⇒ dispatch 的 ctx 就是它的地址。
 * 适配函数因此忽略 payload/len —— 这两个形参属于 dispatch 的通用契约
 * （给"已由 wire 定界的 payload"用），本集成点不需要；不要为了它改组件契约。
 */
#define MSG_ROUTE(name_, handler_)                                           \
    static disp_result_t route_##name_(void *ctx, uint8_t type,             \
                                       const uint8_t *payload, size_t len)   \
    {                                                                        \
        (void)type;                                                          \
        (void)payload;                                                       \
        (void)len;                                                           \
        handler_((frame_decoder_t *)ctx);                                    \
        return DISP_OK;                                                      \
    }

MSG_ROUTE(device_op, handler_device_op_process)
MSG_ROUTE(config_manifest, handler_config_process_manifest)
MSG_ROUTE(write_cmd, handler_writecmd_process)
MSG_ROUTE(ping, handler_hello_process_ping)
MSG_ROUTE(ota_cmd, handler_data_process_ota)
MSG_ROUTE(scan_req, handler_writecmd_process_scan)
MSG_ROUTE(query_req, handler_writecmd_process_query)
MSG_ROUTE(config_query, handler_config_process_query)
MSG_ROUTE(channel_cmd_v2, handler_channel_cmd_v2_process)
MSG_ROUTE(hello_ack, handler_hello_process_ack)
MSG_ROUTE(query_resources, handler_config_process_query_resources)
MSG_ROUTE(periph_cmd, handler_periph_process)
MSG_ROUTE(diag_ack, handler_diag_process_ack)

#undef MSG_ROUTE

static const disp_route_t s_msg_routes[] = {
    { MSG_DEVICE_OP,       route_device_op,       "device_op"       },
    { MSG_CONFIG_MFST,     route_config_manifest, "config_manifest" },
    { MSG_WRITE_CMD,       route_write_cmd,       "write_cmd"       },
    { MSG_PING,            route_ping,            "ping"            },
    { MSG_OTA_CMD,         route_ota_cmd,         "ota_cmd"         },
    { MSG_SCAN_REQ,        route_scan_req,        "scan_req"        },
    { MSG_QUERY_REQ,       route_query_req,       "query_req"       },
    { MSG_CONFIG_QUERY,    route_config_query,    "config_query"    },
    { MSG_CHANNEL_CMD_V2,  route_channel_cmd_v2,  "channel_cmd_v2"  },
    { MSG_HELLO_ACK,       route_hello_ack,       "hello_ack"       },
    { MSG_QUERY_RESOURCES, route_query_resources, "query_resources" },
    { MSG_PERIPH_CMD,      route_periph_cmd,      "periph_cmd"      },
    { MSG_DIAG_ACK,        route_diag_ack,        "diag_ack"        },
};

/* 条数是**手写**的：新增一种消息却忘了加行，编译期就红（而不是静默进 default）。 */
_Static_assert(sizeof(s_msg_routes) / sizeof(s_msg_routes[0]) == 13,
               "路由表必须覆盖 msg_handler 认识的每一种消息（新增类型请同时加行）");

void msg_handler_process(const uint8_t *data, size_t len)
{
    if (len < 1) {
        ESP_LOGW(TAG, "Empty frame");
        return;
    }

    uint8_t msg_type = data[0];
    frame_decoder_t dec;
    frame_err_t err = frame_decoder_init(&dec, data, len);
    if (err != FRAME_OK) {
        ESP_LOGE(TAG, "Decoder init failed: %d", err);
        return;
    }

    ESP_LOGI(TAG, "Received message type=0x%02X, len=%zu", msg_type, len);

    disp_result_t routed = dispatch_frame(s_msg_routes,
                                          sizeof(s_msg_routes) / sizeof(s_msg_routes[0]),
                                          msg_type, data, len, &dec);
    if (routed == DISP_UNKNOWN_TYPE) {
        /* 与旧 switch 的 default 同语义：未知类型必须可见地失败，不静默 */
        ESP_LOGW(TAG, "Unknown message type: 0x%02X", msg_type);
    } else if (routed != DISP_OK) {
        ESP_LOGE(TAG, "Dispatch failed for type=0x%02X (%s)", msg_type,
                 disp_result_name(routed));
    }
}
