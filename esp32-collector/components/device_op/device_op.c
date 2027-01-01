/**
 * @file device_op.c
 * @brief 运维操作实现 —— 顺序结构固定：(擦除) → 刷新 ACK → 重启
 */
#include "device_op.h"

#include "factory_reset_namespaces.h"

static const char *const s_result_names[] = {
    [DEVOP_OK]                    = "OK",
    [DEVOP_ERR_UNKNOWN_OP]        = "UNKNOWN_OP",
    [DEVOP_ERR_BUSY]              = "BUSY",
    [DEVOP_ERR_ERASE_FAILED]      = "ERASE_FAILED",
    [DEVOP_ERR_BAD_ARG]           = "BAD_ARG",
    [DEVOP_ERR_ACK_FLUSH_FAILED]  = "ACK_FLUSH_FAILED",
};

const char *device_op_result_name(device_op_result_t r)
{
    if ((int)r < 0 || r > (int)DEVOP_ERR_ACK_FLUSH_FAILED) return "UNKNOWN";
    return s_result_names[r];
}

const char *device_op_name(device_op_t op)
{
    switch (op) {
    case DEVICE_OP_REBOOT:                  return "REBOOT";
    case DEVICE_OP_FACTORY_RESET_KEEP_CONN: return "FACTORY_RESET_KEEP_CONN";
    case DEVICE_OP_FACTORY_RESET_FULL:      return "FACTORY_RESET_FULL";
    default:                                return "UNKNOWN";
    }
}

/**
 * op2（保留连通性恢复出厂）擦除清单：仅 config。
 * op3（完整恢复出厂）直接复用 factory_reset_namespaces.h 的
 * FACTORY_RESET_NAMESPACES（单一来源），不在此另抄一份 6 项名单。
 */
static const char *const s_factory_ns[] = {
    "config",
};
#define FACTORY_NS_COUNT (sizeof(s_factory_ns) / sizeof(s_factory_ns[0]))

/* 运行期一次性状态。设备上一旦置位就不再清零（操作以重启收尾）。
 *
 * ⚠⚠ 类型是 `uint32_t` 而不是 `bool`，且所有访问都必须是**原子**的 —— 见下方说明。 */
static uint32_t s_in_progress = 0u;

bool device_op_in_progress(void)
{
    return __atomic_load_n(&s_in_progress, __ATOMIC_ACQUIRE) != 0u;
}

void device_op_reset_state(void)
{
    __atomic_store_n(&s_in_progress, 0u, __ATOMIC_RELEASE);
}

/* ── 为什么必须是原子的（2026-10-07，跨传输并发新引入的真实竞态）──
 *
 * 改前是普通 `bool` + check-then-set：
 *     if (s_in_progress) return DEVOP_ERR_BUSY;   // 检查
 *     s_in_progress = true;                        // 置位
 *
 * 2.x 时代这条路径只有 MQTT 一个调用者，实际不会并发，所以问题不显形。
 * 3.0 起**下行可以同时来自两条传输**（MQTT 与 TCP 会话各在自己的任务上下文里
 * 调 msg_handler_process ⇒ 各自可能进入本函数）。于是两个操作可能**同时通过检查**
 * ⇒ "重启"与"恢复出厂"**同时执行**：各自擦 NVS、各自 esp_restart。
 * 症状是设备行为不确定（谁先谁后看调度），且**没有任何日志会说"两个都在跑"**。
 *
 * 因此用仓内既有的原子模式（同 handler_channel_cmd_v2.c:156 的
 * `__atomic_exchange_n` 自旋锁）：**用一次原子交换同时完成"检查+置位"**，
 * 中间不存在可被插入的窗口。
 *
 * 为什么选 exchange 而不是 CAS 循环：单飞语义只需要"第一个到的人赢"，
 * exchange 天然给出这个结论（返回值 0 表示"我是第一个"），且无循环、无饥饿。 */

const char *const *device_op_factory_namespaces(size_t *count_out)
{
    if (count_out != NULL) *count_out = FACTORY_NS_COUNT;
    return s_factory_ns;
}

const char *const *device_op_full_factory_namespaces(size_t *count_out)
{
    if (count_out != NULL) *count_out = FACTORY_RESET_NAMESPACE_COUNT;
    return FACTORY_RESET_NAMESPACES;
}

device_op_result_t device_op_execute(const device_op_io_t *io, void *io_ctx,
                                     device_op_t op,
                                     bool *restarted_out)
{
    if (restarted_out != NULL) *restarted_out = false;
    if (io == NULL) return DEVOP_ERR_BAD_ARG;

    /* 操作码不认识：什么都不做（版本不匹配时不要把设备弄成半执行状态） */
    if (op != DEVICE_OP_REBOOT && op != DEVICE_OP_FACTORY_RESET_KEEP_CONN &&
        op != DEVICE_OP_FACTORY_RESET_FULL) {
        return DEVOP_ERR_UNKNOWN_OP;
    }

    /* 单飞：已有操作在进行中（例如前端重复点击、或重置尚未重启完又来一条）。
     *
     * ⚠ **检查与置位必须是一次原子操作**（exchange），不能拆成
     * "先读再写"两行 —— 见上方 s_in_progress 的说明：跨传输并发下，
     * 拆开会让两个操作同时通过检查 ⇒ 重启与恢复出厂同时执行。 */
    if (__atomic_exchange_n(&s_in_progress, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return DEVOP_ERR_BUSY;
    }

    /* ---- 步骤 1：恢复出厂先擦 NVS（op2 仅 config；op3 完整出厂白名单）----
     * 重启操作不擦任何东西。 */
    const char *const *erase_list = NULL;
    size_t erase_count = 0;
    if (op == DEVICE_OP_FACTORY_RESET_KEEP_CONN) {
        erase_list = s_factory_ns;
        erase_count = FACTORY_NS_COUNT;
    } else if (op == DEVICE_OP_FACTORY_RESET_FULL) {
        erase_list = FACTORY_RESET_NAMESPACES;
        erase_count = FACTORY_RESET_NAMESPACE_COUNT;
    }
    if (erase_count > 0) {
        for (size_t i = 0; i < erase_count; i++) {
            /* 任何一项擦不掉都算失败：不继续、不重启，把结果如实报给前端。
             * 注意：此处 **不** 因为某项失败就跳过 ACK —— 失败也要让前端知道。 */
            if (io->erase_namespace == NULL ||
                io->erase_namespace(io_ctx, erase_list[i]) != 0) {
                if (io->flush_ack != NULL) {
                    /* 报【真实结果】而不是笼统失败：前端据此区分
                     * "擦不掉"（ERASE_FAILED，可重试）与其它原因。 */
                    (void)io->flush_ack(io_ctx, DEVOP_ERR_ERASE_FAILED);
                }
                /* 未重启 ⇒ 必须解除单飞，否则操作员"重试"会拿到 BUSY、
                 * 只能靠重启设备才能再试（与"可重试"的设计意图矛盾）。
                 * 这条是 host 测试抓出来的：我原来的写法把状态留着了。 */
                device_op_reset_state();   /* 原子：见 s_in_progress 说明 */
                return DEVOP_ERR_ERASE_FAILED;
            }
        }
    }

    /* ---- 步骤 2：把 ACK 送出去（必须在重启之前）----
     * 顺序不能反：先重启就断链，前端永远拿不到结果。 */
    if (io->flush_ack == NULL || io->flush_ack(io_ctx, DEVOP_OK) != 0) {
        /* op3 已擦除全部 6 项：NVS 已空，不能让 RAM 旧配置继续运行。
         * 即使 ACK 送不出去，只要 io->restart 存在也必须重启（尽量让设备回到干净状态）。 */
        if (op == DEVICE_OP_FACTORY_RESET_FULL && io->restart != NULL) {
            if (restarted_out != NULL) *restarted_out = true;
            io->restart(io_ctx);   /* 设备上不返回 */
            return DEVOP_ERR_ACK_FLUSH_FAILED;
        }
        /* ACK 送不出去也【不重启】—— 否则操作员看到的是"点了没反应"，
         * 而设备其实重启了。宁可保持现状让操作员重试。
         * 同理解除单飞，让重试可行。 */
        device_op_reset_state();   /* 原子：见 s_in_progress 说明 */
        return DEVOP_ERR_ACK_FLUSH_FAILED;
    }

    /* ---- 步骤 3：重启 ---- */
    if (io->restart == NULL) return DEVOP_ERR_ACK_FLUSH_FAILED;
    if (restarted_out != NULL) *restarted_out = true;
    io->restart(io_ctx);   /* 设备上不返回 */
    return DEVOP_OK;
}
