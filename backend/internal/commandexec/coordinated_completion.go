package commandexec

import (
	"context"
	"encoding/json"
	"fmt"
	"strings"
	"time"

	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"
	"ehome/backend/pkg/metrics"

	"gorm.io/gorm"
	"gorm.io/gorm/clause"
)

// OperationObserver receives parent/ordinary command updates after their
// database transition committed. It is wired by the composition root to the
// authenticated WS broadcast; hidden child commands never reach it because
// only the coordinator's parent transitions call publishOperationUpdate.
type OperationObserver func(models.CommandExecution)

func (s *Service) SetOperationObserver(observer OperationObserver) {
	s.operationObserver = observer
}

func (s *Service) publishOperationUpdate(execution models.CommandExecution) {
	if s == nil || s.operationObserver == nil {
		return
	}
	defer func() {
		if rec := recover(); rec != nil {
			logger.Errorf("commandexec: recovered panic in operation observer: %v", rec)
		}
	}()
	s.operationObserver(execution)
}

func terminalExecutionStatuses() []string {
	return []string{StatusSucceeded, StatusFailed, StatusUnknown, StatusCancelled}
}

func terminalTransactionStates() []string {
	return []string{
		models.CommandTransactionStateDone,
		models.CommandTransactionStateFailed,
		models.CommandTransactionStateUnknown,
		models.CommandTransactionStateCancelled,
	}
}

func activeTransactionStates() []string {
	return []string{
		models.CommandTransactionStateWaitingChannel,
		models.CommandTransactionStateReadBaseline,
		models.CommandTransactionStateWriting,
		models.CommandTransactionStateInspect,
		models.CommandTransactionStateRollback,
		models.CommandTransactionStateFinalRead,
	}
}

func transactionStateForParentStatus(status string) string {
	switch status {
	case StatusSucceeded:
		return models.CommandTransactionStateDone
	case StatusFailed:
		return models.CommandTransactionStateFailed
	case StatusCancelled:
		return models.CommandTransactionStateCancelled
	default:
		return models.CommandTransactionStateUnknown
	}
}

// coordinatedCompletionRequest is the single input to the parent terminal
// write. FinalReason optionally overrides the stable final_reason code for
// deadline-driven completions (for example the WAITING_CHANNEL timeout keeps
// the legacy "deadline expired before dispatch" reason).
type coordinatedCompletionRequest struct {
	ParentCommandID string
	Verdict         drivers.CoordinatedVerdict
	Verified        []drivers.SensorData
	FinalReason     string
}

type coordinatedCompletionEffects struct {
	Applied     bool
	Execution   models.CommandExecution
	Automation  AutomationEventUpdate
	FinalReason string
	Status      string
	CompletedAt time.Time
}

// CompleteCoordinated persists a coordinated parent terminal result: parent
// status/completed_at/final_reason/result_detail_json (and verified_result_json
// on success), the transaction terminal state, and channel_locked=false in one
// database transaction. Automation backfill happens in that transaction and the
// observer publishes happen only after commit. Replays are inert because a
// terminal parent is never rewritten or notified twice.
func (s *Service) CompleteCoordinated(ctx context.Context, parentCommandID string, verdict drivers.CoordinatedVerdict, verified []drivers.SensorData) error {
	_, err := s.completeCoordinatedInternal(ctx, coordinatedCompletionRequest{
		ParentCommandID: parentCommandID, Verdict: verdict, Verified: verified,
	})
	return err
}

func (s *Service) completeCoordinatedInternal(ctx context.Context, req coordinatedCompletionRequest) (bool, error) {
	if s == nil || s.db == nil {
		return false, fmt.Errorf("command service is unavailable")
	}
	if strings.TrimSpace(req.ParentCommandID) == "" {
		return false, fmt.Errorf("missing parent command id")
	}
	var snapshot models.CommandTransaction
	if err := s.db.WithContext(ctx).First(&snapshot, "command_id = ?", req.ParentCommandID).Error; err != nil {
		return false, err
	}
	var effects coordinatedCompletionEffects
	err := s.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
		// Lock order: channels row first, then command_* rows.
		if snapshot.ChannelID != 0 && strings.TrimSpace(snapshot.NodeID) != "" {
			if _, err := lockActionChannelTx(tx, snapshot.NodeID, snapshot.ChannelID); err != nil {
				return err
			}
		}
		var err error
		effects, err = s.applyCoordinatedCompletionTx(tx, req)
		return err
	})
	if err != nil {
		return false, err
	}
	if effects.Applied {
		s.afterCoordinatedCompletion(ctx, effects)
	}
	return effects.Applied, nil
}

// applyCoordinatedCompletionTx writes the terminal parent result inside the
// caller's transaction. Callers must already hold the channels row lock for the
// parent channel. It never fabricates a physical attempt/inbox for the parent.
func (s *Service) applyCoordinatedCompletionTx(tx *gorm.DB, req coordinatedCompletionRequest) (coordinatedCompletionEffects, error) {
	var none coordinatedCompletionEffects
	if tx == nil || strings.TrimSpace(req.ParentCommandID) == "" {
		return none, fmt.Errorf("invalid coordinated completion request")
	}
	verdict := req.Verdict
	status, txState, defaultReason, err := mapCoordinatedOutcome(verdict.Outcome)
	if err != nil {
		return none, err
	}
	finalReason := defaultReason
	if strings.TrimSpace(req.FinalReason) != "" {
		finalReason = strings.TrimSpace(req.FinalReason)
	}
	finalReason = clampRunes(finalReason, FinalReasonColumnRunes)
	var row models.CommandTransaction
	if err := tx.Clauses(clause.Locking{Strength: "UPDATE"}).First(&row, "command_id = ?", req.ParentCommandID).Error; err != nil {
		return none, err
	}
	var execution models.CommandExecution
	if err := tx.Clauses(clause.Locking{Strength: "UPDATE"}).First(&execution, "command_id = ?", req.ParentCommandID).Error; err != nil {
		return none, err
	}
	if execution.IsInternalChild() {
		return none, fmt.Errorf("coordinated completion target %s is an internal child", execution.CommandID)
	}
	if IsTerminal(execution.Status) {
		// Another path (worker or RecoverExpired) already completed the parent.
		// Reconcile a leftover lock without rewriting the terminal result or
		// emitting a second notification.
		if !row.IsTerminal() || row.ChannelLocked {
			updates := map[string]interface{}{"channel_locked": false, "lease_owner": "", "lease_expires_at": nil, "updated_at": s.now()}
			if !row.IsTerminal() {
				updates["state"] = transactionStateForParentStatus(execution.Status)
				updates["current_child_command_id"] = nil
			}
			if err := tx.Model(&models.CommandTransaction{}).Where("command_id = ?", execution.CommandID).Updates(updates).Error; err != nil {
				return none, err
			}
		}
		return none, nil
	}
	var definition deviceaction.Definition
	if s.actions != nil {
		if def, ok := s.actions.Get(execution.DeviceType, execution.ActionID); ok {
			definition = def
		}
	}
	detail := convertVerdictDetail(definition, verdict)
	detailJSON, err := models.MarshalResultDetailJSON(detail)
	if err != nil {
		return none, err
	}
	now := s.now()
	updates := map[string]interface{}{
		"status":             status,
		"completed_at":       now,
		"final_reason":       finalReason,
		"result_detail_json": detailJSON,
	}
	if status == StatusSucceeded {
		verified := req.Verified
		if len(verified) == 0 {
			verified = verdict.Observed
		}
		verifiedJSON := "[]"
		if len(verified) > 0 {
			raw, err := json.Marshal(verified)
			if err != nil {
				return none, err
			}
			verifiedJSON = string(raw)
		}
		updates["verified_result_json"] = verifiedJSON
	}
	result := tx.Model(&models.CommandExecution{}).Where("command_id = ? AND status = ?", execution.CommandID, execution.Status).Updates(updates)
	if result.Error != nil {
		return none, result.Error
	}
	if result.RowsAffected != 1 {
		return none, nil
	}
	txUpdates := map[string]interface{}{
		"state":                    txState,
		"channel_locked":           false,
		"lease_owner":              "",
		"lease_expires_at":         nil,
		"current_child_command_id": nil,
		"updated_at":               now,
	}
	if txState != models.CommandTransactionStateDone {
		stage := strings.TrimSpace(row.FailureStage)
		if stage == "" {
			stage = row.State
		}
		txUpdates["failure_stage"] = clampRunes(stage, 24)
		if strings.TrimSpace(verdict.Message) != "" {
			txUpdates["failure_message"] = verdict.Message
		}
	}
	txResult := tx.Model(&models.CommandTransaction{}).Where("command_id = ?", execution.CommandID).Updates(txUpdates)
	if txResult.Error != nil {
		return none, txResult.Error
	}
	if txResult.RowsAffected != 1 {
		return none, fmt.Errorf("command transaction %s is missing", execution.CommandID)
	}
	automationUpdate, err := backfillAutomationEventTx(tx, AutomationTerminalEvent{
		CommandID:   execution.CommandID,
		Status:      status,
		FinalReason: finalReason,
		Cause:       verdict.Message,
		CauseSource: FailureCauseSourceServer,
	})
	if err != nil {
		return none, err
	}
	completedAt := now
	execution.Status = status
	execution.CompletedAt = &completedAt
	execution.FinalReason = finalReason
	execution.ResultDetailJSON = detailJSON
	if verifiedJSON, ok := updates["verified_result_json"].(string); ok {
		execution.VerifiedResultJSON = verifiedJSON
	}
	execution.FailureDetail = ""
	return coordinatedCompletionEffects{
		Applied: true, Execution: execution, Automation: automationUpdate,
		FinalReason: finalReason, Status: status, CompletedAt: now,
	}, nil
}

func (s *Service) afterCoordinatedCompletion(ctx context.Context, effects coordinatedCompletionEffects) {
	if effects.Status == StatusSucceeded || effects.Status == StatusFailed || effects.Status == StatusUnknown || effects.Status == StatusCancelled {
		metrics.DeviceActionTransitionsTotal.WithLabelValues(effects.Status).Inc()
		if !effects.Execution.CreatedAt.IsZero() {
			metrics.DeviceActionDuration.Observe(effects.CompletedAt.Sub(effects.Execution.CreatedAt).Seconds())
		}
	}
	s.publishAutomationTerminal(effects.Automation)
	s.publishOperationUpdate(effects.Execution)
}

func mapCoordinatedOutcome(outcome string) (status, txState, finalReason string, err error) {
	switch outcome {
	case drivers.CoordinatedOutcomeSucceeded:
		return StatusSucceeded, models.CommandTransactionStateDone, "final_succeeded", nil
	case drivers.CoordinatedOutcomeFailed, drivers.CoordinatedOutcomeRolledBack, drivers.CoordinatedOutcomePartial:
		return StatusFailed, models.CommandTransactionStateFailed, "final_failed", nil
	case drivers.CoordinatedOutcomeUnknown:
		return StatusUnknown, models.CommandTransactionStateUnknown, "unknown", nil
	default:
		return "", "", "", fmt.Errorf("invalid coordinated outcome %q", outcome)
	}
}

// convertVerdictDetail maps the driver verdict into the safe API projection.
// The readback is filtered to the action's declared Setting readback sensors so
// internal markers (write_ack) and unrelated HEEP1 fields never leak there.
func convertVerdictDetail(def deviceaction.Definition, verdict drivers.CoordinatedVerdict) models.ResultDetail {
	detail := models.ResultDetail{
		Outcome:  verdict.Outcome,
		Message:  strings.TrimSpace(verdict.Message),
		Fields:   make([]models.ResultFieldOutcome, 0, len(verdict.Fields)),
		Rollback: verdict.Rollback,
		Readback: projectReadback(def, verdict.Observed),
	}
	for _, field := range verdict.Fields {
		detail.Fields = append(detail.Fields, models.ResultFieldOutcome{Param: field.Param, Outcome: field.Outcome})
	}
	if detail.Rollback == "" {
		detail.Rollback = drivers.CoordinatedRollbackNone
	}
	if detail.Message == "" && detail.Outcome != drivers.CoordinatedOutcomeSucceeded {
		detail.Message = "coordinated action outcome " + detail.Outcome
	}
	return detail
}

func projectReadback(def deviceaction.Definition, observed []drivers.SensorData) []models.ResultReadback {
	if len(observed) == 0 {
		return nil
	}
	wanted := map[string]bool{}
	if def.Setting != nil {
		for _, field := range def.Setting.Fields {
			if strings.TrimSpace(field.ReadbackSensor) != "" {
				wanted[field.ReadbackSensor] = true
			}
		}
	}
	out := make([]models.ResultReadback, 0, len(observed))
	for _, sensor := range observed {
		if sensor.Name == "write_ack" {
			continue
		}
		if len(wanted) > 0 && !wanted[sensor.Name] {
			continue
		}
		if sensor.Name == "" {
			continue
		}
		out = append(out, models.ResultReadback{
			Name: sensor.Name, Value: sensor.Value, Unit: sensor.Unit, StringValue: sensor.StringValue,
		})
	}
	if len(out) == 0 {
		return nil
	}
	return out
}

func snapshotHasReadbackSensors(def deviceaction.Definition, sensors []drivers.SensorData) bool {
	if def.Setting == nil {
		return len(sensors) > 0
	}
	present := make(map[string]int, len(sensors))
	for _, sensor := range sensors {
		if sensor.Name != "write_ack" {
			present[sensor.Name]++
		}
	}
	required := 0
	for _, field := range def.Setting.Fields {
		if strings.TrimSpace(field.ReadbackSensor) == "" {
			continue
		}
		required++
		if present[field.ReadbackSensor] != 1 {
			return false
		}
	}
	return required > 0
}

func parseVerifiedSensors(raw string) ([]drivers.SensorData, bool) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" || !json.Valid([]byte(trimmed)) {
		return nil, false
	}
	var sensors []drivers.SensorData
	if err := json.Unmarshal([]byte(trimmed), &sensors); err != nil || len(sensors) == 0 {
		return nil, false
	}
	return sensors, true
}

func parseBaselineSensors(raw string) ([]drivers.SensorData, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" || !json.Valid([]byte(trimmed)) {
		return nil, fmt.Errorf("coordinated baseline snapshot is missing or invalid")
	}
	var sensors []drivers.SensorData
	if err := json.Unmarshal([]byte(trimmed), &sensors); err != nil || len(sensors) == 0 {
		return nil, fmt.Errorf("coordinated baseline snapshot is missing or invalid")
	}
	return sensors, nil
}

func parseCoordinatedPlan(raw string) (drivers.CoordinatedPlan, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" || !json.Valid([]byte(trimmed)) {
		return drivers.CoordinatedPlan{}, fmt.Errorf("coordinated plan is missing or invalid")
	}
	var plan drivers.CoordinatedPlan
	if err := json.Unmarshal([]byte(trimmed), &plan); err != nil {
		return drivers.CoordinatedPlan{}, fmt.Errorf("coordinated plan is invalid: %w", err)
	}
	return plan, nil
}

func parseCoordinatedSteps(raw string) ([]drivers.CoordinatedWriteStep, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" {
		return nil, nil
	}
	if !json.Valid([]byte(trimmed)) {
		return nil, fmt.Errorf("coordinated rollback plan is invalid")
	}
	var steps []drivers.CoordinatedWriteStep
	if err := json.Unmarshal([]byte(trimmed), &steps); err != nil {
		return nil, fmt.Errorf("coordinated rollback plan is invalid: %w", err)
	}
	return steps, nil
}
