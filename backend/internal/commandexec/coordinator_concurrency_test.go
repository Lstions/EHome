package commandexec

import (
	"context"
	"encoding/json"
	"fmt"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/metrics"
	"ehome/backend/testutil"

	"gorm.io/gorm"
)

func TestCoordinatorDeadlineBudgetStopsNewChild(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 54.0, 44.0), "coord-budget-0001")
	var observed []models.CommandExecution
	s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
		t.Fatalf("lock acquisition: processed=%v err=%v", processed, err)
	}
	baseline := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if baseline == nil {
		t.Fatal("baseline child missing")
	}
	succeedChildWithSensors(t, s, db, baseline, voltageSensors(58.4, 58.0, 44.0), false)
	// Remaining budget is inside the safety margin: no new write child may be created.
	fixed := parent.DeadlineAt.Add(-4 * time.Second)
	s.now = func() time.Time { return fixed }
	coord.now = func() time.Time { return fixed }
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("budget stop ProcessOnce: processed=%v err=%v", processed, err)
	}
	if childByStep(t, db, parent.CommandID, "write:1") != nil {
		t.Fatal("write child was created without deadline budget")
	}
	final := reloadExecution(t, db, parent.CommandID)
	if final.Status != StatusFailed || final.FinalReason != "final_failed" {
		t.Fatalf("parent=%+v", final)
	}
	detail := parseResultDetail(t, final)
	if detail.Outcome != drivers.CoordinatedOutcomeFailed || !strings.Contains(detail.Message, "deadline budget exhausted") {
		t.Fatalf("detail=%+v", detail)
	}
	requireReadback(t, detail, 58.4, 58.0, 44.0)
	requireFieldOutcomes(t, detail, map[string]string{"low_voltage": "not_applied", "charge_voltage": "not_applied", "float_voltage": "not_applied"})
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.State != models.CommandTransactionStateFailed || tx.ChannelLocked {
		t.Fatalf("transaction=%+v", tx)
	}
	if len(observed) != 2 || observed[0].Status != StatusVerifying || observed[1].Status != StatusFailed {
		t.Fatalf("observer=%+v", observed)
	}
}

func TestRecoverExpiredHiddenChildSkipsUserMetrics(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "recover-metrics-0001")
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
		t.Fatalf("lock acquisition: processed=%v err=%v", processed, err)
	}
	baseline := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if baseline == nil {
		t.Fatal("baseline child missing")
	}
	failedBefore := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusFailed))
	unknownBefore := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusUnknown))
	fixed := parent.DeadlineAt.Add(time.Second)
	s.now = func() time.Time { return fixed }
	coord.now = func() time.Time { return fixed }
	expired, err := s.RecoverExpired(context.Background())
	if err != nil || len(expired) != 1 || expired[0].CommandID != parent.CommandID {
		t.Fatalf("expired=%+v err=%v", expired, err)
	}
	if got := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusFailed)) - failedBefore; got != 0 {
		t.Fatalf("hidden child expiry incremented user FAILED transitions by %v", got)
	}
	if got := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusUnknown)) - unknownBefore; got != 1 {
		t.Fatalf("parent UNKNOWN transition delta=%v, want 1", got)
	}
	if got := reloadExecution(t, db, baseline.CommandID); got.Status != StatusFailed {
		t.Fatalf("child status=%s, want FAILED evidence", got.Status)
	}
}

func TestCoordinatorDifferentChannelsDoNotBlock(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	// Add a second channel and edge on the same node.
	subject := models.SystemAdminSubjectKey
	_ = subject
	channel2 := models.Channel{NodeID: edge.NodeID, HardwareType: "uart2", BusType: "UART", Enabled: true}
	if err := db.Create(&channel2).Error; err != nil {
		t.Fatal(err)
	}
	var node models.Node
	if err := db.First(&node, "node_id = ?", edge.NodeID).Error; err != nil {
		t.Fatal(err)
	}
	var channel1 models.Channel
	if err := db.First(&channel1, "node_id = ?", edge.NodeID).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&node).Update("hardware_info", fmt.Sprintf(`{"channels":[{"id":%d,"enabled":true},{"id":%d,"enabled":true}]}`, channel1.ID, channel2.ID)).Error; err != nil {
		t.Fatal(err)
	}
	edge2 := models.EdgeDevice{Name: "inverter-2", NodeID: edge.NodeID, ChannelID: channel2.ID, DeviceConfigID: 2, Type: edge.Type, Enabled: true, Status: "active"}
	if err := db.Create(&edge2).Error; err != nil {
		t.Fatal(err)
	}
	first := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "coord-ch1-0001")
	second := createCoordinatedParent(t, s, &edge2, targetParams(58.4, 58.0, 44.0), "coord-ch2-0001")
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("first channel lock: processed=%v err=%v", processed, err)
	}
	firstTx := reloadTransactionRow(t, db, first.CommandID)
	if !firstTx.ChannelLocked || firstTx.ChannelID != channel1.ID {
		t.Fatalf("first transaction=%+v", firstTx)
	}
	processed, err = coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("second channel lock: processed=%v err=%v", processed, err)
	}
	secondTx := reloadTransactionRow(t, db, second.CommandID)
	if !secondTx.ChannelLocked || secondTx.ChannelID != channel2.ID || secondTx.State != models.CommandTransactionStateReadBaseline {
		t.Fatalf("second transaction=%+v", secondTx)
	}
	if childByStep(t, db, second.CommandID, coordinatedBaselineStepKey) == nil {
		t.Fatal("second channel baseline child missing")
	}
}

func TestRecoverExpiredCleansOrphanedChannelLock(t *testing.T) {
	s, _, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "orphan-lock-0001")
	now := time.Now().UTC()
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", parent.CommandID).Updates(map[string]interface{}{"status": StatusSucceeded, "completed_at": now}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&models.CommandTransaction{}).Where("command_id = ?", parent.CommandID).
		Updates(map[string]interface{}{"channel_locked": true, "state": models.CommandTransactionStateReadBaseline, "current_child_command_id": parent.CommandID}).Error; err != nil {
		t.Fatal(err)
	}
	expired, err := s.RecoverExpired(context.Background())
	if err != nil || len(expired) != 0 {
		t.Fatalf("RecoverExpired: expired=%+v err=%v", expired, err)
	}
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.ChannelLocked || tx.State != models.CommandTransactionStateDone || tx.CurrentChildCommandID != nil {
		t.Fatalf("orphaned lock not cleaned: %+v", tx)
	}
}

func TestCompleteCoordinatedRejectsInvalidOutcome(t *testing.T) {
	s, _, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "complete-invalid-0001")
	if err := s.CompleteCoordinated(context.Background(), parent.CommandID, drivers.CoordinatedVerdict{Outcome: "bogus"}, nil); err == nil {
		t.Fatal("invalid verdict outcome was accepted")
	}
	if got := reloadExecution(t, db, parent.CommandID); got.Status != StatusQueued {
		t.Fatalf("invalid verdict mutated parent status=%s", got.Status)
	}
	if tx := reloadTransactionRow(t, db, parent.CommandID); tx.State != models.CommandTransactionStateWaitingChannel {
		t.Fatalf("invalid verdict mutated transaction=%+v", tx)
	}
}

func TestEnqueueInternalChildTxRejectsPublicAndWrongVersion(t *testing.T) {
	s, _, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "enqueue-reject-0001")
	deadline := parent.DeadlineAt.Add(-time.Minute)
	err := db.Transaction(func(tx *gorm.DB) error {
		if _, err := s.EnqueueInternalChildTx(tx, *parent, "read:public", "set_work_mode", 1, json.RawMessage(`{"mode":"UTI"}`), deadline); err == nil {
			return fmt.Errorf("public non-read action was accepted as an internal child")
		}
		if _, err := s.EnqueueInternalChildTx(tx, *parent, "read:bad-version", coordinatedReadActionID, 99, json.RawMessage(`{}`), deadline); err == nil {
			return fmt.Errorf("wrong child action version was accepted")
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}

func TestPostgresCoordinatedBoundarySerialization(t *testing.T) {
	if !testutil.IsPostgres() {
		t.Skip("postgres-only concurrency liveness test")
	}
	s, _, edge, db := setupCoordinatedEnv(t)
	params := targetParams(56.0, 54.0, 44.0)
	grant, err := s.IssueConfirmation(context.Background(), ConfirmationInput{
		EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
		Params: json.RawMessage(params), Reason: "pg concurrency", SourceIP: "127.0.0.1",
	})
	if err != nil {
		t.Fatal(err)
	}
	inserted := make(chan uint64, 1)
	release := make(chan struct{})
	insertErr := make(chan error, 1)
	go func() {
		tx := db.Begin()
		if tx.Error != nil {
			insertErr <- tx.Error
			return
		}
		if _, err := lockActionChannelTx(tx, edge.NodeID, edge.ChannelID); err != nil {
			tx.Rollback()
			insertErr <- err
			return
		}
		now := time.Now().UTC()
		commandID := "44444444-5555-4666-8777-888888888888"
		execution := models.CommandExecution{
			CommandID: commandID, EdgeDeviceID: edge.ID, NodeID: edge.NodeID, DeviceType: edge.Type,
			DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID, ManifestID: "manifest-coord",
			ActionID: coordinatedReadActionID, ActionVersion: 1, CommandEngineRevision: 1, ActorUserID: 7,
			IdempotencyScope: "pg-concurrency", IdempotencyKey: "pg-concurrency-key-0001",
			RequestHash: "hash", ParamsJSON: "{}", Status: StatusQueued,
			DeadlineAt: now.Add(2 * time.Minute), CreatedAt: now,
		}
		if err := tx.Create(&execution).Error; err != nil {
			tx.Rollback()
			insertErr <- err
			return
		}
		outbox := models.CommandOutbox{CommandID: commandID, EventType: "command.dispatch", PayloadJSON: "{}", State: "PENDING", CreatedAt: now}
		if err := tx.Create(&outbox).Error; err != nil {
			tx.Rollback()
			insertErr <- err
			return
		}
		inserted <- outbox.ID
		<-release
		if err := tx.Commit().Error; err != nil {
			insertErr <- err
		}
	}()
	ordinaryOutboxID := <-inserted
	type createResult struct {
		parent *models.CommandExecution
		err    error
	}
	done := make(chan createResult, 1)
	go func() {
		parent, _, err := s.Create(context.Background(), CreateInput{
			EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
			Params: json.RawMessage(params), IdempotencyKey: "pg-concurrency-parent-0001",
			ConfirmationToken: grant.Token, Reason: "pg concurrency", SourceIP: "127.0.0.1",
		})
		done <- createResult{parent: parent, err: err}
	}()
	select {
	case result := <-done:
		t.Fatalf("coordinated Create did not serialize behind the channels row lock (parent=%v err=%v)", result.parent, result.err)
	case <-time.After(150 * time.Millisecond):
	}
	close(release)
	var result createResult
	select {
	case result = <-done:
	case <-time.After(5 * time.Second):
		t.Fatal("coordinated Create did not complete after the ordinary outbox committed")
	}
	if result.err != nil {
		t.Fatal(result.err)
	}
	select {
	case err := <-insertErr:
		t.Fatal(err)
	default:
	}
	tx := reloadTransactionRow(t, db, result.parent.CommandID)
	if tx.QueueBoundaryOutboxID < ordinaryOutboxID {
		t.Fatalf("boundary=%d missed ordinary outbox %d committed before snapshot", tx.QueueBoundaryOutboxID, ordinaryOutboxID)
	}
}
