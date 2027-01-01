/* device_op_tests.c —— 远程"重启 / 保留连通性恢复出厂(op2) / 完整恢复出厂(op3)"策略
 *
 * 本用例锁住：
 *   1. op2 只擦 config，绝不擦 wifi_cfg/ota/link_cfg/link_psk/ble_auth（语义不变）；
 *   2. op3 擦完整出厂白名单 6 项（复用 FACTORY_RESET_NAMESPACES 单一来源）；
 *   3. 顺序必须是 (擦除) → 刷新 ACK → 重启；擦除失败不重启、解除单飞可重试；
 *      op2 ACK 失败不重启并解除单飞，op3 擦除成功后即使 ACK 失败也必须重启。
 *
 * 用注入的假 I/O 记录【调用顺序与命名空间】，因此这些行为都能在宿主机断言。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "device_op.h"
#include "factory_reset_namespaces.h"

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

/* ---- 假 I/O：记录调用顺序与参数 ---- */
enum { STEP_ERASE = 1, STEP_FLUSH = 2, STEP_RESTART = 3, ORDER_MAX = 32 };

static int  s_order[ORDER_MAX];
static int  s_order_n;
static char s_erased[8][32];
static int  s_erased_n;
static int  s_flush_calls;
static int  s_restart_calls;
/* ⚠ 2026-10-06 新增：模块**被要求上报的结果码**。
 * 旧测试只断言 ACK 长度被原样传递，于是**完全没覆盖 ACK 里写的是什么结果** ——
 * 而当时的签名根本没法写对：ACK 在调用前就已编码，结果码要到跑完才知道。
 * 后果是【擦除失败】会把一个写着 OK 的 ACK 发出去，服务端据此告诉操作员
 * 「恢复出厂成功」，而设备根本没擦、没重启。这条状态就是补上的观测点。 */
static device_op_result_t s_last_flush_result;
static int  s_flush_result_seen;
static int  s_erase_fail_on_call;   /* >0: 第 N 次 erase 返回失败 */
static int  s_flush_fail;           /* 1: flush_ack 返回失败 */

static void note(int step) { if (s_order_n < ORDER_MAX) s_order[s_order_n++] = step; }

static void reset_fake(void)
{
    s_order_n = 0; s_erased_n = 0; s_flush_calls = 0; s_restart_calls = 0;
    s_erase_fail_on_call = 0; s_flush_fail = 0;
    s_last_flush_result = DEVOP_OK; s_flush_result_seen = 0;
}

static int fake_erase(void *ctx, const char *ns)
{
    (void)ctx;
    note(STEP_ERASE);
    if (s_erased_n < 8) snprintf(s_erased[s_erased_n++], 32, "%s", ns);
    if (s_erase_fail_on_call > 0 && s_erased_n == s_erase_fail_on_call) return -1;
    return 0;
}

static int fake_flush(void *ctx, device_op_result_t result)
{
    (void)ctx;
    note(STEP_FLUSH);
    s_flush_calls++;
    /* 记下模块要求上报的结果 —— 这正是服务端最终会看到的东西。 */
    s_last_flush_result = result;
    s_flush_result_seen = 1;
    return s_flush_fail ? -1 : 0;
}

static void fake_restart(void *ctx)
{
    (void)ctx;
    note(STEP_RESTART);
    s_restart_calls++;
}

static const device_op_io_t FAKE_IO = {
    .erase_namespace = fake_erase,
    .flush_ack = fake_flush,
    .restart = fake_restart,
};

static bool erased_contains(const char *ns)
{
    for (int i = 0; i < s_erased_n; i++) {
        if (strcmp(s_erased[i], ns) == 0) return true;
    }
    return false;
}

static bool list_contains(const char *const *list, size_t n, const char *ns)
{
    for (size_t i = 0; i < n; i++) {
        if (list[i] != NULL && strcmp(list[i], ns) == 0) return true;
    }
    return false;
}

/* ============ 1. 【需求核心】wifi_cfg 绝不能被远程擦除 ============ */
static void test_wifi_is_never_erased(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL,
                                             DEVICE_OP_FACTORY_RESET_KEEP_CONN, &restarted);
    CHECK(r == DEVOP_OK, "恢复出厂应成功，实际 %s", device_op_result_name(r));
    CHECK(restarted, "应重启");

    /* 直接断言需求：wifi 连接信息不被重置 */
    CHECK(!erased_contains("wifi_cfg"),
          "**wifi_cfg 被远程擦除了** —— 这是需求明确禁止的（擦了设备永久失联）");
    /* 顺带断言 ota 也不在远程路径（固件状态不是"配置"） */
    CHECK(!erased_contains("ota"),
          "ota 命名空间不应在远程恢复出厂路径里（可能触发非预期回滚）");
    /* 该擦的确实擦了 */
    CHECK(erased_contains("config"),
          "config 应被擦除以迫使重新拉取配置");

    printf("  (远程恢复出厂实际擦除：%d 个命名空间)\n", s_erased_n);
}

/* ============ 2. op2 清单仅 config；op3 复用完整出厂白名单 6 项 ============ */
static void test_namespace_list_is_single_source(void)
{
    size_t n = 0;
    const char *const *ns = device_op_factory_namespaces(&n);
    CHECK(ns != NULL && n == 1 && strcmp(ns[0], "config") == 0,
          "op2 擦除清单应恰为 {config}，实际 %zu 项", n);

    size_t full_n = 0;
    const char *const *full = device_op_full_factory_namespaces(&full_n);
    CHECK(full != NULL, "op3 擦除清单不应为空");
    CHECK(full == FACTORY_RESET_NAMESPACES,
          "op3 必须直接复用 FACTORY_RESET_NAMESPACES（单一来源，不得复制名单）");
    CHECK(full_n == 6 && full_n == FACTORY_RESET_NAMESPACE_COUNT,
          "op3 完整出厂清单应为 6 项，实际 %zu", full_n);
    static const char *const expected[] = {
        "wifi_cfg", "config", "ota", "link_cfg", "link_psk", "ble_auth",
    };
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        CHECK(list_contains(full, full_n, expected[i]),
              "op3 清单缺少 %s", expected[i]);
    }
}

/* ============ 2b. op3 完整恢复出厂：擦全部 6 项 → ACK → 重启 ============ */
static void test_full_factory_reset_erases_all_and_restarts(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL,
                                             DEVICE_OP_FACTORY_RESET_FULL, &restarted);
    CHECK(r == DEVOP_OK, "op3 应成功，实际 %s", device_op_result_name(r));
    CHECK(restarted && s_restart_calls == 1, "op3 成功后应重启");

    size_t n = 0;
    const char *const *full = device_op_full_factory_namespaces(&n);
    CHECK(s_erased_n == (int)n && n == 6,
          "op3 应擦除全部 6 个命名空间，实际 %d", s_erased_n);
    for (size_t i = 0; i < n && i < (size_t)s_erased_n; i++) {
        CHECK(strcmp(s_erased[i], full[i]) == 0,
              "op3 第 %zu 项应擦 %s，实际 %s", i, full[i], s_erased[i]);
    }
    CHECK(s_order_n == (int)n + 2, "op3 顺序应为 6 次擦除 + ACK + 重启，实际 %d 步", s_order_n);
    for (size_t i = 0; i < n && i < (size_t)s_order_n; i++) {
        CHECK(s_order[i] == STEP_ERASE, "op3 第 %zu 步应为擦除", i);
    }
    if (s_order_n == (int)n + 2) {
        CHECK(s_order[n] == STEP_FLUSH, "6 次擦除后应刷新 ACK");
        CHECK(s_order[n + 1] == STEP_RESTART, "ACK 之后才重启");
    }
    CHECK(s_flush_calls == 1 && s_last_flush_result == DEVOP_OK,
          "op3 应恰好送一次 OK ACK");
    CHECK(device_op_in_progress(), "成功后重启前应保持单飞");
}

/* ============ 2c. op3 任一擦除失败：ACK ERASE_FAILED、不重启、可重试 ============ */
static void test_full_factory_reset_erase_failure(void)
{
    for (int fail_at = 1; fail_at <= 6; fail_at++) {
        reset_fake();
        device_op_reset_state();
        s_erase_fail_on_call = fail_at;
        bool restarted = false;

        device_op_result_t r = device_op_execute(&FAKE_IO, NULL,
                                                 DEVICE_OP_FACTORY_RESET_FULL, &restarted);
        CHECK(r == DEVOP_ERR_ERASE_FAILED,
              "op3 第 %d 项失败应返回 ERASE_FAILED，实际 %s",
              fail_at, device_op_result_name(r));
        CHECK(!restarted && s_restart_calls == 0, "op3 擦除失败不应重启");
        CHECK(s_erased_n == fail_at, "op3 失败后不应继续擦后面的命名空间");
        CHECK(s_order_n == fail_at + 1 && s_order[fail_at] == STEP_FLUSH,
              "op3 失败也应刷新 ACK（fail_at=%d）", fail_at);
        CHECK(s_flush_calls == 1 && s_last_flush_result == DEVOP_ERR_ERASE_FAILED,
              "op3 失败 ACK 必须报 ERASE_FAILED");
        CHECK(!device_op_in_progress(), "op3 擦除失败后应解除单飞，允许重试");
    }

    reset_fake();
    device_op_reset_state();
    bool restarted = false;
    CHECK(device_op_execute(&FAKE_IO, NULL, DEVICE_OP_FACTORY_RESET_FULL,
                            &restarted) == DEVOP_OK, "op3 失败后应能重试成功");
    CHECK(restarted && s_erased_n == 6, "重试应擦完 6 项并重启");
}

/* ============ 3. 【顺序】擦除 -> 刷新 ACK -> 重启 ============ */
static void test_order_erase_flush_restart(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    (void)device_op_execute(&FAKE_IO, NULL, DEVICE_OP_FACTORY_RESET_KEEP_CONN, &restarted);

    CHECK(s_order_n == 3, "应有 3 步，实际 %d", s_order_n);
    CHECK(s_order[0] == STEP_ERASE,   "第 1 步应为擦除，实际 %d", s_order[0]);
    CHECK(s_order[1] == STEP_FLUSH,   "第 2 步应为刷新 ACK，实际 %d", s_order[1]);
    CHECK(s_order[2] == STEP_RESTART, "第 3 步应为重启，实际 %d", s_order[2]);
    /* 顺序反了（先重启）前端就永远收不到 ACK —— 这是本条要拦的。
     * （原断言「ACK 长度原样传递」已删除：新签名下模块根本不接收 ACK 字节，
     * 长度由调用方按自己的 request_id 决定，"传递长度"这句话不再有意义。
     * 取而代之的是 test_ack_reports_the_real_result 里对**结果码**的断言。） */
    CHECK(s_flush_calls == 1, "应恰好送出一次 ACK，实际 %d", s_flush_calls);
}

/* ============ 4. 重启操作：不擦任何东西，但同样先 ACK 后重启 ============ */
static void test_reboot_does_not_erase(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL, DEVICE_OP_REBOOT, &restarted);
    CHECK(r == DEVOP_OK, "重启应成功，实际 %s", device_op_result_name(r));
    CHECK(restarted, "应重启");
    CHECK(s_erased_n == 0, "重启【不应】擦除任何命名空间，实际擦了 %d 个", s_erased_n);
    CHECK(s_order_n == 2 && s_order[0] == STEP_FLUSH && s_order[1] == STEP_RESTART,
          "重启顺序应为 刷新ACK -> 重启");
}

/* ============ 5. 未知操作码：什么都不做 ============ */
static void test_unknown_op_does_nothing(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL, (device_op_t)99, &restarted);
    CHECK(r == DEVOP_ERR_UNKNOWN_OP, "应 UNKNOWN_OP，实际 %s", device_op_result_name(r));
    CHECK(!restarted, "未知操作不应重启");
    CHECK(s_order_n == 0, "未知操作不应有任何动作，实际 %d 步", s_order_n);
    CHECK(!device_op_in_progress(), "未知操作不应把状态置为进行中");
}

/* ============ 6. 单飞：重复触发被拒 ============ */
static void test_second_op_is_busy(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    CHECK(device_op_execute(&FAKE_IO, NULL, DEVICE_OP_REBOOT,
                            &restarted) == DEVOP_OK, "第一次应成功");
    CHECK(device_op_in_progress(), "成功后应处于进行中（重启前不允许再来一条）");

    reset_fake();   /* 只重置假 IO，不重置模块状态 */
    bool restarted2 = false;
    device_op_result_t r2 = device_op_execute(&FAKE_IO, NULL,
                                              DEVICE_OP_FACTORY_RESET_KEEP_CONN, &restarted2);
    CHECK(r2 == DEVOP_ERR_BUSY, "第二次应 BUSY，实际 %s", device_op_result_name(r2));
    CHECK(s_order_n == 0, "被拒的操作不应有任何动作");
    CHECK(!restarted2, "被拒的操作不应重启");

    reset_fake();
    bool restarted3 = false;
    device_op_result_t r3 = device_op_execute(&FAKE_IO, NULL,
                                              DEVICE_OP_FACTORY_RESET_FULL, &restarted3);
    CHECK(r3 == DEVOP_ERR_BUSY, "op3 同样受单飞保护（BUSY），实际 %s",
          device_op_result_name(r3));
    CHECK(s_order_n == 0 && !restarted3, "BUSY 的 op3 不应擦除/重启");
}

/* ============ 7. 擦除失败：ACK 报告失败，但【不重启】 ============ */
static void test_erase_failure_reports_but_does_not_restart(void)
{
    reset_fake();
    device_op_reset_state();
    s_erase_fail_on_call = 1;
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL,
                                             DEVICE_OP_FACTORY_RESET_KEEP_CONN, &restarted);
    CHECK(r == DEVOP_ERR_ERASE_FAILED, "应 ERASE_FAILED，实际 %s", device_op_result_name(r));
    CHECK(!restarted, "擦除失败**不应**重启（否则操作员以为成功、设备停在半状态）");
    CHECK(s_restart_calls == 0, "restart 不应被调用");
    CHECK(s_flush_calls == 1, "失败也必须把 ACK 送出，让前端知道，实际 %d 次", s_flush_calls);
    /* 失败后可重试：单飞状态必须被解除（否则重试拿到 BUSY，只能重启设备再试） */
    CHECK(!device_op_in_progress(), "擦除失败后应解除单飞，允许重试");
    reset_fake();
    bool restarted2 = false;
    CHECK(device_op_execute(&FAKE_IO, NULL, DEVICE_OP_FACTORY_RESET_KEEP_CONN, &restarted2) == DEVOP_OK,
          "失败后应能重试成功");
    CHECK(restarted2, "重试成功应重启");
}

/* ============ 8. ACK 送不出去：op2/reboot 不重启；op3 仍必须重启 ============ */
static void test_ack_flush_failure_does_not_restart(void)
{
    reset_fake();
    device_op_reset_state();
    s_flush_fail = 1;
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL, DEVICE_OP_REBOOT, &restarted);
    CHECK(r == DEVOP_ERR_ACK_FLUSH_FAILED, "应 ACK_FLUSH_FAILED，实际 %s",
          device_op_result_name(r));
    CHECK(!restarted, "ACK 送不出去时不应重启（否则操作员看到的是'点了没反应'）");
    CHECK(!device_op_in_progress(), "ACK 刷新失败后应解除单飞，允许重试");
    CHECK(s_restart_calls == 0, "restart 不应被调用");

    /* op2 同样：擦完 config 但 ACK 发不出去 ⇒ 不重启、解除单飞。 */
    reset_fake();
    device_op_reset_state();
    s_flush_fail = 1;
    restarted = false;
    r = device_op_execute(&FAKE_IO, NULL, DEVICE_OP_FACTORY_RESET_KEEP_CONN, &restarted);
    CHECK(r == DEVOP_ERR_ACK_FLUSH_FAILED, "op2 ACK 失败应报 ACK_FLUSH_FAILED");
    CHECK(erased_contains("config"), "op2 应先完成 config 擦除再尝试 ACK");
    CHECK(!restarted && s_restart_calls == 0, "op2 ACK 失败不应重启");
    CHECK(!device_op_in_progress(), "op2 ACK 失败后应解除单飞");
}

/* ============ 8a. op3 ACK 失败：擦除已成功仍必须重启 ============ */
static void test_full_factory_reset_ack_failure_still_restarts(void)
{
    reset_fake();
    device_op_reset_state();
    s_flush_fail = 1;
    bool restarted = false;

    device_op_result_t r = device_op_execute(&FAKE_IO, NULL,
                                             DEVICE_OP_FACTORY_RESET_FULL, &restarted);
    CHECK(r == DEVOP_ERR_ACK_FLUSH_FAILED, "op3 ACK 失败应报 ACK_FLUSH_FAILED");
    CHECK(s_erased_n == 6, "op3 应先完成 6 项擦除再尝试 ACK");
    CHECK(restarted && s_restart_calls == 1,
          "op3 擦除成功后即使 ACK 失败也必须重启（避免 NVS 已空而 RAM 旧配置继续运行）");
    CHECK(s_order_n == 8 && s_order[6] == STEP_FLUSH && s_order[7] == STEP_RESTART,
          "op3 ACK 失败后仍应执行 restart");
    CHECK(device_op_in_progress(), "op3 重启前应保持单飞");
}

/* ============ 8b. 【2026-10-06 新增】ACK 里必须是对的结果码 ============
 *
 * 这条是补漏洞的：旧签名 flush_ack(ctx, ack, len) 让调用方在调用前就编好 ACK，
 * 而结果码要到跑完才知道 ⇒ 失败路径只能把写着 OK 的 ACK 发出去，
 * 服务端会告诉操作员「恢复出厂成功」，
 * **而设备根本没擦、没重启，还在跑旧配置**。
 * 旧测试只断言 ACK 长度，因此这个漏洞完全没有被覆盖到。
 *
 * 现在 flush_ack 收到 result 参数，逐条断言每条路径报的码。 */
static void test_ack_reports_the_real_result(void)
{
    /* (a) 成功：报 OK */
    reset_fake();
    device_op_reset_state();
    bool restarted = false;
    CHECK(device_op_execute(&FAKE_IO, NULL, DEVICE_OP_FACTORY_RESET_KEEP_CONN,
                            &restarted) == DEVOP_OK, "成功路径应为 OK");
    CHECK(s_flush_result_seen, "成功路径也应送出 ACK");
    CHECK(s_last_flush_result == DEVOP_OK,
          "成功路径 ACK 应报 OK，实际 %s", device_op_result_name(s_last_flush_result));

    /* (b) 擦除失败：ACK 必须报 ERASE_FAILED（**不是 OK**） */
    reset_fake();
    device_op_reset_state();
    s_erase_fail_on_call = 1;
    restarted = false;
    CHECK(device_op_execute(&FAKE_IO, NULL, DEVICE_OP_FACTORY_RESET_KEEP_CONN,
                            &restarted) == DEVOP_ERR_ERASE_FAILED, "应为 ERASE_FAILED");
    CHECK(s_flush_calls == 1, "擦除失败也要送 ACK（否则前端不知道）");
    CHECK(s_last_flush_result == DEVOP_ERR_ERASE_FAILED,
          "**擦除失败时 ACK 必须报 ERASE_FAILED**，实际报的是 %s —— "
          "报 OK 等于告诉操作员「恢复出厂成功」，而设备根本没擦没重启",
          device_op_result_name(s_last_flush_result));
    CHECK(!restarted, "擦除失败不应重启");
}

/* ============ 9. 参数校验 ============ */
static void test_bad_args(void)
{
    reset_fake();
    device_op_reset_state();
    bool restarted = false;

    CHECK(device_op_execute(NULL, NULL, DEVICE_OP_REBOOT, &restarted)
              == DEVOP_ERR_BAD_ARG, "io 为 NULL 应 BAD_ARG");
    CHECK(s_order_n == 0, "参数错不应有任何动作");
    CHECK(!restarted, "参数错不应重启");
}

/* ════════ 11. 线上数值契约（跨语言）════════
 *
 * ## 为什么这条必须有（2026-10-07 实测）
 *
 * ACK 帧里 result 是**数值**（handler_device_op.c:98 的 frame_encode_varint
 * 编码的是 device_op_result_t 的枚举值），不是名字。⇒ 这些数值是
 * **跨语言线上契约**：C 的 DEVOP_ERR_ERASE_FAILED 必须等于 Go 的
 * DeviceOpErrEraseFailed（backend/pkg/frame/frame.go:123-132，
 * 注释原文："Mirrors device_op_result_t. The frontend shows these,
 *  so a renumbering would display the wrong reason rather than
 *  fail loudly."）。
 *
 * ## 实测：改一个数值，**全部 107 条宿主测试仍然全绿**
 * 把本文件枚举的 DEVOP_ERR_ERASE_FAILED 从 3 改成 7（Go 侧仍是 3）⇒
 *     ctest: 100% tests passed, 0 tests failed out of 107
 * ⇒ 跨语言契约已破，而本地**一处都不报错** —— 这正是 §134 那一族：
 *   "两端各写一遍的常量，谁都不核对"。
 *
 * ## 为什么在这里钉而不是只靠 Go 侧
 * Go 侧 device_op_test.go:30-38 已把 6 个值逐个钉住（含错误信息
 * "wire value changed"）。但**只有一侧钉住不算契约**：
 * 变了 C 侧、Go 侧测试只会继续用它自己的值通过。
 * ⇒ 两侧都必须钉，且数值必须**逐字相同**（这边抄的就是那份清单）。
 */
static void test_wire_values_are_frozen(void)
{
    /* 逐条断言**数值**（不是符号名）—— 这是在钉线上字节。
     * 顺序与 backend/pkg/frame/device_op_test.go:30-38 的清单一致，
     * 改动任一端的任一数值都必须同步改另一端的测试。 */
    CHECK((int)DEVOP_OK                    == 0, "DEVOP_OK 线上值应为 0，实际 %d", (int)DEVOP_OK);
    CHECK((int)DEVOP_ERR_UNKNOWN_OP        == 1, "DEVOP_ERR_UNKNOWN_OP 应为 1，实际 %d", (int)DEVOP_ERR_UNKNOWN_OP);
    CHECK((int)DEVOP_ERR_BUSY              == 2, "DEVOP_ERR_BUSY 应为 2，实际 %d", (int)DEVOP_ERR_BUSY);
    CHECK((int)DEVOP_ERR_ERASE_FAILED      == 3, "DEVOP_ERR_ERASE_FAILED 应为 3，实际 %d", (int)DEVOP_ERR_ERASE_FAILED);
    CHECK((int)DEVOP_ERR_BAD_ARG           == 4, "DEVOP_ERR_BAD_ARG 应为 4，实际 %d", (int)DEVOP_ERR_BAD_ARG);
    CHECK((int)DEVOP_ERR_ACK_FLUSH_FAILED  == 5, "DEVOP_ERR_ACK_FLUSH_FAILED 应为 5，实际 %d", (int)DEVOP_ERR_ACK_FLUSH_FAILED);

    /* 操作码同样是线上值（0x22 的 field 1）：1/2 保留原义，3 为完整恢复出厂。 */
    CHECK((int)DEVICE_OP_REBOOT                  == 1, "DEVICE_OP_REBOOT 应为 1，实际 %d", (int)DEVICE_OP_REBOOT);
    CHECK((int)DEVICE_OP_FACTORY_RESET_KEEP_CONN == 2, "FACTORY_RESET_KEEP_CONN 应为 2，实际 %d", (int)DEVICE_OP_FACTORY_RESET_KEEP_CONN);
    CHECK((int)DEVICE_OP_FACTORY_RESET_FULL      == 3, "FACTORY_RESET_FULL 应为 3，实际 %d", (int)DEVICE_OP_FACTORY_RESET_FULL);

    /* 名字表（本地诊断用）也必须与研究出的码一一对应：
     * 若有人插入一个枚举值让下标错位，这里会立刻发现。 */
    CHECK(strcmp(device_op_result_name(DEVOP_OK), "OK") == 0,
          "DEVOP_OK 的名字应为 OK，实际 %s", device_op_result_name(DEVOP_OK));
    CHECK(strcmp(device_op_result_name(DEVOP_ERR_ERASE_FAILED), "ERASE_FAILED") == 0,
          "ERASE_FAILED 的名字应正确，实际 %s", device_op_result_name(DEVOP_ERR_ERASE_FAILED));
    CHECK(strcmp(device_op_result_name(DEVOP_ERR_ACK_FLUSH_FAILED), "ACK_FLUSH_FAILED") == 0,
          "ACK_FLUSH_FAILED（最大值）名字应正确，实际 %s",
          device_op_result_name(DEVOP_ERR_ACK_FLUSH_FAILED));
    CHECK(strcmp(device_op_name(DEVICE_OP_REBOOT), "REBOOT") == 0,
          "REBOOT 名字应正确");
    CHECK(strcmp(device_op_name(DEVICE_OP_FACTORY_RESET_KEEP_CONN),
                 "FACTORY_RESET_KEEP_CONN") == 0,
          "FACTORY_RESET_KEEP_CONN 名字应正确");
    CHECK(strcmp(device_op_name(DEVICE_OP_FACTORY_RESET_FULL),
                 "FACTORY_RESET_FULL") == 0,
          "FACTORY_RESET_FULL 名字应正确");
}
int main(void)
{
    test_wifi_is_never_erased();
    test_namespace_list_is_single_source();
    test_full_factory_reset_erases_all_and_restarts();
    test_full_factory_reset_erase_failure();
    test_order_erase_flush_restart();
    test_reboot_does_not_erase();
    test_unknown_op_does_nothing();
    test_second_op_is_busy();
    test_erase_failure_reports_but_does_not_restart();
    test_ack_flush_failure_does_not_restart();
    test_full_factory_reset_ack_failure_still_restarts();
    test_ack_reports_the_real_result();
    test_bad_args();
    test_wire_values_are_frozen();

    if (s_failures) { printf("device_op_tests: %d FAILURE(S)\n", s_failures); return 1; }
    printf("device_op_tests: all checks passed\n");
    return 0;
}
