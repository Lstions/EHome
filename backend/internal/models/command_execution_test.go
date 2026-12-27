package models

import (
	"encoding/json"
	"strings"
	"testing"
	"time"

	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
)

func marshalExecutionMap(t *testing.T, execution CommandExecution) map[string]json.RawMessage {
	t.Helper()
	raw, err := json.Marshal(execution)
	if err != nil {
		t.Fatalf("marshal execution: %v", err)
	}
	var out map[string]json.RawMessage
	if err := json.Unmarshal(raw, &out); err != nil {
		t.Fatalf("unmarshal execution JSON: %v; raw=%s", err, raw)
	}
	return out
}

func TestCommandExecutionMarshalJSONExposesSafeResultDetail(t *testing.T) {
	legacy := CommandExecution{CommandID: "legacy-1", Status: "SUCCEEDED"}
	out := marshalExecutionMap(t, legacy)
	if got := string(out["result_detail"]); got != "{}" {
		t.Fatalf("legacy row result_detail = %s, want {}", got)
	}
	for _, hidden := range []string{"parent_command_id", "parent_step_key", "result_detail_json"} {
		if _, ok := out[hidden]; ok {
			t.Fatalf("field %q must not be exposed directly in JSON: %s", hidden, out[hidden])
		}
	}
	if string(out["verified_result"]) != "[]" {
		t.Fatalf("legacy verified_result = %s, want []", out["verified_result"])
	}
	if string(out["command_id"]) != `"legacy-1"` || string(out["status"]) != `"SUCCEEDED"` {
		t.Fatalf("existing fields changed: command_id=%s status=%s", out["command_id"], out["status"])
	}

	detail := ResultDetail{
		Outcome:  ResultOutcomeRolledBack,
		Message:  "子命令失败；已恢复原值",
		Fields:   []ResultFieldOutcome{{Param: "charge_voltage", Outcome: ResultFieldRolledBack}, {Param: "low_voltage", Outcome: ResultFieldUnchanged}},
		Rollback: ResultRollbackComplete,
		Readback: []ResultReadback{{Name: "eeprom_charge_voltage", Value: 58.4, Unit: "V"}},
	}
	rawDetail, err := MarshalResultDetailJSON(detail)
	if err != nil {
		t.Fatalf("marshal result detail: %v", err)
	}
	withDetail := CommandExecution{CommandID: "cmd-1", ResultDetailJSON: rawDetail}
	out = marshalExecutionMap(t, withDetail)
	var gotDetail ResultDetail
	if err := json.Unmarshal(out["result_detail"], &gotDetail); err != nil {
		t.Fatalf("unmarshal exposed result_detail: %v", err)
	}
	if gotDetail.Outcome != ResultOutcomeRolledBack || gotDetail.Message != detail.Message ||
		len(gotDetail.Fields) != 2 || len(gotDetail.Readback) != 1 || gotDetail.Readback[0].Name != "eeprom_charge_voltage" {
		t.Fatalf("exposed result_detail mismatch: %+v", gotDetail)
	}

	for _, bad := range []string{"", "not-json", "null", "[]", `"text"`} {
		row := CommandExecution{CommandID: "bad", ResultDetailJSON: bad}
		out = marshalExecutionMap(t, row)
		if string(out["result_detail"]) != "{}" {
			t.Fatalf("result_detail_json=%q exposed as %s, want {}", bad, out["result_detail"])
		}
	}
}

func TestCommandExecutionInternalChildAndFailureFallback(t *testing.T) {
	parent := CommandExecution{CommandID: "parent-1"}
	if parent.IsInternalChild() {
		t.Fatal("parent command must not be an internal child")
	}
	parentID := "parent-1"
	child := CommandExecution{CommandID: "child-1", ParentCommandID: &parentID, ParentStepKey: "write:1"}
	if !child.IsInternalChild() {
		t.Fatal("child command with ParentCommandID must be internal child")
	}
	childOut := marshalExecutionMap(t, child)
	if _, ok := childOut["parent_command_id"]; ok {
		t.Fatalf("child parent_command_id leaked in JSON: %s", childOut["parent_command_id"])
	}
	if _, ok := childOut["parent_step_key"]; ok {
		t.Fatalf("child parent_step_key leaked in JSON: %s", childOut["parent_step_key"])
	}

	row := CommandExecution{CommandID: "failed-parent", ResultDetailJSON: `{"outcome":"failed","message":"设备拒绝写入，已回读","fields":[]}`}
	row.EnsureFailureDetail()
	if row.FailureDetail != "设备拒绝写入，已回读" {
		t.Fatalf("failure_detail fallback = %q, want result_detail.message", row.FailureDetail)
	}
	row.FailureDetail = "inbox 明确原因"
	row.EnsureFailureDetail()
	if row.FailureDetail != "inbox 明确原因" {
		t.Fatalf("existing failure_detail was overwritten: %q", row.FailureDetail)
	}
	for _, bad := range []string{"", "not-json", "[]", `{"outcome":"failed"}`} {
		plain := CommandExecution{CommandID: "plain", ResultDetailJSON: bad}
		plain.EnsureFailureDetail()
		if plain.FailureDetail != "" {
			t.Fatalf("result_detail_json=%q should not fill failure_detail, got %q", bad, plain.FailureDetail)
		}
	}
}

func TestResultDetailMarshalAndParseShape(t *testing.T) {
	// 空 fields/rollback/readback 输出稳定形状：fields=[]、rollback=none，不输出 readback。
	raw, err := MarshalResultDetailJSON(ResultDetail{Outcome: ResultOutcomeFailed, Message: "等待通道超时，未执行任何读写"})
	if err != nil {
		t.Fatalf("marshal minimal detail: %v", err)
	}
	if !strings.Contains(raw, `"fields":[]`) || !strings.Contains(raw, `"rollback":"none"`) {
		t.Fatalf("minimal result_detail shape wrong: %s", raw)
	}
	if strings.Contains(raw, `"readback"`) {
		t.Fatalf("minimal result_detail must omit readback: %s", raw)
	}

	detail := ResultDetail{
		Outcome:  ResultOutcomeSucceeded,
		Fields:   []ResultFieldOutcome{{Param: "charge_voltage", Outcome: ResultFieldApplied}, {Param: "low_voltage", Outcome: ResultFieldUnchanged}},
		Rollback: ResultRollbackNone,
		Readback: []ResultReadback{
			{Name: "eeprom_charge_voltage", Value: 58.4, Unit: "V"},
			{Name: "hardware_version", Value: 0, StringValue: "V05"},
		},
	}
	raw, err = MarshalResultDetailJSON(detail)
	if err != nil {
		t.Fatalf("marshal detail: %v", err)
	}
	parsed, ok := ParseResultDetailJSON(raw)
	if !ok {
		t.Fatalf("parse result detail failed: %s", raw)
	}
	if parsed.Outcome != ResultOutcomeSucceeded || len(parsed.Fields) != 2 || len(parsed.Readback) != 2 {
		t.Fatalf("parsed detail mismatch: %+v", parsed)
	}
	if parsed.Readback[1].StringValue != "V05" {
		t.Fatalf("string value readback lost: %+v", parsed.Readback[1])
	}
	if strings.Contains(raw, `"name":"hardware_version","value":0,"unit":""`) {
		t.Fatalf("empty unit must be omitted: %s", raw)
	}

	for _, bad := range []string{"", "not-json", "null", "[]", `{"fields":"bad"}`} {
		if _, ok := ParseResultDetailJSON(bad); ok {
			t.Fatalf("ParseResultDetailJSON(%q) should fail", bad)
		}
	}
}

func TestCommandExecutionUniqueParentStepIndex(t *testing.T) {
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&CommandExecution{}); err != nil {
		t.Fatalf("automigrate command_executions: %v", err)
	}
	if !db.Migrator().HasIndex(&CommandExecution{}, "idx_cmd_parent_step") {
		t.Fatal("unique index idx_cmd_parent_step missing")
	}

	base := func(id string) CommandExecution {
		return CommandExecution{
			CommandID: id, EdgeDeviceID: 1, NodeID: "node-1", DeviceType: "techfine_inverter",
			DeviceConfigID: 1, ChannelID: 1, ManifestID: "m1", ActionID: "set_battery_voltage_profile",
			ActionVersion: 2, ActorUserID: 1, IdempotencyScope: "scope-" + id, IdempotencyKey: "key-" + id,
			RequestHash: "hash", ParamsJSON: "{}", Status: "QUEUED", DeadlineAt: time.Now().UTC().Add(time.Minute),
		}
	}
	parentA := base("parent-a")
	parentB := base("parent-b")
	if err := db.Create(&parentA).Error; err != nil {
		t.Fatalf("create first parent (NULL parent_command_id): %v", err)
	}
	if err := db.Create(&parentB).Error; err != nil {
		t.Fatalf("create second parent (NULL parent_command_id must be allowed multiple times): %v", err)
	}

	makeChild := func(id, parentID, step string) CommandExecution {
		child := base(id)
		child.ParentCommandID = &parentID
		child.ParentStepKey = step
		return child
	}
	if err := db.Create(newCommandExecutionPtr(makeChild("child-a1", parentA.CommandID, "write:1"))).Error; err != nil {
		t.Fatalf("create child: %v", err)
	}
	if err := db.Create(newCommandExecutionPtr(makeChild("child-a1-dup", parentA.CommandID, "write:1"))).Error; err == nil {
		t.Fatal("duplicate (parent_command_id, parent_step_key) was accepted — unique index missing")
	}
	if err := db.Create(newCommandExecutionPtr(makeChild("child-b1", parentB.CommandID, "write:1"))).Error; err != nil {
		t.Fatalf("same step on a different parent must be allowed: %v", err)
	}
	if err := db.Create(newCommandExecutionPtr(makeChild("child-a2", parentA.CommandID, "write:2"))).Error; err != nil {
		t.Fatalf("different step on same parent must be allowed: %v", err)
	}
}

func newCommandExecutionPtr(v CommandExecution) *CommandExecution { return &v }
