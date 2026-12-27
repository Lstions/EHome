package datalifecycle

import (
	"context"
	"fmt"
	"log/slog"
	"time"

	"gorm.io/gorm"

	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/metrics"
)

// CommandExecutionCleanupReport summarizes one command_executions cleanup pass.
//
// 2026-12-27 编排内部子命令上线后, 删除范围分成两类且口径不同:
//   - 用户可见行 (parent_command_id IS NULL): 父命令与普通命令, 删除行累加进
//     command_metrics_baselines (Control 指标读它);
//   - 隐藏子命令 (parent_command_id IS NOT NULL): 与用户行同窗清理 (含无人工
//     处置入口的 UNKNOWN 子命令), 但【不得】累加进基线 —— 按方案 §7.2.6, Control
//     指标只统计 parent_command_id IS NULL 的行 (api/handler_metrics.go), 累加了会
//     让面板永久虚高。
//
// 因此本报告把删除总数拆成 DeletedVisibleTotal / DeletedHiddenChildren,
// 且 DeletedTotal == DeletedVisibleTotal + DeletedHiddenChildren。
// DeletedByStatus 是【每档实际删除的全部行数】 (可见 + 隐藏), 与 DeletedTotal 对齐;
// BaselineApplied 只与 DeletedVisibleTotal 逐字段相等 (B-INV-3: 累加行数与
// 用户可见删除行数不许分叉)。
type CommandExecutionCleanupReport struct {
	DeletedTotal          int64            `json:"deleted_total"`
	DeletedVisibleTotal   int64            `json:"deleted_visible_total"`
	DeletedHiddenChildren int64            `json:"deleted_hidden_children"`
	DeletedByStatus       map[string]int64 `json:"deleted_by_status,omitempty"`
	// BaselineApplied 是本次【实际写进 command_metrics_baselines 的】增量, 只包含
	// 用户可见删除行。正常情况它与 DeletedVisibleTotal / 用户可见分档删除行逐字段
	// 相等; 分开记录是为了让"删了行但没累加基线"或"把隐藏子命令算进基线"立刻可见。
	BaselineApplied commandexec.MetricsBaselineDelta `json:"baseline_applied"`
}

// CommandExecutionCleaner 按保留期分批硬删 command_executions 的终态行。
//
// 与 NotificationCleaner / NotificationDeliveryCleaner 同构的【无自己 goroutine 的
// 纯执行体】: 调度交给既有每日 retention 任务 (RetentionTask.RunOnce 调用)。
//
// 删除范围【不是】本文件自己写的状态白名单, 而是复用
// commandexec/retention_scope.go 的 PrunableExecutionsQuery —— 让"未处置 UNKNOWN
// 不得删"这条能力保证只有一处实现 (硬约束 1)。有人把 UNKNOWN 擅自加进删除范围,
// commandexec 的 B-INV-1b 测试与本地测试会同时变红。
type CommandExecutionCleaner struct {
	db         *gorm.DB
	batchSize  int // 0 → dialect default (PG 1万 / SQLite 1千)
	batchSleep time.Duration
	// windowDays > 0 显式覆盖保留期 (测试用); 生产默认 DefaultCommandExecutionRetentionDays。
	windowDays int
	// now is injectable for tests.
	now func() time.Time
}

// NewCommandExecutionCleaner creates the cleaner with the batching defaults
// shared with purge/retention.
func NewCommandExecutionCleaner(db *gorm.DB) *CommandExecutionCleaner {
	return &CommandExecutionCleaner{
		db:         db,
		batchSleep: purgeBatchSleep,
		now:        time.Now,
	}
}

// SetRetention overrides the retention window in days (tests only).
func (c *CommandExecutionCleaner) SetRetention(days int) { c.windowDays = days }

// SetBatchSize overrides the per-transaction delete batch size (tests only).
func (c *CommandExecutionCleaner) SetBatchSize(n int) {
	if n > 0 {
		c.batchSize = n
	}
}

// SetBatchSleep overrides the inter-batch sleep (tests only; 0 disables).
func (c *CommandExecutionCleaner) SetBatchSleep(d time.Duration) { c.batchSleep = d }

// retentionWindowDays resolves the effective retention window (days).
//
// 脏值防御: 非正值一律回落到默认值, 避免负保留期算出未来的 cutoff 而删除本不该删
// 的行 (与 notification_cleanup.go / globalPartitionRetentionDays 同思路)。
func (c *CommandExecutionCleaner) retentionWindowDays() int {
	if c.windowDays > 0 {
		return c.windowDays
	}
	return DefaultCommandExecutionRetentionDays
}

// RunOnce deletes terminal executions older than the retention window.
//
// 用户可见行 (parent_command_id IS NULL): 每批删除与基线累加在同一事务内完成
// (INV-2: 面板计数不得被清理改写)。隐藏子命令 (parent_command_id IS NOT NULL):
// 用同一条 PrunableExecutionsQuery + 同一批处理循环清理, 但不写基线。
//
// Idempotent: a second pass finds nothing past the cutoff and deletes 0 rows.
// Returns the error of the failing pass; the caller logs it and moves on —
// cleanup failure must never break the main business path.
func (c *CommandExecutionCleaner) RunOnce(ctx context.Context) (CommandExecutionCleanupReport, error) {
	report := CommandExecutionCleanupReport{DeletedByStatus: map[string]int64{}}
	if c.db == nil {
		return report, errCommandCleanupNoDB("command execution")
	}
	cutoff := c.now().Add(-time.Duration(c.retentionWindowDays()) * 24 * time.Hour)
	batchSize := commandDomainBatchSize(c.db, c.batchSize)
	// visibleByStatus 用于自检: 用户可见删除行按状态分桶 == BaselineApplied 逐字段。
	visibleByStatus := map[string]int64{}

	for _, status := range terminalExecutionStatuses() {
		visibleDeleted, visibleDelta, err := c.deleteStatusBatches(ctx, status, cutoff, batchSize, true)
		if err != nil {
			metrics.LifecycleTaskFailures.WithLabelValues("command_execution_cleanup").Inc()
			return report, err
		}
		hiddenDeleted, _, err := c.deleteStatusBatches(ctx, status, cutoff, batchSize, false)
		if err != nil {
			metrics.LifecycleTaskFailures.WithLabelValues("command_execution_cleanup").Inc()
			return report, err
		}
		report.DeletedVisibleTotal += visibleDeleted
		report.DeletedHiddenChildren += hiddenDeleted
		report.DeletedTotal += visibleDeleted + hiddenDeleted
		if statusDeleted := visibleDeleted + hiddenDeleted; statusDeleted > 0 {
			report.DeletedByStatus[status] = statusDeleted
		}
		visibleByStatus[status] += visibleDeleted
		report.BaselineApplied.Total += visibleDelta.Total
		report.BaselineApplied.Succeeded += visibleDelta.Succeeded
		report.BaselineApplied.Failed += visibleDelta.Failed
		report.BaselineApplied.Unknown += visibleDelta.Unknown
		report.BaselineApplied.Cancelled += visibleDelta.Cancelled
	}

	if report.DeletedTotal > 0 {
		metrics.LifecyclePurgedRows.WithLabelValues("command_execution_cleanup").Add(float64(report.DeletedTotal))
	}
	// 报告自检 1: 删除总数必须等于两类删除之和。
	if report.DeletedTotal != report.DeletedVisibleTotal+report.DeletedHiddenChildren {
		slog.Error("datalifecycle: command execution cleanup deleted total mismatch",
			"deleted_total", report.DeletedTotal,
			"deleted_visible_total", report.DeletedVisibleTotal,
			"deleted_hidden_children", report.DeletedHiddenChildren)
	}
	// 报告自检 2: 基线累加只允许等于用户可见删除行 (逐字段)。不一致说明有人把累加与
	// 删除拆开了, 或把隐藏子命令按到了基线 —— 都是 INV-2 / B-INV-3 的直接违反。
	expectedBaseline := expectedVisibleBaselineDelta(visibleByStatus)
	if report.BaselineApplied != expectedBaseline {
		slog.Error("datalifecycle: command execution cleanup baseline mismatch",
			"deleted_visible_total", report.DeletedVisibleTotal,
			"baseline_applied", report.BaselineApplied,
			"expected_baseline", expectedBaseline)
	}
	return report, nil
}

// deleteStatusBatches 删除【单一终态】中到期且可清理的执行行, 每批一个独立事务。
//
// visible=true: 只处理用户可见行 (parent_command_id IS NULL), 每批事务内固定三步
// (顺序不可换):
//  1. 用 PrunableExecutionsQuery 选出本批的 command_id (LIMIT batchSize);
//  2. 按主键删除【同一批 id】(不是按时间重新筛一遍 —— 批间可能有人写入新行);
//  3. 用【实际删掉的行数】累加基线 (AccumulateMetricsBaseline, 同一事务)。
//
// 第 3 步与第 2 步同事务是本函数的全部意义: 分开做会留下"行删了但基线没加"的窗口,
// 面板数字凭空变小 —— 正是 INV-2 要防的损坏。
//
// visible=false: 处理隐藏编排子命令 (parent_command_id IS NOT NULL), 复用同一条
// PrunableExecutionsQuery 与同一批处理循环, 但【不写基线】 —— 它们的终态 UNKNOWN
// 没有人工处置入口, 由 PrunableExecutionsQuery 的 parent_command_id 分支同窗清理;
// Control 指标过滤隐藏子命令, 若把它们的删除行算进基线, 面板数字会永久虚高。
func (c *CommandExecutionCleaner) deleteStatusBatches(ctx context.Context, status string, cutoff time.Time, batchSize int, visible bool) (int64, commandexec.MetricsBaselineDelta, error) {
	var total int64
	var delta commandexec.MetricsBaselineDelta
	visibility := "hidden child"
	visibilityPredicate := "parent_command_id IS NOT NULL"
	if visible {
		visibility = "user-visible"
		visibilityPredicate = "parent_command_id IS NULL"
	}
	for batch := 0; batch < maxPurgeBatches; batch++ {
		var batchDelta commandexec.MetricsBaselineDelta
		var affected int64
		err := c.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
			var ids []string
			if err := commandexec.PrunableExecutionsQuery(tx, cutoff).
				Where("status = ?", status).
				Where(visibilityPredicate).
				Order("command_id").
				Limit(batchSize).
				Pluck("command_id", &ids).Error; err != nil {
				return fmt.Errorf("select prunable command executions (status=%s, %s): %w", status, visibility, err)
			}
			if len(ids) == 0 {
				return nil
			}
			args := make([]interface{}, 0, len(ids))
			for _, id := range ids {
				args = append(args, id)
			}
			res := tx.Exec(
				"DELETE FROM command_executions WHERE command_id IN ("+placeholders(len(ids))+") AND "+visibilityPredicate,
				args...,
			)
			if res.Error != nil {
				return fmt.Errorf("delete command executions (status=%s, %s): %w", status, visibility, res.Error)
			}
			affected = res.RowsAffected
			if !visible {
				// 隐藏子命令不累加 command_metrics_baselines (Control 指标只统计用户可见行)。
				return nil
			}

			// 基线按【实际删除的用户可见行数】累加, 且只累加本档对应的桶。
			batchDelta.Total = affected
			switch status {
			case commandexec.StatusSucceeded:
				batchDelta.Succeeded = affected
			case commandexec.StatusFailed:
				batchDelta.Failed = affected
			case commandexec.StatusUnknown:
				// 【只有已被人工处置的 UNKNOWN 会走到这里】——
				// PrunableExecutionsQuery 的第二分支要求 EXISTS(command_manual_resolutions)
				// (用户可见行); 隐藏子命令的 UNKNOWN 走 visible=false 另一段, 不在此处。
				batchDelta.Unknown = affected
			case commandexec.StatusCancelled:
				batchDelta.Cancelled = affected
			}
			return commandexec.AccumulateMetricsBaseline(tx, batchDelta)
		})
		if err != nil {
			return total, delta, fmt.Errorf("datalifecycle: command execution cleanup batch (status=%s, %s): %w", status, visibility, err)
		}
		total += affected
		delta.Total += batchDelta.Total
		delta.Succeeded += batchDelta.Succeeded
		delta.Failed += batchDelta.Failed
		delta.Unknown += batchDelta.Unknown
		delta.Cancelled += batchDelta.Cancelled

		if affected < int64(batchSize) {
			break // 本档到期行删尽
		}
		if err := sleepBetweenCommandBatches(ctx, c.batchSleep); err != nil {
			return total, delta, err
		}
	}
	return total, delta, nil
}

// expectedVisibleBaselineDelta 把用户可见删除行按状态映射成基线增量期望值,
// 用于 RunOnce 自检: BaselineApplied 必须与它逐字段相等 (隐藏子命令永远不计入)。
func expectedVisibleBaselineDelta(visibleByStatus map[string]int64) commandexec.MetricsBaselineDelta {
	var delta commandexec.MetricsBaselineDelta
	for _, status := range terminalExecutionStatuses() {
		affected := visibleByStatus[status]
		if affected == 0 {
			continue
		}
		delta.Total += affected
		switch status {
		case commandexec.StatusSucceeded:
			delta.Succeeded += affected
		case commandexec.StatusFailed:
			delta.Failed += affected
		case commandexec.StatusUnknown:
			delta.Unknown += affected
		case commandexec.StatusCancelled:
			delta.Cancelled += affected
		}
	}
	return delta
}

// runOnceLogged is the best-effort wrapper used by the daily retention task:
// 失败只记日志与指标, 不向调用方传播 (旁路清理不得影响主业务)。
func (c *CommandExecutionCleaner) runOnceLogged(ctx context.Context) {
	report, err := c.RunOnce(ctx)
	if err != nil {
		slog.Warn("datalifecycle: command execution cleanup failed",
			"error", err, "deleted", report.DeletedTotal)
		return
	}
	if report.DeletedTotal > 0 {
		slog.Info("datalifecycle: command executions cleaned",
			"deleted_total", report.DeletedTotal,
			"deleted_visible_total", report.DeletedVisibleTotal,
			"deleted_hidden_children", report.DeletedHiddenChildren,
			"deleted_by_status", report.DeletedByStatus,
			"baseline_unknown", report.BaselineApplied.Unknown)
	}
}

// ── 测试可观察的纯函数 (不碰 DB) ─────────────────────────────────────
//
// 下面两个函数把"删除范围"的裁决从 SQL 里抽出来, 让测试可以【直接调用】它们并断言
// 语义 —— 与 commandexec/retention_scope.go 的 PrunableStatuses 同一手法:
// 有人把某个非终态或未处置 UNKNOWN 放进删除范围, 测试立刻变红, 而不是等到上线后
// 由用户发现"命令发不出去了"或"悬案结不了案"。

// ExecutionStatusPrunable 报告某终态是否参与时间窗删除【在不考虑人工处置的前提下】。
//
// UNKNOWN 恒为 false: 它只有在被 command_manual_resolutions 处置后才可删, 那条路径
// 由 PrunableExecutionsQuery 的 EXISTS 分支实现, 【不】由这里返回 true。隐藏编排
// 子命令的 UNKNOWN 是另一条例外: 它没有人工处置入口, 由 PrunableExecutionsQuery
// 的 parent_command_id 分支同窗清理 (基线另由 visible=false 路径隔离)。
func ExecutionStatusPrunable(status string) bool {
	for _, s := range commandexec.PrunableStatuses() {
		if s == status {
			return true
		}
	}
	return false
}

// CommandExecutionCleanupScope 是给测试/文档看的删除范围快照:
// 白名单状态 + 时间字段 + 窗口 + UNKNOWN 前提, 一起构成"这条规则删什么"。
type CommandExecutionCleanupScope struct {
	Statuses        []string
	TimeExpression  string
	RetentionDays   int
	UnknownRequires string
}

// ExecutionCleanupScope 返回可清理范围快照。
func ExecutionCleanupScope() CommandExecutionCleanupScope {
	// models.CommandExecution 的 CompletedAt 可空, 故时间字段必须是 COALESCE:
	// 只用 completed_at 会漏掉所有非终态历史行 (它们 completed_at 为空), 只用
	// created_at 会把"创建很早但最近才完成"的行提前删掉。
	return CommandExecutionCleanupScope{
		Statuses:        terminalExecutionStatuses(),
		TimeExpression:  "COALESCE(completed_at, created_at)",
		RetentionDays:   DefaultCommandExecutionRetentionDays,
		UnknownRequires: "EXISTS(command_manual_resolutions.command_id = command_executions.command_id) OR parent_command_id IS NOT NULL (隐藏子命令)",
	}
}

// 编译期守卫: 本文件引用的模型必须存在且字段名与 SQL 字符串一致。
var _ = models.CommandExecution{}
