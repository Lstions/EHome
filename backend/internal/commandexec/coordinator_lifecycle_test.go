package commandexec

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/metrics"

	dto "github.com/prometheus/client_model/go"
	"gorm.io/gorm"
)

type coordTestTransport struct {
	calls  []models.CommandExecution
	result DispatchResult
	err    error
}

func (t *coordTestTransport) Dispatch(_ context.Context, execution models.CommandExecution, _ models.CommandAttempt) (DispatchResult, error) {
	t.calls = append(t.calls, execution)
	if t.err != nil {
		return DispatchResult{}, t.err
	}
	result := t.result
	if result.PublishedAt.IsZero() {
		result.PublishedAt = time.Now().UTC()
	}
	return result, nil
}

func createOrdinaryRead(t *testing.T, s *Service, edge *models.EdgeDevice, key string) *models.CommandExecution {
	t.Helper()
	execution, replayed, err := s.Create(context.Background(), CreateInput{
		EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: coordinatedReadActionID,
		Params: json.RawMessage(`{}`), IdempotencyKey: key, SourceIP: "127.0.0.1",
	})
	if err != nil || replayed {
		t.Fatalf("create ordinary read: err=%v replayed=%v", err, replayed)
	}
	return execution
}

func outboxIDFor(t *testing.T, db *gorm.DB, commandID string) uint64 {
	t.Helper()
	var outbox models.CommandOutbox
	if err := db.First(&outbox, "command_id = ?", commandID).Error; err != nil {
		t.Fatalf("outbox for %s: %v", commandID, err)
	}
	return outbox.ID
}

func outboxStateFor(t *testing.T, db *gorm.DB, commandID string) string {
	t.Helper()
	var outbox models.CommandOutbox
	if err := db.First(&outbox, "command_id = ?", commandID).Error; err != nil {
		t.Fatalf("outbox for %s: %v", commandID, err)
	}
	return outbox.State
}

func metricCounterValue(t *testing.T, metric interface{ Write(*dto.Metric) error }) float64 {
	t.Helper()
	var sample dto.Metric
	if err := metric.Write(&sample); err != nil {
		t.Fatalf("read metric: %v", err)
	}
	return sample.GetCounter().GetValue()
}

func completeDispatchedRead(t *testing.T, s *Service, db *gorm.DB, execution *models.CommandExecution) {
	t.Helper()
	var attempt models.CommandAttempt
	if err := db.First(&attempt, "command_id = ? AND attempt_no = ?", execution.CommandID, 1).Error; err != nil {
		t.Fatalf("attempt for %s: %v", execution.CommandID, err)
	}
	updated, applied, err := s.RecordInbox(context.Background(), InboxEvent{
		EventID: execution.CommandID + ":final", CommandID: execution.CommandID, EventType: "final_succeeded",
		AttemptNo: attempt.AttemptNo, BootID: attempt.BootID, Payload: map[string]interface{}{},
		VerifiedResultJSON: `[{"name":"eeprom_charge_voltage","value":58.4}]`,
	})
	if err != nil || !applied || updated.Status != StatusSucceeded {
		t.Fatalf("complete read %s: err=%v applied=%v status=%s", execution.CommandID, err, applied, updated.Status)
	}
}

func TestCoordinatorWaitingChannelTimeout(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	blocker := createOrdinaryRead(t, s, edge, "ordinary-block-0001")
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "coord-wait-timeout-0001")
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.QueueBoundaryOutboxID != outboxIDFor(t, db, blocker.CommandID) {
		t.Fatalf("boundary=%d, want blocker outbox %d", tx.QueueBoundaryOutboxID, outboxIDFor(t, db, blocker.CommandID))
	}
	autoUpdates := collectAutomationUpdates(s)
	ev := seedAutomationEventForCommand(t, db, parent.CommandID)
	var observed []models.CommandExecution
	s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
	// The boundary blocker keeps the coordinator waiting: no lock, no child.
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || processed {
		t.Fatalf("ProcessOnce while blocked: processed=%v err=%v", processed, err)
	}
	if current := reloadExecution(t, db, parent.CommandID); current.Status != StatusQueued {
		t.Fatalf("parent status while waiting=%s, want QUEUED", current.Status)
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 0 {
		t.Fatalf("children created while waiting: %d", got)
	}
	// Remaining time (4s) is inside the safety margin: fail before taking the lock.
	fixed := parent.DeadlineAt.Add(-4 * time.Second)
	s.now = func() time.Time { return fixed }
	coord.now = func() time.Time { return fixed }
	processed, err = coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("timeout ProcessOnce: processed=%v err=%v", processed, err)
	}
	final := reloadExecution(t, db, parent.CommandID)
	if final.Status != StatusFailed || final.FinalReason != "deadline expired before dispatch" || final.CompletedAt == nil {
		t.Fatalf("timeout parent=%+v", final)
	}
	detail := parseResultDetail(t, final)
	if detail.Outcome != drivers.CoordinatedOutcomeFailed || detail.Rollback != drivers.CoordinatedRollbackNone {
		t.Fatalf("detail=%+v", detail)
	}
	if detail.Message != "等待通道超时，未执行任何读写" || len(detail.Fields) != 0 {
		t.Fatalf("timeout detail fields/message=%+v", detail)
	}
	requireNoReadback(t, detail)
	tx = reloadTransactionRow(t, db, parent.CommandID)
	if tx.State != models.CommandTransactionStateFailed || tx.ChannelLocked || tx.LeaseOwner != "" {
		t.Fatalf("timeout transaction=%+v", tx)
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 0 {
		t.Fatalf("timeout created children: %d", got)
	}
	for _, tuple := range []struct {
		model interface{}
		label string
	}{
		{&models.CommandOutbox{}, "outbox"},
		{&models.CommandAttempt{}, "attempt"},
		{&models.CommandInbox{}, "inbox"},
	} {
		if got := countRows(t, db, tuple.model, "command_id = ?", parent.CommandID); got != 0 {
			t.Fatalf("timeout created %s rows: %d", tuple.label, got)
		}
	}
	if len(*autoUpdates) != 1 || (*autoUpdates)[0].CommandID != parent.CommandID || (*autoUpdates)[0].Status != StatusFailed {
		t.Fatalf("automation updates=%+v", *autoUpdates)
	}
	reloaded := reloadAutomationEvent(t, db, ev.ID)
	if reloaded.Result != models.AutomationResultFailedExecution || !strings.Contains(reloaded.Detail, "deadline expired before dispatch") {
		t.Fatalf("automation event=%+v", reloaded)
	}
	if len(observed) != 1 || observed[0].CommandID != parent.CommandID || observed[0].Status != StatusFailed {
		t.Fatalf("operation observer=%+v", observed)
	}
	// Worker and RecoverExpired race: already terminal -> neither notifies again.
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("second ProcessOnce: processed=%v err=%v", processed, err)
	}
	expired, err := s.RecoverExpired(context.Background())
	if err != nil || len(expired) != 0 {
		t.Fatalf("RecoverExpired after timeout: expired=%+v err=%v", expired, err)
	}
	if len(*autoUpdates) != 1 || len(observed) != 1 {
		t.Fatalf("duplicate notifications after race: automation=%d observer=%d", len(*autoUpdates), len(observed))
	}
}

func TestRecoverExpiredWaitingTimeoutAndBoundaryRelease(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	a := createOrdinaryRead(t, s, edge, "recover-boundary-a-0001")
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "recover-wait-timeout-0001")
	b := createOrdinaryRead(t, s, edge, "recover-boundary-b-0001")
	// Keep the ordinary boundary commands alive past the parent deadline so
	// only the coordinated parent expires in this pass.
	farFuture := time.Now().UTC().Add(10 * time.Minute)
	if err := db.Model(&models.CommandExecution{}).Where("command_id IN ?", []string{a.CommandID, b.CommandID}).Update("deadline_at", farFuture).Error; err != nil {
		t.Fatal(err)
	}
	autoUpdates := collectAutomationUpdates(s)
	ev := seedAutomationEventForCommand(t, db, parent.CommandID)
	fixed := parent.DeadlineAt.Add(time.Second)
	s.now = func() time.Time { return fixed }
	coord.now = func() time.Time { return fixed }
	expired, err := s.RecoverExpired(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if len(expired) != 1 || expired[0].CommandID != parent.CommandID || expired[0].Status != StatusFailed {
		t.Fatalf("expired=%+v", expired)
	}
	if expired[0].FinalReason != "deadline expired before dispatch" {
		t.Fatalf("reason=%s", expired[0].FinalReason)
	}
	final := reloadExecution(t, db, parent.CommandID)
	detail := parseResultDetail(t, final)
	if final.Status != StatusFailed || detail.Outcome != drivers.CoordinatedOutcomeFailed || len(detail.Fields) != 0 || detail.Message != "等待通道超时，未执行任何读写" {
		t.Fatalf("recovered parent=%+v detail=%+v", final, detail)
	}
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.State != models.CommandTransactionStateFailed || tx.ChannelLocked {
		t.Fatalf("transaction=%+v", tx)
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 0 {
		t.Fatalf("children=%d, want 0", got)
	}
	for _, model := range []interface{}{&models.CommandOutbox{}, &models.CommandAttempt{}, &models.CommandInbox{}} {
		if got := countRows(t, db, model, "command_id = ?", parent.CommandID); got != 0 {
			t.Fatalf("unexpected parent rows: %d", got)
		}
	}
	if len(*autoUpdates) != 1 || (*autoUpdates)[0].CommandID != parent.CommandID {
		t.Fatalf("automation updates=%+v", *autoUpdates)
	}
	reloaded := reloadAutomationEvent(t, db, ev.ID)
	if reloaded.Result != models.AutomationResultFailedExecution {
		t.Fatalf("automation result=%s", reloaded.Result)
	}
	// Idempotent: second pass and the worker must both be inert.
	expired, err = s.RecoverExpired(context.Background())
	if err != nil || len(expired) != 0 || len(*autoUpdates) != 1 {
		t.Fatalf("second RecoverExpired: expired=%+v err=%v updates=%d", expired, err, len(*autoUpdates))
	}
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("worker after RecoverExpired: processed=%v err=%v", processed, err)
	}
	// Fairness boundary released: once the earlier boundary command is terminal,
	// the deferred out-of-boundary command resumes dispatch immediately.
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", a.CommandID).Updates(map[string]interface{}{"status": StatusSucceeded, "completed_at": time.Now().UTC()}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&models.CommandOutbox{}).Where("command_id = ?", a.CommandID).Updates(map[string]interface{}{"state": "CANCELLED", "processed_at": time.Now().UTC()}).Error; err != nil {
		t.Fatal(err)
	}
	transport := &coordTestTransport{result: DispatchResult{BootID: coordinatedTestBootID}}
	dispatcher := NewDispatcher(db, transport, "test-dispatcher")
	processed, err := dispatcher.ProcessOnce(context.Background())
	if err != nil || !processed || len(transport.calls) != 1 || transport.calls[0].CommandID != b.CommandID {
		t.Fatalf("deferred command not dispatched: processed=%v err=%v calls=%+v", processed, err, transport.calls)
	}
}

func TestCoordinatorWorkerWinsWaitingTimeoutRace(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	a := createOrdinaryRead(t, s, edge, "race-boundary-a-0001")
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "race-wait-timeout-0001")
	farFuture := time.Now().UTC().Add(10 * time.Minute)
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", a.CommandID).Update("deadline_at", farFuture).Error; err != nil {
		t.Fatal(err)
	}
	autoUpdates := collectAutomationUpdates(s)
	var observed []models.CommandExecution
	s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
	_ = seedAutomationEventForCommand(t, db, parent.CommandID)
	fixed := parent.DeadlineAt.Add(time.Second)
	s.now = func() time.Time { return fixed }
	coord.now = func() time.Time { return fixed }
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("worker timeout: processed=%v err=%v", processed, err)
	}
	if final := reloadExecution(t, db, parent.CommandID); final.Status != StatusFailed {
		t.Fatalf("parent status=%s", final.Status)
	}
	if len(*autoUpdates) != 1 || len(observed) != 1 || observed[0].Status != StatusFailed {
		t.Fatalf("worker notifications: automation=%d observer=%+v", len(*autoUpdates), observed)
	}
	expired, err := s.RecoverExpired(context.Background())
	if err != nil || len(expired) != 0 {
		t.Fatalf("RecoverExpired after worker: expired=%+v err=%v", expired, err)
	}
	if len(*autoUpdates) != 1 || len(observed) != 1 {
		t.Fatalf("duplicate notifications: automation=%d observer=%d", len(*autoUpdates), len(observed))
	}
}

func TestRecoverExpiredVerifyingTimeoutUnknown(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "recover-verify-timeout-0001")
	autoUpdates := collectAutomationUpdates(s)
	var observed []models.CommandExecution
	s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
	ev := seedAutomationEventForCommand(t, db, parent.CommandID)
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("acquire lock: processed=%v err=%v", processed, err)
	}
	if current := reloadExecution(t, db, parent.CommandID); current.Status != StatusVerifying {
		t.Fatalf("parent status=%s, want VERIFYING", current.Status)
	}
	baselineChild := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if baselineChild == nil {
		t.Fatal("baseline child missing after lock acquisition")
	}
	if len(observed) != 1 || observed[0].Status != StatusVerifying {
		t.Fatalf("observer after lock=%+v", observed)
	}
	fixed := parent.DeadlineAt.Add(time.Second)
	s.now = func() time.Time { return fixed }
	coord.now = func() time.Time { return fixed }
	expired, err := s.RecoverExpired(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if len(expired) != 1 || expired[0].CommandID != parent.CommandID || expired[0].Status != StatusUnknown {
		t.Fatalf("expired=%+v", expired)
	}
	if expired[0].FinalReason != "deadline expired without final evidence" {
		t.Fatalf("final reason=%s", expired[0].FinalReason)
	}
	final := reloadExecution(t, db, parent.CommandID)
	if final.Status != StatusUnknown {
		t.Fatalf("parent status=%s, want UNKNOWN", final.Status)
	}
	detail := parseResultDetail(t, final)
	if detail.Outcome != drivers.CoordinatedOutcomeUnknown || detail.Message != "编排执行超过截止时间，结果未知" || len(detail.Fields) != 0 {
		t.Fatalf("detail=%+v", detail)
	}
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.State != models.CommandTransactionStateUnknown || tx.ChannelLocked || tx.FailureStage != models.CommandTransactionStateReadBaseline {
		t.Fatalf("transaction=%+v", tx)
	}
	// Hidden child evidence is preserved but never returned/broadcast.
	child := reloadExecution(t, db, baselineChild.CommandID)
	if child.Status != StatusFailed || child.CompletedAt == nil {
		t.Fatalf("child evidence=%+v", child)
	}
	if len(*autoUpdates) != 1 || (*autoUpdates)[0].CommandID != parent.CommandID || (*autoUpdates)[0].Status != StatusUnknown {
		t.Fatalf("automation updates=%+v", *autoUpdates)
	}
	if len(observed) != 1 {
		t.Fatalf("RecoverExpired must not emit a second observer event: %+v", observed)
	}
	reloaded := reloadAutomationEvent(t, db, ev.ID)
	if reloaded.Result != models.AutomationResultFailedExecution {
		t.Fatalf("automation result=%s", reloaded.Result)
	}
	loaded, err := s.Get(context.Background(), parent.CommandID)
	if err != nil || loaded.FailureDetail != detail.Message {
		t.Fatalf("Get parent failure_detail=%q err=%v", loaded.FailureDetail, err)
	}
	if expired2, err := s.RecoverExpired(context.Background()); err != nil || len(expired2) != 0 {
		t.Fatalf("second RecoverExpired: expired=%+v err=%v", expired2, err)
	}
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("worker after UNKNOWN: processed=%v err=%v", processed, err)
	}
	if len(*autoUpdates) != 1 {
		t.Fatalf("duplicate automation updates: %d", len(*autoUpdates))
	}
}

func TestDispatcherFairnessBoundaryAndLockGating(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	a := createOrdinaryRead(t, s, edge, "fairness-a-0001")
	parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "fairness-parent-0001")
	b := createOrdinaryRead(t, s, edge, "fairness-b-0001")
	boundary := outboxIDFor(t, db, a.CommandID)
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.QueueBoundaryOutboxID != boundary {
		t.Fatalf("boundary=%d, want %d", tx.QueueBoundaryOutboxID, boundary)
	}
	if outboxIDFor(t, db, b.CommandID) <= boundary {
		t.Fatalf("deferred command outbox must be > boundary")
	}
	transport := &coordTestTransport{result: DispatchResult{BootID: coordinatedTestBootID}}
	dispatcher := NewDispatcher(db, transport, "test-dispatcher")
	var observed []models.CommandExecution
	s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
	// While the boundary command is pending, only it may be dispatched.
	processed, err := dispatcher.ProcessOnce(context.Background())
	if err != nil || !processed || len(transport.calls) != 1 || transport.calls[0].CommandID != a.CommandID {
		t.Fatalf("first dispatch: processed=%v err=%v calls=%+v", processed, err, transport.calls)
	}
	completeDispatchedRead(t, s, db, a)
	// The boundary command is terminal; the waiting transaction now owns the
	// drain boundary and the out-of-boundary command must remain deferred.
	processed, err = dispatcher.ProcessOnce(context.Background())
	if err != nil || processed {
		t.Fatalf("dispatcher leaked deferred command: processed=%v err=%v", processed, err)
	}
	if got := outboxStateFor(t, db, b.CommandID); got != "PENDING" {
		t.Fatalf("deferred outbox state=%s", got)
	}
	// Lock condition 2 only checks outbox.id <= boundary: the non-terminal
	// deferred command must not block lock acquisition.
	processed, err = coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("lock acquisition with out-of-boundary command: processed=%v err=%v", processed, err)
	}
	if got := reloadExecution(t, db, parent.CommandID); got.Status != StatusVerifying {
		t.Fatalf("parent status=%s, want VERIFYING", got.Status)
	}
	tx = reloadTransactionRow(t, db, parent.CommandID)
	if tx.State != models.CommandTransactionStateReadBaseline || !tx.ChannelLocked {
		t.Fatalf("transaction after lock=%+v", tx)
	}
	baselineChild := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if baselineChild == nil {
		t.Fatal("baseline child missing")
	}
	// While the channel is locked, only the locked transaction's child passes.
	transport.calls = nil
	processed, err = dispatcher.ProcessOnce(context.Background())
	if err != nil || !processed || len(transport.calls) != 1 || transport.calls[0].CommandID != baselineChild.CommandID {
		t.Fatalf("locked channel dispatch: processed=%v err=%v calls=%+v", processed, err, transport.calls)
	}
	if got := outboxStateFor(t, db, b.CommandID); got != "PENDING" {
		t.Fatalf("deferred outbox state while locked=%s", got)
	}
	// Finish the coordinated parent (target equals baseline -> read-only).
	sim := newCoordSim(t, s, coord, edge, db, parent.CommandID, 58.4, 58.0, 44.0)
	sim.run()
	if got := reloadExecution(t, db, parent.CommandID); got.Status != StatusSucceeded {
		t.Fatalf("parent status after sim=%s", got.Status)
	}
	if tx := reloadTransactionRow(t, db, parent.CommandID); tx.ChannelLocked || tx.State != models.CommandTransactionStateDone {
		t.Fatalf("transaction after parent done=%+v", tx)
	}
	// Lock released: the deferred command resumes dispatch.
	transport.calls = nil
	processed, err = dispatcher.ProcessOnce(context.Background())
	if err != nil || !processed || len(transport.calls) != 1 || transport.calls[0].CommandID != b.CommandID {
		t.Fatalf("deferred command after lock release: processed=%v err=%v calls=%+v", processed, err, transport.calls)
	}
}

func TestCoordinatorTransactionsAcquireChannelLockInCreationOrder(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	blocker := createOrdinaryRead(t, s, edge, "order-blocker-0001")
	first := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "order-parent-0001")
	second := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "order-parent-0002")
	// Both are waiting; release the blocker by making it terminal.
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", blocker.CommandID).Updates(map[string]interface{}{"status": StatusSucceeded, "completed_at": time.Now().UTC()}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&models.CommandOutbox{}).Where("command_id = ?", blocker.CommandID).Updates(map[string]interface{}{"state": "CANCELLED", "processed_at": time.Now().UTC()}).Error; err != nil {
		t.Fatal(err)
	}
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("first lock: processed=%v err=%v", processed, err)
	}
	firstTx := reloadTransactionRow(t, db, first.CommandID)
	secondTx := reloadTransactionRow(t, db, second.CommandID)
	if !firstTx.ChannelLocked || firstTx.State != models.CommandTransactionStateReadBaseline {
		t.Fatalf("earliest transaction did not acquire lock: %+v", firstTx)
	}
	if secondTx.ChannelLocked || secondTx.State != models.CommandTransactionStateWaitingChannel {
		t.Fatalf("later transaction must stay waiting: %+v", secondTx)
	}
	// The locked transaction blocks every other lock attempt on the channel.
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("second transaction stole or advanced the lock: processed=%v err=%v", processed, err)
	}
	if secondTx = reloadTransactionRow(t, db, second.CommandID); secondTx.ChannelLocked || secondTx.State != models.CommandTransactionStateWaitingChannel {
		t.Fatalf("later transaction changed under active lock: %+v", secondTx)
	}
}

func TestCoordinatedCreateStaticValidationAndBoundarySnapshot(t *testing.T) {
	invalidCases := []struct {
		name       string
		params     string
		issueGrant bool
	}{
		{"charge not greater than float", `{"low_voltage":44.0,"charge_voltage":54.0,"float_voltage":54.0}`, true},
		{"precision more than one decimal", `{"low_voltage":44.0,"charge_voltage":56.55,"float_voltage":54.0}`, true},
		{"out of range", `{"low_voltage":44.0,"charge_voltage":70.0,"float_voltage":54.0}`, false},
		{"non numeric", `{"low_voltage":44.0,"charge_voltage":"abc","float_voltage":54.0}`, false},
	}
	for _, tc := range invalidCases {
		t.Run(tc.name, func(t *testing.T) {
			s, _, edge, db := setupCoordinatedEnv(t)
			token := "bogus-token"
			var grantTokenHash string
			if tc.issueGrant {
				grant, err := s.IssueConfirmation(context.Background(), ConfirmationInput{
					EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
					Params: json.RawMessage(tc.params), Reason: "invalid static test", SourceIP: "127.0.0.1",
				})
				if err != nil {
					t.Fatalf("issue confirmation for schema-valid params: %v", err)
				}
				token = grant.Token
				grantTokenHash = confirmationHash(grant.Token)
			}
			_, _, err := s.Create(context.Background(), CreateInput{
				EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
				Params: json.RawMessage(tc.params), IdempotencyKey: "coord-invalid-0001",
				ConfirmationToken: token, Reason: "invalid static test", SourceIP: "127.0.0.1",
			})
			if !errors.Is(err, ErrInvalidParams) {
				t.Fatalf("Create error=%v, want ErrInvalidParams", err)
			}
			if grantTokenHash != "" {
				var confirmation models.CommandConfirmation
				if err := db.First(&confirmation, "token_hash = ?", grantTokenHash).Error; err != nil {
					t.Fatal(err)
				}
				if confirmation.ConsumedAt != nil {
					t.Fatal("invalid params consumed the confirmation token")
				}
			}
			for _, tuple := range []struct {
				model interface{}
				label string
			}{
				{&models.CommandExecution{}, "command_executions"},
				{&models.CommandTransaction{}, "command_transactions"},
				{&models.CommandOutbox{}, "command_outboxes"},
				{&models.CommandAttempt{}, "command_attempts"},
				{&models.CommandInbox{}, "command_inboxes"},
			} {
				if got := countRows(t, db, tuple.model, ""); got != 0 {
					t.Fatalf("invalid create persisted %s rows: %d", tuple.label, got)
				}
			}
		})
	}
	t.Run("valid create snapshots boundary and hides internal actions", func(t *testing.T) {
		s, _, edge, db := setupCoordinatedEnv(t)
		ordinary := createOrdinaryRead(t, s, edge, "boundary-ordinary-0001")
		params := targetParams(56.0, 54.0, 44.0)
		parent := createCoordinatedParent(t, s, edge, params, "coord-valid-0001")
		tx := reloadTransactionRow(t, db, parent.CommandID)
		if tx.QueueBoundaryOutboxID != outboxIDFor(t, db, ordinary.CommandID) {
			t.Fatalf("boundary=%d, want ordinary outbox %d", tx.QueueBoundaryOutboxID, outboxIDFor(t, db, ordinary.CommandID))
		}
		if tx.State != models.CommandTransactionStateWaitingChannel || tx.ChannelLocked {
			t.Fatalf("initial transaction=%+v", tx)
		}
		if got := countRows(t, db, &models.CommandOutbox{}, "command_id = ?", parent.CommandID); got != 0 {
			t.Fatalf("parent outbox rows=%d, want 0", got)
		}
		if got := countRows(t, db, &models.CommandAttempt{}, "command_id = ?", parent.CommandID); got != 0 {
			t.Fatalf("parent attempt rows=%d, want 0", got)
		}
		if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 0 {
			t.Fatalf("parent child rows=%d, want 0", got)
		}
		var audit models.SecurityAuditEvent
		if err := db.First(&audit, "request_id = ? AND event_name = ?", parent.CommandID, "device_action.created").Error; err != nil {
			t.Fatalf("parent created audit missing: %v", err)
		}
		// Replay with the same idempotency key returns the durable parent without
		// consuming another confirmation or creating another transaction.
		replayed, isReplay, err := s.Create(context.Background(), CreateInput{
			EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
			Params: json.RawMessage(params), IdempotencyKey: "coord-valid-0001", SourceIP: "127.0.0.1",
		})
		if err != nil || !isReplay || replayed.CommandID != parent.CommandID {
			t.Fatalf("replay err=%v replayed=%v command=%v", err, isReplay, replayed)
		}
		if got := countRows(t, db, &models.CommandTransaction{}, "command_id = ?", parent.CommandID); got != 1 {
			t.Fatalf("transaction rows after replay=%d, want 1", got)
		}
		_, _, err = s.Create(context.Background(), CreateInput{
			EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
			Params: json.RawMessage(targetParams(57.0, 55.0, 43.0)), IdempotencyKey: "coord-valid-0001", SourceIP: "127.0.0.1",
		})
		if !errors.Is(err, ErrIdempotencyCollision) {
			t.Fatalf("collision error=%v", err)
		}
		// Static validation runs before replay: an invalid request with an
		// existing key is rejected as invalid params, not replayed.
		_, _, err = s.Create(context.Background(), CreateInput{
			EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
			Params:         json.RawMessage(`{"low_voltage":44.0,"charge_voltage":54.0,"float_voltage":54.0}`),
			IdempotencyKey: "coord-valid-0001", SourceIP: "127.0.0.1",
		})
		if !errors.Is(err, ErrInvalidParams) {
			t.Fatalf("invalid replay error=%v, want ErrInvalidParams", err)
		}
		// Hidden action is not visible in the catalog and rejects external Create.
		items, err := s.Catalog(context.Background(), edge.ID)
		if err != nil {
			t.Fatal(err)
		}
		var parentItem *CatalogItem
		for i := range items {
			if items[i].Definition.Internal {
				t.Fatalf("internal action leaked into catalog: %s", items[i].Definition.ID)
			}
			if items[i].Definition.ID == drivers.InternalSetBatteryVoltageFieldActionID {
				t.Fatalf("internal action present in catalog")
			}
			if items[i].Definition.ID == drivers.BatteryVoltageProfileActionID {
				parentItem = &items[i]
			}
		}
		if parentItem == nil || parentItem.Definition.Version != 2 || parentItem.Definition.ExecutionShape != deviceaction.ExecutionShapeCoordinated || !parentItem.Available {
			t.Fatalf("coordinated parent catalog item=%+v", parentItem)
		}
		_, _, err = s.Create(context.Background(), CreateInput{
			EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.InternalSetBatteryVoltageFieldActionID,
			Params:         json.RawMessage(`{"field":"float_voltage","voltage":54.0}`),
			IdempotencyKey: "coord-internal-0001", SourceIP: "127.0.0.1",
		})
		if !errors.Is(err, ErrActionUnavailable) {
			t.Fatalf("external internal create error=%v, want ErrActionUnavailable", err)
		}
		if _, err := s.IssueConfirmation(context.Background(), ConfirmationInput{
			EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.InternalSetBatteryVoltageFieldActionID,
			Params: json.RawMessage(`{"field":"float_voltage","voltage":54.0}`), Reason: "hidden", SourceIP: "127.0.0.1",
		}); !errors.Is(err, ErrActionUnavailable) {
			t.Fatalf("issue confirmation for hidden action error=%v", err)
		}
	})
}

func TestCoordinatedParentCapabilityGate(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	// The parent requires ChannelCmdV2 plus a 2-step bounded batch.
	if err := db.Model(&models.Node{}).Where("node_id = ?", edge.NodeID).
		Update("command_engine_capabilities", `{"supports_channel_cmd_v2":true,"supports_bounded_batch":false,"supports_finally":true,"max_batch_steps":0,"max_tx_bytes":128,"max_rx_bytes":256,"max_step_timeout_ms":30000}`).Error; err != nil {
		t.Fatal(err)
	}
	items, err := s.Catalog(context.Background(), edge.ID)
	if err != nil {
		t.Fatal(err)
	}
	item := catalogAction(items, drivers.BatteryVoltageProfileActionID)
	if item == nil || item.Available || item.ReasonCode != "capability_mismatch" {
		t.Fatalf("capability-gated catalog item=%+v", item)
	}
	_, _, err = s.Create(context.Background(), CreateInput{
		EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
		Params: json.RawMessage(targetParams(56.0, 54.0, 44.0)), IdempotencyKey: "coord-cap-gate-0001", SourceIP: "127.0.0.1",
	})
	if !errors.Is(err, ErrActionUnavailable) {
		t.Fatalf("capability-gated create error=%v", err)
	}
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("coordinator advanced without parent: processed=%v err=%v", processed, err)
	}
}

func TestCoordinatedHiddenChildSideEffectsAndVisibility(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	createdBefore := metricCounterValue(t, metrics.DeviceActionCreatedTotal.WithLabelValues("queued"))
	admissionBefore := metricCounterValue(t, metrics.DeviceActionAdmissionTotal.WithLabelValues("queued"))
	transitionsBefore := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusSucceeded))
	parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "coord-hidden-0001")
	if got := metricCounterValue(t, metrics.DeviceActionCreatedTotal.WithLabelValues("queued")) - createdBefore; got != 1 {
		t.Fatalf("parent create incremented created metric by %v, want 1", got)
	}
	if got := metricCounterValue(t, metrics.DeviceActionAdmissionTotal.WithLabelValues("queued")) - admissionBefore; got != 1 {
		t.Fatalf("parent create incremented admission metric by %v, want 1", got)
	}
	parentEvent := seedAutomationEventForCommand(t, db, parent.CommandID)
	var observed []models.CommandExecution
	s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("ProcessOnce: processed=%v err=%v", processed, err)
	}
	if got := metricCounterValue(t, metrics.DeviceActionCreatedTotal.WithLabelValues("queued")) - createdBefore; got != 1 {
		t.Fatalf("child enqueue changed created metric: %v", got)
	}
	if got := metricCounterValue(t, metrics.DeviceActionAdmissionTotal.WithLabelValues("queued")) - admissionBefore; got != 1 {
		t.Fatalf("child enqueue changed admission metric: %v", got)
	}
	child := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if child == nil {
		t.Fatal("baseline child missing")
	}
	autoUpdates := collectAutomationUpdates(s)
	childEvent := seedAutomationEventForCommand(t, db, child.CommandID)
	seedChildAttempt(t, db, child)
	var finalizerCalled bool
	edgeBefore := edge.HardwareID
	updated, applied, err := s.RecordInboxWithFinalizer(context.Background(), InboxEvent{
		EventID: child.CommandID + ":final", CommandID: child.CommandID, EventType: "final_succeeded",
		AttemptNo: 1, BootID: coordinatedTestBootID, Payload: map[string]interface{}{},
		VerifiedResultJSON: mustSensorsJSON(t, voltageSensors(58.4, 58.0, 44.0)),
	}, func(tx *gorm.DB) error {
		finalizerCalled = true
		return tx.Model(&models.EdgeDevice{}).Where("id = ?", edge.ID).Update("hardware_id", "99").Error
	})
	if err != nil || !applied || updated.Status != StatusSucceeded {
		t.Fatalf("child final success: err=%v applied=%v status=%s", err, applied, updated.Status)
	}
	if finalizerCalled {
		t.Fatal("hidden child ran the config side-effect finalizer")
	}
	if got := reloadExecution(t, db, child.CommandID); got.VerifiedResultJSON == "" || got.ParentCommandID == nil {
		t.Fatalf("child evidence lost: %+v", got)
	}
	var edgeRow models.EdgeDevice
	if err := db.First(&edgeRow, edge.ID).Error; err != nil {
		t.Fatal(err)
	}
	if edgeRow.HardwareID != edgeBefore {
		t.Fatalf("hidden child mutated edge hardware_id=%q", edgeRow.HardwareID)
	}
	if got := countRows(t, db, &models.CommandInbox{}, "command_id = ?", child.CommandID); got == 0 {
		t.Fatal("child inbox evidence missing")
	}
	if len(*autoUpdates) != 0 {
		t.Fatalf("hidden child emitted automation updates: %+v", *autoUpdates)
	}
	if got := reloadAutomationEvent(t, db, childEvent.ID); got.Result != models.AutomationResultExecuted {
		t.Fatalf("hidden child automation event was backfilled to %s", got.Result)
	}
	if got := reloadAutomationEvent(t, db, parentEvent.ID); got.Result != models.AutomationResultExecuted {
		t.Fatalf("parent automation event leaked early: %s", got.Result)
	}
	if got := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusSucceeded)) - transitionsBefore; got != 0 {
		t.Fatalf("hidden child final incremented transitions metric by %v", got)
	}
	if got := countRows(t, db, &models.SecurityAuditEvent{}, "request_id = ?", child.CommandID); got != 0 {
		t.Fatalf("hidden child wrote %d user audit rows", got)
	}
	items, err := s.List(context.Background(), edge.ID, 0)
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 1 || items[0].CommandID != parent.CommandID {
		t.Fatalf("List returned %+v", items)
	}
	if _, err := s.Get(context.Background(), child.CommandID); !errors.Is(err, gorm.ErrRecordNotFound) {
		t.Fatalf("Get(child) error=%v, want not found", err)
	}
	if _, err := s.Cancel(context.Background(), child.CommandID, 7); !errors.Is(err, gorm.ErrRecordNotFound) {
		t.Fatalf("Cancel(child) error=%v, want not found", err)
	}
	if _, _, err := s.ResolveUnknown(context.Background(), ResolveUnknownInput{CommandID: child.CommandID, ActorUserID: 7, Outcome: ResolutionAcknowledgedUnknown, Reason: "try hidden"}); !errors.Is(err, gorm.ErrRecordNotFound) {
		t.Fatalf("ResolveUnknown(child) error=%v, want not found", err)
	}
	// Complete the parent unchanged success: exactly one user transition metric
	// and exactly one automation/observer terminal notification for the parent.
	processed, err = coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("parent completion: processed=%v err=%v", processed, err)
	}
	if got := reloadExecution(t, db, parent.CommandID); got.Status != StatusSucceeded {
		t.Fatalf("parent status=%s", got.Status)
	}
	if got := metricCounterValue(t, metrics.DeviceActionTransitionsTotal.WithLabelValues(StatusSucceeded)) - transitionsBefore; got != 1 {
		t.Fatalf("parent success incremented transitions metric by %v, want 1", got)
	}
	if len(*autoUpdates) != 1 || (*autoUpdates)[0].CommandID != parent.CommandID || (*autoUpdates)[0].Status != StatusSucceeded {
		t.Fatalf("parent automation updates=%+v", *autoUpdates)
	}
	if len(observed) != 2 || observed[0].Status != StatusVerifying || observed[1].Status != StatusSucceeded || observed[1].CommandID != parent.CommandID {
		t.Fatalf("operation observer=%+v", observed)
	}
	if got := reloadAutomationEvent(t, db, parentEvent.ID); got.Result != models.AutomationResultExecuted || got.Detail == "" {
		t.Fatalf("parent automation event=%+v", got)
	}
}

func mustSensorsJSON(t *testing.T, sensors []drivers.SensorData) string {
	t.Helper()
	raw, err := json.Marshal(sensors)
	if err != nil {
		t.Fatal(err)
	}
	return string(raw)
}

func TestCoordinatedCancelQueuedParentReleasesTransactionAndBoundary(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(56.0, 54.0, 44.0), "coord-cancel-0001")
	autoUpdates := collectAutomationUpdates(s)
	ev := seedAutomationEventForCommand(t, db, parent.CommandID)
	cancelled, err := s.Cancel(context.Background(), parent.CommandID, 7)
	if err != nil {
		t.Fatal(err)
	}
	if cancelled.Status != StatusCancelled || cancelled.FinalReason != "cancelled by actor" {
		t.Fatalf("cancelled=%+v", cancelled)
	}
	tx := reloadTransactionRow(t, db, parent.CommandID)
	if tx.State != models.CommandTransactionStateCancelled || tx.ChannelLocked {
		t.Fatalf("transaction after cancel=%+v", tx)
	}
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("cancelled parent started: processed=%v err=%v", processed, err)
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ?", parent.CommandID); got != 0 {
		t.Fatalf("cancelled parent created children: %d", got)
	}
	if len(*autoUpdates) != 1 || (*autoUpdates)[0].CommandID != parent.CommandID || (*autoUpdates)[0].Status != StatusCancelled {
		t.Fatalf("cancel automation updates=%+v", *autoUpdates)
	}
	reloaded := reloadAutomationEvent(t, db, ev.ID)
	if reloaded.Result != models.AutomationResultFailedExecution {
		t.Fatalf("cancelled automation event result=%s", reloaded.Result)
	}
	if got := countRows(t, db, &models.SecurityAuditEvent{}, "request_id = ? AND event_name = ?", parent.CommandID, "device_action.cancelled"); got != 1 {
		t.Fatalf("cancel audit rows=%d, want 1", got)
	}
	// Cancelling the parent released the fairness boundary: a new ordinary
	// command on the same channel dispatches immediately.
	ordinary := createOrdinaryRead(t, s, edge, "after-cancel-0001")
	transport := &coordTestTransport{result: DispatchResult{BootID: coordinatedTestBootID}}
	dispatcher := NewDispatcher(db, transport, "test-dispatcher")
	processed, err := dispatcher.ProcessOnce(context.Background())
	if err != nil || !processed || len(transport.calls) != 1 || transport.calls[0].CommandID != ordinary.CommandID {
		t.Fatalf("dispatch after cancel: processed=%v err=%v calls=%+v", processed, err, transport.calls)
	}
}

func TestCoordinatorLeaseTakeoverAndUniqueChildStep(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 54.0, 44.0), "coord-recover-0001")
	processed, err := coord.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("initial ProcessOnce: processed=%v err=%v", processed, err)
	}
	baseline := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if baseline == nil {
		t.Fatal("baseline child missing")
	}
	// The unique (parent_command_id, parent_step_key) index rejects a duplicate step.
	duplicate := models.CommandExecution{
		CommandID: "dup-child-0001", EdgeDeviceID: edge.ID, NodeID: parent.NodeID, DeviceType: parent.DeviceType,
		DeviceConfigID: 1, ChannelID: parent.ChannelID, ManifestID: parent.ManifestID,
		ActionID: coordinatedReadActionID, ActionVersion: 1, ActorUserID: 7,
		IdempotencyScope: "dup-scope", IdempotencyKey: "dup-key-0001", RequestHash: "hash", ParamsJSON: "{}",
		Status: StatusQueued, DeadlineAt: time.Now().UTC().Add(time.Minute), CreatedAt: time.Now().UTC(),
		ParentCommandID: &parent.CommandID, ParentStepKey: coordinatedBaselineStepKey,
	}
	if err := db.Create(&duplicate).Error; err == nil {
		t.Fatal("duplicate parent step was accepted")
	}
	// EnqueueInternalChildTx is idempotent per step and rejects deadlines at/after parent.
	err = db.Transaction(func(tx *gorm.DB) error {
		again, err := s.EnqueueInternalChildTx(tx, *parent, coordinatedBaselineStepKey, coordinatedReadActionID, 1, json.RawMessage(`{}`), time.Now().UTC().Add(10*time.Second))
		if err != nil {
			return err
		}
		if again.CommandID != baseline.CommandID {
			return fmt.Errorf("idempotent enqueue returned %s, want %s", again.CommandID, baseline.CommandID)
		}
		if _, err := s.EnqueueInternalChildTx(tx, *parent, "read:invalid-deadline", coordinatedReadActionID, 1, json.RawMessage(`{}`), parent.DeadlineAt); err == nil {
			return fmt.Errorf("deadline equal to parent deadline was accepted")
		}
		if _, err := s.EnqueueInternalChildTx(tx, *parent, "read:invalid-deadline-2", coordinatedReadActionID, 1, json.RawMessage(`{}`), parent.DeadlineAt.Add(time.Second)); err == nil {
			return fmt.Errorf("deadline after parent deadline was accepted")
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ? AND parent_step_key = ?", parent.CommandID, coordinatedBaselineStepKey); got != 1 {
		t.Fatalf("baseline child rows=%d, want 1", got)
	}
	// Simulate the worker crash after the baseline child became terminal and
	// before the next stage: an expired lease lets another worker take over.
	succeedChildWithSensors(t, s, db, baseline, voltageSensors(58.4, 58.0, 44.0), false)
	past := time.Now().UTC().Add(-time.Minute)
	if err := db.Model(&models.CommandTransaction{}).Where("command_id = ?", parent.CommandID).
		Updates(map[string]interface{}{"lease_owner": "dead-worker", "lease_expires_at": past}).Error; err != nil {
		t.Fatal(err)
	}
	takeover := NewCoordinator(db, s, s.actions)
	takeover.owner = "takeover-worker"
	// An unexpired lease held by another worker blocks takeover processing.
	future := time.Now().UTC().Add(time.Minute)
	if err := db.Model(&models.CommandTransaction{}).Where("command_id = ?", parent.CommandID).
		Updates(map[string]interface{}{"lease_owner": "other-worker", "lease_expires_at": future}).Error; err != nil {
		t.Fatal(err)
	}
	if processed, err := takeover.ProcessOnce(context.Background()); err != nil || processed {
		t.Fatalf("unexpired lease was stolen: processed=%v err=%v", processed, err)
	}
	if err := db.Model(&models.CommandTransaction{}).Where("command_id = ?", parent.CommandID).
		Updates(map[string]interface{}{"lease_owner": "dead-worker", "lease_expires_at": past}).Error; err != nil {
		t.Fatal(err)
	}
	processed, err = takeover.ProcessOnce(context.Background())
	if err != nil || !processed {
		t.Fatalf("lease takeover: processed=%v err=%v", processed, err)
	}
	firstWrite := childByStep(t, db, parent.CommandID, "write:1")
	if firstWrite == nil {
		t.Fatal("takeover did not create write:1")
	}
	if got := countRows(t, db, &models.CommandExecution{}, "parent_command_id = ? AND parent_step_key = ?", parent.CommandID, coordinatedBaselineStepKey); got != 1 {
		t.Fatalf("baseline child rows after takeover=%d, want 1", got)
	}
	// Finish the remaining forward write through the takeover coordinator.
	sim := newCoordSim(t, s, takeover, edge, db, parent.CommandID, 58.4, 58.0, 44.0)
	sim.run()
	final := sim.parent()
	if final.Status != StatusSucceeded {
		t.Fatalf("parent after takeover=%+v", final)
	}
	children := listChildren(t, db, parent.CommandID)
	if strings.Join(childStepKeys(children), ",") != strings.Join([]string{coordinatedBaselineStepKey, "write:1"}, ",") {
		t.Fatalf("children after takeover=%v", childStepKeys(children))
	}
}

func TestChannelCmdV2TransportRejectsCoordinatedParentAndPublishesHiddenChild(t *testing.T) {
	s, _, edge, db := setupCoordinatedEnv(t)
	now := time.Now().UTC()
	publisher := &capturePublisher{}
	transport := NewChannelCmdV2Transport(db, publisher, s.actions)
	transport.now = func() time.Time { return now }
	parentExecution := models.CommandExecution{
		CommandID: "11112233-4455-6677-8899-aabbccddeeff", EdgeDeviceID: edge.ID, NodeID: edge.NodeID,
		DeviceType: edge.Type, DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID,
		ManifestID: "manifest-coord", ActionID: drivers.BatteryVoltageProfileActionID, ActionVersion: 2,
		CommandEngineRevision: 1, DeadlineAt: now.Add(time.Minute), ParamsJSON: targetParams(56.0, 54.0, 44.0),
	}
	if _, err := transport.Dispatch(context.Background(), parentExecution, models.CommandAttempt{AttemptNo: 1}); err == nil || !strings.Contains(err.Error(), "no physical plan") {
		t.Fatalf("coordinated parent dispatch error=%v", err)
	}
	if len(publisher.payload) != 0 {
		t.Fatal("coordinated parent was published")
	}
	// The hidden single-field action keeps using the existing bounded v1 plan.
	childExecution := models.CommandExecution{
		CommandID: "22222222-3333-4444-8555-666666666666", EdgeDeviceID: edge.ID, NodeID: edge.NodeID,
		DeviceType: edge.Type, DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID,
		ManifestID: "manifest-coord", ActionID: drivers.InternalSetBatteryVoltageFieldActionID, ActionVersion: 1,
		CommandEngineRevision: 1, DeadlineAt: now.Add(time.Minute), ParamsJSON: `{"field":"charge_voltage","voltage":56}`,
	}
	if _, err := transport.Dispatch(context.Background(), childExecution, models.CommandAttempt{AttemptNo: 1}); err != nil {
		t.Fatalf("hidden child dispatch: %v", err)
	}
	cmd, err := frame.DecodeChannelCmdV2(publisher.payload)
	if err != nil {
		t.Fatal(err)
	}
	if len(cmd.Plan) != 2 || cmd.Plan[0].Kind != 1 || cmd.Plan[1].Kind != 2 {
		t.Fatalf("hidden child plan=%+v", cmd.Plan)
	}
	if !strings.Contains(string(cmd.Plan[0].TXData), "PCVV56.0") || !strings.HasPrefix(string(cmd.Plan[1].TXData), "HEEP1") {
		t.Fatalf("hidden child step frames=% X / % X", cmd.Plan[0].TXData, cmd.Plan[1].TXData)
	}
	if cmd.BootID != coordinatedTestBootID || cmd.EdgeDeviceID != uint32(edge.ID) {
		t.Fatalf("hidden child envelope=%+v", cmd)
	}
	// Legacy v1 bounded action (single setting write + readback) is unchanged.
	legacyExecution := childExecution
	legacyExecution.CommandID = "33333333-4444-4555-8666-777777777777"
	legacyExecution.ActionID = "set_work_mode"
	legacyExecution.ParamsJSON = `{"mode":"UTI"}`
	publisher.payload = nil
	if _, err := transport.Dispatch(context.Background(), legacyExecution, models.CommandAttempt{AttemptNo: 1}); err != nil {
		t.Fatalf("legacy v1 action dispatch: %v", err)
	}
	legacy, err := frame.DecodeChannelCmdV2(publisher.payload)
	if err != nil {
		t.Fatal(err)
	}
	if len(legacy.Plan) != 2 || legacy.Plan[0].Kind != 1 || legacy.Plan[1].Kind != 2 || !strings.Contains(string(legacy.Plan[0].TXData), "POP00") {
		t.Fatalf("legacy v1 plan changed: %+v", legacy.Plan)
	}
}

func TestCoordinatedRetentionScopeIncludesParentsAndChildren(t *testing.T) {
	s, coord, edge, db := setupCoordinatedEnv(t)
	parent := createCoordinatedParent(t, s, edge, targetParams(58.4, 58.0, 44.0), "coord-retention-0001")
	if processed, err := coord.ProcessOnce(context.Background()); err != nil || !processed {
		t.Fatalf("acquire baseline child: processed=%v err=%v", processed, err)
	}
	child := childByStep(t, db, parent.CommandID, coordinatedBaselineStepKey)
	if child == nil {
		t.Fatal("baseline child missing")
	}
	old := time.Now().UTC().Add(-800 * 24 * time.Hour)
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", parent.CommandID).
		Updates(map[string]interface{}{"status": StatusSucceeded, "completed_at": old}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", child.CommandID).
		Updates(map[string]interface{}{"status": StatusSucceeded, "completed_at": old}).Error; err != nil {
		t.Fatal(err)
	}
	unknownOld := models.CommandExecution{
		CommandID: "99999999-0000-4000-8000-000000000001", EdgeDeviceID: edge.ID, NodeID: edge.NodeID,
		DeviceType: edge.Type, DeviceConfigID: 1, ChannelID: edge.ChannelID, ManifestID: "manifest-coord",
		ActionID: "set_work_mode", ActionVersion: 1, ActorUserID: 7, IdempotencyScope: "retention-scope",
		IdempotencyKey: "retention-key-0001", RequestHash: "hash", ParamsJSON: "{}", Status: StatusUnknown,
		DeadlineAt: old, CreatedAt: old, CompletedAt: &old,
	}
	if err := db.Create(&unknownOld).Error; err != nil {
		t.Fatal(err)
	}
	cutoff := time.Now().UTC().Add(time.Hour)
	var prunable []models.CommandExecution
	if err := PrunableExecutionsQuery(db, cutoff).Find(&prunable).Error; err != nil {
		t.Fatal(err)
	}
	seen := map[string]string{}
	for _, row := range prunable {
		seen[row.CommandID] = row.Status
	}
	if seen[parent.CommandID] != StatusSucceeded || seen[child.CommandID] != StatusSucceeded {
		t.Fatalf("parent/child not prunable by retention scope: %+v", seen)
	}
	if _, ok := seen[unknownOld.CommandID]; ok {
		t.Fatal("unresolved UNKNOWN row must not be prunable")
	}
	// A hidden child UNKNOWN has no manual-resolution entry point and is pruned
	// after the same retention window instead of staying un-actionable forever.
	hiddenUnknown := models.CommandExecution{
		CommandID: "99999999-0000-4000-8000-000000000002", EdgeDeviceID: edge.ID, NodeID: edge.NodeID,
		DeviceType: edge.Type, DeviceConfigID: 1, ChannelID: edge.ChannelID, ManifestID: "manifest-coord",
		ActionID: coordinatedReadActionID, ActionVersion: 1, ActorUserID: 7, IdempotencyScope: "retention-scope",
		IdempotencyKey: "retention-key-0002", RequestHash: "hash", ParamsJSON: "{}", Status: StatusUnknown,
		DeadlineAt: old, CreatedAt: old, CompletedAt: &old, ParentCommandID: &parent.CommandID, ParentStepKey: "inspect:1",
	}
	if err := db.Create(&hiddenUnknown).Error; err != nil {
		t.Fatal(err)
	}
	var prunableWithChild []models.CommandExecution
	if err := PrunableExecutionsQuery(db, cutoff).Find(&prunableWithChild).Error; err != nil {
		t.Fatal(err)
	}
	hiddenSeen := false
	for _, row := range prunableWithChild {
		if row.CommandID == hiddenUnknown.CommandID {
			hiddenSeen = true
		}
	}
	if !hiddenSeen {
		t.Fatal("hidden child UNKNOWN was not prunable after the retention window")
	}
	if got := len(PrunableStatuses()); got != 3 {
		t.Fatalf("prunable status whitelist changed: %v", PrunableStatuses())
	}
}
