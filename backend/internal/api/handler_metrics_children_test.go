package api

// 隐藏内部子命令（parent_command_id IS NOT NULL）是后端编排的物理步骤，
// 不得计入 /metrics/summary 的 Control 用户操作计数与 outbox 计数。

import (
	"testing"
	"time"

	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

func newControlMetricsRouter(t *testing.T) (*gin.Engine, *gorm.DB) {
	t.Helper()
	gin.SetMode(gin.TestMode)
	db := testutil.OpenTestDB(t)
	r := gin.New()
	registerMetricsRoutes(r.Group("/api/v1"), db)
	return r, db
}

// seedControlExecution 造一条 Control 计数关心的执行行；parentID 为 nil 表示父/普通命令。
func seedControlExecution(t *testing.T, db *gorm.DB, commandID, status string, parentID *string, at time.Time) {
	t.Helper()
	row := models.CommandExecution{
		CommandID: commandID, EdgeDeviceID: 1, NodeID: "node-control",
		ActionID: "low_read", ActionVersion: 1, ActorUserID: 1,
		IdempotencyScope: "control-test", IdempotencyKey: "idem-" + commandID,
		RequestHash: "hash", ParamsJSON: "{}", Status: status,
		DeadlineAt: at.Add(time.Minute), CreatedAt: at, UpdatedAt: at,
		ParentCommandID: parentID,
	}
	if parentID != nil {
		row.ParentStepKey = "step:" + commandID
	}
	if commandexec.IsTerminal(status) {
		done := at
		row.CompletedAt = &done
	}
	if err := db.Create(&row).Error; err != nil {
		t.Fatal(err)
	}
}

func seedControlOutbox(t *testing.T, db *gorm.DB, commandID, state string) {
	t.Helper()
	now := time.Now().UTC()
	outbox := models.CommandOutbox{
		CommandID: commandID, EventType: "dispatch", PayloadJSON: "{}",
		State: state, CreatedAt: now, UpdatedAt: now,
	}
	if err := db.Create(&outbox).Error; err != nil {
		t.Fatal(err)
	}
}

func TestMetricsControlExcludesHiddenChildren(t *testing.T) {
	r, db := newControlMetricsRouter(t)
	now := time.Now().UTC()
	visibleIDs := []string{"vis-succeeded", "vis-failed", "vis-unknown", "vis-cancelled", "vis-queued", "vis-dispatched"}
	seedControlExecution(t, db, visibleIDs[0], commandexec.StatusSucceeded, nil, now)
	seedControlExecution(t, db, visibleIDs[1], commandexec.StatusFailed, nil, now)
	seedControlExecution(t, db, visibleIDs[2], commandexec.StatusUnknown, nil, now)
	seedControlExecution(t, db, visibleIDs[3], commandexec.StatusCancelled, nil, now)
	seedControlExecution(t, db, visibleIDs[4], commandexec.StatusQueued, nil, now)
	seedControlExecution(t, db, visibleIDs[5], commandexec.StatusDispatched, nil, now)
	seedControlOutbox(t, db, visibleIDs[4], "PENDING")
	seedControlOutbox(t, db, visibleIDs[5], "LEASED")

	parentID := "parent-control-hidden"
	hiddenStatuses := []string{
		commandexec.StatusSucceeded, commandexec.StatusFailed, commandexec.StatusUnknown,
		commandexec.StatusCancelled, commandexec.StatusQueued, commandexec.StatusDispatched,
		commandexec.StatusDeviceAccepted, commandexec.StatusVerifying,
	}
	for i, status := range hiddenStatuses {
		childID := "child-control-" + status
		seedControlExecution(t, db, childID, status, &parentID, now)
		if i == 0 {
			seedControlOutbox(t, db, childID, "PENDING")
		}
		if i == 1 {
			seedControlOutbox(t, db, childID, "LEASED")
		}
	}
	// 已清理执行留下的孤立 outbox 仍按原口径计数（NOT EXISTS 不会把它当成子命令）。
	seedControlOutbox(t, db, "orphan-outbox-command", "PENDING")

	counts, raw := fetchControl(t, r)
	want := map[string]int64{
		"operations_total":   6,
		"active":             2,
		"queued":             1,
		"succeeded":          1,
		"failed":             1,
		"unknown":            1,
		"unresolved_unknown": 1,
		"cancelled":          1,
		"outbox_pending":     2,
		"outbox_leased":      1,
	}
	for field, expected := range want {
		if counts[field] != expected {
			t.Fatalf("control.%s=%d, want %d (hidden children must not count; all=%v)", field, counts[field], expected, counts)
		}
	}
	if len(raw) != 12 {
		t.Fatalf("control 字段数=%d, want 12 (JSON 契约不得变动)", len(raw))
	}
}

func TestMetricsHiddenChildrenBaselineOnlyAppliesToVisibleCommands(t *testing.T) {
	r, db := newControlMetricsRouter(t)
	now := time.Now().UTC()
	old := now.Add(-800 * 24 * time.Hour)
	parentID := "parent-old-pruned"
	seedControlExecution(t, db, "vis-old-failed", commandexec.StatusFailed, nil, old)
	seedControlExecution(t, db, "child-old-failed", commandexec.StatusFailed, &parentID, old)
	seedControlExecution(t, db, "child-old-unknown", commandexec.StatusUnknown, &parentID, old)

	before, _ := fetchControl(t, r)
	if before["operations_total"] != 1 || before["failed"] != 1 || before["unknown"] != 0 || before["unresolved_unknown"] != 0 {
		t.Fatalf("清理前 control=%v, 期望仅可见 FAILED 行计数 1/1/0/0", before)
	}

	// 清理器只把父/普通行的删除计入用户基线；隐藏子命令清理不写基线。
	err := db.Transaction(func(tx *gorm.DB) error {
		if err := tx.Where("command_id = ?", "vis-old-failed").Delete(&models.CommandExecution{}).Error; err != nil {
			return err
		}
		return commandexec.AccumulateMetricsBaseline(tx, commandexec.MetricsBaselineDelta{Total: 1, Failed: 1})
	})
	if err != nil {
		t.Fatalf("prune visible command: %v", err)
	}
	if err := db.Where("command_id LIKE ?", "child-old-%").Delete(&models.CommandExecution{}).Error; err != nil {
		t.Fatalf("prune hidden children: %v", err)
	}

	after, _ := fetchControl(t, r)
	if after["operations_total"] != 1 || after["failed"] != 1 || after["unknown"] != 0 || after["unresolved_unknown"] != 0 {
		t.Fatalf("清理后 control=%v, 期望基线仅补偿可见行 1/1/0/0", after)
	}

	// 清理后再出现隐藏子命令也不会污染已有基线口径。
	seedControlExecution(t, db, "child-new-failed", commandexec.StatusFailed, &parentID, now)
	seedControlExecution(t, db, "child-new-unknown", commandexec.StatusUnknown, &parentID, now)
	final, _ := fetchControl(t, r)
	if final["operations_total"] != 1 || final["failed"] != 1 || final["unknown"] != 0 || final["unresolved_unknown"] != 0 {
		t.Fatalf("新隐藏子命令污染了 control=%v", final)
	}
}
