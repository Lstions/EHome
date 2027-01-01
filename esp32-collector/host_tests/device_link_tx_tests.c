/* device_link_tx_tests.c —— device_link 上行成帧/分类/续写/READY 门控的**纯判定**（宿主可测）
 *
 * ## 为什么这些断言值得存在
 *
 * 1. **"能否上行"的判据**（device_link_uplink_ready）。若把 WAIT_HANDSHAKE 也算 true，
 *    普通上行会在应用层握手前被发出/静默丢弃。
 * 2. **PARTIAL 必须续写**：dl_tx_send_frame 保留 progress 继续从已写位置发送，
 *    不重新成帧、不重置 progress、不重发前缀；只有已写出部分后遇到不可续写错误
 *    才归 STREAM_DIRTY（调用方失败/重建，绝不重发整帧）。
 * 3. 断言的是**线上字节**：部分写场景最终必须恰好一条完整帧（无重复前缀）。
 */
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "device_link_tx.h"

static int s_failures = 0;
#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d  ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
            s_failures++;                                                    \
        }                                                                    \
    } while (0)

/* ════════ 1. "能否上行"只认 READY ════════ */
static void test_only_ready_counts_as_up(void)
{
    CHECK(device_link_uplink_ready(SESSION_READY) == true,
          "READY 必须是可上行");

    /* 其余四个状态**全部**不可上行。逐个断言而不是一句 !=READY：
     * 逐个才能在将来新增状态时立刻发现"新状态没被归类"。 */
    CHECK(device_link_uplink_ready(SESSION_DOWN) == false, "DOWN 不可上行");
    CHECK(device_link_uplink_ready(SESSION_BACKOFF) == false, "BACKOFF 不可上行");
    CHECK(device_link_uplink_ready(SESSION_FATAL) == false, "FATAL 不可上行");

    /* ⭐ 最关键的一条：WAIT_HANDSHAKE **不算**可上行。
     * 链路是通的（TLS 已连），但应用层未握手 ⇒ 投给它就是静默丢弃。
     * 这条若写成 true，症状是"帧消失且没有任何错误"。 */
    CHECK(device_link_uplink_ready(SESSION_WAIT_HANDSHAKE) == false,
          "WAIT_HANDSHAKE 不算可上行（链路通但应用层未就绪）—— "
          "算 true 会让 transport_broadcast 把帧投给发不出去的链路，表现为静默丢弃");
}

/* ════════ 2. 整帧写出 = DONE ════════ */
static void test_full_write_is_done(void)
{
    CHECK(dl_tx_classify(LINK_SENT_FULL, 100, 100) == DL_TX_DONE,
          "progress==len 且 FULL ⇒ DONE");
    /* 契约不符（FULL 但 progress<len）⇒ 保守按"流已污染"，不当作成功。 */
    CHECK(dl_tx_classify(LINK_SENT_FULL, 50, 100) == DL_TX_STREAM_DIRTY,
          "FULL 却 progress<len（link 层违约）⇒ 必须按 STREAM_DIRTY，不能当成功");
}

/* ════════ 3. ⭐ PARTIAL 续写 vs 不可续写错误 STREAM_DIRTY ════════ */
static void test_partial_write_classification(void)
{
    /* PARTIAL/BACKPRESSURE 且未完成 ⇒ 可继续从 progress 写，不是流污染。 */
    CHECK(dl_tx_classify(LINK_SENT_PARTIAL, 40, 100) == DL_TX_RETRY,
          "PARTIAL 已写出 40/100 ⇒ RETRY（调用方从 progress 续写，不得重发前缀）");
    CHECK(dl_tx_classify(LINK_SENT_PARTIAL, 0, 100) == DL_TX_RETRY,
          "PARTIAL 但 progress==0 ⇒ 仍可重试");
    CHECK(dl_tx_classify(LINK_BACKPRESSURE, 40, 100) == DL_TX_RETRY,
          "BACKPRESSURE 且本次未推进（累计 40/100）⇒ 从同一 progress 重试");
    CHECK(dl_tx_classify(LINK_BACKPRESSURE, 0, 100) == DL_TX_RETRY,
          "BACKPRESSURE 且一字节没写出 ⇒ RETRY（整帧重发安全）");

    /* 已写出部分后遇到不可续写错误 ⇒ STREAM_DIRTY（流里已有半帧）。 */
    CHECK(dl_tx_classify(LINK_FATAL, 1, 100) == DL_TX_STREAM_DIRTY,
          "FATAL 但已写出 1 字节 ⇒ STREAM_DIRTY（不是 NOT_READY —— 流已脏）");
    CHECK(dl_tx_classify(LINK_NOT_READY, 40, 100) == DL_TX_STREAM_DIRTY,
          "NOT_READY 但已写出 40/100 ⇒ STREAM_DIRTY");
    CHECK(dl_tx_classify(LINK_PAYLOAD_TOO_BIG, 40, 100) == DL_TX_STREAM_DIRTY,
          "TOO_BIG 但已写出 40/100 ⇒ STREAM_DIRTY");
    CHECK(dl_tx_classify((link_result_t)999, 40, 100) == DL_TX_STREAM_DIRTY,
          "未知结果但已写出部分 ⇒ STREAM_DIRTY");

    /* 对照：progress==0 时按原错误分类，重试整帧安全。 */
    CHECK(dl_tx_classify(LINK_NOT_READY, 0, 100) == DL_TX_NOT_READY,
          "NOT_READY 且未写出 ⇒ NOT_READY");
    CHECK(dl_tx_classify(LINK_FATAL, 0, 100) == DL_TX_NOT_READY,
          "FATAL 且未写出 ⇒ NOT_READY");
    CHECK(dl_tx_classify(LINK_PAYLOAD_TOO_BIG, 0, 100) == DL_TX_TOO_BIG,
          "TOO_BIG 且未写出 ⇒ TOO_BIG");
}

/* ════════ 4. 未就绪 / 超 MTU ════════ */
static void test_not_ready_and_too_big(void)
{
    CHECK(dl_tx_classify(LINK_NOT_READY, 0, 100) == DL_TX_NOT_READY,
          "NOT_READY ⇒ NOT_READY");
    CHECK(dl_tx_classify(LINK_FATAL, 0, 100) == DL_TX_NOT_READY,
          "FATAL 且未写出 ⇒ NOT_READY");
    CHECK(dl_tx_classify(LINK_PAYLOAD_TOO_BIG, 0, 20000) == DL_TX_TOO_BIG,
          "超 MTU ⇒ TOO_BIG（重试无用，调用方必须分片或拒绝）");

    /* 未知取值必须保守（不能默认成功）。 */
    CHECK(dl_tx_classify((link_result_t)999, 0, 100) == DL_TX_NOT_READY,
          "未知 link_result ⇒ 保守 NOT_READY，绝不能默认 DONE");
}

/* ════════ 5. 映射到 esp_err：**成功只有一种，且不是 0 以外的任何值** ════════ */
static void test_esp_err_mapping(void)
{
    CHECK(dl_tx_to_esp_err(DL_TX_DONE) == 0, "DONE ⇒ ESP_OK(0)");

    /* 关键性质：除 DONE 外**都不得**返回 0。
     * 否则上层会把"没发出去"当成功 —— D-01 的病根就是压平错误。 */
    const dl_tx_result_t bad[] = { DL_TX_RETRY, DL_TX_NOT_READY,
                                     DL_TX_TOO_BIG, DL_TX_STREAM_DIRTY };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(dl_tx_to_esp_err(bad[i]) != 0,
              "非 DONE 的分类 %s 不得映射为 ESP_OK(0)",
              dl_tx_result_name(bad[i]));
    }

    /* 可重试与不可重试必须**可区分**：否则调用方无法决定"稍后再来"还是"换路"。 */
    CHECK(dl_tx_to_esp_err(DL_TX_RETRY) != dl_tx_to_esp_err(DL_TX_NOT_READY),
          "RETRY 与 NOT_READY 必须映射到不同错误码（调用方处置不同）");
    CHECK(dl_tx_to_esp_err(DL_TX_TOO_BIG) != dl_tx_to_esp_err(DL_TX_STREAM_DIRTY),
          "TOO_BIG 与 STREAM_DIRTY 必须可区分（前者分片、后者重建链路）");
}

/* ════════ 6. 名字非空（日志/诊断会打印）════════ */
static void test_names_nonempty(void)
{
    const dl_tx_result_t all[] = { DL_TX_DONE, DL_TX_RETRY, DL_TX_NOT_READY,
                                     DL_TX_TOO_BIG, DL_TX_STREAM_DIRTY };
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        CHECK(dl_tx_result_name(all[i])[0] != '\0', "分类名不应为空");
    }
    CHECK(dl_tx_result_name((dl_tx_result_t)999) != NULL, "未知枚举应返回非 NULL");
}


/* ════════ 9. 上行成帧（task-32）—— 本段的理由见 §134 ════════
 *
 * ## 为什么这几条断言值钱
 *
 * 生产上行曾经**全程不成帧**（唯一会写 magic 的 wire_encode_header 在生产代码里
 * 零调用）⇒ 后端 protoframe.DecodeHeader 一律 ErrMagic ⇒ 链路永远进不了 READY。
 * 而当时**宿主 107/107、对锚 rc=0、后端 31 包、17 条门禁全绿**。
 *
 * 它能活下来是因为：出问题的那段代码在 #ifndef SESSION_TRANSPORT_HOST_TEST 里，
 * 宿主测试**结构上看不到**；而对锚客户端**自己拼了 12 B 头**
 * （即对锚证明的是"另一个程序"）。
 *
 * ⇒ 现在成帧编排在**宿主可编段**，且下面断言的是**回调收到的字节**：
 *   "有人把 devlink_encode_frame 这一行删掉"会**立刻**在这里变红。
 */

#include <string.h>
#include "wire.h"   /* WIRE_MAGIC / WIRE_HEADER_BYTES / WIRE_VER —— 判据唯一来源 */

typedef struct {
    uint8_t       buf[4096];
    size_t        len;
    int           calls;
    link_result_t next;      /* 下一次返回什么 */
} cap_t;

static link_result_t cap_write(void *ctx, const uint8_t *data, size_t len, size_t *progress)
{
    cap_t *c = (cap_t *)ctx;
    c->calls++;
    /* ⚠ 契约（link.h + dl_tx_classify 都按它判）：
     *   LINK_SENT_FULL  ⇒ *progress 必须被推进到 len，否则分类器按"未完成"处理
     *   LINK_SENT_PARTIAL ⇒ 只写了一部分，progress 推进到实际写出量，
     *                       调用方从这里**续写**（绝不重发整帧）
     * 我第一版忘了推进 progress，于是 LINK_SENT_FULL 被判成 STREAM_DIRTY
     * （rc=257）—— 这恰好说明那些断言**真的在看线上的字节**，不是在看返回值。 */
    if (c->next == LINK_SENT_PARTIAL && *progress == 0) {
        size_t half = len / 2;
        memcpy(c->buf, data, half);      /* 只落下前半 */
        c->len = half;
        *progress = half;                /* 推进到实际写出量 */
        c->next = LINK_SENT_FULL;        /* 下一次写完 */
        return LINK_SENT_PARTIAL;
    }
    if (c->next == LINK_BACKPRESSURE && *progress == 0 && c->calls == 1) {
        /* 第一次：**一个字节都没写出**（link.h 对 BACKPRESSURE 的契约），
         * progress 保持 0 ⇒ 调用方重发整帧是安全的。 */
        return LINK_BACKPRESSURE;
    }
    /* 整帧写出：把 data 中尚未写出的剩余部分接到已写下的后面。 */
    size_t from = *progress;
    if (from > len) return LINK_FATAL;
    memcpy(c->buf + from, data + from, len - from);
    c->len = len;
    *progress = len;                     /* == 整帧长度 ⇒ 分类为 DONE */
    return LINK_SENT_FULL;
}

static void test_uplink_is_framed(void)
{
    cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.next = LINK_SENT_FULL;
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = cap_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    /* 最小 payload：首字节是**消息类型**（0x23 = device_op ACK）。
     * 值本身不重要，重要的是它与帧头 type 必须相等 —— 后端
     * manager.go:418 会强校验，不一致即丢弃（FrameTypeMismatchTotal）。 */
    const uint8_t payload[] = { 0x23, 0x08, 0x00, 0x12, 0x0a, 0x01, 0x41 };
    int rc = dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    CHECK(rc == 0, "成帧+发送应成功，实际 rc=%d", rc);
    CHECK(cap.calls == 1, "应只调用一次 write，实际 %d", cap.calls);

    const size_t want = WIRE_HEADER_BYTES + sizeof(payload);
    CHECK(cap.len == want,
          "线上长度应为 header(%u)+payload(%u)=%u，实际 %u —— 若等于 payload 长度，说明成帧被删掉了",
          (unsigned)WIRE_HEADER_BYTES, (unsigned)sizeof(payload), (unsigned)want,
          (unsigned)cap.len);
    CHECK(cap.len > sizeof(payload),
          "线上字节数(%u)必须大于载荷(%u)，否则就是没成帧",
          (unsigned)cap.len, (unsigned)sizeof(payload));
    CHECK(cap.buf[0] == 0x45 && cap.buf[1] == 0x48,
          "magic 必须是 0x45 0x48，实际 0x%02X 0x%02X", cap.buf[0], cap.buf[1]);
    CHECK(cap.buf[2] == (uint8_t)WIRE_VER, "ver 应为 0x%02X，实际 0x%02X",
          (unsigned)WIRE_VER, cap.buf[2]);
    CHECK(cap.buf[3] == payload[0],
          "帧头 type 必须等于 payload[0]=0x%02X（后端强校验），实际 0x%02X",
          payload[0], cap.buf[3]);
    CHECK(cap.buf[4] == 0x00 && cap.buf[5] == 0x00,
          "flags 应为 0（不置 CRC 位，与后端下行对称），实际 0x%02X 0x%02X",
          cap.buf[4], cap.buf[5]);
    {
        const unsigned plen = ((unsigned)cap.buf[10] << 8) | cap.buf[11];
        CHECK(plen == (unsigned)sizeof(payload),
              "payload_len 大端应为 %u，实际 %u", (unsigned)sizeof(payload), plen);
    }
    CHECK(memcmp(cap.buf + WIRE_HEADER_BYTES, payload, sizeof(payload)) == 0,
          "头之后的载荷必须逐字节原样");
}

static void test_uplink_framing_refusals(void)
{
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    cap_t cap;
    memset(&cap, 0, sizeof(cap));
    memset(&tx, 0, sizeof(tx));
    tx.write = cap_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);
    const uint8_t p[] = { 0x23, 0x01 };

    CHECK(dl_tx_send_frame(&tx, p, 0, 0) != 0, "空载荷必须被拒（取不到 type）");
    CHECK(dl_tx_send_frame(&tx, NULL, 2, 0) != 0, "NULL 载荷必须被拒");
    CHECK(cap.calls == 0, "被拒的帧不得触发 write，实际 %d 次", cap.calls);

    static uint8_t big[DEV_LINK_TX_PAYLOAD_MAX + 1];
    memset(big, 0x23, sizeof(big));
    CHECK(dl_tx_send_frame(&tx, big, sizeof(big), 0) != 0, "超上界必须被拒");
    CHECK(tx.stats.too_big >= 1, "超上界必须计数（可观测），实际 %u",
          (unsigned)tx.stats.too_big);
    CHECK(cap.calls == 0, "超界的帧不得触发 write");

    dl_tx_t tx2 = tx;
    tx2.stats.too_big = 0;
    tx2.scratch_cap = DEV_LINK_TX_FRAME_MAX - 1;
    CHECK(dl_tx_send_frame(&tx2, p, sizeof(p), 0) != 0, "scratch 不足必须被拒");
    CHECK(tx2.stats.too_big >= 1, "scratch 不足也要计数");
}

static void test_uplink_backpressure_retries_without_duplicating(void)
{
    /* 背压重试：线上不得出现重复前缀（D-30）。 */
    cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.next = LINK_BACKPRESSURE;
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = cap_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    const uint8_t payload[] = { 0x23, 0x08, 0x00, 0x12, 0x0a, 0x01, 0x42 };
    int rc = dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    CHECK(rc == 0, "背压后重试应能成功，实际 rc=%d", rc);
    CHECK(cap.calls >= 2, "背压应触发重试（至少 2 次 write），实际 %d", cap.calls);
    CHECK(tx.stats.retries >= 1, "背压重试应计数，实际 %u", (unsigned)tx.stats.retries);
    CHECK(cap.len == WIRE_HEADER_BYTES + sizeof(payload),
          "重试后线上应恰好一条完整帧 %u 字节，实际 %u（多了=重复写，D-30）",
          (unsigned)(WIRE_HEADER_BYTES + sizeof(payload)), (unsigned)cap.len);
    CHECK(cap.buf[0] == 0x45 && cap.buf[1] == 0x48, "重试后 magic 仍必须正确");
    CHECK(cap.buf[3] == payload[0], "重试后 type 仍必须等于 payload[0]");
    CHECK(memcmp(cap.buf + WIRE_HEADER_BYTES, payload, sizeof(payload)) == 0,
          "重试后载荷必须逐字节原样");
}

/* 通用分块写驱动：每次只写 chunk 字节，可选指定某次调用返回背压或错误。
 * 严格按 link 契约：data 是整帧，*progress 是累计写出量，写入 data[*progress..]。 */
typedef struct {
    uint8_t       buf[4096];
    size_t        len;
    int           calls;
    size_t        chunk;              /* 每次最多写多少；0 = 全部剩余 */
    int           backpressure_at;    /* 1-based：该次返回 LINK_BACKPRESSURE；0 无 */
    int           fail_at;            /* 1-based：该次返回 fail_result；0 无 */
    link_result_t fail_result;
} chunk_cap_t;

static link_result_t chunk_write(void *ctx, const uint8_t *data, size_t len, size_t *progress)
{
    chunk_cap_t *c = (chunk_cap_t *)ctx;
    c->calls++;
    if (c->fail_at > 0 && c->calls == c->fail_at) {
        return c->fail_result;
    }
    if (c->backpressure_at > 0 && c->calls == c->backpressure_at) {
        return LINK_BACKPRESSURE;
    }
    if (*progress > len) return LINK_FATAL;
    const size_t remaining = len - *progress;
    if (remaining == 0) return LINK_SENT_FULL;
    size_t n = (c->chunk == 0 || c->chunk > remaining) ? remaining : c->chunk;
    memcpy(c->buf + *progress, data + *progress, n);
    *progress += n;
    c->len = *progress;
    return (*progress == len) ? LINK_SENT_FULL : LINK_SENT_PARTIAL;
}

static void test_uplink_partial_write_continues_without_duplicating(void)
{
    chunk_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.chunk = 7;   /* 小分块，强制多次 PARTIAL */
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = chunk_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    const uint8_t payload[] = { 0x23, 0x08, 0x00, 0x12, 0x0a, 0x01, 0x43, 0x55, 0x66 };
    const size_t frame_len = WIRE_HEADER_BYTES + sizeof(payload);
    uint8_t expected[DEV_LINK_TX_FRAME_MAX];
    size_t expected_len = 0;
    CHECK(devlink_encode_frame(expected, sizeof(expected), payload, sizeof(payload), 0,
                               &expected_len) == DEVLINK_FRAME_OK,
          "参考成帧应成功");

    int rc = dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    CHECK(rc == 0, "多次 PARTIAL 后应续写完成，实际 rc=0x%x", (unsigned)rc);
    CHECK(cap.calls > 1, "应发生多次写调用（续写），实际 %d", cap.calls);
    CHECK(cap.len == frame_len,
          "线上应恰好一条完整帧 %u 字节（无重复前缀），实际 %u",
          (unsigned)frame_len, (unsigned)cap.len);
    CHECK(expected_len == frame_len, "参考帧长应等于 header+payload");
    CHECK(memcmp(cap.buf, expected, frame_len) == 0,
          "线上字节必须与唯一一次成帧的结果逐字节一致（不得重发前缀/重复成帧）");
}

static void test_uplink_partial_then_backpressure_continues(void)
{
    chunk_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.chunk = 10;
    cap.backpressure_at = 2;   /* 第一次 PARTIAL 后插入一次背压 */
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = chunk_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    const uint8_t payload[] = { 0x23, 0x08, 0x00, 0x12, 0x0a, 0x01, 0x44, 0x77, 0x88, 0x99 };
    const size_t frame_len = WIRE_HEADER_BYTES + sizeof(payload);
    int rc = dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    CHECK(rc == 0, "PARTIAL 后遇背压应继续并最终完成，实际 rc=0x%x", (unsigned)rc);
    CHECK(cap.calls >= 4, "应包含 PARTIAL/背压/续写多次调用，实际 %d", cap.calls);
    CHECK(tx.stats.retries >= 1, "背压重试应计数，实际 %u", (unsigned)tx.stats.retries);
    CHECK(cap.len == frame_len,
          "线上应恰好一条完整帧 %u 字节，实际 %u",
          (unsigned)frame_len, (unsigned)cap.len);
    CHECK(cap.buf[0] == 0x45 && cap.buf[1] == 0x48, "magic 必须正确");
    CHECK(cap.buf[3] == payload[0], "type 必须等于 payload[0]");
    CHECK(memcmp(cap.buf + WIRE_HEADER_BYTES, payload, sizeof(payload)) == 0,
          "载荷必须逐字节原样（无重复前缀）");
}

static void test_uplink_partial_then_error_is_stream_dirty(void)
{
    chunk_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.chunk = 10;
    cap.fail_at = 2;            /* 先写 10 B，再返回 FATAL */
    cap.fail_result = LINK_FATAL;
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = chunk_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    const uint8_t payload[] = { 0x23, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
    int rc = dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    CHECK(rc == dl_tx_to_esp_err(DL_TX_STREAM_DIRTY),
          "已写出部分后遇不可续写错误必须返回 STREAM_DIRTY，实际 rc=0x%x", (unsigned)rc);
    CHECK(cap.calls == 2, "STREAM_DIRTY 后不得再写（不得重发整帧），实际 %d", cap.calls);
    CHECK(cap.len == 10, "线上只应有已写出的 10 字节（半帧），实际 %u", (unsigned)cap.len);
    CHECK(tx.stats.failed >= 1, "失败必须计数，实际 %u", (unsigned)tx.stats.failed);
}

static void test_uplink_attempts_exhausted_with_partial_is_stream_dirty(void)
{
    chunk_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.chunk = 1;              /* 每次只前进 1 字节，必然触及总尝试上限 */
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = chunk_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    uint8_t payload[100];
    payload[0] = 0x23;
    for (size_t i = 1; i < sizeof(payload); i++) payload[i] = (uint8_t)i;
    int rc = dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    CHECK(rc == dl_tx_to_esp_err(DL_TX_STREAM_DIRTY),
          "续写轮次耗尽且已写出部分必须 STREAM_DIRTY（不得返回可重试整帧），实际 rc=0x%x",
          (unsigned)rc);
    CHECK(cap.calls == DEV_LINK_TX_MAX_ATTEMPTS,
          "总尝试次数必须受上限约束（%u），实际 %d",
          (unsigned)DEV_LINK_TX_MAX_ATTEMPTS, cap.calls);
    CHECK(cap.len == (size_t)DEV_LINK_TX_MAX_ATTEMPTS,
          "线上仅应留下已写出的部分字节（%u），实际 %u",
          (unsigned)DEV_LINK_TX_MAX_ATTEMPTS, (unsigned)cap.len);
    CHECK(tx.stats.retries_exhausted >= 1, "重试耗尽必须计数");
    CHECK(tx.stats.failed >= 1, "失败必须计数");
}

/* Hello 路径（devlink_send_payload 的纯逻辑层回归）：
 * Hello 走同一 dl_tx_send_frame/共享 scratch；部分写必须续写完成，线上恰好一条完整帧，
 * 帧头 type 必须是 Hello(0x01) 且载荷逐字节一致。 */
static void test_hello_payload_partial_continuation(void)
{
    chunk_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.chunk = 37;
    uint8_t scratch[DEV_LINK_TX_FRAME_MAX];
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = chunk_write;
    tx.ctx = &cap;
    tx.scratch = scratch;
    tx.scratch_cap = sizeof(scratch);

    uint8_t hello[200];
    hello[0] = 0x01;   /* MSG_HELLO */
    for (size_t i = 1; i < sizeof(hello); i++) hello[i] = (uint8_t)(i * 3u);
    uint8_t expected[DEV_LINK_TX_FRAME_MAX];
    size_t expected_len = 0;
    CHECK(devlink_encode_frame(expected, sizeof(expected), hello, sizeof(hello), 0,
                               &expected_len) == DEVLINK_FRAME_OK,
          "Hello 参考成帧应成功");
    CHECK(expected_len == WIRE_HEADER_BYTES + sizeof(hello), "Hello 帧长应为 12+200");

    int rc = dl_tx_send_frame(&tx, hello, sizeof(hello), 0);
    CHECK(rc == 0, "Hello 部分写后应续写完成，实际 rc=0x%x", (unsigned)rc);
    CHECK(tx.stats.framed == 1, "Hello 必须只成帧一次，实际 framed=%u",
          (unsigned)tx.stats.framed);
    CHECK(cap.calls >= 6, "200B Hello 以 37B 分块应至少 6 次调用，实际 %d", cap.calls);
    CHECK(cap.len == expected_len,
          "Hello 线上应恰好一条完整帧 %u 字节（无重复前缀），实际 %u",
          (unsigned)expected_len, (unsigned)cap.len);
    CHECK(cap.buf[0] == 0x45 && cap.buf[1] == 0x48 && cap.buf[3] == 0x01,
          "Hello 帧头 magic/type 必须正确");
    CHECK(memcmp(cap.buf, expected, expected_len) == 0,
          "Hello 线上字节必须与唯一一次成帧结果逐字节一致");
}


/* ════════ 13. ⚠⚠ 共享成帧缓冲：并发发送会互相覆盖（§258 同族缺陷）════════
 *
 * 背景（读码定位）：固件里 dl_tx_send_frame() 的 scratch 来自
 * components/device_link/device_link.c 的**单个静态**数组 s_tx_scratch，而它被
 * 所有上行任务共用：
 *   report_tx（bus_worker 上报）、log_tx_task（日志流）、
 *   status_task（每秒 Status/MemReport）、crash_diag、dev_link（Hello）。
 *
 * dl_tx_send_frame 的流程是「整帧编码进 scratch」→「循环 write(scratch)」。
 * 两个任务并发进入时，后者的编码会**覆盖**前者尚未写完的缓冲
 * ⇒ 线上出现「半条帧 + 另一条帧的头」⇒ 对端定界器永久错位
 * （症状是"链路莫名卡死"，不是一条错误日志）。
 *
 * 本用例把该机制**确定性地**复现：两个线程共用一个 scratch，
 * 各自 dl_tx_send_frame；write 回调在编码完成后用 barrier 对齐，
 * 使两条帧的编码必然交错。断言"线上必须收到两条各自完整的帧"。
 *
 * ⚠ **覆盖边界（如实标注）**：这里测的是**机制**（共享 scratch + 交错编码
 *   ⇒ 损坏），不是 device_link.c 的 IDF 胶水段本身（那段在宿主不编，
 *   s_tx_scratch 与 tx_lock 都在 #ifndef DEVICE_LINK_HOST_TEST 内）。
 *   ⇒ 若将来有人删掉 tx_lock，本用例**不会**变红。
 *   tx_lock 的存在性由真机验证与 §258 的注释守护，不靠这条用例。
 *   把边界写清楚，胜过让它看起来覆盖了它其实没覆盖的东西。
 */
typedef struct {
    pthread_barrier_t encoded;   /* 两个线程都编码完毕（scratch 已被覆盖） */
    uint8_t           buf[1024];
    size_t            len;
    int               calls;
    pthread_mutex_t   mtx;       /* 保护 buf/len（模拟真实 socket 的顺序追加） */
} shared_cap_t;

static shared_cap_t s_sc;

/* 串行化门（模拟修复后的 tx_lock）：false = 不串行（复现缺陷），true = 串行。
 * 同一个用例两种模式跑，才能证明"是串行化消除了损坏"，
 * 而不是"换个环境碰巧不坏"。
 * ⚠ 声明必须在 shared_write 之前 —— 它要读这个标志（实测踩到编译错误）。 */
static pthread_mutex_t s_sc_lock;
static bool            s_sc_serialize;

static link_result_t shared_write(void *ctx, const uint8_t *data, size_t len,
                                  size_t *progress)
{
    shared_cap_t *c = (shared_cap_t *)ctx;
    /* 编码已完成；等另一个线程也编码完（此时共享的 scratch 已被覆盖）。
     * ⚠ 只在**不串行**模式等：串行模式下同一时刻只有一个线程能进到这里，
     *   等 barrier 必然死锁（实测 EXIT=124 超时）。
     *   串行模式不需要制造交错 —— 它要证明的恰恰是"没有交错"。 */
    if (!s_sc_serialize) (void)pthread_barrier_wait(&c->encoded);
    pthread_mutex_lock(&c->mtx);
    if (c->len + len <= sizeof(c->buf)) {
        memcpy(c->buf + c->len, data, len);
        c->len += len;
    }
    c->calls++;
    pthread_mutex_unlock(&c->mtx);
    *progress = len;
    return LINK_SENT_FULL;
}

typedef struct { uint8_t *scratch; size_t cap; uint8_t type; } sc_arg_t;

static void *sc_sender(void *arg)
{
    sc_arg_t *a = (sc_arg_t *)arg;
    if (s_sc_serialize) pthread_mutex_lock(&s_sc_lock);
    dl_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.write = shared_write;
    tx.ctx = &s_sc;
    tx.scratch = a->scratch;
    tx.scratch_cap = a->cap;
    /* payload 首字节 = 消息类型（后端强校验 frame type == payload[0]），
     * 两条帧用**不同** type，便于在线上区分是否串了。 */
    uint8_t payload[64];
    payload[0] = a->type;
    for (size_t i = 1; i < sizeof(payload); i++) payload[i] = (uint8_t)(a->type + i);
    (void)dl_tx_send_frame(&tx, payload, sizeof(payload), 0);
    if (s_sc_serialize) pthread_mutex_unlock(&s_sc_lock);
    return NULL;
}

/* 跑一轮并发发送，返回 (0x23 条数, 0x31 条数, 线上总字节)。
 * 不直接用 CHECK —— 因为**两种模式都要跑**，断言在调用处做。 */
static void run_shared_scratch_case(bool serialize, int *n23, int *n31, size_t *len)
{
    memset(&s_sc, 0, sizeof(s_sc));
    (void)pthread_barrier_init(&s_sc.encoded, NULL, 2);
    (void)pthread_mutex_init(&s_sc.mtx, NULL);
    (void)pthread_mutex_init(&s_sc_lock, NULL);
    s_sc_serialize = serialize;

    /* 关键：**同一个** scratch 给两个线程 —— 这正是固件里 s_tx_scratch 的形态 */
    static uint8_t shared[DEV_LINK_TX_FRAME_MAX];
    sc_arg_t a1 = { .scratch = shared, .cap = sizeof(shared), .type = 0x23 };
    sc_arg_t a2 = { .scratch = shared, .cap = sizeof(shared), .type = 0x31 };

    pthread_t t1, t2;
    if (pthread_create(&t1, NULL, sc_sender, &a1) != 0) { *n23 = *n31 = -1; return; }
    if (pthread_create(&t2, NULL, sc_sender, &a2) != 0) { *n23 = *n31 = -1; return; }
    (void)pthread_join(t1, NULL);
    (void)pthread_join(t2, NULL);

    const size_t one = WIRE_HEADER_BYTES + 64;
    *len = s_sc.len;
    *n23 = 0; *n31 = 0;
    for (size_t off = 0; off + one <= s_sc.len; off += one) {
        const uint8_t *f = s_sc.buf + off;
        if (f[0] == 0x45 && f[1] == 0x48) {
            if (f[3] == 0x23) (*n23)++;
            else if (f[3] == 0x31) (*n31)++;
        }
    }
    (void)pthread_barrier_destroy(&s_sc.encoded);
    (void)pthread_mutex_destroy(&s_sc.mtx);
    (void)pthread_mutex_destroy(&s_sc_lock);
}

static void test_shared_scratch_corrupts_concurrent_sends(void)
{
    int n23 = 0, n31 = 0;
    size_t len = 0;

    /* ① 不串行 —— 复现缺陷：一条帧被覆盖后丢失，另一条重复。
     * 哪个线程最后编码取决于调度；损坏本质是"一种丢失、另一种重复 2 次"，
     * 不锁死方向（实测 0/2 与 2/0 都会出现；锁死方向会让用例本身 flaky）。 */
    run_shared_scratch_case(false, &n23, &n31, &len);
    CHECK(n23 + n31 > 0, "并发发送应产生输出");
    CHECK((n23 == 0 && n31 == 2) || (n23 == 2 && n31 == 0),
          "**不串行时**必须复现损坏（一种丢失、另一种重复 2 次；期望 0/2 或 2/0，"
          "实际 0x23=%d/0x31=%d）—— 若这里变成 1/1，说明用例没有真正制造交错，需先修用例",
          n23, n31);

    /* ② 串行（= 修复后的 tx_lock）—— 必须完好 */
    run_shared_scratch_case(true, &n23, &n31, &len);
    CHECK(n23 == 1 && n31 == 1,
          "**串行化后**必须两种帧各一条（实际 0x23=%d/0x31=%d）", n23, n31);
    CHECK(len == 2 * (WIRE_HEADER_BYTES + 64),
          "串行化后线上应恰好两条完整帧 %u 字节，实际 %u",
          (unsigned)(2 * (WIRE_HEADER_BYTES + 64)), (unsigned)len);

    /* 旧版"单跑 + 自洽计数"断言已删除 —— 它是**假绿**的：
     * 共享 scratch 被覆盖后两个线程拿到的是**同一块**缓冲，
     * 线上是 B 帧的两份拷贝，两份都自洽 => "自洽==2" 照样通过。
     * 必须按**类型分布**断言（一条丢失、另一条重复），见上面 ①② 两步。 */
}

int main(void)
{
    test_only_ready_counts_as_up();
    test_full_write_is_done();
    test_partial_write_classification();
    test_not_ready_and_too_big();
    test_esp_err_mapping();
    test_names_nonempty();
    test_uplink_is_framed();
    test_uplink_framing_refusals();
    test_uplink_backpressure_retries_without_duplicating();
    test_uplink_partial_write_continues_without_duplicating();
    test_uplink_partial_then_backpressure_continues();
    test_uplink_partial_then_error_is_stream_dirty();
    test_uplink_attempts_exhausted_with_partial_is_stream_dirty();
    test_hello_payload_partial_continuation();
    test_shared_scratch_corrupts_concurrent_sends();

    if (s_failures) { printf("device_link_tx_tests: %d FAILURE(S)\n", s_failures); return 1; }
    printf("device_link_tx_tests: all checks passed\n");
    return 0;
}
