package database

import (
	"testing"
	"time"

	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"
	"ehome/backend/testutil"

	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
)

// TestAutoMigrateCommandDomainSchema 验证生产 AutoMigrate 路径建出事务表与
// command_executions 新列/索引，并保留旧命令域数据。
func TestAutoMigrateCommandDomainSchema(t *testing.T) {
	logger.Init("error")
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	prev := DB
	DB = db
	t.Cleanup(func() { DB = prev })

	if err := AutoMigrate(); err != nil {
		t.Fatalf("AutoMigrate: %v", err)
	}
	if !db.Migrator().HasTable(&models.CommandTransaction{}) {
		t.Fatal("command_transactions 表未被生产 AutoMigrate 创建")
	}
	for _, column := range []string{"parent_command_id", "parent_step_key", "result_detail_json"} {
		if !db.Migrator().HasColumn(&models.CommandExecution{}, column) {
			t.Fatalf("command_executions.%s 未被生产 AutoMigrate 创建", column)
		}
	}
	if !db.Migrator().HasIndex(&models.CommandExecution{}, "idx_cmd_parent_step") {
		t.Fatal("command_executions 唯一索引 idx_cmd_parent_step 未创建")
	}
	for _, idx := range []string{
		"idx_command_transaction_state_lease",
		"idx_command_transaction_channel_lock",
		"idx_command_transaction_state_created",
		"idx_command_transaction_channel_boundary",
	} {
		if !db.Migrator().HasIndex(&models.CommandTransaction{}, idx) {
			t.Fatalf("command_transactions 缺少索引 %s", idx)
		}
	}

	// 幂等：重复执行 AutoMigrate 不应报错或丢表。
	if err := AutoMigrate(); err != nil {
		t.Fatalf("second AutoMigrate: %v", err)
	}
	if !db.Migrator().HasTable(&models.CommandTransaction{}) {
		t.Fatal("二次 AutoMigrate 后 command_transactions 丢失")
	}
}

// TestOpenTestDBIncludesCommandTransactionModel 守住 testutil.allModels 与生产
// AutoMigrate 清单同步（其他包的测试依赖该清单建表）。
func TestOpenTestDBIncludesCommandTransactionModel(t *testing.T) {
	db := testutil.OpenTestDB(t)
	if !db.Migrator().HasTable(&models.CommandTransaction{}) {
		t.Fatal("testutil.allModels 未注册 models.CommandTransaction")
	}
	for _, column := range []string{"parent_command_id", "parent_step_key", "result_detail_json"} {
		if !db.Migrator().HasColumn(&models.CommandExecution{}, column) {
			t.Fatalf("testutil 建表后 command_executions.%s 缺失", column)
		}
	}
}

// legacyCommandExecutionTable 复刻本次变更前的 command_executions 列集合，
// 用来模拟老库加列：父/普通命令旧行不得被重建或改写。
type legacyCommandExecutionTable struct {
	CommandID             string    `gorm:"primaryKey;size:36"`
	EdgeDeviceID          uint      `gorm:"not null"`
	NodeID                string    `gorm:"size:32;not null"`
	DeviceType            string    `gorm:"size:32;not null"`
	DeviceConfigID        uint      `gorm:"not null"`
	ChannelID             uint      `gorm:"not null"`
	ManifestID            string    `gorm:"size:64;not null"`
	ActionID              string    `gorm:"size:96;not null"`
	ActionVersion         int       `gorm:"not null"`
	CommandEngineRevision uint32    `gorm:"not null;default:0"`
	ActorUserID           uint      `gorm:"not null"`
	IdempotencyScope      string    `gorm:"size:160;not null"`
	IdempotencyKey        string    `gorm:"size:128;not null"`
	RequestHash           string    `gorm:"size:64;not null"`
	ParamsJSON            string    `gorm:"type:text;not null"`
	Status                string    `gorm:"size:32;not null"`
	DeadlineAt            time.Time `gorm:"not null"`
	FinalReason           string    `gorm:"size:256"`
	VerifiedResultJSON    string    `gorm:"type:jsonb;default:'[]'"`
	CreatedAt             time.Time `gorm:"not null"`
	UpdatedAt             time.Time
	CompletedAt           *time.Time
}

func (legacyCommandExecutionTable) TableName() string { return "command_executions" }

func TestCommandExecutionMigrationAddsColumnsToLegacyRows(t *testing.T) {
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&legacyCommandExecutionTable{}); err != nil {
		t.Fatalf("create legacy command_executions: %v", err)
	}
	old := legacyCommandExecutionTable{
		CommandID: "legacy-cmd-1", EdgeDeviceID: 1, NodeID: "node-1", DeviceType: "techfine_inverter",
		DeviceConfigID: 1, ChannelID: 1, ManifestID: "m1", ActionID: "set_battery_voltage_profile",
		ActionVersion: 1, ActorUserID: 1, IdempotencyScope: "scope-legacy", IdempotencyKey: "key-legacy",
		RequestHash: "hash", ParamsJSON: `{"charge_voltage":56,"float_voltage":54,"low_voltage":44}`,
		Status: "FAILED", FinalReason: "final_failed", DeadlineAt: time.Now().UTC().Add(time.Minute),
		VerifiedResultJSON: "[]", CreatedAt: time.Now().UTC(), UpdatedAt: time.Now().UTC(),
	}
	if err := db.Create(&old).Error; err != nil {
		t.Fatalf("insert legacy row: %v", err)
	}

	if err := db.AutoMigrate(&models.CommandExecution{}); err != nil {
		t.Fatalf("migrate command_executions: %v", err)
	}
	for _, column := range []string{"parent_command_id", "parent_step_key", "result_detail_json"} {
		if !db.Migrator().HasColumn(&models.CommandExecution{}, column) {
			t.Fatalf("加列后 command_executions.%s 仍缺失", column)
		}
	}

	var stored models.CommandExecution
	if err := db.First(&stored, "command_id = ?", "legacy-cmd-1").Error; err != nil {
		t.Fatalf("load legacy row after migration: %v", err)
	}
	if stored.ActionID != "set_battery_voltage_profile" || stored.ActionVersion != 1 || stored.Status != "FAILED" || stored.FinalReason != "final_failed" {
		t.Fatalf("legacy row changed by migration: %+v", stored)
	}
	if stored.ParentCommandID != nil {
		t.Fatalf("legacy row parent_command_id = %q, want NULL", *stored.ParentCommandID)
	}
	if stored.ParentStepKey != "" {
		t.Fatalf("legacy row parent_step_key = %q, want empty", stored.ParentStepKey)
	}
	if stored.ResultDetailJSON != "{}" {
		t.Fatalf("legacy row result_detail_json = %q, want {}", stored.ResultDetailJSON)
	}
	stored.EnsureFailureDetail()
	if stored.FailureDetail != "" {
		t.Fatalf("legacy empty result_detail must not fabricate failure_detail, got %q", stored.FailureDetail)
	}

	// 二次迁移幂等且旧行唯一。
	if err := db.AutoMigrate(&models.CommandExecution{}); err != nil {
		t.Fatalf("second migrate: %v", err)
	}
	var count int64
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", "legacy-cmd-1").Count(&count).Error; err != nil {
		t.Fatalf("count legacy row: %v", err)
	}
	if count != 1 {
		t.Fatalf("legacy row count = %d, want 1", count)
	}
}
