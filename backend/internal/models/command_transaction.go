package models

import "time"

// command_transactions 是后端编排父命令的持久状态机（设计文档 §7.3.2）。
// command_id 是逻辑外键指向 command_executions.command_id；命令域按既有约定
// 不建数据库外键，清理/保留由 datalifecycle 统一处理。

const (
	CommandTransactionStateWaitingChannel = "WAITING_CHANNEL"
	CommandTransactionStateReadBaseline   = "READ_BASELINE"
	CommandTransactionStateWriting        = "WRITING"
	CommandTransactionStateInspect        = "INSPECT"
	CommandTransactionStateRollback       = "ROLLBACK"
	CommandTransactionStateFinalRead      = "FINAL_READ"
	CommandTransactionStateDone           = "DONE"
	CommandTransactionStateFailed         = "FAILED"
	CommandTransactionStateUnknown        = "UNKNOWN"
	CommandTransactionStateCancelled      = "CANCELLED"
)

// CommandTransaction 保存一次编排父命令的锁、基线/计划、子命令进度与失败阶段。
type CommandTransaction struct {
	CommandID      string     `gorm:"primaryKey;size:36;index:idx_command_transaction_state_created,priority:3" json:"command_id"`
	NodeID         string     `gorm:"size:32;not null;index:idx_command_transaction_channel_lock,priority:1;index:idx_command_transaction_channel_boundary,priority:1" json:"node_id"`
	ChannelID      uint       `gorm:"not null;index:idx_command_transaction_channel_lock,priority:2;index:idx_command_transaction_channel_boundary,priority:2" json:"channel_id"`
	EdgeDeviceID   uint       `gorm:"not null" json:"edge_device_id"`
	ActionID       string     `gorm:"size:96;not null" json:"action_id"`
	ActionVersion  int        `gorm:"not null" json:"action_version"`
	State          string     `gorm:"size:24;not null;index:idx_command_transaction_state_lease,priority:1;index:idx_command_transaction_state_created,priority:1" json:"state"`
	ChannelLocked  bool       `gorm:"not null;default:false;index:idx_command_transaction_channel_lock,priority:3" json:"channel_locked"`
	LeaseOwner     string     `gorm:"size:96" json:"lease_owner,omitempty"`
	LeaseExpiresAt *time.Time `gorm:"index:idx_command_transaction_state_lease,priority:2" json:"lease_expires_at,omitempty"`
	// BaselineJSON / PlanJSON / RollbackJSON 保存安全传感器投影与字段值，不保存原始协议帧。
	BaselineJSON          string    `gorm:"type:jsonb;default:'[]'" json:"-"`
	PlanJSON              string    `gorm:"type:jsonb;default:'{}'" json:"-"`
	RollbackJSON          string    `gorm:"type:jsonb;default:'[]'" json:"-"`
	CurrentChildCommandID *string   `gorm:"size:36" json:"current_child_command_id,omitempty"`
	ForwardIndex          int       `gorm:"not null;default:0" json:"forward_index"`
	RollbackIndex         int       `gorm:"not null;default:0" json:"rollback_index"`
	InspectIndex          int       `gorm:"not null;default:0" json:"inspect_index"`
	FinalIndex            int       `gorm:"not null;default:0" json:"final_index"`
	QueueBoundaryOutboxID uint64    `gorm:"not null;default:0;index:idx_command_transaction_channel_boundary,priority:3" json:"queue_boundary_outbox_id"`
	FailureStage          string    `gorm:"size:24" json:"failure_stage,omitempty"`
	FailureMessage        string    `gorm:"type:text" json:"failure_message,omitempty"`
	CreatedAt             time.Time `gorm:"not null;index:idx_command_transaction_state_created,priority:2" json:"created_at"`
	UpdatedAt             time.Time `json:"updated_at"`
}

// TableName 显式固定表名，避免依赖 GORM 复数化规则。
func (CommandTransaction) TableName() string {
	return "command_transactions"
}

// IsTerminal 报告事务是否已进入终态（终态事务不再由 worker 推进或持有通道锁）。
func (t CommandTransaction) IsTerminal() bool {
	switch t.State {
	case CommandTransactionStateDone, CommandTransactionStateFailed,
		CommandTransactionStateUnknown, CommandTransactionStateCancelled:
		return true
	}
	return false
}
