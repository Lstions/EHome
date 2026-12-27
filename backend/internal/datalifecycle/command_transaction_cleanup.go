package datalifecycle

import (
	"context"
	"fmt"
	"log/slog"
	"time"

	"gorm.io/gorm"

	"ehome/backend/internal/models"
	"ehome/backend/pkg/metrics"
)

// DefaultCommandTransactionRetentionDays 是 command_transactions (编排父命令持久状态机,
// 设计 §7.3.2) 的保留期。
//
// 与 DefaultCommandExecutionRetentionDays 同寿命 (730 天): 事务行保存基线/计划/补偿
// 记录与失败阶段 (设计 §8.3), 是父执行证据的一部分, 不能比父执行先死; 也不能更长,
// 否则父执行行被清理后会长期留下孤儿行。RetentionTask 里本清理器排在 execution
// 清理之后, 同一轮即可收走"父执行刚被删 / 已终态且到期"的事务行。
const DefaultCommandTransactionRetentionDays = DefaultCommandExecutionRetentionDays

// commandTransactionTerminalStates 返回 command_transactions 的终态白名单
// (与 models.CommandTransaction.IsTerminal 逐项一致)。
//
// 白名单 fail-closed: 将来新增终态也不会被当垃圾删; WAITING_CHANNEL/READ_BASELINE/
// WRITING/INSPECT/ROLLBACK/FINAL_READ 是在途状态, 永不删除。
func commandTransactionTerminalStates() []string {
	return []string{
		models.CommandTransactionStateDone,
		models.CommandTransactionStateFailed,
		models.CommandTransactionStateUnknown,
		models.CommandTransactionStateCancelled,
	}
}

// CommandTransactionCleanupReport summarizes one command_transactions cleanup pass.
type CommandTransactionCleanupReport struct {
	Deleted int64 `json:"deleted"`
}

// CommandTransactionCleaner 按保留期分批硬删 command_transactions 的终态行。
//
// 与 CommandExecutionCleaner 同构的【无自己 goroutine 的纯执行体】: 调度交给既有
// 每日 RetentionTask.RunOnce, 失败只 slog.Warn + 指标。
//
// 四条删除前置条件缺一不可 (命令域按既有约定无 DB 外键, 必须由查询条件自己兜住):
//  1. 事务已终态 (state IN DONE/FAILED/UNKNOWN/CANCELLED; 在途永不删);
//  2. channel_locked = false —— 仍持逻辑通道锁的终态行也不删 (异常锁另行收尾);
//  3. 已过保留期: COALESCE(updated_at, created_at) < cutoff;
//  4. 不存在非终态父执行 (NOT EXISTS command_executions e WHERE e.command_id =
//     t.command_id AND e.status NOT IN 终态白名单)。父执行已删除 (孤儿) 或父执行
//     已终态都放行; 父执行仍在 QUEUED/DISPATCHED/DEVICE_ACCEPTED/VERIFYING 或
//     状态无法识别 (fail-closed) 时保留事务行, 避免删掉在途编排的状态机。
//
// 单表 DELETE, 不级联 (INV-3); 幂等: 第二轮找不到到期行, 删除 0 行。
type CommandTransactionCleaner struct {
	db         *gorm.DB
	batchSize  int // 0 → dialect default (PG 1万 / SQLite 1千)
	batchSleep time.Duration
	// windowDays > 0 显式覆盖保留期 (测试用)。
	windowDays int
	// now is injectable for tests.
	now func() time.Time
}

// NewCommandTransactionCleaner creates the cleaner with the batching defaults
// shared with purge/retention.
func NewCommandTransactionCleaner(db *gorm.DB) *CommandTransactionCleaner {
	return &CommandTransactionCleaner{
		db:         db,
		batchSleep: purgeBatchSleep,
		now:        time.Now,
	}
}

// SetRetention overrides the retention window in days (tests only).
func (c *CommandTransactionCleaner) SetRetention(days int) { c.windowDays = days }

// SetBatchSize overrides the per-transaction delete batch size (tests only).
func (c *CommandTransactionCleaner) SetBatchSize(n int) {
	if n > 0 {
		c.batchSize = n
	}
}

// SetBatchSleep overrides the inter-batch sleep (tests only; 0 disables).
func (c *CommandTransactionCleaner) SetBatchSleep(d time.Duration) { c.batchSleep = d }

// retentionWindowDays resolves the effective retention window (days).
func (c *CommandTransactionCleaner) retentionWindowDays() int {
	if c.windowDays > 0 {
		return c.windowDays
	}
	return DefaultCommandTransactionRetentionDays
}

// RunOnce deletes terminal transaction rows older than the retention window.
func (c *CommandTransactionCleaner) RunOnce(ctx context.Context) (CommandTransactionCleanupReport, error) {
	var report CommandTransactionCleanupReport
	if c.db == nil {
		return report, errCommandCleanupNoDB("command transaction")
	}
	cutoff := c.now().Add(-time.Duration(c.retentionWindowDays()) * 24 * time.Hour)
	batchSize := commandDomainBatchSize(c.db, c.batchSize)
	states := commandTransactionTerminalStates()
	execStatuses := terminalExecutionStatuses()
	if len(states) == 0 || len(execStatuses) == 0 {
		// 白名单为空 = 不删任何行 (fail-closed, 绝不退化成无 WHERE 的 DELETE)。
		return report, nil
	}

	// SQL 全静态: 状态白名单由 placeholders 展开成 ?, 不拼接外部输入。
	// - 父执行条件写成 NOT EXISTS(非终态父执行) 而不是 EXISTS(终态父执行):
	//   前者对"父执行行已被删除 (孤儿)"放行, 后者会让孤儿成为永远删不掉的行。
	// - 父执行状态用【终态白名单取反】: 未知状态按非终态 fail-closed 保留。
	query := fmt.Sprintf(
		"DELETE FROM command_transactions WHERE command_id IN ("+
			"SELECT t.command_id FROM command_transactions t "+
			"WHERE t.state IN (%s) "+
			"AND t.channel_locked = ? "+
			"AND COALESCE(t.updated_at, t.created_at) < ? "+
			"AND NOT EXISTS (SELECT 1 FROM command_executions e WHERE e.command_id = t.command_id AND e.status NOT IN (%s)) "+
			"ORDER BY t.command_id LIMIT ?)",
		placeholders(len(states)), placeholders(len(execStatuses)),
	)
	args := make([]interface{}, 0, len(states)+len(execStatuses)+3)
	for _, s := range states {
		args = append(args, s)
	}
	args = append(args, false, cutoff)
	for _, s := range execStatuses {
		args = append(args, s)
	}
	args = append(args, batchSize)

	for batch := 0; batch < maxPurgeBatches; batch++ {
		var affected int64
		err := c.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
			res := tx.Exec(query, args...)
			affected = res.RowsAffected
			return res.Error
		})
		if err != nil {
			metrics.LifecycleTaskFailures.WithLabelValues("command_transaction_cleanup").Inc()
			return report, fmt.Errorf("datalifecycle: command transaction cleanup batch: %w", err)
		}
		report.Deleted += affected
		if affected < int64(batchSize) {
			break // 到期行删尽
		}
		if err := sleepBetweenCommandBatches(ctx, c.batchSleep); err != nil {
			return report, err
		}
	}

	if report.Deleted > 0 {
		metrics.LifecyclePurgedRows.WithLabelValues("command_transaction_cleanup").Add(float64(report.Deleted))
	}
	return report, nil
}

// runOnceLogged is the best-effort wrapper used by the daily retention task.
func (c *CommandTransactionCleaner) runOnceLogged(ctx context.Context) {
	report, err := c.RunOnce(ctx)
	if err != nil {
		slog.Warn("datalifecycle: command transaction cleanup failed",
			"error", err, "deleted", report.Deleted)
		return
	}
	if report.Deleted > 0 {
		slog.Info("datalifecycle: command transactions cleaned", "deleted", report.Deleted)
	}
}

// 编译期守卫: 本文件引用的模型必须存在且状态常量与 SQL 中的白名单一致。
var _ = models.CommandTransaction{}
