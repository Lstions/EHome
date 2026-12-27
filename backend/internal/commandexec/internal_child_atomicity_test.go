package commandexec

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"

	"gorm.io/gorm"
)

// injectOutboxCreateFailure installs a test-only GORM create callback that fails
// command_outboxes inserts matching the predicate. The failure happens after the
// child command insert already executed, so it exercises the savepoint wrapping
// in EnqueueInternalChildTx.
func injectOutboxCreateFailure(t *testing.T, db *gorm.DB, match func(*models.CommandOutbox) bool) func() {
	t.Helper()
	const callbackName = "test:inject_outbox_create_failure"
	_ = db.Callback().Create().Remove(callbackName)
	if err := db.Callback().Create().Before("gorm:create").Register(callbackName, func(tx *gorm.DB) {
		outbox, ok := tx.Statement.Dest.(*models.CommandOutbox)
		if !ok {
			return
		}
		if match == nil || match(outbox) {
			tx.AddError(errors.New("injected outbox insert failure"))
		}
	}); err != nil {
		t.Fatal(err)
	}
	return func() {
		_ = db.Callback().Create().Remove(callbackName)
	}
}

func outboxPayloadFieldFailure(outbox *models.CommandOutbox) bool {
	return strings.Contains(outbox.PayloadJSON, `"field"`)
}

func TestEnqueueInternalChildTxAtomicWhenOutboxInsertFails(t *testing.T) {
	s, _, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "atomic-direct-0001")
	removeFault := injectOutboxCreateFailure(t, db, nil)
	defer removeFault()
	var enqueueErr error
	err := db.Transaction(func(tx *gorm.DB) error {
		_, enqueueErr = s.EnqueueInternalChildTx(tx, *parent, "read:atomic", coordinatedReadActionID, 1, json.RawMessage(`{}`), time.Now().UTC().Add(30*time.Second))
		if enqueueErr == nil {
			return fmt.Errorf("expected enqueue to fail when outbox insert fails")
		}
		var children int64
		if err := tx.Model(&models.CommandExecution{}).Where("parent_command_id = ? AND parent_step_key = ?", parent.CommandID, "read:atomic").Count(&children).Error; err != nil {
			return err
		}
		if children != 0 {
			return fmt.Errorf("child row leaked inside the transaction after savepoint rollback: %d", children)
		}
		var outboxes int64
		if err := tx.Model(&models.CommandOutbox{}).Where("payload_json LIKE ?", `%"field"%`).Count(&outboxes).Error; err != nil {
			return err
		}
		if outboxes != 0 {
			return fmt.Errorf("outbox row leaked inside the transaction: %d", outboxes)
		}
		// The outer transaction must remain usable after the savepoint rollback.
		if err := tx.Model(&models.EdgeDevice{}).Where("id = ?", edge.ID).Update("name", "still-usable").Error; err != nil {
			return err
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if enqueueErr == nil || !strings.Contains(enqueueErr.Error(), "injected outbox insert failure") {
		t.Fatalf("enqueue error=%v", enqueueErr)
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ? AND parent_step_key = ?", parent.CommandID, "read:atomic"); got != 0 {
		t.Fatalf("orphan child committed: %d", got)
	}
	if got := countRows(t, db, &models.CommandOutbox{}, ""); got != 0 {
		t.Fatalf("orphan outbox committed: %d", got)
	}
	if got := countRows(t, db, &models.CommandAttempt{}, "command_id IN (SELECT command_id FROM command_executions WHERE parent_command_id = ?)", parent.CommandID); got != 0 {
		t.Fatalf("orphan attempt committed: %d", got)
	}
	txRow := reloadTransactionRow(t, db, parent.CommandID)
	if txRow.State != models.CommandTransactionStateWaitingChannel || txRow.ChannelLocked {
		t.Fatalf("parent transaction mutated by failed enqueue: %+v", txRow)
	}
}

func TestCoordinatorStageRollsBackChildWhenOutboxInsertFails(t *testing.T) {
	t.Run("baseline child outbox failure during lock acquisition", func(t *testing.T) {
		s, coord, edge, db := setupCoordinatedEnv(t)
		parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "atomic-wait-0001")
		removeFault := injectOutboxCreateFailure(t, db, nil)
		processed, err := coord.ProcessOnce(context.Background())
		removeFault()
		if err != nil || !processed {
			t.Fatalf("ProcessOnce: processed=%v err=%v", processed, err)
		}
		final := reloadExecution(t, db, parent.CommandID)
		if final.Status != StatusFailed || final.FinalReason != "final_failed" {
			t.Fatalf("parent=%+v", final)
		}
		detail := parseResultDetail(t, final)
		if detail.Outcome != drivers.CoordinatedOutcomeFailed || len(detail.Readback) != 0 {
			t.Fatalf("detail=%+v", detail)
		}
		if !strings.Contains(detail.Message, "baseline read child enqueue failed") || !strings.Contains(detail.Message, "injected outbox insert failure") {
			t.Fatalf("detail message=%q", detail.Message)
		}
		requireFieldOutcomes(t, detail, map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"})
		txRow := reloadTransactionRow(t, db, parent.CommandID)
		if txRow.State != models.CommandTransactionStateFailed || txRow.ChannelLocked || txRow.LeaseOwner != "" {
			t.Fatalf("transaction=%+v", txRow)
		}
		if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 0 {
			t.Fatalf("orphan child committed: %d", got)
		}
		for _, model := range []interface{}{&models.CommandOutbox{}, &models.CommandAttempt{}, &models.CommandInbox{}} {
			if got := countRows(t, db, model, ""); got != 0 {
				t.Fatalf("orphan child row committed: %d", got)
			}
		}
	})
	t.Run("write child outbox failure after baseline read", func(t *testing.T) {
		s, coord, edge, db := setupCoordinatedEnv(t)
		parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 54.0, 44.0), "atomic-write-0001")
		if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
			t.Fatalf("lock acquisition: processed=%v err=%v", processed, err)
		}
		baseline := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
		if baseline == nil {
			t.Fatal("baseline child missing")
		}
		succeedChildWithSensors(t, s, db, baseline, voltageSensors(58.4, 58.0, 44.0), false)
		removeFault := injectOutboxCreateFailure(t, db, outboxPayloadFieldFailure)
		processed, err := coord.ProcessOnce(context.Background())
		removeFault()
		if err != nil || !processed {
			t.Fatalf("baseline processing: processed=%v err=%v", processed, err)
		}
		final := reloadExecution(t, db, parent.CommandID)
		if final.Status != StatusFailed || final.FinalReason != "final_failed" {
			t.Fatalf("parent=%+v", final)
		}
		detail := parseResultDetail(t, final)
		if detail.Outcome != drivers.CoordinatedOutcomeFailed || !strings.Contains(detail.Message, "write child enqueue failed before any physical write") || !strings.Contains(detail.Message, "injected outbox insert failure") {
			t.Fatalf("detail=%+v", detail)
		}
		requireFieldOutcomes(t, detail, map[string]string{"low_voltage": "not_applied", "charge_voltage": "not_applied", "float_voltage": "not_applied"})
		requireReadback(t, detail, 58.4, 58.0, 44.0)
		txRow := reloadTransactionRow(t, db, parent.CommandID)
		if txRow.State != models.CommandTransactionStateFailed || txRow.ChannelLocked || txRow.LeaseOwner != "" {
			t.Fatalf("transaction=%+v", txRow)
		}
		if writeChild := childByStep(t, db, parent.CommandID, "write:1"); writeChild != nil {
			t.Fatalf("orphan write child committed: %+v", writeChild)
		}
		if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 1 {
			t.Fatalf("children=%d, want only baseline child", got)
		}
		if got := countRows(t, db, &models.CommandOutbox{}, "payload_json LIKE ?", `%"field"%`); got != 0 {
			t.Fatalf("orphan write outbox committed: %d", got)
		}
		if got := reloadExecution(t, db, baseline.CommandID); got.Status != StatusSucceeded || got.VerifiedResultJSON == "" {
			t.Fatalf("baseline evidence lost: %+v", got)
		}
	})
	t.Run("rollback child outbox failure after inspection", func(t *testing.T) {
		s, coord, edge, db := setupCoordinatedEnv(t)
		parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "atomic-rollback-0001")
		if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
			t.Fatalf("lock acquisition: processed=%v err=%v", processed, err)
		}
		baseline := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
		succeedChildWithSensors(t, s, db, baseline, voltageSensors(58.4, 58.0, 44.0), false)
		if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
			t.Fatalf("write child creation: processed=%v err=%v", processed, err)
		}
		writeChild := childByStep(t, db, parent.CommandID, "write:1")
		if writeChild == nil {
			t.Fatal("write child missing")
		}
		failChildWithAttempt(t, s, db, writeChild, "device returned NAK")
		if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
			t.Fatalf("inspect child creation: processed=%v err=%v", processed, err)
		}
		inspect := childByStep(t, db, parent.CommandID, "inspect:1")
		if inspect == nil {
			t.Fatal("inspect child missing")
		}
		succeedChildWithSensors(t, s, db, inspect, voltageSensors(58.4, 54.0, 44.0), false)
		removeFault := injectOutboxCreateFailure(t, db, outboxPayloadFieldFailure)
		processed, err := coord.ProcessOnce(context.Background())
		removeFault()
		if err != nil || !processed {
			t.Fatalf("inspection processing: processed=%v err=%v", processed, err)
		}
		final := reloadExecution(t, db, parent.CommandID)
		if final.Status != StatusUnknown || final.FinalReason != "unknown" {
			t.Fatalf("parent=%+v", final)
		}
		detail := parseResultDetail(t, final)
		if detail.Outcome != drivers.CoordinatedOutcomeUnknown || !strings.Contains(detail.Message, "rollback child enqueue failed") || !strings.Contains(detail.Message, "injected outbox insert failure") {
			t.Fatalf("detail=%+v", detail)
		}
		txRow := reloadTransactionRow(t, db, parent.CommandID)
		if txRow.State != models.CommandTransactionStateUnknown || txRow.ChannelLocked || txRow.LeaseOwner != "" {
			t.Fatalf("transaction=%+v", txRow)
		}
		if rollbackChild := childByStep(t, db, parent.CommandID, "rollback:1"); rollbackChild != nil {
			t.Fatalf("orphan rollback child committed: %+v", rollbackChild)
		}
		if got := countRows(t, db, &models.CommandOutbox{}, "payload_json LIKE ?", `%"field"%`); got != 1 {
			// write:1 already had its own field outbox; no extra rollback outbox may exist.
			t.Fatalf("field outbox rows=%d, want only the previous write child's outbox", got)
		}
		if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 3 {
			t.Fatalf("children=%d, want baseline+write+inspect only", got)
		}
	})
}
