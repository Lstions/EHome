/**
 * @file device_link.c
 * @brief 3.0 设备侧链路（TCP + TLS 1.3 PSK）接线。判定与胶水分离；理由见 device_link_wiring.h。
 *
 * 编译形态：
 *   - 默认（固件）：纯判定 + IDF 胶水；
 *   - `-DDEVICE_LINK_HOST_TEST=1`（宿主）：只编纯判定，不含任何 IDF 头。
 *     这样"有判断的部分"能被宿主测试真正跑到，而不是靠 EXEMPT 绕过去。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "device_link.h"
#include "variant.h"
#include "wire.h"      /* 只为了 WIRE_HEADER_BYTES / WIRE_CRC_BYTES（IDF 无关）*/

/* ── Kconfig 值兜底（IDF 与宿主两侧都可能没定义）──
 * IDF 对 bool=n **不生成** #define，所以不能直接引用 CONFIG_x，必须先兜底。 */
#if defined(CONFIG_EHOME_DEVICE_LINK_ENABLED) && (CONFIG_EHOME_DEVICE_LINK_ENABLED == 1)
#define EHOME_DEVLINK_ENABLED 1
#else
#define EHOME_DEVLINK_ENABLED 0
#endif

#ifndef CONFIG_EHOME_DEVICE_LINK_HOST
#define CONFIG_EHOME_DEVICE_LINK_HOST "192.0.2.1"
#endif
#ifndef CONFIG_EHOME_DEVICE_LINK_PORT
#define CONFIG_EHOME_DEVICE_LINK_PORT 8443
#endif
#ifndef CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD
#define CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD 4096
#endif
#ifndef CONFIG_EHOME_DEVICE_LINK_RX_BUF
#define CONFIG_EHOME_DEVICE_LINK_RX_BUF 2048
#endif
#ifndef CONFIG_EHOME_DEVICE_LINK_TIMEOUT_MS
#define CONFIG_EHOME_DEVICE_LINK_TIMEOUT_MS 10000
#endif
/* 空串（默认）= 没配 NTP 服务器 => sntp_mgr 进 DISABLED，不假装能同步。
 * 兜底不是为了"能编过"：IDF 对 string 选项在 depends 不满足时**不生成**
 * #define，宿主编译更是一个 Kconfig 都没有，两处都必须能落到"空"。 */
#ifndef CONFIG_EHOME_NTP_SERVER
#define CONFIG_EHOME_NTP_SERVER ""
#endif

/* ══════════════════════════ 纯判定（宿主与固件都编）══════════════════════════ */

const char *devlink_place_name(devlink_place_t v)
{
    switch (v) {
    case DEVLINK_PLACE_OK:                   return "OK";
    case DEVLINK_PLACE_NO_VARIANT:           return "NO_VARIANT";
    case DEVLINK_PLACE_EXCEEDS_CONTIGUOUS:   return "EXCEEDS_CONTIGUOUS";
    case DEVLINK_PLACE_EXCEEDS_COEXIST:      return "EXCEEDS_COEXIST";
    default:                                 return "UNKNOWN";
    }
}

/* ── PSK hex / identity 判定（纯函数，宿主可测）──
 *
 * 生产 PSK 来自加密 NVS（link_psk_load，由蓝牙配网写入），空/损坏一律拒绝
 * （不发起 TLS 连接，fail-closed）。devlink_psk_hex_decode 保留为兼容/测试用
 * 纯函数，不再有构建期注入路径。
 * identity = node_id（可打印 ASCII、无空白、1..64 字符，与服务端 key 文件一致）。
 */
static int devlink_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool devlink_psk_hex_decode(const char *hex, uint8_t out[32])
{
    if (hex == NULL || out == NULL) return false;
    uint8_t tmp[32];
    for (size_t i = 0; i < 32; i++) {
        if (hex[2u * i] == '\0' || hex[2u * i + 1u] == '\0') return false;
        int hi = devlink_hex_nibble(hex[2u * i]);
        int lo = devlink_hex_nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) return false;
        tmp[i] = (uint8_t)((hi << 4) | lo);
    }
    if (hex[64] != '\0') return false;
    for (size_t i = 0; i < 32; i++) out[i] = tmp[i];
    return true;
}

bool devlink_psk_identity_valid(const char *identity)
{
    if (identity == NULL) return false;
    size_t n = 0;
    for (; identity[n] != '\0'; n++) {
        if (n >= 64u) return false;
        unsigned char c = (unsigned char)identity[n];
        if (c < 0x21u || c > 0x7eu) return false;
    }
    return n >= 1u;
}

uint32_t device_link_delim_bytes(uint32_t max_payload)
{
    return max_payload + (uint32_t)WIRE_HEADER_BYTES + (uint32_t)WIRE_CRC_BYTES;
}

/* ⭐ task-34：3.0 链路缓冲的**内存池选择**（纯判定，宿主可测）。
 *
 * ## 为什么需要它
 * 3.0 链路在内部 RAM 上新增了 8 KB 任务栈 + 2 KB 读缓冲 + 4 KB 定界器缓冲，
 * 而 s3p 的内部连续块余量只剩 7 KB ⇒ 实测差 512 字节 ⇒ ConfigManifest 被
 * 内存门禁**永久拒绝**（真机 §139.4）。
 *
 * ## 推理（逐条对应"能不能放外部"）
 *   - **定界器缓冲**：纯字节累积缓冲。**不参与 DMA**（字节由 CPU 从 TLS 读入后
 *     逐块喂进 wire_delim_feed），因此**不受"flash 写期间 cache 关闭"的限制** ——
 *     那条限制针对的是被 DMA/ISR 访问的缓冲。
 *     先例：接收方向**同一形态**的缓冲早就在 PSRAM 里 ——
 *     config_mgr 的 manifest 槽（CONFIG_MGR_MANIFEST_BYTES，见 config_mgr.c:91
 *     的 collector_mem_alloc_pref_psram 调用）；那是"后端下发的配置字节"，
 *     与定界器缓冲是同一类东西。⇒ **允许外部**。
 *   - **读缓冲 rx_buf**：同理（TLS 读入的普通缓冲，非 DMA）。
 *   - **任务栈**：**不放外部**。理由不是"做不到"，而是：
 *     ① 3.0 任务会执行 OTA 与所有下行分发（见 devlink_on_msg），而 OTA 写 flash
 *        期间 flash cache 关闭、PSRAM **不可访问** ⇒ 栈放 PSRAM 会在 OTA 中崩；
 *     ② s3p 的 CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=n（**实测未开**）。
 *     ⇒ 栈**保持内部**；大小见 DEVLINK_TASK_STACK（**已从 8192 缩到 6144**）。
 *
 *     ⚠ 这里曾写过「真机实测栈峰值仅 ~1.4 KB」并据此把栈缩到 4096 ——
 *     **那是编造的**：当时**从来没有测过** dev_link 的水位（采样名单里没有它，
 *     日志里也没有任何读数）。已还原；后来**真测到了**：
 *         high_water=4024 B（栈 8192）⇒ 实际峰值 **4168 B**（两次采样一致）
 *     ⇒ 据此缩到 **6144**（1.47x 余量，高于本仓已接受的 status 1.28x / hello_super 1.41x）。
 *     ⇒ 先测、再改；把 dev_link 加进采样名单（纯观测）正是让这一步可做的前提。
 *
 *     ⚠ 缩栈的**前置**已核实：OTA **不在此任务栈上**（首次 ota_start() 经
 *     ota_task_ensure_started() 用 xTaskCreateStatic 创建一次常驻 ota_task，
 *     之后复用同一任务与静态 .bss 栈，见 ota.c）⇒ 第 ① 条只影响
 *     "栈不能放 PSRAM"，不影响栈**多大**。
 *
 * ## 归一化（P8 不变性）
 * 三型号都走**同一条**判据；差别只在"PSRAM 可用与否"这一个**放置**维度：
 * 无 PSRAM 的 s3/c6 上 collector_mem 的桩返回 NULL ⇒ 自动落回内部 RAM，
 * 与改动前**逐字节相同**。⇒ 行为不变，只有放置不同。
 *
 * @param psram_available  该型号是否有可用的外部 RAM 池
 * @return 定界器/读缓冲应放的外部内存（应放且不能放时要如实报错，**不静默降级**）
 */
/* 类型与取值定义在 device_link_wiring.h（单一来源 P4）—— 本文件只放实现。 */
devlink_buf_place_t devlink_buf_place(bool psram_available)
{
    return psram_available ? DEVLINK_BUF_PLACE_PSRAM : DEVLINK_BUF_PLACE_INTERNAL;
}

const char *devlink_buf_place_name(devlink_buf_place_t p)
{
    switch (p) {
    case DEVLINK_BUF_PLACE_INTERNAL: return "INTERNAL";
    case DEVLINK_BUF_PLACE_PSRAM:    return "PSRAM";
    default:                         return "UNKNOWN";
    }
}

devlink_place_t device_link_check_placement(uint32_t max_payload,
                                            uint32_t tls_in_bytes,
                                            const variant_caps_t *caps)
{
    /* 取不到型号能力时**不猜**：默默用一个默认上界会把"型号表没接上"
     * 伪装成"内存刚好够"，之后在真机上以随机失败的形式回来。 */
    if (caps == NULL) return DEVLINK_PLACE_NO_VARIANT;

    const uint32_t delim = device_link_delim_bytes(max_payload);

    /* 判据 1：单笔连续块（定界器的 `calloc(max_payload+16)`）。 */
    if (delim > caps->internal_contiguous_max) {
        return DEVLINK_PLACE_EXCEEDS_CONTIGUOUS;
    }

    /* 判据 2：⭐ **并存**需求（2026-10-07 补，推导见 §125）。
     *
     * 为什么必须有这一条：
     * 定界器缓冲与 mbedTLS 记录缓冲**在会话存活期内同时存在**，
     * 而三型号的 `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC` **都没开**
     * （实测，含带 PSRAM 的 s3p）⇒ **mbedTLS 的分配器被强制进内部 RAM**。
 *
 *   ⚠ 2026-10-07 **真机否证了本段原先的强断言**（原文写"TLS 的 IN 缓冲**一定**来自内部 RAM"）：
 *     ✅ "**若**走到分配阶段，则在内部"成立，机制已查到：
 *        IDF `components/mbedtls/port/esp_mem.c:17` 在 `CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y`
 *        时走 `heap_caps_calloc(..., MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)` ——
 *        与通用 malloc 的 `SPIRAM_MALLOC_ALWAYSINTERNAL` 阈值**无关**（那条管不到 mbedTLS）。
 *     ❌ "**一定分配了**"不成立：真机实测 3.0 **第一次**连接尝试
 *        `esp_tls_conn_new_sync` 返回 **-1（失败）**，此时 mbedTLS 尚未分派记录缓冲；
 *        把 `IN_CONTENT_LEN` 16384 → 8192，internal 只回收 **284 B**（PSRAM 反而 −40 B）
 *        ⇒ **那 16 KB 从未被分配**，改它的上限自然什么都没变。
 *     ⇒ 判据 2 的算术在"握手**成功**"时仍成立；但不能据此断言
 *        "握手期间内部一定少了 16 KB"。
     * ⇒ 两笔各自都要在内部找到连续块。
     *
     * 用 S3/S3P 的 23552 B 上界算：
     *   单笔判据放行到 max_payload = 23536（Kconfig 上限 16368 ⇒ 旧守卫**恒过**）
     *   并存判据只放行到 max_payload = 23552 − 16384 − 16 = **7152**
     * ⇒ 旧守卫在 (7152, 23536] 区间说"OK"，而运行期 TLS 必然失败 ——
     *   正是"**守卫说没事、真机才炸**"的形态。
     *
     * `tls_in_bytes == 0` 表示该构建没有 TLS（或调用方明确不评估）⇒ 退化为旧行为。
     * ⚠ 传 0 必须**是有意的**：调用方在 main 里传的是编译期常量
     * `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN`，不会因为"忘了传"而静默通过。 */
    if (tls_in_bytes > 0 &&
        (delim + tls_in_bytes) > caps->internal_contiguous_max) {
        return DEVLINK_PLACE_EXCEEDS_COEXIST;
    }

    return DEVLINK_PLACE_OK;
}

devlink_net_edge_t devlink_net_edge(bool was_up, bool is_up)
{
    if (was_up == is_up) return DEVLINK_NET_EDGE_NONE;
    return is_up ? DEVLINK_NET_EDGE_UP : DEVLINK_NET_EDGE_DOWN;
}

uint64_t devlink_now_epoch_value(bool have_epoch, uint64_t epoch)
{
    /* 取不到 => 0（tls_guard 判不可信）。**不钳制**：阈值只有 tls_guard 一处。 */
    return have_epoch ? epoch : 0u;
}

/* ── 3.0 下行帧的分发判定 ── */

static const char *const s_rx_verdict_names[] = {
    [DEVLINK_RX_DISPATCH]           = "DISPATCH",
    [DEVLINK_RX_DROP_EMPTY]         = "DROP_EMPTY",
    [DEVLINK_RX_DROP_TYPE_MISMATCH] = "DROP_TYPE_MISMATCH",
};

const char *devlink_rx_verdict_name(devlink_rx_verdict_t v)
{
    if ((int)v < 0 || v > DEVLINK_RX_DROP_TYPE_MISMATCH) return "UNKNOWN";
    return s_rx_verdict_names[v];
}

devlink_rx_verdict_t devlink_rx_verdict(uint8_t header_type, uint16_t payload_len,
                                        const uint8_t *payload)
{
    /* 顺序很重要：**先判空，再读首字节**。
     * 反过来写（先读 payload[0]）在 payload_len==0 时既是越界读，也是空指针解引用
     * —— 而这一路正是"后端发了一条空帧"就会走到的路径。 */
    if (payload == NULL || payload_len == 0) return DEVLINK_RX_DROP_EMPTY;

    /* §118.4：头里的 type 与载荷首字节必须一致。
     *
     * 为什么**丢弃**而不是"挑一个信"：这两处是同一语义的两种表示
     * （wire 头 + 2.x 的类型首字节）。挑一个信会让"按 header 派发、
     * 按 payload 解码"这种错配**静默地**成立 —— 派给了 A 处理器，
     * 解出来的却是 B 的字段。丢弃 + 计数至少能被看见。 */
    if (payload[0] != header_type) return DEVLINK_RX_DROP_TYPE_MISMATCH;

    return DEVLINK_RX_DISPATCH;
}

devlink_rx_verdict_t devlink_rx_handle(uint8_t header_type, uint16_t payload_len,
                                       const uint8_t *payload,
                                       devlink_dispatch_fn dispatch,
                                       devlink_rx_stats_t *stats)
{
    devlink_rx_verdict_t v = devlink_rx_verdict(header_type, payload_len, payload);

    if (stats != NULL) {
        switch (v) {
        case DEVLINK_RX_DISPATCH:           stats->dispatched++; break;
        case DEVLINK_RX_DROP_EMPTY:         stats->dropped_empty++; break;
        case DEVLINK_RX_DROP_TYPE_MISMATCH: stats->dropped_type_mismatch++; break;
        default: break;
        }
    }

    if (v == DEVLINK_RX_DISPATCH && dispatch != NULL) {
        /* ⚠ 传 **payload 原样**（含首字节），**不是** header。
         * msg_handler_process 的第一行是 data[0]（2.x 的类型约定），
         * 传 header 会让它把 header 的第 0 字节（ver）当成消息号。 */
        dispatch(payload, payload_len);
    }
    return v;
}

devlink_reload_action_t devlink_reload_action_decide(bool reload_nvs_pending,
                                                     bool pending_cfg_valid,
                                                     bool rebuild_pending,
                                                     bool psk_valid)
{
    if (reload_nvs_pending) return DEVLINK_RELOAD_ACTION_RELOAD_NVS;
    if (pending_cfg_valid) {
        return psk_valid ? DEVLINK_RELOAD_ACTION_REBUILD_CFG
                         : DEVLINK_RELOAD_ACTION_CLEAR_SESSION;
    }
    if (rebuild_pending) {
        return psk_valid ? DEVLINK_RELOAD_ACTION_REBUILD_CFG
                         : DEVLINK_RELOAD_ACTION_CLEAR_SESSION;
    }
    return DEVLINK_RELOAD_ACTION_NONE;
}

devlink_reload_gate_t devlink_reload_gate(bool wanted, bool link_inited,
                                          bool task_started, bool sem_ready)
{
    if (!wanted) return DEVLINK_RELOAD_GATE_OK_NOOP;
    /* 启动窗口：init 尚未运行，NVS 已写入新配置，init 启动时自然读取。 */
    if (!link_inited) return DEVLINK_RELOAD_GATE_OK_NOOP;
    if (!task_started || !sem_ready) return DEVLINK_RELOAD_GATE_INVALID_STATE;
    return DEVLINK_RELOAD_GATE_RUN;
}

/* ══════════════════════════ IDF 胶水（宿主构建不含）══════════════════════════ */
#ifndef DEVICE_LINK_HOST_TEST

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "link_cfg.h"
#include "link_psk.h"
#include "collector_mem.h"
#include "frame_codec.h"
#include "device_link_handshake.h"

static const char *TAG = "DEV_LINK";

#define DEVLINK_TASK_STACK 6144
#define DEVLINK_TASK_PRIO  5
#define DEVLINK_RELOAD_WAIT_MS \
    (((CONFIG_EHOME_DEVICE_LINK_TIMEOUT_MS) > 0 ? (CONFIG_EHOME_DEVICE_LINK_TIMEOUT_MS) : 10000) + 2000)

static device_link_config_t s_cfg;
static bool s_enabled;
static bool s_inited;
static bool s_running;
static bool s_task_started;
static volatile bool s_stop_requested;

static session_t *s_session;
static void *s_tls_cfg;
static uint8_t *s_rx_buf;
static uint8_t *s_delim_buf;
static devlink_buf_place_t s_buf_place = DEVLINK_BUF_PLACE_INTERNAL;

static link_cfg_t s_link_cfg;
static link_cfg_t s_pending_cfg;
static bool s_pending_cfg_valid;
static bool s_rebuild_pending;
static bool s_reload_psk_pending;
/* 已写出部分后遇到不可续写错误 ⇒ 流已污染：禁止继续发送，由链路任务重建会话。 */
static bool s_stream_dirty;
static portMUX_TYPE s_link_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_psk[32];
static bool s_psk_valid;
static char s_psk_identity[65];
static SemaphoreHandle_t s_reload_done;
static esp_err_t s_reload_result;
static bool s_link_inited;

static SemaphoreHandle_t s_tx_lock;
static uint8_t s_tx_scratch[DEV_LINK_TX_FRAME_MAX];
static TaskHandle_t s_task_handle;
static SemaphoreHandle_t s_task_exited;

static volatile session_state_t s_state = SESSION_DOWN;
static const char *s_state_txt = "NONE";
static bool s_hello_sent;
static session_state_t s_prev_state = SESSION_DOWN;
static uint32_t s_hello_nonce;
static bool s_ready_notified;
static volatile uint8_t s_last_rx_type;
static devlink_rx_stats_t s_rx_stats;

static bool devlink_wanted(void) { return EHOME_DEVLINK_ENABLED != 0; }

static uint64_t devlink_now_ms_cb(void)
{
    return (s_cfg.now_ms != NULL) ? s_cfg.now_ms() : 0u;
}

static uint32_t devlink_rand_permille_cb(void)
{
    return (s_cfg.rand_permille != NULL) ? s_cfg.rand_permille() : 500u;
}

static bool devlink_psram_available(void)
{
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
}

static void devlink_free_bufs(void)
{
    if (s_rx_buf != NULL) {
        if (s_buf_place == DEVLINK_BUF_PLACE_PSRAM) collector_mem_free(s_rx_buf);
        else free(s_rx_buf);
        s_rx_buf = NULL;
    }
    if (s_delim_buf != NULL) {
        if (s_buf_place == DEVLINK_BUF_PLACE_PSRAM) collector_mem_free(s_delim_buf);
        else free(s_delim_buf);
        s_delim_buf = NULL;
    }
}

static void devlink_mark_rebuild_pending(void)
{
    portENTER_CRITICAL(&s_link_lock);
    s_rebuild_pending = true;
    portEXIT_CRITICAL(&s_link_lock);
}

static void devlink_reset_runtime_flags(void)
{
    portENTER_CRITICAL(&s_link_lock);
    s_pending_cfg_valid = false;
    s_rebuild_pending = false;
    s_reload_psk_pending = false;
    s_reload_result = ESP_OK;
    portEXIT_CRITICAL(&s_link_lock);
    s_stream_dirty = false;
    s_stop_requested = false;
    s_hello_sent = false;
    s_ready_notified = false;
    s_hello_nonce = 0;
    s_last_rx_type = 0;
    s_prev_state = SESSION_DOWN;
    s_state = SESSION_DOWN;
    s_state_txt = "NONE";
    s_task_started = false;
    s_running = false;
}

static void devlink_delete_sync_objects(void)
{
    if (s_tx_lock != NULL) { vSemaphoreDelete(s_tx_lock); s_tx_lock = NULL; }
    if (s_reload_done != NULL) { vSemaphoreDelete(s_reload_done); s_reload_done = NULL; }
    if (s_task_exited != NULL) { vSemaphoreDelete(s_task_exited); s_task_exited = NULL; }
}

static uint8_t devlink_take_rx_type(void)
{
    uint8_t t = s_last_rx_type;
    s_last_rx_type = 0;
    return t;
}

static void devlink_downlink_dispatch(const uint8_t *data, size_t len)
{
    if (s_cfg.on_message != NULL) {
        s_cfg.on_message(s_cfg.on_message_ctx, data, len);
    }
}

static bool devlink_on_msg(const rx_msg_t *m, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "rx 3.0 msg ver=0x%02X type=0x%02X seq=%u plen=%u",
             (unsigned)m->ver, (unsigned)m->type, (unsigned)m->seq,
             (unsigned)m->payload_len);

    devlink_rx_verdict_t v = devlink_rx_handle(m->type, m->payload_len, m->payload,
                                               devlink_downlink_dispatch, &s_rx_stats);
    if (v != DEVLINK_RX_DISPATCH) {
        ESP_LOGW(TAG, "下行帧被丢弃：%s（header type=0x%02X plen=%u）",
                 devlink_rx_verdict_name(v), (unsigned)m->type,
                 (unsigned)m->payload_len);
    }

    const bool ack_accepted = (s_cfg.hello_ack_accepted != NULL) ?
                              s_cfg.hello_ack_accepted(s_cfg.hello_ctx) : false;
    if (m->type == MSG_HELLO_ACK && !ack_accepted) {
        ESP_LOGW(TAG, "HelloAck 被应用层拒绝（nonce 未通过校验）⇒ **不推进握手**，"
                      "等待重发/重连");
    }
    s_last_rx_type = m->type;
    return true;
}

static void devlink_load_link_cfg(void)
{
    esp_err_t err = link_cfg_load(&s_link_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "link_cfg_load 失败（%s）—— 回退编译期默认值", esp_err_to_name(err));
        (void)link_cfg_load_defaults(&s_link_cfg);
    }
    ESP_LOGI(TAG, "连接配置：%s:%u（来源=%s）",
             s_link_cfg.host, (unsigned)s_link_cfg.port,
             link_cfg_source_name(link_cfg_get_source()));
}

static void *devlink_tls_ctx_new(const link_cfg_t *cfg)
{
    if (cfg == NULL || !s_psk_valid || s_psk_identity[0] == '\0' ||
        s_cfg.tls.ctx_new == NULL) {
        return NULL;
    }
    device_link_tls_params_t p;
    memset(&p, 0, sizeof(p));
    p.host = cfg->host;
    p.port = cfg->port;
    p.timeout_ms = CONFIG_EHOME_DEVICE_LINK_TIMEOUT_MS;
    p.psk = s_psk;
    p.psk_len = sizeof(s_psk);
    p.psk_identity = s_psk_identity;
    p.now_epoch = s_cfg.now_epoch;
    return s_cfg.tls.ctx_new(s_cfg.tls.user, &p);
}

static void devlink_tls_ctx_free(void *tls_ctx)
{
    if (tls_ctx != NULL && s_cfg.tls.ctx_free != NULL) {
        s_cfg.tls.ctx_free(s_cfg.tls.user, tls_ctx);
    }
}

static session_t *devlink_session_build(void *tls_ctx)
{
    if (tls_ctx == NULL || s_cfg.tls.io == NULL) return NULL;
    session_config_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.io = s_cfg.tls.io;
    scfg.io_ctx = tls_ctx;
    scfg.max_payload = (uint32_t)CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD;
    scfg.rx_buf = s_rx_buf;
    scfg.rx_buf_cap = (size_t)CONFIG_EHOME_DEVICE_LINK_RX_BUF;
    scfg.delim_buf = s_delim_buf;
    scfg.delim_buf_cap = (size_t)device_link_delim_bytes(
        (uint32_t)CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD);
    scfg.now_ms = devlink_now_ms_cb;
    scfg.rand_permille = devlink_rand_permille_cb;
    scfg.on_msg = devlink_on_msg;
    scfg.on_msg_ctx = NULL;
    return session_create(&scfg);
}

static void devlink_destroy_session_and_tls(void)
{
    session_t *old_session;
    void *old_tls;
    if (s_tx_lock != NULL) xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    old_session = s_session;
    old_tls = s_tls_cfg;
    s_session = NULL;
    s_tls_cfg = NULL;
    s_stream_dirty = false;
    if (s_tx_lock != NULL) xSemaphoreGive(s_tx_lock);
    if (old_session != NULL) session_destroy(old_session);
    if (old_tls != NULL) devlink_tls_ctx_free(old_tls);
    s_state = SESSION_DOWN;
    s_state_txt = "NONE";
}

static void devlink_attach_session(session_t *new_session, void *new_tls)
{
    if (s_tx_lock != NULL) xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    s_session = new_session;
    s_tls_cfg = new_tls;
    s_stream_dirty = false;
    if (s_tx_lock != NULL) xSemaphoreGive(s_tx_lock);
    s_state = (new_session != NULL) ? session_state(new_session) : SESSION_DOWN;
    s_state_txt = (new_session != NULL) ? session_state_name(s_state) : "NONE";
    s_prev_state = SESSION_DOWN;
    s_hello_sent = false;
    s_ready_notified = false;
}

static esp_err_t devlink_reload_psk_cfg_safe(void)
{
    uint8_t new_psk[32];
    memset(new_psk, 0, sizeof(new_psk));
    esp_err_t psk_err = link_psk_load(new_psk);
    if (psk_err != ESP_OK) {
        ESP_LOGW(TAG, "热生效重载失败：link_psk 读取/校验失败（%s）", esp_err_to_name(psk_err));
        return psk_err;
    }

    const char *node_id = (s_cfg.get_node_id != NULL) ?
                          s_cfg.get_node_id(s_cfg.identity_ctx) : NULL;
    if (!devlink_psk_identity_valid(node_id)) {
        ESP_LOGE(TAG, "热生效重载失败：node_id 不可用/非法（PSK identity 必须为 1..64 可打印 ASCII）");
        memset(new_psk, 0, sizeof(new_psk));
        return ESP_ERR_INVALID_STATE;
    }
    char new_identity[65];
    memset(new_identity, 0, sizeof(new_identity));
    size_t nid_len = strlen(node_id);
    memcpy(new_identity, node_id, nid_len);

    link_cfg_t new_cfg;
    esp_err_t cfg_err = link_cfg_load(&new_cfg);
    if (cfg_err != ESP_OK) {
        ESP_LOGW(TAG, "热生效重载：link_cfg_load 失败（%s），回退编译期默认值", esp_err_to_name(cfg_err));
        if (link_cfg_load_defaults(&new_cfg) != ESP_OK) {
            memset(new_psk, 0, sizeof(new_psk));
            return ESP_ERR_INVALID_ARG;
        }
    }

    uint8_t old_psk[32];
    bool old_psk_valid = s_psk_valid;
    char old_identity[65];
    link_cfg_t old_cfg;
    memset(old_psk, 0, sizeof(old_psk));
    memcpy(old_psk, s_psk, sizeof(old_psk));
    memcpy(old_identity, s_psk_identity, sizeof(old_identity));
    old_cfg = s_link_cfg;

    memcpy(s_psk, new_psk, sizeof(s_psk));
    s_psk_valid = true;
    memcpy(s_psk_identity, new_identity, sizeof(s_psk_identity));
    s_link_cfg = new_cfg;

    void *new_tls = devlink_tls_ctx_new(&s_link_cfg);
    session_t *new_session = (new_tls != NULL) ? devlink_session_build(new_tls) : NULL;
    if (new_tls == NULL || new_session == NULL) {
        ESP_LOGE(TAG, "热生效重载失败：构造新 tls/session 失败（内存？）—— 保留旧会话");
        if (new_session != NULL) session_destroy(new_session);
        if (new_tls != NULL) devlink_tls_ctx_free(new_tls);
        memcpy(s_psk, old_psk, sizeof(s_psk));
        s_psk_valid = old_psk_valid;
        memcpy(s_psk_identity, old_identity, sizeof(s_psk_identity));
        s_link_cfg = old_cfg;
        memset(new_psk, 0, sizeof(new_psk));
        memset(old_psk, 0, sizeof(old_psk));
        return ESP_ERR_NO_MEM;
    }

    devlink_destroy_session_and_tls();
    devlink_attach_session(new_session, new_tls);
    ESP_LOGI(TAG, "热生效重载成功：host=%s port=%u（PSK 来自加密 NVS，无需重启）",
             s_link_cfg.host, (unsigned)s_link_cfg.port);
    memset(new_psk, 0, sizeof(new_psk));
    memset(old_psk, 0, sizeof(old_psk));
    return ESP_OK;
}

int device_link_apply_cfg(const struct link_cfg *cfg)
{
    if (cfg == NULL) return ESP_ERR_INVALID_ARG;
    const link_cfg_t *c = (const link_cfg_t *)cfg;
    if (!link_cfg_validate(c)) return ESP_ERR_INVALID_ARG;
    if (!devlink_wanted() || s_session == NULL) return ESP_ERR_INVALID_STATE;

    portENTER_CRITICAL(&s_link_lock);
    s_pending_cfg = *c;
    s_pending_cfg_valid = true;
    portEXIT_CRITICAL(&s_link_lock);

    ESP_LOGI(TAG, "已登记新连接配置：%s:%u（链路任务安全点重连）",
             c->host, (unsigned)c->port);
    return ESP_OK;
}

static link_result_t dl_tx_write_session(void *ctx, const uint8_t *data, size_t len,
                                         size_t *progress)
{
    return session_send((session_t *)ctx, data, len, progress);
}

static bool devlink_send_payload(const uint8_t *payload, size_t len, const char *what)
{
    if (payload == NULL || len == 0 || len > DEV_LINK_TX_PAYLOAD_MAX) {
        ESP_LOGE(TAG, "%s：上行载荷长度 %u 超出本路径上限 %u —— 拒绝发送"
                      "（宁可不发，也不发半条帧）",
                 what, (unsigned)len, (unsigned)DEV_LINK_TX_PAYLOAD_MAX);
        return false;
    }
    if (s_tx_lock == NULL) return false;
    bool became_dirty = false;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    session_t *sess = s_session;
    int rc = dl_tx_to_esp_err(DL_TX_NOT_READY);
    if (s_stream_dirty) {
        rc = dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
        ESP_LOGE(TAG, "%s：流已污染，拒绝发送（等待会话重建）", what);
    } else if (sess != NULL) {
        dl_tx_t tx;
        memset(&tx, 0, sizeof(tx));
        tx.write = dl_tx_write_session;
        tx.ctx = sess;
        tx.scratch = s_tx_scratch;
        tx.scratch_cap = sizeof(s_tx_scratch);
        rc = dl_tx_send_frame(&tx, payload, len, 0u);
        if (rc == dl_tx_to_esp_err(DL_TX_STREAM_DIRTY)) {
            s_stream_dirty = true;
            became_dirty = true;
            ESP_LOGE(TAG, "%s：流已污染（已写出部分后不可续写）—— 标记会话重建，禁止继续发送", what);
        } else if (rc != 0) {
            ESP_LOGE(TAG, "%s：发送失败 rc=0x%x", what, (unsigned)rc);
        }
    } else {
        ESP_LOGE(TAG, "%s：发送失败（会话未建立）", what);
    }
    xSemaphoreGive(s_tx_lock);
    if (became_dirty) devlink_mark_rebuild_pending();
    return rc == 0;
}

int device_link_send(const uint8_t *payload, size_t len)
{
    if (!s_enabled || !s_running || s_tx_lock == NULL) {
        return dl_tx_to_esp_err(DL_TX_NOT_READY);
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    session_t *sess = s_session;
    int rc;
    bool became_dirty = false;
    if (s_stream_dirty) {
        rc = dl_tx_to_esp_err(DL_TX_STREAM_DIRTY);
    } else if (sess == NULL || !device_link_uplink_ready(session_state(sess))) {
        rc = dl_tx_to_esp_err(DL_TX_NOT_READY);
    } else {
        dl_tx_t tx;
        memset(&tx, 0, sizeof(tx));
        tx.write = dl_tx_write_session;
        tx.ctx = sess;
        tx.scratch = s_tx_scratch;
        tx.scratch_cap = sizeof(s_tx_scratch);
        rc = dl_tx_send_frame(&tx, payload, len, 0u);
        if (rc == dl_tx_to_esp_err(DL_TX_STREAM_DIRTY)) {
            s_stream_dirty = true;
            became_dirty = true;
            ESP_LOGE(TAG, "send 流污染：已写出部分后不可续写 ⇒ 标记会话重建，禁止继续发送（载荷 %u B）",
                     (unsigned)len);
        } else if (rc == dl_tx_to_esp_err(DL_TX_RETRY)) {
            ESP_LOGW(TAG, "send 背压：重试 %u 次后仍未写出（载荷 %u B）",
                     (unsigned)tx.stats.retries, (unsigned)len);
        } else if (rc != 0) {
            ESP_LOGW(TAG, "send 失败 rc=0x%x（framed=%u too_big=%u encode_failed=%u failed=%u）",
                     (unsigned)rc, (unsigned)tx.stats.framed, (unsigned)tx.stats.too_big,
                     (unsigned)tx.stats.encode_failed, (unsigned)tx.stats.failed);
        }
    }
    xSemaphoreGive(s_tx_lock);
    if (became_dirty) devlink_mark_rebuild_pending();
    if (rc == dl_tx_to_esp_err(DL_TX_RETRY)) vTaskDelay(1);
    return rc;
}

bool device_link_is_ready(void)
{
    return s_enabled && s_running && s_state == SESSION_READY;
}

const char *device_link_state_name(void)
{
    return EHOME_DEVLINK_ENABLED ? s_state_txt : "DISABLED";
}

static void devlink_task(void *arg)
{
    (void)arg;
    session_t *s = s_session;
    session_state_t last = (s != NULL) ? session_state(s) : SESSION_DOWN;
    s_state = last;
    s_state_txt = session_state_name(last);

    ESP_LOGI(TAG, "3.0 链路任务启动：host=%s port=%d max_payload=%d 初始状态=%s",
             s_link_cfg.host, (int)s_link_cfg.port,
             (int)CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD, s_state_txt);

    for (;;) {
        if (s_stop_requested) break;
        const bool net_up = (s_cfg.network_up != NULL) ?
                            s_cfg.network_up(s_cfg.network_ctx) : false;

        {
            bool reload_pending = false;
            bool cfg_valid = false;
            bool rebuild_pending = false;
            bool psk_valid = false;
            bool have_cfg = false;
            link_cfg_t new_cfg;
            memset(&new_cfg, 0, sizeof(new_cfg));

            portENTER_CRITICAL(&s_link_lock);
            reload_pending = s_reload_psk_pending;
            cfg_valid = s_pending_cfg_valid;
            rebuild_pending = s_rebuild_pending;
            psk_valid = s_psk_valid;
            devlink_reload_action_t act = devlink_reload_action_decide(
                reload_pending, cfg_valid, rebuild_pending, psk_valid);
            if (act == DEVLINK_RELOAD_ACTION_RELOAD_NVS) {
                s_reload_psk_pending = false;
            } else if (act == DEVLINK_RELOAD_ACTION_REBUILD_CFG ||
                       act == DEVLINK_RELOAD_ACTION_CLEAR_SESSION) {
                if (cfg_valid) {
                    new_cfg = s_pending_cfg;
                    s_pending_cfg_valid = false;
                    have_cfg = true;
                } else if (rebuild_pending) {
                    new_cfg = s_link_cfg;
                    s_rebuild_pending = false;
                    have_cfg = true;
                }
            }
            portEXIT_CRITICAL(&s_link_lock);

            if (act == DEVLINK_RELOAD_ACTION_RELOAD_NVS) {
                esp_err_t r = devlink_reload_psk_cfg_safe();
                portENTER_CRITICAL(&s_link_lock);
                s_reload_result = r;
                portEXIT_CRITICAL(&s_link_lock);
                if (s_reload_done != NULL) xSemaphoreGive(s_reload_done);
                if (r == ESP_OK) {
                    s = s_session;
                    last = SESSION_DOWN;
                    s_prev_state = SESSION_DOWN;
                    s_hello_sent = false;
                    s_ready_notified = false;
                    s_state = (s_session != NULL) ? session_state(s_session) : SESSION_DOWN;
                    s_state_txt = (s_session != NULL) ? session_state_name(s_state) : "NONE";
                }
            } else if (act == DEVLINK_RELOAD_ACTION_CLEAR_SESSION) {
                ESP_LOGW(TAG, "安全点清空链路会话（无有效 PSK/identity）—— 等待热生效");
                devlink_destroy_session_and_tls();
                s = NULL;
                last = SESSION_DOWN;
                s_prev_state = SESSION_DOWN;
                s_hello_sent = false;
                s_ready_notified = false;
            } else if (act == DEVLINK_RELOAD_ACTION_REBUILD_CFG && have_cfg) {
                ESP_LOGI(TAG, "重建设备链路：cfg_change=1");
                portENTER_CRITICAL(&s_link_lock);
                s_link_cfg = new_cfg;
                portEXIT_CRITICAL(&s_link_lock);

                void *new_tls = devlink_tls_ctx_new(&s_link_cfg);
                if (new_tls == NULL) {
                    ESP_LOGE(TAG, "重建链路失败：tls 配置构造失败（内存/PSK 配置？）");
                    s_prev_state = SESSION_DOWN;
                    s_hello_sent = false;
                    s_ready_notified = false;
                    portENTER_CRITICAL(&s_link_lock);
                    s_rebuild_pending = true;
                    portEXIT_CRITICAL(&s_link_lock);
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    continue;
                }
                session_t *new_session = devlink_session_build(new_tls);
                if (new_session == NULL) {
                    ESP_LOGE(TAG, "重建链路失败：session_create 失败（参数/内存）");
                    devlink_tls_ctx_free(new_tls);
                    s_prev_state = SESSION_DOWN;
                    s_hello_sent = false;
                    s_ready_notified = false;
                    portENTER_CRITICAL(&s_link_lock);
                    s_rebuild_pending = true;
                    portEXIT_CRITICAL(&s_link_lock);
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    continue;
                }
                devlink_destroy_session_and_tls();
                devlink_attach_session(new_session, new_tls);
                s = s_session;
                last = SESSION_DOWN;
                s_prev_state = SESSION_DOWN;
                s_hello_sent = false;
                s_ready_notified = false;
                ESP_LOGI(TAG, "设备链路已重建：host=%s port=%u",
                         s_link_cfg.host, (unsigned)s_link_cfg.port);
            }
        }

        if (s_session == NULL) {
            s_state = SESSION_DOWN;
            s_state_txt = "NONE";
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        s = s_session;
        if (!net_up) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        uint32_t delivered = 0;
        session_state_t st = session_poll(s, &delivered);
        s_state = st;
        if (dlhs_link_generation_changed(s_prev_state, st)) {
            s_hello_sent = false;
            s_ready_notified = false;
            if (s_cfg.clear_hello_nonce != NULL) s_cfg.clear_hello_nonce(s_cfg.hello_ctx);
            if (s_cfg.arm_hello_nonce == NULL ||
                !s_cfg.arm_hello_nonce(s_cfg.hello_ctx, &s_hello_nonce)) {
                s_hello_nonce = 0;
                ESP_LOGE(TAG, "链路代际更新（%s -> %s）：**取不到 nonce**，本轮不发 Hello（握手无法推进）",
                         session_state_name(s_prev_state), session_state_name(st));
            } else {
                ESP_LOGI(TAG, "链路代际更新（%s -> %s）：Hello 可重发，nonce=%u（来自握手 runtime）",
                         session_state_name(s_prev_state), session_state_name(st),
                         (unsigned)s_hello_nonce);
            }
        }
        s_prev_state = st;

        const bool ack_accepted = (s_cfg.hello_ack_accepted != NULL) ?
                                  s_cfg.hello_ack_accepted(s_cfg.hello_ctx) : false;
        switch (dlhs_decide(st, s_hello_sent, devlink_take_rx_type(), ack_accepted)) {
        case DLHS_SEND_HELLO: {
            uint8_t hello[DEVICE_LINK_HELLO_MAX_BYTES];
            size_t hlen = (s_cfg.encode_hello != NULL) ?
                          s_cfg.encode_hello(s_cfg.hello_ctx, hello, sizeof(hello), s_hello_nonce) : 0;
            if (hlen == 0) {
                ESP_LOGE(TAG, "Hello 构造失败（nonce=%u）—— 握手无法推进",
                         (unsigned)s_hello_nonce);
                break;
            }
            if (devlink_send_payload(hello, hlen, "Hello(0x01)")) {
                s_hello_sent = true;
                ESP_LOGI(TAG, "已发 Hello(0x01) payload=%u B（已成帧 %u B，等待 HelloAck）",
                         (unsigned)hlen, (unsigned)(hlen + WIRE_HEADER_BYTES));
            }
            break;
        }
        case DLHS_NOTE_HANDSHAKE:
            session_note_handshake(s);
            s_state = SESSION_READY;
            s_state_txt = session_state_name(SESSION_READY);
            if (!s_ready_notified) {
                s_ready_notified = true;
                if (s_cfg.on_ready != NULL) s_cfg.on_ready(s_cfg.on_ready_ctx);
            }
            ESP_LOGI(TAG, "HelloAck(0x12) 被应用层接受 ⇒ READY（退避计数归零）");
            break;
        case DLHS_DONE:
        case DLHS_IDLE:
        default:
            break;
        }

        {
            static devlink_rx_stats_t s_rx_stats_logged;
            static uint32_t s_rx_log_ms;
            bool changed = (s_rx_stats.dispatched != s_rx_stats_logged.dispatched) ||
                           (s_rx_stats.dropped_empty != s_rx_stats_logged.dropped_empty) ||
                           (s_rx_stats.dropped_type_mismatch != s_rx_stats_logged.dropped_type_mismatch);
            uint32_t now_ms = (uint32_t)(devlink_now_ms_cb() & 0xFFFFFFFFu);
            if (changed && (s_rx_log_ms == 0u || (now_ms - s_rx_log_ms) >= 5000u)) {
                s_rx_log_ms = now_ms;
                s_rx_stats_logged = s_rx_stats;
                ESP_LOGI(TAG, "下行计数：派发=%u 空帧丢弃=%u 类型不一致丢弃=%u",
                         (unsigned)s_rx_stats.dispatched,
                         (unsigned)s_rx_stats.dropped_empty,
                         (unsigned)s_rx_stats.dropped_type_mismatch);
            }
        }

        if (st != last) {
            s_state_txt = session_state_name(st);
            ESP_LOGW(TAG, "状态 %s -> %s（重连尝试=%u）",
                     session_state_name(last), s_state_txt,
                     (unsigned)session_reconnect_attempt(s));
            if (st == SESSION_FATAL) {
                ESP_LOGE(TAG, "FATAL：重试无意义（本地配置类）。"
                              "请检查加密 NVS 中的设备链路 PSK（link_psk，经蓝牙配网写入）"
                              "与 node_id；时间源状态见 main 的 SNTP 日志");
            }
            last = st;
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (s_task_exited != NULL) xSemaphoreGive(s_task_exited);
    vTaskDelete(NULL);
}

int device_link_reload_psk(void)
{
    devlink_reload_gate_t gate = devlink_reload_gate(devlink_wanted(), s_link_inited,
                                                     s_task_started, s_reload_done != NULL);
    if (gate == DEVLINK_RELOAD_GATE_OK_NOOP) return ESP_OK;
    if (gate == DEVLINK_RELOAD_GATE_INVALID_STATE) return ESP_ERR_INVALID_STATE;
    while (xSemaphoreTake(s_reload_done, 0) == pdTRUE) { }
    portENTER_CRITICAL(&s_link_lock);
    s_reload_psk_pending = true;
    s_reload_result = ESP_ERR_INVALID_STATE;
    portEXIT_CRITICAL(&s_link_lock);
    if (xSemaphoreTake(s_reload_done, pdMS_TO_TICKS(DEVLINK_RELOAD_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "热生效重载等待链路任务超时（%d ms）", DEVLINK_RELOAD_WAIT_MS);
        return ESP_ERR_TIMEOUT;
    }
    return s_reload_result;
}

int device_link_init(const device_link_config_t *cfg)
{
    if (s_inited) return ESP_OK;
    if (cfg == NULL) return ESP_ERR_INVALID_ARG;
    if (cfg->on_message == NULL || cfg->arm_hello_nonce == NULL ||
        cfg->clear_hello_nonce == NULL || cfg->hello_ack_accepted == NULL ||
        cfg->encode_hello == NULL || cfg->get_node_id == NULL ||
        cfg->network_up == NULL || cfg->now_ms == NULL ||
        cfg->rand_permille == NULL || cfg->tls.io == NULL ||
        cfg->tls.ctx_new == NULL || cfg->tls.ctx_free == NULL) {
        ESP_LOGE(TAG, "device_link_init: 缺少必需回调/配置");
        return ESP_ERR_INVALID_ARG;
    }
    devlink_reset_runtime_flags();
    s_cfg = *cfg;
    s_enabled = devlink_wanted();
    s_psk_valid = false;
    memset(s_psk, 0, sizeof(s_psk));
    if (!s_enabled) {
        s_inited = true;
        s_link_inited = true;
        s_state_txt = "NONE";
        ESP_LOGI(TAG, "3.0 设备侧链路**未启用**（CONFIG_EHOME_DEVICE_LINK_ENABLED=n）："
                      "实现已编译进来，但不建任务、不分配堆、不发一个包");
        return ESP_OK;
    }

    s_state = SESSION_DOWN;
    s_state_txt = "NONE";
    s_prev_state = SESSION_DOWN;

    memset(s_psk_identity, 0, sizeof(s_psk_identity));
    const char *node_id = s_cfg.get_node_id(s_cfg.identity_ctx);
    if (!devlink_psk_identity_valid(node_id)) {
        ESP_LOGE(TAG, "设备 node_id 不可用/非法（PSK identity 必须为 1..64 可打印 ASCII）——"
                      "本地配置错误，暂不建立链路会话");
    } else {
        size_t nid_len = strlen(node_id);
        memcpy(s_psk_identity, node_id, nid_len);
        s_psk_identity[nid_len] = '\0';
    }
    {
        esp_err_t psk_err = link_psk_load(s_psk);
        s_psk_valid = (psk_err == ESP_OK);
        if (!s_psk_valid) {
            memset(s_psk, 0, sizeof(s_psk));
            if (psk_err == ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "未配置设备链路 PSK（加密 NVS link_psk 为空）——"
                              "链路任务常驻等待蓝牙配网热生效写入");
            } else {
                ESP_LOGE(TAG, "设备链路 PSK 读取/校验失败（%s）——"
                              "不发起 TLS 连接（fail-closed；不尝试证书/TLS1.2）",
                         esp_err_to_name(psk_err));
            }
        } else if (s_psk_identity[0] != '\0') {
            ESP_LOGI(TAG, "设备链路认证：TLS 1.3 external PSK（identity=%s，来源=加密NVS）",
                     s_psk_identity);
        }
    }

    devlink_place_t place = device_link_check_placement(
        (uint32_t)CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD,
        (uint32_t)CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN,
        variant_caps());
    if (place != DEVLINK_PLACE_OK) {
        const variant_caps_t *vc = variant_caps();
        ESP_LOGE(TAG, "拒绝启动：%s（需 %u B 连续块，型号 %s 上界 %u B）。"
                      "请调小 CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD",
                 devlink_place_name(place),
                 (unsigned)device_link_delim_bytes(CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD),
                 vc ? vc->name : "(null)", vc ? (unsigned)vc->internal_contiguous_max : 0u);
        devlink_reset_runtime_flags();
        return ESP_ERR_INVALID_STATE;
    }

    s_buf_place = devlink_buf_place(devlink_psram_available());
    const size_t rx_bytes = (size_t)CONFIG_EHOME_DEVICE_LINK_RX_BUF;
    const size_t delim_bytes =
        (size_t)device_link_delim_bytes((uint32_t)CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD);
    if (s_buf_place == DEVLINK_BUF_PLACE_PSRAM) {
        s_rx_buf = (uint8_t *)collector_mem_alloc_pref_psram(rx_bytes);
        s_delim_buf = (uint8_t *)collector_mem_alloc_pref_psram(delim_bytes);
    } else {
        s_rx_buf = (uint8_t *)malloc(rx_bytes);
        s_delim_buf = (uint8_t *)malloc(delim_bytes);
    }
    if (s_rx_buf == NULL || s_delim_buf == NULL) {
        ESP_LOGE(TAG, "链路缓冲分配失败（place=%s rx=%u delim=%u，internal free=%u largest=%u）"
                      " —— 不启动链路",
                 devlink_buf_place_name(s_buf_place), (unsigned)rx_bytes,
                 (unsigned)delim_bytes,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        devlink_free_bufs();
        devlink_reset_runtime_flags();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "链路缓冲放置=%s（rx=%u B、delim=%u B；internal largest 现在=%u）",
             devlink_buf_place_name(s_buf_place), (unsigned)rx_bytes,
             (unsigned)delim_bytes,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    s_tx_lock = xSemaphoreCreateMutex();
    s_reload_done = xSemaphoreCreateBinary();
    s_task_exited = xSemaphoreCreateBinary();
    if (s_tx_lock == NULL || s_reload_done == NULL || s_task_exited == NULL) {
        ESP_LOGE(TAG, "链路锁/信号量创建失败（内存？）—— 不启动链路");
        devlink_delete_sync_objects();
        devlink_free_bufs();
        devlink_reset_runtime_flags();
        return ESP_ERR_NO_MEM;
    }

    devlink_load_link_cfg();

    if (s_psk_valid && s_psk_identity[0] != '\0') {
        void *tls_cfg = devlink_tls_ctx_new(&s_link_cfg);
        if (tls_cfg == NULL) {
            ESP_LOGE(TAG, "tls 配置构造失败（内存？）—— 任务仍常驻等待热生效");
        } else {
            session_t *sess = devlink_session_build(tls_cfg);
            if (sess == NULL) {
                ESP_LOGE(TAG, "session_create 失败（参数/内存）—— 任务仍常驻等待热生效");
                devlink_tls_ctx_free(tls_cfg);
            } else {
                s_tls_cfg = tls_cfg;
                s_session = sess;
            }
        }
    } else {
        ESP_LOGW(TAG, "暂不建立链路会话（无有效 PSK/identity）——任务常驻等待蓝牙配网热生效");
    }

    s_inited = true;
    s_link_inited = true;
    return ESP_OK;
}

int device_link_start(void)
{
    if (!s_enabled) return ESP_OK;
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (s_task_started) return ESP_OK;
    s_stop_requested = false;
    /* 先置 running：xTaskCreate 可能立刻调度 dev_link，它会连接并触发 READY→
     * on_ready（crash_diag_report_pending）→ device_link_send；若 running 还是
     * false，首个 READY 副作用会被误判为未就绪而丢弃。 */
    s_running = true;
    s_task_started = true;
    BaseType_t ok = xTaskCreate(devlink_task, "dev_link", DEVLINK_TASK_STACK,
                                NULL, DEVLINK_TASK_PRIO, &s_task_handle);
    if (ok != pdPASS) {
        s_running = false;
        s_task_started = false;
        ESP_LOGE(TAG, "链路任务创建失败（需 %d B 连续栈）：free=%u largest=%u",
                 DEVLINK_TASK_STACK,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        devlink_destroy_session_and_tls();
        devlink_free_bufs();
        devlink_reset_runtime_flags();
        devlink_delete_sync_objects();
        s_inited = false;
        s_link_inited = false;
        return ESP_ERR_NO_MEM;
    }
    s_state = (s_session != NULL) ? session_state(s_session) : SESSION_DOWN;
    s_state_txt = (s_session != NULL) ? session_state_name(s_state) : "NONE";
    ESP_LOGI(TAG, "3.0 设备侧链路已启动：tls_esp -> session(link_tcp/link_rx_adapt/rx_pump/wire)");
    return ESP_OK;
}

void device_link_stop(void)
{
    if (!s_enabled) return;
    if (s_task_started) {
        s_stop_requested = true;
        s_running = false;
        if (s_task_exited == NULL ||
            xSemaphoreTake(s_task_exited, pdMS_TO_TICKS(15000)) != pdTRUE) {
            ESP_LOGW(TAG, "device_link_stop: 任务未在 15s 内退出，保留资源");
            return;
        }
        s_task_started = false;
    }
    s_running = false;
    devlink_destroy_session_and_tls();
    devlink_free_bufs();
    devlink_reset_runtime_flags();
    devlink_delete_sync_objects();
    s_inited = false;
    s_link_inited = false;
    s_psk_valid = false;
    memset(s_psk, 0, sizeof(s_psk));
    memset(s_psk_identity, 0, sizeof(s_psk_identity));
}

#endif /* !DEVICE_LINK_HOST_TEST */
