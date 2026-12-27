package models

import (
	"encoding/json"
	"strings"
	"testing"
	"time"

	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
)

func TestCommandTransactionTableAndStateConstants(t *testing.T) {
	if got := (CommandTransaction{}).TableName(); got != "command_transactions" {
		t.Fatalf("TableName() = %q, want command_transactions", got)
	}
	wantStates := map[string]string{
		CommandTransactionStateWaitingChannel: "WAITING_CHANNEL",
		CommandTransactionStateReadBaseline:   "READ_BASELINE",
		CommandTransactionStateWriting:        "WRITING",
		CommandTransactionStateInspect:        "INSPECT",
		CommandTransactionStateRollback:       "ROLLBACK",
		CommandTransactionStateFinalRead:      "FINAL_READ",
		CommandTransactionStateDone:           "DONE",
		CommandTransactionStateFailed:         "FAILED",
		CommandTransactionStateUnknown:        "UNKNOWN",
		CommandTransactionStateCancelled:      "CANCELLED",
	}
	for got, want := range wantStates {
		if got != want {
			t.Fatalf("state constant = %q, want %q", got, want)
		}
	}
	for _, terminal := range []string{CommandTransactionStateDone, CommandTransactionStateFailed, CommandTransactionStateUnknown, CommandTransactionStateCancelled} {
		if !(CommandTransaction{State: terminal}).IsTerminal() {
			t.Fatalf("state %q must be terminal", terminal)
		}
	}
	for _, active := range []string{CommandTransactionStateWaitingChannel, CommandTransactionStateReadBaseline, CommandTransactionStateWriting, CommandTransactionStateInspect, CommandTransactionStateRollback, CommandTransactionStateFinalRead} {
		if (CommandTransaction{State: active}).IsTerminal() {
			t.Fatalf("state %q must not be terminal", active)
		}
	}
}

func TestCommandTransactionSchemaDefaultsAndIndexes(t *testing.T) {
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&CommandTransaction{}); err != nil {
		t.Fatalf("automigrate command_transactions: %v", err)
	}
	for _, idx := range []string{
		"idx_command_transaction_state_lease",
		"idx_command_transaction_channel_lock",
		"idx_command_transaction_state_created",
		"idx_command_transaction_channel_boundary",
	} {
		if !db.Migrator().HasIndex(&CommandTransaction{}, idx) {
			t.Fatalf("index %s missing on command_transactions", idx)
		}
	}
	assertIndexColumns(t, db, "idx_command_transaction_state_created", []string{"state", "created_at", "command_id"})
	assertIndexColumns(t, db, "idx_command_transaction_state_lease", []string{"state", "lease_expires_at"})
	assertIndexColumns(t, db, "idx_command_transaction_channel_lock", []string{"node_id", "channel_id", "channel_locked"})
	assertIndexColumns(t, db, "idx_command_transaction_channel_boundary", []string{"node_id", "channel_id", "queue_boundary_outbox_id"})

	row := CommandTransaction{
		CommandID: "tx-1", NodeID: "node-1", ChannelID: 11, EdgeDeviceID: 7,
		ActionID: "set_battery_voltage_profile", ActionVersion: 2,
		State: CommandTransactionStateWaitingChannel,
	}
	if err := db.Create(&row).Error; err != nil {
		t.Fatalf("create transaction: %v", err)
	}
	var stored CommandTransaction
	if err := db.First(&stored, "command_id = ?", "tx-1").Error; err != nil {
		t.Fatalf("load transaction: %v", err)
	}
	if stored.ChannelLocked || stored.QueueBoundaryOutboxID != 0 || stored.ForwardIndex != 0 ||
		stored.RollbackIndex != 0 || stored.InspectIndex != 0 || stored.FinalIndex != 0 {
		t.Fatalf("zero defaults mismatch: %+v", stored)
	}
	if stored.BaselineJSON != "[]" || stored.PlanJSON != "{}" || stored.RollbackJSON != "[]" {
		t.Fatalf("JSON defaults mismatch: baseline=%q plan=%q rollback=%q", stored.BaselineJSON, stored.PlanJSON, stored.RollbackJSON)
	}
	if stored.LeaseOwner != "" || stored.LeaseExpiresAt != nil || stored.CurrentChildCommandID != nil {
		t.Fatalf("nullable fields should start empty: %+v", stored)
	}

	dup := CommandTransaction{CommandID: "tx-1", NodeID: "node-1", ChannelID: 11, EdgeDeviceID: 7, ActionID: "x", ActionVersion: 1, State: CommandTransactionStateFailed}
	if err := db.Create(&dup).Error; err == nil {
		t.Fatal("duplicate primary key command_id was accepted")
	}
}

func assertIndexColumns(t *testing.T, db *gorm.DB, index string, want []string) {
	t.Helper()
	rows, err := db.Raw("PRAGMA index_info('" + index + "')").Rows()
	if err != nil {
		t.Fatalf("inspect index %s: %v", index, err)
	}
	defer rows.Close()
	var got []string
	for rows.Next() {
		var seqNo, cid int
		var name string
		if err := rows.Scan(&seqNo, &cid, &name); err != nil {
			t.Fatalf("scan index %s: %v", index, err)
		}
		got = append(got, name)
	}
	if len(got) != len(want) {
		t.Fatalf("index %s columns = %v, want %v", index, got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("index %s columns = %v, want %v", index, got, want)
		}
	}
}

func TestCommandTransactionJSONHidesRawProjectionColumns(t *testing.T) {
	raw, err := json.Marshal(CommandTransaction{
		CommandID: "tx-1", State: CommandTransactionStateWriting,
		BaselineJSON: `[{"name":"eeprom_charge_voltage","value":58.4,"unit":"V"}]`,
		PlanJSON:     `{}`, RollbackJSON: `[]`,
	})
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	for _, hidden := range []string{"baseline_json", "plan_json", "rollback_json"} {
		if strings.Contains(string(raw), hidden) {
			t.Fatalf("column %q must not be exposed directly in JSON: %s", hidden, raw)
		}
	}
	if !strings.Contains(string(raw), `"state":"WRITING"`) {
		t.Fatalf("state missing from JSON: %s", raw)
	}
}

func TestCommandTransactionLeaseAndProgressFields(t *testing.T) {
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&CommandTransaction{}); err != nil {
		t.Fatalf("automigrate command_transactions: %v", err)
	}
	now := time.Now().UTC().Truncate(time.Second)
	childID := "child-1"
	row := CommandTransaction{
		CommandID: "tx-lease", NodeID: "node-1", ChannelID: 2, EdgeDeviceID: 3,
		ActionID: "set_battery_voltage_profile", ActionVersion: 2, State: CommandTransactionStateReadBaseline,
		ChannelLocked: true, LeaseOwner: "worker-a", LeaseExpiresAt: &now, CurrentChildCommandID: &childID,
		BaselineJSON: `[{"name":"eeprom_charge_voltage","value":58.4}]`, PlanJSON: `{"forward":[]}`, RollbackJSON: `[]`,
		ForwardIndex: 1, RollbackIndex: 2, InspectIndex: 3, FinalIndex: 4, QueueBoundaryOutboxID: 99,
		FailureStage: "read_baseline", FailureMessage: "设备无响应",
	}
	if err := db.Create(&row).Error; err != nil {
		t.Fatalf("create: %v", err)
	}
	var stored CommandTransaction
	if err := db.First(&stored, "command_id = ?", "tx-lease").Error; err != nil {
		t.Fatalf("load: %v", err)
	}
	if !stored.ChannelLocked || stored.LeaseOwner != "worker-a" || stored.LeaseExpiresAt == nil || !stored.LeaseExpiresAt.Equal(now) {
		t.Fatalf("lease fields mismatch: %+v", stored)
	}
	if stored.CurrentChildCommandID == nil || *stored.CurrentChildCommandID != childID {
		t.Fatalf("current_child_command_id mismatch: %+v", stored.CurrentChildCommandID)
	}
	if stored.ForwardIndex != 1 || stored.RollbackIndex != 2 || stored.InspectIndex != 3 || stored.FinalIndex != 4 || stored.QueueBoundaryOutboxID != 99 {
		t.Fatalf("progress fields mismatch: %+v", stored)
	}
	if stored.FailureStage != "read_baseline" || stored.FailureMessage != "设备无响应" {
		t.Fatalf("failure fields mismatch: %+v", stored)
	}
}
