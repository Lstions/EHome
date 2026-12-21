/**
 * @file ota_cmd_mailbox.h
 * @brief OTA 常驻任务的单槽命令邮箱（与任务通知配合）。
 *
 * HTTP OTA 由 s_upgrading 保证同一时刻只有一个生产者。常驻 ota_task 取件时
 * 先原子清空槽位，失败路径在释放旧命令之后才清 s_upgrading，因此下一次写入
 * 不会覆盖未取走的命令。
 */
#ifndef OTA_CMD_MAILBOX_H
#define OTA_CMD_MAILBOX_H

#include <stdatomic.h>
#include "ota.h"

typedef _Atomic(ota_cmd_t *) ota_cmd_mailbox_t;

/* 写入单槽（调用方保证槽为空）。release 发布命令内容。 */
static inline void ota_cmd_mailbox_put(ota_cmd_mailbox_t *slot, ota_cmd_t *cmd)
{
    atomic_store_explicit(slot, cmd, memory_order_release);
}

/* 取走并立即清空槽位，返回 NULL 表示当前没有待处理命令。 */
static inline ota_cmd_t *ota_cmd_mailbox_take(ota_cmd_mailbox_t *slot)
{
    return atomic_exchange_explicit(slot, NULL, memory_order_acq_rel);
}

#endif /* OTA_CMD_MAILBOX_H */
