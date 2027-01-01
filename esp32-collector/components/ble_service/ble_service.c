/**
 * @file ble_service.c
 * @brief Merged BLE service (R4.3): NimBLE peripheral/GATT/advertising + worker +
 *        protocol/auth/provisioning pure logic + fixed TX response pool.
 *
 * 线程模型（方案 docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md §6.7）：
 *  - GATT 写回调（host 任务）只把分片拷进 ble_worker 队列并立即返回，让 ATT
 *    Write Response 尽快发出；
 *  - 所有 ble_proto_* 运行时操作只在 ble_worker 任务执行（命令处理/鉴权/重组）；
 *  - worker 的响应帧入 TX 队列，并通过 ble_npl_event 投递到 NimBLE host 事件
 *    队列（ble_hs_evq_get()）：host 任务在写响应之后按当前 MTU 分片 Notify；
 *  - Notify 返回 ENOMEM/EBUSY 时保留未发分片，用 ble_npl_callout 稍后在 host
 *    任务内重试；断连/连接代号变化立即丢弃旧响应；
 *  - 连接代号（generation）由 host 任务维护并随 worker 事件传递，避免旧连接
 *    的响应串到新连接。
 *
 * 其余设计约束（方案 v0.2 §6.2/§6.5）：
 *  - 仅 Peripheral + Broadcaster、单连接；仅用 GATT client 的 MTU exchange
 *    过程（开启 CONFIG_BT_NIMBLE_GATT_CLIENT，其 Kconfig 依赖 ROLE_CENTRAL；
 *    不发起 Central 连接/扫描，OBSERVER 保持关闭）；
 *  - 无连接时广播（默认 100~150 ms），连接后停止、断开/失败立即恢复；
 *  - 管理命令走 RX(0x0003) 写入 → worker → ble_proto → TX → Notify(0x0004)；
 *  - 每个 ATT Notify 有效载荷 ≤ MTU-3，由 ble_proto_frag_iter_* 统一切片
 *    （20 B MTU 也能工作：8 B 分片头 + 12 B 数据）；
 *  - 所有业务/密钥/链路/证书/重启/恢复出厂动作都经 ble_proto_ops_t 注入，
 *    本文件不 include link_cfg/wifi_mgr/device_link/factory_reset；
 *  - 不做 SMP 配对/绑定：鉴权在 ble_proto + ble_auth 层完成（方案 §10.2）。
 */

#include "ble_mgr.h"
#include "ble_worker.h"
#include "ble_service.h"
#include "tx_pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#ifndef CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS
#define CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS 100
#endif
#ifndef CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS
#define CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS 150
#endif
#ifndef CONFIG_EHOME_BLE_MGR_PREFERRED_MTU
#define CONFIG_EHOME_BLE_MGR_PREFERRED_MTU 256
#endif
#ifndef CONFIG_EHOME_BLE_MGR_DEVICE_NAME_PREFIX
#define CONFIG_EHOME_BLE_MGR_DEVICE_NAME_PREFIX "EHome-"
#endif
#ifndef CONFIG_EHOME_BLE_TX_POOL_SLOTS
#define CONFIG_EHOME_BLE_TX_POOL_SLOTS 3
#endif

/* Fixed TX response pool: slots configured by Kconfig (default 3, range 2..8).
 * Pool memory is allocated once from internal heap at init (not .bss) and freed
 * on release; the TX queue stores slot indices only. */
#define BLE_SERVICE_TX_POOL_SLOTS ((uint8_t)CONFIG_EHOME_BLE_TX_POOL_SLOTS)
_Static_assert(CONFIG_EHOME_BLE_TX_POOL_SLOTS >= 2 && CONFIG_EHOME_BLE_TX_POOL_SLOTS <= 8,
               "CONFIG_EHOME_BLE_TX_POOL_SLOTS must be in range 2..8");
_Static_assert(BLE_TX_POOL_DATA_MAX == BLE_PROTO_MAX_TX,
               "tx pool slot data capacity must equal BLE_PROTO_MAX_TX");

/* Notify ENOMEM/EBUSY 重试：间隔与上限（超过后丢弃剩余分片并记录）。 */
#define BLE_MGR_TX_RETRY_DELAY_MS 20u
#define BLE_MGR_TX_MAX_RETRIES    50u

#define BLE_MGR_TAG "ble_mgr"

/* node_id 上限（与 app_state NODE_ID_MAX_LEN 对齐，含 NUL 33）。 */
#define BLE_MGR_NODE_ID_MAX 32u
/* "EHome-" + 32 + NUL = 39，留余量。 */
#define BLE_MGR_NAME_MAX 48u
/* 首选 MTU 上限（用于分片缓冲；与 Kconfig 256 对齐）。 */
#define BLE_MGR_MAX_MTU 256u
/* 最小 ATT MTU（BLE 规范默认 23）。 */
#define BLE_MGR_MIN_MTU 23u

#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED && \
    defined(CONFIG_BT_NIMBLE_ROLE_PERIPHERAL) && CONFIG_BT_NIMBLE_ROLE_PERIPHERAL && \
    defined(CONFIG_BT_NIMBLE_ROLE_BROADCASTER) && CONFIG_BT_NIMBLE_ROLE_BROADCASTER && \
    defined(CONFIG_BT_NIMBLE_GATT_SERVER) && CONFIG_BT_NIMBLE_GATT_SERVER

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nimble/nimble_npl.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_uuid.h"
#include "host/ble_gatt.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

/* NimBLE 的私有/无公共头声明函数（官方示例同样手动前置声明）。 */
void ble_store_config_init(void);
struct ble_npl_eventq *ble_hs_evq_get(void);

/* ==================================================================== */
/* GATT UUID（方案 §6.2 固定值）                                         */
/* ==================================================================== */

/* e0a00001-7b5a-4c4e-9a00-000000000001（NimBLE 128 位 UUID 按小端字节序） */
static const ble_uuid128_t s_uuid_svc =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9a,
                     0x4e, 0x4c, 0x5a, 0x7b, 0x01, 0x00, 0xa0, 0xe0);
static const ble_uuid128_t s_uuid_read =
    BLE_UUID128_INIT(0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9a,
                     0x4e, 0x4c, 0x5a, 0x7b, 0x02, 0x00, 0xa0, 0xe0);
static const ble_uuid128_t s_uuid_rx =
    BLE_UUID128_INIT(0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9a,
                     0x4e, 0x4c, 0x5a, 0x7b, 0x03, 0x00, 0xa0, 0xe0);
static const ble_uuid128_t s_uuid_notify =
    BLE_UUID128_INIT(0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9a,
                     0x4e, 0x4c, 0x5a, 0x7b, 0x04, 0x00, 0xa0, 0xe0);
static const ble_uuid128_t s_uuid_bulk =
    BLE_UUID128_INIT(0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9a,
                     0x4e, 0x4c, 0x5a, 0x7b, 0x05, 0x00, 0xa0, 0xe0);

/** Read(0x0002) 返回的静态描述（不含动态数据；动态信息走 GET_INFO/GET_STATUS）。 */
static const char s_info_text[] = "EHome BLE local management v1";

/* ==================================================================== */
/* 运行期状态                                                            */
/* ==================================================================== */

static ble_proto_t *s_proto;
static ble_auth_t *s_owned_auth;   /* 本组件创建的 ble_auth_simple（需释放） */
static bool s_inited;
static bool s_started;

static char s_gap_name[BLE_MGR_NAME_MAX];   /* 完整设备名（GAP） */
static char s_adv_name[BLE_MGR_NAME_MAX];   /* 广播名（超长时截断） */
static uint8_t s_own_addr_type;
static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_mtu = BLE_MGR_MIN_MTU;
static bool s_notify_subscribed;

/* 连接代号：host 任务在连接建立/断开时递增；随 worker 事件传递并写入 TX 帧。 */
static uint32_t s_conn_generation;
static uint32_t s_generation_seq;

/* 特征值句柄（注册时由 NimBLE 填入；用于 Notify 与订阅跟踪） */
static uint16_t s_read_val_handle;
static uint16_t s_rx_val_handle;
static uint16_t s_notify_val_handle;
static uint16_t s_bulk_val_handle;

/* 注入回调（不依赖 ble_ota / main）：BULK 数据流与连接生命周期。 */
static void (*s_bulk_write)(void *, const uint8_t *, size_t);
static void *s_bulk_write_ctx;
static void (*s_link_state_cb)(void *, bool);
static void *s_link_state_ctx;

static void ble_mgr_notify_link(bool connected)
{
    if (s_link_state_cb != NULL) {
        s_link_state_cb(s_link_state_ctx, connected);
    }
}

/* ==================================================================== */
/* 响应 TX：worker 取固定槽入队 → host 事件队列 → host 按 MTU 分片 Notify */
/* ==================================================================== */

/* Pool lock: worker (acquire) and NimBLE host (release) run on different tasks;
 * the pure tx_pool module calls these callbacks around slot bitmap updates. */
static portMUX_TYPE s_tx_pool_mux = portMUX_INITIALIZER_UNLOCKED;

static void ble_mgr_tx_pool_lock(void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_tx_pool_mux);
}

static void ble_mgr_tx_pool_unlock(void *ctx)
{
    (void)ctx;
    portEXIT_CRITICAL(&s_tx_pool_mux);
}

static QueueHandle_t s_tx_q;                  /* 元素：uint8_t 固定池槽索引 */
static struct ble_npl_event s_tx_event;       /* host 事件队列里的 TX 唤醒事件 */
static struct ble_npl_callout s_tx_retry_co;  /* ENOMEM/EBUSY 重试 callout */
static bool s_tx_event_inited;
static bool s_tx_retry_inited;
static uint8_t *s_tx_pool_mem;                /* 一次性内部堆分配（非 .bss） */
static ble_tx_pool_t *s_tx_pool;
static uint8_t s_tx_active_idx = BLE_TX_POOL_INVALID_IDX;
static ble_tx_slot_t *s_tx_active;            /* 正在发送的响应槽 */
static ble_proto_frag_iter_t s_tx_iter;       /* 当前响应帧的分片迭代器 */
static uint16_t s_tx_retry_count;

/* Queue/host-handshake state for the TX fixed pool:
 * - s_tx_q_lock serializes s_tx_q enqueue/dequeue/rollback + per-slot state, so
 *   the worker can safely roll back an index when host event delivery fails
 *   without racing the NimBLE host task's dequeue (which marks DEQUEUED).
 * - s_tx_slot_token distinguishes a reused slot after disconnect/drop_all from
 *   the frame that originally queued idx (prevents rolling back a newer frame).
 * - ble_npl_eventq_put() is void in IDF 6.1.1 (nimble_npl.h), and the FreeRTOS
 *   port silently drops the event when its eventq is full; s_tx_wake_seq lets
 *   emit detect whether the host callback actually ran for this wake. */
#define BLE_TX_SLOT_STATE_FREE 0u
#define BLE_TX_SLOT_STATE_QUEUED 1u
#define BLE_TX_SLOT_STATE_DEQUEUED 2u
static SemaphoreHandle_t s_tx_q_lock;
static uint8_t s_tx_slot_state[BLE_TX_POOL_MAX_SLOTS];
static uint32_t s_tx_slot_token[BLE_TX_POOL_MAX_SLOTS];
static uint32_t s_tx_token_seq;
static volatile uint32_t s_tx_wake_seq;
static uint32_t s_tx_eventq_fail_count;

static int ble_mgr_gap_event(struct ble_gap_event *event, void *arg);
static void ble_mgr_tx_process(void);

static uint16_t ble_mgr_att_payload(void)
{
    uint16_t att_payload = (s_mtu > 3u) ? (uint16_t)(s_mtu - 3u) : 20u;
    if (att_payload > BLE_MGR_MAX_MTU - 3u) {
        att_payload = (uint16_t)(BLE_MGR_MAX_MTU - 3u);
    }
    return att_payload;
}

static bool ble_mgr_tx_frame_valid(const ble_tx_slot_t *f)
{
    return f != NULL && s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
           s_conn_generation != 0 && f->generation == s_conn_generation &&
           f->conn_handle == s_conn_handle;
}

static void ble_mgr_tx_q_take(void)
{
    if (s_tx_q_lock != NULL) {
        (void)xSemaphoreTake(s_tx_q_lock, portMAX_DELAY);
    }
}

static void ble_mgr_tx_q_give(void)
{
    if (s_tx_q_lock != NULL) {
        (void)xSemaphoreGive(s_tx_q_lock);
    }
}

static void ble_mgr_tx_slot_state_clear(uint8_t idx)
{
    if (idx >= BLE_TX_POOL_MAX_SLOTS) {
        return;
    }
    ble_mgr_tx_q_take();
    s_tx_slot_state[idx] = BLE_TX_SLOT_STATE_FREE;
    s_tx_slot_token[idx] = 0u;
    ble_mgr_tx_q_give();
}

static bool ble_mgr_tx_dequeue(uint8_t *out_idx)
{
    bool got = false;
    ble_mgr_tx_q_take();
    if (s_tx_q != NULL && out_idx != NULL &&
        xQueueReceive(s_tx_q, out_idx, 0) == pdTRUE) {
        if (*out_idx < BLE_TX_POOL_MAX_SLOTS) {
            s_tx_slot_state[*out_idx] = BLE_TX_SLOT_STATE_DEQUEUED;
        }
        got = true;
    }
    ble_mgr_tx_q_give();
    return got;
}

static void ble_mgr_tx_free_active(void)
{
    if (s_tx_active != NULL) {
        ble_mgr_tx_slot_state_clear(s_tx_active_idx);
        if (s_tx_pool != NULL && s_tx_active_idx != BLE_TX_POOL_INVALID_IDX) {
            if (!ble_tx_pool_release(s_tx_pool, s_tx_active_idx)) {
                ESP_LOGW(BLE_MGR_TAG, "tx slot release rejected (idx=%u)",
                         (unsigned)s_tx_active_idx);
            }
        }
        s_tx_active = NULL;
        s_tx_active_idx = BLE_TX_POOL_INVALID_IDX;
    }
    s_tx_retry_count = 0;
}

static void ble_mgr_tx_drop_active(const char *why)
{
    if (s_tx_active != NULL) {
        ESP_LOGW(BLE_MGR_TAG,
                 "drop response op=0x%02x len=%u gen=%u handle=%u: %s",
                 s_tx_active->len > 0 ? s_tx_active->data[0] : 0,
                 (unsigned)s_tx_active->len, (unsigned)s_tx_active->generation,
                 (unsigned)s_tx_active->conn_handle, why);
        ble_mgr_tx_free_active();
        return;
    }
    s_tx_retry_count = 0;
}

static void ble_mgr_tx_drop_all(const char *why)
{
    if (s_tx_retry_inited) {
        ble_npl_callout_stop(&s_tx_retry_co);
    }
    ble_mgr_tx_drop_active(why);
    if (s_tx_q != NULL) {
        uint8_t drained[BLE_TX_POOL_MAX_SLOTS];
        unsigned dropped = 0;
        ble_mgr_tx_q_take();
        while (dropped < BLE_TX_POOL_MAX_SLOTS && s_tx_q != NULL) {
            uint8_t idx = BLE_TX_POOL_INVALID_IDX;
            if (xQueueReceive(s_tx_q, &idx, 0) != pdTRUE) {
                break;
            }
            if (idx == BLE_TX_POOL_INVALID_IDX || idx >= BLE_TX_POOL_MAX_SLOTS) {
                ESP_LOGW(BLE_MGR_TAG, "drop queued response: invalid tx slot idx=%u",
                         (unsigned)idx);
                continue;
            }
            s_tx_slot_state[idx] = BLE_TX_SLOT_STATE_FREE;
            s_tx_slot_token[idx] = 0u;
            drained[dropped++] = idx;
        }
        ble_mgr_tx_q_give();
        for (unsigned i = 0; i < dropped; i++) {
            if (s_tx_pool != NULL && !ble_tx_pool_release(s_tx_pool, drained[i])) {
                ESP_LOGW(BLE_MGR_TAG, "drop queued response: bad tx slot idx=%u",
                         (unsigned)drained[i]);
            }
        }
        if (dropped > 0) {
            ESP_LOGW(BLE_MGR_TAG, "dropped %u queued response(s): %s", dropped, why);
        }
    }
}

/**
 * @brief 在 host 任务内发送当前响应帧的剩余分片；队列为空则返回。
 *
 * 调用上下文：NimBLE host 事件队列里的 s_tx_event 回调，或 s_tx_retry_co 触发后
 * 再次投递的同一事件。ble_gatts_notify_custom 只在这里调用。
 */
static void ble_mgr_tx_process(void)
{
    for (;;) {
        if (s_tx_active == NULL) {
            uint8_t idx = BLE_TX_POOL_INVALID_IDX;
            if (s_tx_q == NULL || !ble_mgr_tx_dequeue(&idx) ||
                idx == BLE_TX_POOL_INVALID_IDX) {
                break;
            }
            ble_tx_slot_t *f = (s_tx_pool != NULL) ? ble_tx_pool_slot(s_tx_pool, idx) : NULL;
            if (f == NULL) {
                ESP_LOGW(BLE_MGR_TAG, "drop queued response: invalid tx slot idx=%u",
                         (unsigned)idx);
                ble_mgr_tx_slot_state_clear(idx);
                continue;
            }
            if (!ble_mgr_tx_frame_valid(f)) {
                ESP_LOGW(BLE_MGR_TAG,
                         "drop queued response op=0x%02x len=%u gen=%u handle=%u "
                         "(active gen=%u handle=%u)",
                         f->len > 0 ? f->data[0] : 0, (unsigned)f->len,
                         (unsigned)f->generation, (unsigned)f->conn_handle,
                         (unsigned)s_conn_generation, (unsigned)s_conn_handle);
                ble_mgr_tx_slot_state_clear(idx);
                (void)ble_tx_pool_release(s_tx_pool, idx);
                continue;
            }
            if (!s_notify_subscribed || s_notify_val_handle == 0) {
                ESP_LOGW(BLE_MGR_TAG,
                         "drop response op=0x%02x len=%u gen=%u: notify not subscribed",
                         f->len > 0 ? f->data[0] : 0, (unsigned)f->len,
                         (unsigned)f->generation);
                ble_mgr_tx_slot_state_clear(idx);
                (void)ble_tx_pool_release(s_tx_pool, idx);
                continue;
            }
            s_tx_active = f;
            s_tx_active_idx = idx;
            ble_proto_frag_iter_init(&s_tx_iter, f->data, f->len,
                                     ble_mgr_att_payload());
            s_tx_retry_count = 0;
        }

        if (!ble_mgr_tx_frame_valid(s_tx_active)) {
            ble_mgr_tx_drop_active("connection/generation changed");
            continue;
        }
        if (!s_notify_subscribed || s_notify_val_handle == 0) {
            ble_mgr_tx_drop_active("notify not subscribed");
            continue;
        }

        /* MTU 可能在发送过程中更新：只调整剩余分片大小，保持 offset/seq。 */
        uint16_t att_payload = ble_mgr_att_payload();
        uint16_t max_frag = (att_payload > BLE_PROTO_FRAG_HDR_LEN)
                                ? (uint16_t)(att_payload - BLE_PROTO_FRAG_HDR_LEN)
                                : 1u;
        if (s_tx_iter.max_frag != max_frag) {
            s_tx_iter.max_frag = max_frag;
        }

        uint8_t frag[BLE_PROTO_FRAG_HDR_LEN + BLE_MGR_MAX_MTU];
        ble_proto_frag_iter_t saved = s_tx_iter;
        size_t n = ble_proto_frag_iter_next(&s_tx_iter, frag, sizeof frag);
        if (n == 0) {
            ESP_LOGD(BLE_MGR_TAG, "response op=0x%02x gen=%u sent",
                     s_tx_active->len > 0 ? s_tx_active->data[0] : 0,
                     (unsigned)s_tx_active->generation);
            ble_mgr_tx_free_active();
            continue;
        }

        struct os_mbuf *om = ble_hs_mbuf_from_flat(frag, (uint16_t)n);
        int rc;
        if (om == NULL) {
            rc = BLE_HS_ENOMEM;
        } else {
            /* notify_custom 无论成败都消费 om，不要再 free。 */
            rc = ble_gatts_notify_custom(s_conn_handle, s_notify_val_handle, om);
        }

        if (rc == 0) {
            if (s_tx_retry_count != 0) {
                ESP_LOGI(BLE_MGR_TAG,
                         "notify recovered after %u retries (op=0x%02x gen=%u)",
                         (unsigned)s_tx_retry_count,
                         s_tx_active->len > 0 ? s_tx_active->data[0] : 0,
                         (unsigned)s_tx_active->generation);
                s_tx_retry_count = 0;
            }
            continue;
        }

        /* 本次分片未发出：回退迭代器，稍后重试或丢弃。 */
        s_tx_iter = saved;
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) {
            if (s_tx_retry_count >= BLE_MGR_TX_MAX_RETRIES) {
                ESP_LOGW(BLE_MGR_TAG,
                         "notify drop: retries exhausted (%u) after rc=%d "
                         "(op=0x%02x gen=%u)",
                         (unsigned)s_tx_retry_count, rc,
                         s_tx_active->len > 0 ? s_tx_active->data[0] : 0,
                         (unsigned)s_tx_active->generation);
                ble_mgr_tx_drop_active("notify retry limit reached");
                continue;
            }
            s_tx_retry_count++;
            ESP_LOGW(BLE_MGR_TAG,
                     "notify busy rc=%d: retry %u/%u in %u ms "
                     "(op=0x%02x gen=%u offset=%u)",
                     rc, (unsigned)s_tx_retry_count,
                     (unsigned)BLE_MGR_TX_MAX_RETRIES,
                     (unsigned)BLE_MGR_TX_RETRY_DELAY_MS,
                     s_tx_active->len > 0 ? s_tx_active->data[0] : 0,
                     (unsigned)s_tx_active->generation, (unsigned)saved.offset);
            if (!s_tx_retry_inited ||
                ble_npl_callout_reset(&s_tx_retry_co,
                                      ble_npl_time_ms_to_ticks32(
                                          BLE_MGR_TX_RETRY_DELAY_MS)) != 0) {
                ESP_LOGE(BLE_MGR_TAG, "notify retry timer failed; drop response");
                ble_mgr_tx_drop_active("retry timer reset failed");
                continue;
            }
            return;  /* 稍后由 callout 在 host 事件队列里再次触发 process */
        }
        ESP_LOGW(BLE_MGR_TAG,
                 "notify failed rc=%d (op=0x%02x gen=%u frag_len=%u); drop remaining",
                 rc, s_tx_active->len > 0 ? s_tx_active->data[0] : 0,
                 (unsigned)s_tx_active->generation, (unsigned)n);
        ble_mgr_tx_drop_active("notify failed");
    }
}

static void ble_mgr_tx_event_cb(struct ble_npl_event *ev)
{
    (void)ev;
    s_tx_wake_seq++;  /* lets emit tell a delivered wake from a dropped event */
    ble_mgr_tx_process();
}

static void ble_mgr_tx_retry_cb(struct ble_npl_event *ev)
{
    (void)ev;
    ble_mgr_tx_process();
}

/**
 * @brief Wake the NimBLE host task to drain s_tx_q; return false if the event
 *        was definitely dropped.
 *
 * IDF 6.1.1 declares ble_npl_eventq_put() as void; the FreeRTOS port logs and
 * drops the event when its queue is full. Detect that via ble_npl_event_is_queued()
 * plus the host callback sequence number; give the host one tick if the event may
 * have been consumed right before the check.
 */
static bool ble_mgr_tx_post_host_event(struct ble_npl_eventq *evq)
{
    if (ble_npl_event_is_queued(&s_tx_event)) {
        return true;  /* an earlier wake is pending and will drain the queue */
    }
    const uint32_t wake_before = s_tx_wake_seq;
    ble_npl_eventq_put(evq, &s_tx_event);
    if (ble_npl_event_is_queued(&s_tx_event) || s_tx_wake_seq != wake_before) {
        return true;
    }
    vTaskDelay(1);
    if (ble_npl_event_is_queued(&s_tx_event) || s_tx_wake_seq != wake_before) {
        return true;
    }
    return false;
}

/**
 * @brief ble_proto 响应回调（在 worker 任务内执行）：拷入 TX 队列并唤醒 host。
 *
 * ble_proto 的 tx_buf 会被下一条响应复用，所以必须同步拷贝走；Notify 不在这里
 * 调用（host 任务稍后按 MTU 分片发送，保证在 ATT 写响应之后）。
 */
static void ble_mgr_emit(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    if (frame == NULL || len == 0 || len > 0xFFFFu) {
        return;
    }
    if (len > BLE_TX_POOL_DATA_MAX) {
        ESP_LOGW(BLE_MGR_TAG,
                 "drop response op=0x%02x len=%u: exceeds tx slot capacity %u",
                 frame[0], (unsigned)len, (unsigned)BLE_TX_POOL_DATA_MAX);
        return;
    }
    uint32_t gen = ble_worker_active_generation();
    uint16_t handle = ble_worker_active_conn_handle();
    if (gen == 0 || handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(BLE_MGR_TAG,
                 "drop response op=0x%02x len=%u: no active worker connection",
                 frame[0], (unsigned)len);
        return;
    }
    if (s_tx_q == NULL || !s_tx_event_inited || s_tx_pool == NULL) {
        ESP_LOGE(BLE_MGR_TAG, "drop response op=0x%02x: tx path not initialized",
                 frame[0]);
        return;
    }
    struct ble_npl_eventq *evq = ble_hs_evq_get();
    if (evq == NULL) {
        ESP_LOGE(BLE_MGR_TAG,
                 "drop response op=0x%02x: host eventq unavailable", frame[0]);
        return;
    }
    uint8_t idx = BLE_TX_POOL_INVALID_IDX;
    ble_tx_slot_t *f = ble_tx_pool_acquire(s_tx_pool, &idx);
    if (f == NULL) {
        ble_tx_pool_stats_t st;
        ble_tx_pool_get_stats(s_tx_pool, &st);
        ESP_LOGW(BLE_MGR_TAG,
                 "drop response op=0x%02x len=%u: tx pool full (slots=%u full_drops=%u)",
                 frame[0], (unsigned)len, (unsigned)BLE_SERVICE_TX_POOL_SLOTS,
                 (unsigned)st.full_drops);
        return;
    }
    f->generation = gen;
    f->conn_handle = handle;
    f->len = (uint16_t)len;
    memcpy(f->data, frame, len);
    ble_mgr_tx_q_take();
    if (s_tx_q == NULL) {
        ble_mgr_tx_q_give();
        ESP_LOGE(BLE_MGR_TAG, "drop response op=0x%02x: tx queue unavailable", frame[0]);
        (void)ble_tx_pool_release(s_tx_pool, idx);
        return;
    }
    s_tx_token_seq++;
    if (s_tx_token_seq == 0u) {
        s_tx_token_seq = 1u;
    }
    const uint32_t token = s_tx_token_seq;
    s_tx_slot_token[idx] = token;
    s_tx_slot_state[idx] = BLE_TX_SLOT_STATE_QUEUED;
    if (xQueueSend(s_tx_q, &idx, 0) != pdTRUE) {
        s_tx_slot_state[idx] = BLE_TX_SLOT_STATE_FREE;
        s_tx_slot_token[idx] = 0u;
        ble_mgr_tx_q_give();
        ESP_LOGW(BLE_MGR_TAG,
                 "tx queue full: drop response op=0x%02x len=%u gen=%u (worker)",
                 frame[0], (unsigned)len, (unsigned)gen);
        (void)ble_tx_pool_release(s_tx_pool, idx);
        return;
    }
    ble_mgr_tx_q_give();
    if (!ble_mgr_tx_post_host_event(evq)) {
        /* Eventq put failed: roll back the queued slot unless the host has
         * already dequeued this exact frame (state/token protected by s_tx_q_lock;
         * a disconnect/drop_all + slot reuse changes state/token, so we never
         * touch or release a newer frame). */
        bool rolled_back = false;
        ble_mgr_tx_q_take();
        if (s_tx_slot_state[idx] == BLE_TX_SLOT_STATE_QUEUED &&
            s_tx_slot_token[idx] == token) {
            uint8_t keep[BLE_TX_POOL_MAX_SLOTS];
            size_t keep_n = 0;
            bool removed = false;
            while (s_tx_q != NULL) {
                uint8_t got = BLE_TX_POOL_INVALID_IDX;
                if (xQueueReceive(s_tx_q, &got, 0) != pdTRUE) {
                    break;
                }
                if (!removed && got == idx) {
                    removed = true;
                    continue;
                }
                if (keep_n < (sizeof keep / sizeof keep[0])) {
                    keep[keep_n++] = got;
                } else {
                    ESP_LOGE(BLE_MGR_TAG, "tx rollback queue overflow (idx=%u)", (unsigned)got);
                }
            }
            for (size_t i = 0; i < keep_n; i++) {
                if (xQueueSend(s_tx_q, &keep[i], 0) != pdTRUE) {
                    ESP_LOGE(BLE_MGR_TAG, "tx rollback re-enqueue failed (idx=%u)",
                             (unsigned)keep[i]);
                }
            }
            if (!removed) {
                ESP_LOGW(BLE_MGR_TAG, "tx rollback: slot idx=%u not found in queue",
                         (unsigned)idx);
            }
            s_tx_slot_state[idx] = BLE_TX_SLOT_STATE_FREE;
            s_tx_slot_token[idx] = 0u;
            rolled_back = true;
        }
        ble_mgr_tx_q_give();
        s_tx_eventq_fail_count++;
        if (rolled_back) {
            ESP_LOGW(BLE_MGR_TAG,
                     "drop response op=0x%02x len=%u gen=%u: host eventq put failed; "
                     "slot %u returned (fail=%u)",
                     frame[0], (unsigned)len, (unsigned)gen, (unsigned)idx,
                     (unsigned)s_tx_eventq_fail_count);
            (void)ble_tx_pool_release(s_tx_pool, idx);
        } else {
            ESP_LOGW(BLE_MGR_TAG,
                     "host eventq put failed but slot %u already dequeued; "
                     "leaving delivery to host (fail=%u)",
                     (unsigned)idx, (unsigned)s_tx_eventq_fail_count);
        }
        return;
    }
}

/* ==================================================================== */
/* GATT 访问回调                                                         */
/* ==================================================================== */

static bool uuid_is(const ble_uuid_t *a, const ble_uuid128_t *b)
{
    return a != NULL && ble_uuid_cmp(a, &b->u) == 0;
}

/* RX 写入（分片协议）：只入队并立即返回（GATT 回调不执行 ble_proto_*）。 */
static int ble_mgr_handle_write(uint16_t conn_handle, struct ble_gatt_access_ctxt *ctxt)
{
    uint16_t pkt_len = OS_MBUF_PKTLEN(ctxt->om);
    if (pkt_len == 0 || pkt_len > BLE_MGR_MAX_WRITE) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (conn_handle != s_conn_handle) {
        ESP_LOGW(BLE_MGR_TAG, "write on stale handle=%u (active=%u)",
                 (unsigned)conn_handle, (unsigned)s_conn_handle);
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint8_t buf[BLE_MGR_MAX_WRITE];
    uint16_t len = 0;
    int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &len);
    if (rc != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    /* 只做 memcpy + 非阻塞入队：ATT Write Response 由 host 任务在本回调返回后发出；
     * 业务处理与响应 Notify 都在其后（worker → host 事件队列）。 */
    if (!ble_worker_post_fragment(buf, len)) {
        ESP_LOGW(BLE_MGR_TAG,
                 "worker queue full: reject write len=%u conn_handle=%u",
                 (unsigned)len, (unsigned)conn_handle);
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

/* BULK(0x0005) 写入（Write Without Response）：只允许已鉴权当前连接；
 * 只拷入注入回调（ble_ota_push）非阻塞入队，不经过 ble_proto 分片。 */
static int ble_mgr_handle_bulk_write(uint16_t conn_handle,
                                     struct ble_gatt_access_ctxt *ctxt)
{
    const uint16_t pkt_len = OS_MBUF_PKTLEN(ctxt->om);
    if (pkt_len == 0 || pkt_len > BLE_MGR_MAX_WRITE) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (conn_handle != s_conn_handle) {
        ESP_LOGW(BLE_MGR_TAG, "bulk write on stale handle=%u (active=%u)",
                 (unsigned)conn_handle, (unsigned)s_conn_handle);
        return 0;
    }
    if (s_bulk_write == NULL) {
        return 0;
    }
    /* 只允许已鉴权当前连接：未鉴权时静默丢弃（写无响应，不改会话状态）。 */
    if (s_proto == NULL || !ble_proto_is_authenticated(s_proto)) {
        ESP_LOGD(BLE_MGR_TAG, "bulk write ignored: not authenticated (len=%u)",
                 (unsigned)pkt_len);
        return 0;
    }
    uint8_t buf[BLE_MGR_MAX_WRITE];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &len) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    s_bulk_write(s_bulk_write_ctx, buf, len);
    return 0;
}

static int ble_mgr_gatt_access(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if (uuid_is(ctxt->chr->uuid, &s_uuid_read)) {
            size_t total = sizeof s_info_text - 1u;
            if (ctxt->offset >= total) {
                return BLE_ATT_ERR_INVALID_OFFSET;
            }
            size_t off = ctxt->offset;
            int rc = os_mbuf_append(ctxt->om, s_info_text + off,
                                    (uint16_t)(total - off));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        if (uuid_is(ctxt->chr->uuid, &s_uuid_rx)) {
            return ble_mgr_handle_write(conn_handle, ctxt);
        }
        if (uuid_is(ctxt->chr->uuid, &s_uuid_bulk)) {
            return ble_mgr_handle_bulk_write(conn_handle, ctxt);
        }
        return BLE_ATT_ERR_UNLIKELY;

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_uuid_svc.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &s_uuid_read.u,
                .access_cb = ble_mgr_gatt_access,
                .flags = BLE_GATT_CHR_F_READ,
                .val_handle = &s_read_val_handle,
            },
            {
                .uuid = &s_uuid_rx.u,
                .access_cb = ble_mgr_gatt_access,
                .flags = BLE_GATT_CHR_F_WRITE,
                .val_handle = &s_rx_val_handle,
            },
            {
                .uuid = &s_uuid_notify.u,
                .access_cb = ble_mgr_gatt_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_notify_val_handle,
            },
            {
                .uuid = &s_uuid_bulk.u,
                .access_cb = ble_mgr_gatt_access,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_bulk_val_handle,
            },
            { 0 }, /* 结束 */
        },
    },
    { 0 }, /* 结束 */
};

/* ==================================================================== */
/* 广播                                                                  */
/* ==================================================================== */

/** 把毫秒换成 BLE 广播间隔单位（0.625 ms），并夹到规范范围 [0x20, 0x4000]。 */
static uint16_t adv_interval_units(uint32_t ms)
{
    uint32_t units = (ms * 8u) / 5u;
    if (units < 0x0020u) {
        units = 0x0020u;
    }
    if (units > 0x4000u) {
        units = 0x4000u;
    }
    return (uint16_t)units;
}

/** 无连接时启动广播；已在广播/已连接则直接返回（幂等）。*/
static void ble_mgr_advertise(void)
{
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    if (ble_gap_adv_active()) {
        return;
    }

    /* 广播数据：flags + 设备名（EHome-<node_id>）。flags 占 3 B，名最多 26 B。 */
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof fields);
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;

    size_t name_len = strlen(s_adv_name);
    if (name_len > 26u) {
        name_len = 26u;
        fields.name_is_complete = 0;  /* 截断为 Shortened Local Name */
    } else {
        fields.name_is_complete = 1;
    }
    fields.name = (const uint8_t *)s_adv_name;
    fields.name_len = (uint8_t)name_len;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(BLE_MGR_TAG, "adv_set_fields failed rc=%d", rc);
        return;
    }

    /* 扫描响应：128 位服务 UUID（18 B，放不下在主广播里与名字共存）。 */
    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof rsp);
    rsp.uuids128 = &s_uuid_svc;
    rsp.num_uuids128 = 1;
    rsp.uuids128_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        /* 扫描响应失败不阻止主广播：名字仍可被扫描到，服务可通过 GATT 发现。 */
        ESP_LOGW(BLE_MGR_TAG, "adv_rsp_set_fields failed rc=%d", rc);
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof params);
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = adv_interval_units(CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS);
    params.itvl_max = adv_interval_units(CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS);
    if (params.itvl_max < params.itvl_min) {
        params.itvl_max = params.itvl_min;
    }

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params,
                           ble_mgr_gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(BLE_MGR_TAG, "adv_start failed rc=%d (interval %u-%u ms)", rc,
                 (unsigned)CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS,
                 (unsigned)CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS);
    } else {
        ESP_LOGI(BLE_MGR_TAG, "advertising as %s (interval %u-%u ms)", s_adv_name,
                 (unsigned)CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS,
                 (unsigned)CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS);
    }
}

/* ==================================================================== */
/* GAP 事件                                                              */
/* ==================================================================== */

#if defined(CONFIG_BT_NIMBLE_GATT_CLIENT) && CONFIG_BT_NIMBLE_GATT_CLIENT
static int ble_mgr_mtu_exchange_cb(uint16_t conn_handle,
                                   const struct ble_gatt_error *error,
                                   uint16_t mtu, void *arg)
{
    (void)arg;
    if (conn_handle != s_conn_handle) {
        ESP_LOGD(BLE_MGR_TAG, "ignore stale MTU exchange response handle=%u",
                 (unsigned)conn_handle);
        return 0;
    }
    if (error != NULL && error->status != 0) {
        ESP_LOGW(BLE_MGR_TAG, "MTU exchange failed status=%d; keep mtu=%u",
                 (int)error->status, (unsigned)s_mtu);
        return 0;
    }
    uint16_t m = mtu;
    if (m < BLE_MGR_MIN_MTU) {
        m = BLE_MGR_MIN_MTU;
    }
    if (m > BLE_MGR_MAX_MTU) {
        m = BLE_MGR_MAX_MTU;
    }
    s_mtu = m;
    ESP_LOGI(BLE_MGR_TAG, "MTU exchange complete: mtu=%u (peer=%u)",
             (unsigned)s_mtu, (unsigned)mtu);
    return 0;
}
#endif

static int ble_mgr_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            /* 连接建立：controller 已自动停止广播；清理上一次连接遗留状态。 */
            s_conn_handle = event->connect.conn_handle;
            s_mtu = BLE_MGR_MIN_MTU;
            s_notify_subscribed = false;
            s_generation_seq++;
            if (s_generation_seq == 0) {
                s_generation_seq = 1;
            }
            s_conn_generation = s_generation_seq;
            ble_mgr_tx_drop_all("new connection");
            ble_mgr_notify_link(true);  /* 新连接：中止任何遗留 BLE OTA 会话 */
            ble_worker_set_connection(s_conn_generation, s_conn_handle);
            ble_worker_post_event(BLE_WORKER_EVT_CONNECT, s_conn_handle);
            ESP_LOGI(BLE_MGR_TAG,
                     "connected handle=%u gen=%u mtu=%u (worker notified)",
                     (unsigned)s_conn_handle, (unsigned)s_conn_generation,
                     (unsigned)s_mtu);
#if defined(CONFIG_BT_NIMBLE_GATT_CLIENT) && CONFIG_BT_NIMBLE_GATT_CLIENT
            int mrc = ble_gattc_exchange_mtu(s_conn_handle,
                                            ble_mgr_mtu_exchange_cb, NULL);
            if (mrc != 0) {
                ESP_LOGW(BLE_MGR_TAG,
                         "MTU exchange request failed rc=%d; keep mtu=%u",
                         mrc, (unsigned)s_mtu);
            } else {
                ESP_LOGI(BLE_MGR_TAG, "MTU exchange started (request=%u)",
                         (unsigned)CONFIG_EHOME_BLE_MGR_PREFERRED_MTU);
            }
#else
            ESP_LOGI(BLE_MGR_TAG,
                     "GATT client disabled: skip MTU exchange, keep mtu=%u",
                     (unsigned)s_mtu);
#endif
        } else {
            ESP_LOGW(BLE_MGR_TAG, "connect failed status=%d; advertising again",
                     event->connect.status);
            ble_mgr_advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(BLE_MGR_TAG, "disconnected handle=%u reason=0x%02x gen=%u",
                 (unsigned)event->disconnect.conn.conn_handle,
                 event->disconnect.reason, (unsigned)s_conn_generation);
        if (event->disconnect.conn.conn_handle == s_conn_handle) {
            const uint32_t old_gen = s_conn_generation;
            const uint16_t old_handle = s_conn_handle;
            /* DISCONNECT 事件必须带旧连接的 generation 入队，之后才切换代号。 */
            ble_worker_set_connection(old_gen, old_handle);
            ble_worker_post_event(BLE_WORKER_EVT_DISCONNECT, old_handle);
            s_generation_seq++;
            if (s_generation_seq == 0) {
                s_generation_seq = 1;
            }
            s_conn_generation = 0;
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            s_mtu = BLE_MGR_MIN_MTU;
            s_notify_subscribed = false;
            ble_worker_set_connection(0, BLE_HS_CONN_HANDLE_NONE);
            ble_mgr_tx_drop_all("disconnected");
            ble_mgr_notify_link(false);  /* 断开：中止 BLE OTA 会话 */
        }
        ble_mgr_advertise();  /* 断开后立即恢复广播（方案 §4.4） */
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        /* duration=BLE_HS_FOREVER 时正常不会触发；被显式 stop 后不应重启。 */
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
            ble_mgr_advertise();
        }
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_notify_val_handle) {
            s_notify_subscribed = event->subscribe.cur_notify != 0;
            ESP_LOGI(BLE_MGR_TAG, "notify subscription %s (gen=%u)",
                     s_notify_subscribed ? "on" : "off",
                     (unsigned)s_conn_generation);
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        if (event->mtu.conn_handle == s_conn_handle) {
            uint16_t mtu = event->mtu.value;
            if (mtu < BLE_MGR_MIN_MTU) {
                mtu = BLE_MGR_MIN_MTU;
            }
            if (mtu > BLE_MGR_MAX_MTU) {
                mtu = BLE_MGR_MAX_MTU;
            }
            s_mtu = mtu;
            ESP_LOGI(BLE_MGR_TAG, "MTU updated to %u (gen=%u)",
                     (unsigned)s_mtu, (unsigned)s_conn_generation);
        }
        return 0;

    default:
        return 0;
    }
}

/* ==================================================================== */
/* NimBLE host 同步/复位/任务                                            */
/* ==================================================================== */

static void ble_mgr_on_reset(int reason)
{
    ESP_LOGE(BLE_MGR_TAG, "NimBLE host reset, reason=%d gen=%u handle=%u",
             reason, (unsigned)s_conn_generation, (unsigned)s_conn_handle);
    if (s_conn_generation != 0 || s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_worker_set_connection(s_conn_generation, s_conn_handle);
    } else {
        ble_worker_set_connection(0, BLE_HS_CONN_HANDLE_NONE);
    }
    ble_worker_post_event(BLE_WORKER_EVT_RESET, s_conn_handle);
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_conn_generation = 0;
    s_notify_subscribed = false;
    s_mtu = BLE_MGR_MIN_MTU;
    ble_worker_set_connection(0, BLE_HS_CONN_HANDLE_NONE);
    ble_mgr_tx_drop_all("host reset");
    ble_mgr_notify_link(false);
}

static void ble_mgr_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(BLE_MGR_TAG, "ble_hs_util_ensure_addr failed rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(BLE_MGR_TAG, "ble_hs_id_infer_auto failed rc=%d", rc);
        return;
    }
    uint8_t addr[6] = {0};
    (void)ble_hs_id_copy_addr(s_own_addr_type, addr, NULL);
    ESP_LOGI(BLE_MGR_TAG, "host synced; addr=%02x:%02x:%02x:%02x:%02x:%02x",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    ble_mgr_advertise();
}

static void ble_mgr_host_task(void *param)
{
    (void)param;
    ESP_LOGI(BLE_MGR_TAG, "NimBLE host task started");
    nimble_port_run();  /* 直到 nimble_port_stop() 才返回 */
    nimble_port_freertos_deinit();
}

/** 释放 ble_proto 与（本组件创建的）鉴权实例；注入的外部 auth 不释放。 */
static void ble_mgr_release_proto(void)
{
    if (s_proto != NULL) {
        ble_proto_destroy(s_proto);
        s_proto = NULL;
    }
    if (s_owned_auth != NULL) {
        ble_auth_simple_destroy(s_owned_auth);
        s_owned_auth = NULL;
    }
}

static void ble_mgr_release_tx(void)
{
    ble_mgr_tx_drop_all("tx release");
    if (s_tx_retry_inited) {
        ble_npl_callout_deinit(&s_tx_retry_co);
        s_tx_retry_inited = false;
    }
    if (s_tx_event_inited) {
        ble_npl_event_deinit(&s_tx_event);
        s_tx_event_inited = false;
    }
    if (s_tx_q != NULL) {
        vQueueDelete(s_tx_q);
        s_tx_q = NULL;
    }
    if (s_tx_q_lock != NULL) {
        vSemaphoreDelete(s_tx_q_lock);
        s_tx_q_lock = NULL;
    }
    memset(s_tx_slot_state, 0, sizeof s_tx_slot_state);
    memset(s_tx_slot_token, 0, sizeof s_tx_slot_token);
    s_tx_token_seq = 0u;
    s_tx_wake_seq = 0u;
    if (s_tx_pool_mem != NULL) {
        free(s_tx_pool_mem);
        s_tx_pool_mem = NULL;
    }
    s_tx_pool = NULL;
    s_tx_active = NULL;
    s_tx_active_idx = BLE_TX_POOL_INVALID_IDX;
}

/* ==================================================================== */
/* 生命周期                                                              */
/* ==================================================================== */

esp_err_t ble_mgr_init(const ble_mgr_config_t *cfg)
{
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (cfg == NULL || cfg->node_id == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t node_len = strlen(cfg->node_id);
    if (node_len == 0 || node_len > BLE_MGR_NODE_ID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->auth == NULL && cfg->key_provider == NULL) {
        /* 无鉴权来源 ⇒ 拒绝启动，绝不退化成免鉴权。 */
        return ESP_ERR_INVALID_ARG;
    }
    s_bulk_write = cfg->bulk_write;
    s_bulk_write_ctx = cfg->bulk_write_ctx;
    s_link_state_cb = cfg->link_state_changed;
    s_link_state_ctx = cfg->link_state_ctx;

    /* 设备名：GAP 用完整名；广播名缓冲同源。 */
    int n = snprintf(s_gap_name, sizeof s_gap_name, "%s%s",
                     CONFIG_EHOME_BLE_MGR_DEVICE_NAME_PREFIX, cfg->node_id);
    if (n <= 0 || (size_t)n >= sizeof s_gap_name) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_adv_name, s_gap_name, sizeof s_adv_name);

    /* 鉴权实例：优先用注入实例；否则用首期 ble_auth_simple + 设备侧 provider。 */
    ble_auth_t *auth = cfg->auth;
    if (auth == NULL) {
        ble_auth_simple_cfg_t acfg;
        memset(&acfg, 0, sizeof acfg);
        acfg.node_id = cfg->node_id;
        acfg.key_provider = cfg->key_provider;
        acfg.key_provider_ctx = cfg->key_provider_ctx;
        acfg.hmac = ble_auth_esp_hmac_sha256;
        acfg.hmac_ctx = NULL;
        acfg.random = ble_auth_esp_random;
        acfg.random_ctx = NULL;
        auth = ble_auth_simple_create(&acfg);
        if (auth == NULL) {
            ESP_LOGE(BLE_MGR_TAG, "ble_auth_simple_create failed");
            return ESP_ERR_NO_MEM;
        }
        s_owned_auth = auth;
    }

    ble_proto_config_t pcfg;
    memset(&pcfg, 0, sizeof pcfg);
    pcfg.ops = cfg->ops;
    pcfg.auth = auth;
    pcfg.emit = ble_mgr_emit;
    pcfg.emit_ctx = NULL;
    pcfg.auth_timeout_ms = cfg->auth_timeout_ms;
    pcfg.reassembly_timeout_ms = cfg->reassembly_timeout_ms;
    pcfg.device_unprovisioned = cfg->device_unprovisioned;
    pcfg.device_unprovisioned_ctx = cfg->device_unprovisioned_ctx;
    s_proto = ble_proto_create(&pcfg);
    if (s_proto == NULL) {
        ESP_LOGE(BLE_MGR_TAG, "ble_proto_create failed");
        if (s_owned_auth != NULL) {
            ble_auth_simple_destroy(s_owned_auth);
            s_owned_auth = NULL;
        }
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(BLE_MGR_TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        ble_mgr_release_proto();
        return err;
    }

    /* host 配置：只做外设 + 广播；不做 SMP 配对/绑定（鉴权在协议层）。 */
    ble_hs_cfg.reset_cb = ble_mgr_on_reset;
    ble_hs_cfg.sync_cb = ble_mgr_on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 0;

    uint16_t preferred_mtu = (uint16_t)CONFIG_EHOME_BLE_MGR_PREFERRED_MTU;
    if (preferred_mtu < BLE_MGR_MIN_MTU) {
        preferred_mtu = BLE_MGR_MIN_MTU;
    }
    if (preferred_mtu > BLE_MGR_MAX_MTU) {
        preferred_mtu = BLE_MGR_MAX_MTU;
    }
    int rc = ble_att_set_preferred_mtu(preferred_mtu);
    if (rc != 0) {
        ESP_LOGW(BLE_MGR_TAG, "ble_att_set_preferred_mtu(%u) failed rc=%d",
                 (unsigned)preferred_mtu, rc);
    }

#if defined(CONFIG_BT_NIMBLE_GAP_SERVICE) && CONFIG_BT_NIMBLE_GAP_SERVICE
    ble_svc_gap_init();
#endif
    ble_svc_gatt_init();

    rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc != 0) {
        ESP_LOGE(BLE_MGR_TAG, "ble_gatts_count_cfg failed rc=%d", rc);
        ble_mgr_release_proto();
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    if (rc != 0) {
        ESP_LOGE(BLE_MGR_TAG, "ble_gatts_add_svcs failed rc=%d", rc);
        ble_mgr_release_proto();
        return ESP_FAIL;
    }

#if defined(CONFIG_BT_NIMBLE_GAP_SERVICE) && CONFIG_BT_NIMBLE_GAP_SERVICE
    rc = ble_svc_gap_device_name_set(s_gap_name);
    if (rc != 0) {
        ESP_LOGW(BLE_MGR_TAG, "ble_svc_gap_device_name_set failed rc=%d", rc);
    }
#endif

    ble_store_config_init();

    /* TX 队列 + host 事件/重试 callout：必须在 nimble_port_init 之后初始化
     * （NimBLE 的 NPL event/callout 池与默认事件队列由 esp_nimble_init 创建）。 */
    /* 固定 TX 池：init 时一次性从内部堆分配（不进入 .bss），release 时释放；
     * TX 队列只保存槽索引。 */
    const uint8_t tx_pool_slots = BLE_SERVICE_TX_POOL_SLOTS;
    const size_t tx_pool_bytes = ble_tx_pool_bytes(tx_pool_slots);
    s_tx_pool_mem = (uint8_t *)heap_caps_malloc(tx_pool_bytes,
                                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_tx_pool_mem == NULL) {
        ESP_LOGE(BLE_MGR_TAG, "tx pool alloc failed (%u bytes, slots=%u)",
                 (unsigned)tx_pool_bytes, (unsigned)tx_pool_slots);
        ble_mgr_release_proto();
        return ESP_ERR_NO_MEM;
    }
    const ble_tx_pool_lock_t tx_pool_lock = {
        .lock = ble_mgr_tx_pool_lock,
        .unlock = ble_mgr_tx_pool_unlock,
        .ctx = NULL,
    };
    s_tx_pool = ble_tx_pool_init(s_tx_pool_mem, tx_pool_bytes, tx_pool_slots,
                                 &tx_pool_lock);
    if (s_tx_pool == NULL) {
        ESP_LOGE(BLE_MGR_TAG, "tx pool init failed (slots=%u)",
                 (unsigned)tx_pool_slots);
        ble_mgr_release_tx();
        ble_mgr_release_proto();
        return ESP_ERR_NO_MEM;
    }
    s_tx_q = xQueueCreate(tx_pool_slots, sizeof(uint8_t));
    if (s_tx_q == NULL) {
        ESP_LOGE(BLE_MGR_TAG, "tx queue create failed (depth=%u)",
                 (unsigned)tx_pool_slots);
        ble_mgr_release_tx();
        ble_mgr_release_proto();
        return ESP_ERR_NO_MEM;
    }
    s_tx_q_lock = xSemaphoreCreateMutex();
    if (s_tx_q_lock == NULL) {
        ESP_LOGE(BLE_MGR_TAG, "tx queue lock create failed");
        ble_mgr_release_tx();
        ble_mgr_release_proto();
        return ESP_ERR_NO_MEM;
    }
    memset(s_tx_slot_state, 0, sizeof s_tx_slot_state);
    memset(s_tx_slot_token, 0, sizeof s_tx_slot_token);
    s_tx_token_seq = 0u;
    s_tx_wake_seq = 0u;
    s_tx_eventq_fail_count = 0u;
    ble_npl_event_init(&s_tx_event, ble_mgr_tx_event_cb, NULL);
    s_tx_event_inited = true;
    if (ble_npl_callout_init(&s_tx_retry_co, ble_hs_evq_get(),
                             ble_mgr_tx_retry_cb, NULL) != 0) {
        ESP_LOGE(BLE_MGR_TAG, "tx retry callout init failed");
        ble_mgr_release_tx();
        ble_mgr_release_proto();
        return ESP_FAIL;
    }
    s_tx_retry_inited = true;

    /* worker 任务：所有 ble_proto_* 运行时调用都在这里发生。 */
    err = ble_worker_init(s_proto);
    if (err != ESP_OK) {
        ESP_LOGE(BLE_MGR_TAG, "ble_worker_init failed: %s", esp_err_to_name(err));
        ble_mgr_release_tx();
        ble_mgr_release_proto();
        return err;
    }

    s_inited = true;
    ESP_LOGI(BLE_MGR_TAG,
             "initialized: name=%s preferred_mtu=%u adv=%u-%u ms worker_queue=%u tx_pool_slots=%u tx_queue=%u",
             s_gap_name, (unsigned)preferred_mtu,
             (unsigned)CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MIN_MS,
             (unsigned)CONFIG_EHOME_BLE_MGR_ADV_INTERVAL_MAX_MS,
             (unsigned)CONFIG_EHOME_BLE_MGR_WORKER_QUEUE_DEPTH,
             (unsigned)BLE_SERVICE_TX_POOL_SLOTS,
             (unsigned)BLE_SERVICE_TX_POOL_SLOTS);
    return ESP_OK;
}

esp_err_t ble_mgr_start(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_started) {
        return ESP_OK;
    }
    nimble_port_freertos_init(ble_mgr_host_task);
    s_started = true;
    return ESP_OK;
}

bool ble_mgr_is_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

bool ble_mgr_is_advertising(void)
{
    return s_inited && ble_gap_adv_active() != 0;
}

#else /* !(NimBLE 外设 + 广播 + GATT server) */

esp_err_t ble_mgr_init(const ble_mgr_config_t *cfg)
{
    (void)cfg;
    ESP_LOGW(BLE_MGR_TAG,
             "BLE disabled (need BT_ENABLED + NIMBLE ROLE_PERIPHERAL/BROADCASTER + "
             "GATT_SERVER)");
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t ble_mgr_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool ble_mgr_is_connected(void)
{
    return false;
}

bool ble_mgr_is_advertising(void)
{
    return false;
}

#endif

/* ==================================================================== */
/* R4.3 ble_service API aliases (thin wrappers over the compatible ble_mgr */
/* API; main.c keeps calling ble_mgr_* and needs no change)               */
/* ==================================================================== */

esp_err_t ble_service_init(const ble_service_config_t *cfg)
{
    return ble_mgr_init(cfg);
}

esp_err_t ble_service_start(void)
{
    return ble_mgr_start();
}

bool ble_service_is_connected(void)
{
    return ble_mgr_is_connected();
}

bool ble_service_is_advertising(void)
{
    return ble_mgr_is_advertising();
}
