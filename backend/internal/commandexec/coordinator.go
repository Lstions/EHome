package commandexec

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"strconv"
	"strings"
	"time"

	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"

	"gorm.io/gorm"
	"gorm.io/gorm/clause"
)

const (
	// coordinatedReadActionID is the public single-step read action reused for
	// baseline/check/final child commands.
	coordinatedReadActionID = "read_eeprom"

	// coordinatedChildDeadlineBudget bounds one child command; the safety
	// margin keeps every child deadline strictly earlier than the parent
	// deadline so no write child can outlive its parent.
	coordinatedChildDeadlineBudget  = 20 * time.Second
	coordinatedDeadlineSafetyMargin = 5 * time.Second

	coordinatorLeaseDuration = 30 * time.Second
	coordinatorPollInterval  = 1 * time.Second
	coordinatorScanLimit     = 32
)

// Coordinated child step keys are deterministic so the unique
// (parent_command_id, parent_step_key) index makes every step idempotent.
const (
	coordinatedBaselineStepKey = "read:baseline"
)

// Coordinator drives the persistent backend state machine for
// coordinated_sequence parent commands. It never holds a database transaction
// while waiting for a child command; every stage advances one short
// transaction and releases its lease.
type Coordinator struct {
	db            *gorm.DB
	service       *Service
	actions       *deviceaction.Registry
	now           func() time.Time
	owner         string
	leaseDuration time.Duration
	pollInterval  time.Duration
}

func NewCoordinator(db *gorm.DB, service *Service, actions *deviceaction.Registry) *Coordinator {
	if actions == nil && service != nil {
		actions = service.actions
	}
	now := func() time.Time { return time.Now().UTC() }
	if service != nil && service.now != nil {
		now = service.now
	}
	return &Coordinator{
		db: db, service: service, actions: actions, now: now,
		owner:         NewDispatcherOwner("coordinator"),
		leaseDuration: coordinatorLeaseDuration, pollInterval: coordinatorPollInterval,
	}
}

// Run ticks ProcessOnce until the context is cancelled.
func (c *Coordinator) Run(ctx context.Context) {
	if c == nil || c.db == nil || c.service == nil || c.actions == nil {
		return
	}
	interval := c.pollInterval
	if interval <= 0 {
		interval = coordinatorPollInterval
	}
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		if _, err := c.ProcessOnce(ctx); err != nil && !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
			logger.Warnf("commandexec: coordinator tick failed: %v", err)
		}
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
	}
}

// ProcessOnce advances at most one actionable transaction. Transactions that
// are merely waiting on a child command or the channel lock release their lease
// and are skipped so other channels/transactions can progress.
func (c *Coordinator) ProcessOnce(ctx context.Context) (bool, error) {
	if c == nil || c.db == nil || c.service == nil || c.actions == nil {
		return false, nil
	}
	now := c.now()
	var ids []string
	if err := c.db.WithContext(ctx).Model(&models.CommandTransaction{}).
		Where("state NOT IN ?", terminalTransactionStates()).
		Where("(lease_owner = '' OR lease_owner IS NULL OR lease_expires_at IS NULL OR lease_expires_at <= ?)", now).
		Order("created_at ASC, command_id ASC").Limit(coordinatorScanLimit).
		Pluck("command_id", &ids).Error; err != nil {
		return false, err
	}
	for _, id := range ids {
		claimed, err := c.claim(ctx, id, c.now())
		if err != nil {
			return false, err
		}
		if !claimed {
			continue
		}
		advanced, err := c.processClaimed(ctx, id)
		if releaseErr := c.releaseLease(ctx, id); releaseErr != nil && err == nil {
			err = releaseErr
		}
		if err != nil {
			return false, err
		}
		if advanced {
			return true, nil
		}
	}
	return false, nil
}

func (c *Coordinator) claim(ctx context.Context, commandID string, now time.Time) (bool, error) {
	claimed := false
	err := c.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
		var row models.CommandTransaction
		if err := tx.Clauses(clause.Locking{Strength: "UPDATE"}).First(&row, "command_id = ?", commandID).Error; err != nil {
			if errors.Is(err, gorm.ErrRecordNotFound) {
				return nil
			}
			return err
		}
		if row.IsTerminal() {
			return nil
		}
		if row.LeaseOwner != "" && row.LeaseExpiresAt != nil && row.LeaseExpiresAt.After(now) {
			return nil
		}
		expires := now.Add(c.leaseDuration)
		result := tx.Model(&models.CommandTransaction{}).
			Where("command_id = ? AND state = ?", commandID, row.State).
			Where("(lease_owner = '' OR lease_owner IS NULL OR lease_expires_at IS NULL OR lease_expires_at <= ?)", now).
			Updates(map[string]interface{}{"lease_owner": c.owner, "lease_expires_at": expires, "updated_at": now})
		if result.Error != nil {
			return result.Error
		}
		if result.RowsAffected == 1 {
			claimed = true
		}
		return nil
	})
	return claimed, err
}

func (c *Coordinator) releaseLease(ctx context.Context, commandID string) error {
	return c.db.WithContext(ctx).Model(&models.CommandTransaction{}).
		Where("command_id = ? AND lease_owner = ?", commandID, c.owner).
		Updates(map[string]interface{}{"lease_owner": "", "lease_expires_at": nil}).Error
}

type stageOutcome struct {
	advanced        bool
	completion      *coordinatedCompletionRequest
	verifyingUpdate *models.CommandExecution
}

func (c *Coordinator) processClaimed(ctx context.Context, commandID string) (bool, error) {
	var snapshot models.CommandTransaction
	if err := c.db.WithContext(ctx).First(&snapshot, "command_id = ?", commandID).Error; err != nil {
		return false, err
	}
	var outcome stageOutcome
	err := c.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
		// Lock order: channels row first, then command_transactions/executions.
		if snapshot.ChannelID != 0 && strings.TrimSpace(snapshot.NodeID) != "" {
			if _, err := lockActionChannelTx(tx, snapshot.NodeID, snapshot.ChannelID); err != nil {
				return err
			}
		}
		var row models.CommandTransaction
		if err := tx.Clauses(clause.Locking{Strength: "UPDATE"}).First(&row, "command_id = ?", commandID).Error; err != nil {
			return err
		}
		if row.IsTerminal() || row.LeaseOwner != c.owner {
			return nil
		}
		now := c.now()
		var parent models.CommandExecution
		if err := tx.First(&parent, "command_id = ?", row.CommandID).Error; err != nil {
			return err
		}
		if IsTerminal(parent.Status) {
			return c.reconcileTerminalTx(tx, &row, parent.Status, now)
		}
		result, err := c.advanceStageTx(tx, &row, parent, now)
		if err != nil {
			return err
		}
		outcome = result
		return nil
	})
	if err != nil {
		return false, err
	}
	advanced := outcome.advanced
	if outcome.verifyingUpdate != nil {
		c.service.publishOperationUpdate(*outcome.verifyingUpdate)
		advanced = true
	}
	if outcome.completion != nil {
		applied, err := c.service.completeCoordinatedInternal(ctx, *outcome.completion)
		if err != nil {
			return advanced, err
		}
		if applied {
			advanced = true
		}
	}
	return advanced, nil
}

// reconcileTerminalTx releases an orphaned lock/state when the parent execution
// was already completed by another path. It never rewrites the parent result or
// emits notifications.
func (c *Coordinator) reconcileTerminalTx(tx *gorm.DB, row *models.CommandTransaction, parentStatus string, now time.Time) error {
	updates := map[string]interface{}{
		"state":                    transactionStateForParentStatus(parentStatus),
		"channel_locked":           false,
		"lease_owner":              "",
		"lease_expires_at":         nil,
		"current_child_command_id": nil,
		"updated_at":               now,
	}
	return tx.Model(&models.CommandTransaction{}).Where("command_id = ?", row.CommandID).Updates(updates).Error
}

func (c *Coordinator) advanceStageTx(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	switch row.State {
	case models.CommandTransactionStateWaitingChannel:
		return c.advanceWaitingChannel(tx, row, parent, now)
	case models.CommandTransactionStateReadBaseline:
		return c.advanceReadBaseline(tx, row, parent, now)
	case models.CommandTransactionStateWriting:
		return c.advanceWriting(tx, row, parent, now)
	case models.CommandTransactionStateInspect:
		return c.advanceInspect(tx, row, parent, now)
	case models.CommandTransactionStateRollback:
		return c.advanceRollback(tx, row, parent, now)
	case models.CommandTransactionStateFinalRead:
		return c.advanceFinalRead(tx, row, parent, now)
	default:
		return stageOutcome{}, fmt.Errorf("unknown command transaction state %q", row.State)
	}
}

func (c *Coordinator) childDeadline(parentDeadline, now time.Time) (time.Time, bool) {
	deadline := now.Add(coordinatedChildDeadlineBudget)
	safe := parentDeadline.Add(-coordinatedDeadlineSafetyMargin)
	if safe.Before(deadline) {
		deadline = safe
	}
	if !deadline.After(now) {
		return time.Time{}, false
	}
	return deadline, true
}

func (c *Coordinator) parentDefinition(parent models.CommandExecution) (deviceaction.Definition, json.RawMessage, error) {
	if c.actions == nil {
		return deviceaction.Definition{}, nil, fmt.Errorf("action registry is unavailable")
	}
	definition, ok := c.actions.Get(parent.DeviceType, parent.ActionID)
	if !ok || definition.Version != parent.ActionVersion {
		return deviceaction.Definition{}, nil, fmt.Errorf("action definition %s version %d is unavailable", parent.ActionID, parent.ActionVersion)
	}
	if definition.ExecutionShape != deviceaction.ExecutionShapeCoordinated {
		return deviceaction.Definition{}, nil, fmt.Errorf("action %s is not a coordinated action", parent.ActionID)
	}
	params, err := deviceaction.CanonicalizeParams(definition.InputSchema, json.RawMessage(parent.ParamsJSON))
	if err != nil {
		return deviceaction.Definition{}, nil, fmt.Errorf("persisted coordinated parameters are invalid: %w", err)
	}
	return definition, params, nil
}

func (c *Coordinator) fieldWriteDefinition(parent models.CommandExecution) (deviceaction.Definition, error) {
	definition, ok := c.actions.Get(parent.DeviceType, drivers.InternalSetBatteryVoltageFieldActionID)
	if !ok || !definition.Internal || definition.ExecutionShape != "bounded_sequence" {
		return deviceaction.Definition{}, fmt.Errorf("hidden single-field write action is unavailable")
	}
	if !definition.Enabled || !deviceaction.CurrentEngineAllows(definition) {
		return deviceaction.Definition{}, fmt.Errorf("hidden single-field write action is not executable")
	}
	return definition, nil
}

func fieldWriteParams(step drivers.CoordinatedWriteStep) (json.RawMessage, error) {
	raw, err := json.Marshal(map[string]interface{}{"field": step.Param, "voltage": step.Value})
	if err != nil {
		return nil, err
	}
	return raw, nil
}

func (c *Coordinator) currentChild(tx *gorm.DB, row *models.CommandTransaction, stepKey string) (*models.CommandExecution, error) {
	var child models.CommandExecution
	err := tx.Where("parent_command_id = ? AND parent_step_key = ?", row.CommandID, stepKey).First(&child).Error
	if err == nil {
		return &child, nil
	}
	if !errors.Is(err, gorm.ErrRecordNotFound) {
		return nil, err
	}
	if row.CurrentChildCommandID != nil && *row.CurrentChildCommandID != "" {
		var fallback models.CommandExecution
		if err := tx.First(&fallback, "command_id = ?", *row.CurrentChildCommandID).Error; err == nil && fallback.ParentCommandID != nil && *fallback.ParentCommandID == row.CommandID {
			return &fallback, nil
		}
	}
	return nil, nil
}

func (c *Coordinator) updateTransaction(tx *gorm.DB, row *models.CommandTransaction, updates map[string]interface{}, now time.Time) error {
	updates["updated_at"] = now
	result := tx.Model(&models.CommandTransaction{}).Where("command_id = ? AND state = ?", row.CommandID, row.State).Updates(updates)
	if result.Error != nil {
		return result.Error
	}
	if result.RowsAffected != 1 {
		return fmt.Errorf("command transaction %s changed concurrently", row.CommandID)
	}
	return nil
}

// --- WAITING_CHANNEL ---

func (c *Coordinator) advanceWaitingChannel(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	if parent.Status != StatusQueued {
		return stageOutcome{}, nil
	}
	// Wait timeout: no lock, no child, no read/write -> FAILED (not UNKNOWN).
	if !parent.DeadlineAt.After(now.Add(coordinatedDeadlineSafetyMargin)) {
		return stageOutcome{completion: waitTimeoutCompletion(row.CommandID)}, nil
	}
	// Condition 1: no other active locked transaction on this channel.
	var lockedOthers int64
	if err := tx.Model(&models.CommandTransaction{}).
		Where("node_id = ? AND channel_id = ? AND command_id <> ? AND channel_locked = ?", row.NodeID, row.ChannelID, row.CommandID, true).
		Where("state NOT IN ?", terminalTransactionStates()).
		Count(&lockedOthers).Error; err != nil {
		return stageOutcome{}, err
	}
	if lockedOthers > 0 {
		return stageOutcome{}, nil
	}
	// Condition 2: no other non-terminal physical command inside the boundary.
	var blocking int64
	if err := tx.Table("command_outboxes AS o").
		Joins("JOIN command_executions AS e ON e.command_id = o.command_id").
		Where("e.node_id = ? AND e.channel_id = ?", row.NodeID, row.ChannelID).
		Where("e.status NOT IN ?", terminalExecutionStatuses()).
		Where("COALESCE(e.parent_command_id, '') <> ?", row.CommandID).
		Where("o.id <= ?", row.QueueBoundaryOutboxID).
		Count(&blocking).Error; err != nil {
		return stageOutcome{}, err
	}
	if blocking > 0 {
		return stageOutcome{}, nil
	}
	// Condition 3: earliest active orchestrated transaction on the channel.
	var earliest models.CommandTransaction
	err := tx.Model(&models.CommandTransaction{}).Select("command_id").
		Where("node_id = ? AND channel_id = ? AND state NOT IN ?", row.NodeID, row.ChannelID, terminalTransactionStates()).
		Order("created_at ASC, command_id ASC").Take(&earliest).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return stageOutcome{}, nil
	}
	if err != nil {
		return stageOutcome{}, err
	}
	if earliest.CommandID != row.CommandID {
		return stageOutcome{}, nil
	}
	if _, _, err := c.parentDefinition(parent); err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdictForParent(c.actions, parent, drivers.CoordinatedOutcomeFailed, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	readDef, ok := c.actions.Get(parent.DeviceType, coordinatedReadActionID)
	if !ok {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdictForParent(c.actions, parent, drivers.CoordinatedOutcomeFailed, "baseline read action read_eeprom is unavailable", nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	childDeadline, okDeadline := c.childDeadline(parent.DeadlineAt, now)
	if !okDeadline {
		return stageOutcome{completion: waitTimeoutCompletion(row.CommandID)}, nil
	}
	child, err := c.service.EnqueueInternalChildTx(tx, parent, coordinatedBaselineStepKey, coordinatedReadActionID, readDef.Version, json.RawMessage(`{}`), childDeadline)
	if err != nil {
		message := "baseline read child enqueue failed: " + err.Error()
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdictForParent(c.actions, parent, drivers.CoordinatedOutcomeFailed, message, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	result := tx.Model(&models.CommandExecution{}).Where("command_id = ? AND status = ?", parent.CommandID, StatusQueued).Update("status", StatusVerifying)
	if result.Error != nil {
		return stageOutcome{}, result.Error
	}
	if result.RowsAffected != 1 {
		return stageOutcome{}, fmt.Errorf("parent execution %s is no longer queued", parent.CommandID)
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{
		"state":                    models.CommandTransactionStateReadBaseline,
		"channel_locked":           true,
		"current_child_command_id": child.CommandID,
		"baseline_json":            "[]",
		"plan_json":                "{}",
		"rollback_json":            "[]",
		"forward_index":            0,
		"rollback_index":           0,
		"inspect_index":            0,
		"final_index":              0,
	}, now); err != nil {
		return stageOutcome{}, err
	}
	updatedParent := parent
	updatedParent.Status = StatusVerifying
	return stageOutcome{advanced: true, verifyingUpdate: &updatedParent}, nil
}

// --- READ_BASELINE ---

func (c *Coordinator) advanceReadBaseline(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	child, err := c.currentChild(tx, row, coordinatedBaselineStepKey)
	if err != nil {
		return stageOutcome{}, err
	}
	if child == nil {
		return stageOutcome{}, fmt.Errorf("baseline child command is missing")
	}
	if !IsTerminal(child.Status) {
		return stageOutcome{}, nil
	}
	definition, params, defErr := c.parentDefinition(parent)
	switch child.Status {
	case StatusFailed, StatusCancelled:
		message := "baseline read failed: " + childFailureCause(tx, child)
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, message, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	case StatusUnknown:
		message := "baseline read result unknown: " + childFailureCause(tx, child)
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, message, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	baseline, ok := parseVerifiedSensors(child.VerifiedResultJSON)
	if !ok || !snapshotHasReadbackSensors(definition, baseline) {
		message := "baseline read returned no usable snapshot"
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, message, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	if defErr != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, defErr.Error(), baseline, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	plan, err := definition.CompileCoordinatedPlan(params, baseline)
	if err != nil {
		message := "coordinated plan validation failed: " + err.Error()
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, message, baseline, drivers.CoordinatedFieldNotApplied), nil)}, nil
	}
	baselineJSON, err := json.Marshal(baseline)
	if err != nil {
		return stageOutcome{}, err
	}
	planJSON, err := json.Marshal(plan)
	if err != nil {
		return stageOutcome{}, err
	}
	baseUpdates := map[string]interface{}{"baseline_json": string(baselineJSON), "plan_json": string(planJSON), "rollback_json": "[]"}
	if len(plan.Forward) == 0 {
		// No field changed: the fresh baseline read is the final confirmation.
		if err := c.updateTransaction(tx, row, baseUpdates, now); err != nil {
			return stageOutcome{}, err
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, baseline, plan, drivers.CoordinatedExecutionState{})
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeFailed, "evaluate coordinated result failed: "+evalErr.Error(), baseline, drivers.CoordinatedFieldNotApplied)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, baseline)}, nil
	}
	writeDef, err := c.fieldWriteDefinition(parent)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, err.Error(), baseline, drivers.CoordinatedFieldNotApplied), nil)}, nil
	}
	deadline, ok := c.childDeadline(parent.DeadlineAt, now)
	if !ok {
		if err := c.updateTransaction(tx, row, baseUpdates, now); err != nil {
			return stageOutcome{}, err
		}
		message := "deadline budget exhausted before any write"
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, message, baseline, drivers.CoordinatedFieldNotApplied), nil)}, nil
	}
	step := plan.Forward[0]
	stepParams, err := fieldWriteParams(step)
	if err != nil {
		return stageOutcome{}, err
	}
	writeChild, err := c.service.EnqueueInternalChildTx(tx, parent, "write:1", drivers.InternalSetBatteryVoltageFieldActionID, writeDef.Version, stepParams, deadline)
	if err != nil {
		if err := c.updateTransaction(tx, row, baseUpdates, now); err != nil {
			return stageOutcome{}, err
		}
		message := "write child enqueue failed before any physical write: " + err.Error()
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeFailed, message, baseline, drivers.CoordinatedFieldNotApplied), nil)}, nil
	}
	updates := map[string]interface{}{}
	for key, value := range baseUpdates {
		updates[key] = value
	}
	updates["state"] = models.CommandTransactionStateWriting
	updates["forward_index"] = 1
	updates["current_child_command_id"] = writeChild.CommandID
	if err := c.updateTransaction(tx, row, updates, now); err != nil {
		return stageOutcome{}, err
	}
	return stageOutcome{advanced: true}, nil
}

// --- WRITING ---

func (c *Coordinator) advanceWriting(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	definition, params, err := c.parentDefinition(parent)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(deviceaction.Definition{}, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	plan, err := parseCoordinatedPlan(row.PlanJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	baseline, err := parseBaselineSensors(row.BaselineJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	if row.ForwardIndex < 1 || row.ForwardIndex > len(plan.Forward) {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, "coordinated forward index is invalid", nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	stepKey := fmt.Sprintf("write:%d", row.ForwardIndex)
	child, err := c.currentChild(tx, row, stepKey)
	if err != nil {
		return stageOutcome{}, err
	}
	if child == nil {
		return stageOutcome{}, fmt.Errorf("write child %s is missing", stepKey)
	}
	if !IsTerminal(child.Status) {
		return stageOutcome{}, nil
	}
	param := plan.Forward[row.ForwardIndex-1].Param
	if child.Status == StatusSucceeded {
		if row.ForwardIndex < len(plan.Forward) {
			return c.enqueueNextWrite(tx, row, parent, definition, params, plan, baseline, child, now)
		}
		return c.finishForwardWrites(tx, row, parent, definition, params, plan, baseline, child, now)
	}
	// A forward write child reached FAILED/UNKNOWN/CANCELLED: stop forward writes,
	// record the cause and obtain a fresh read after the last write attempt.
	cause := fmt.Sprintf("write %s failed (%s): %s", param, strings.ToLower(child.Status), childFailureCause(tx, child))
	deadline, ok := c.childDeadline(parent.DeadlineAt, now)
	if !ok {
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, cause, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	readDef, ok := c.actions.Get(parent.DeviceType, coordinatedReadActionID)
	if !ok {
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, cause, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	inspectIndex := row.InspectIndex + 1
	inspectKey := fmt.Sprintf("inspect:%d", inspectIndex)
	inspectChild, err := c.service.EnqueueInternalChildTx(tx, parent, inspectKey, coordinatedReadActionID, readDef.Version, json.RawMessage(`{}`), deadline)
	if err != nil {
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, cause, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{
		"state":                    models.CommandTransactionStateInspect,
		"inspect_index":            inspectIndex,
		"current_child_command_id": inspectChild.CommandID,
		"failure_stage":            models.CommandTransactionStateWriting,
		"failure_message":          cause,
	}, now); err != nil {
		return stageOutcome{}, err
	}
	return stageOutcome{advanced: true}, nil
}

func (c *Coordinator) enqueueNextWrite(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, definition deviceaction.Definition, params json.RawMessage, plan drivers.CoordinatedPlan, baseline []drivers.SensorData, current *models.CommandExecution, now time.Time) (stageOutcome, error) {
	writeDef, err := c.fieldWriteDefinition(parent)
	if err != nil {
		return c.completeWithoutNextWrite(tx, row, parent, definition, params, plan, baseline, current, err.Error(), now)
	}
	deadline, ok := c.childDeadline(parent.DeadlineAt, now)
	if !ok {
		cause := "deadline budget exhausted before all managed fields were written"
		return c.completeWithoutNextWrite(tx, row, parent, definition, params, plan, baseline, current, cause, now)
	}
	nextIndex := row.ForwardIndex + 1
	stepParams, err := fieldWriteParams(plan.Forward[nextIndex-1])
	if err != nil {
		return stageOutcome{}, err
	}
	child, err := c.service.EnqueueInternalChildTx(tx, parent, fmt.Sprintf("write:%d", nextIndex), drivers.InternalSetBatteryVoltageFieldActionID, writeDef.Version, stepParams, deadline)
	if err != nil {
		cause := "next write child enqueue failed: " + err.Error()
		return c.completeWithoutNextWrite(tx, row, parent, definition, params, plan, baseline, current, cause, now)
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{"forward_index": nextIndex, "current_child_command_id": child.CommandID}, now); err != nil {
		return stageOutcome{}, err
	}
	return stageOutcome{advanced: true}, nil
}

// completeWithoutNextWrite finalizes a partially written forward sequence when
// no further child can be enqueued. The last successful snapshot (when usable)
// is the freshest read after the last physical write.
func (c *Coordinator) completeWithoutNextWrite(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, definition deviceaction.Definition, params json.RawMessage, plan drivers.CoordinatedPlan, baseline []drivers.SensorData, current *models.CommandExecution, cause string, now time.Time) (stageOutcome, error) {
	var observed []drivers.SensorData
	if current != nil && current.Status == StatusSucceeded {
		if sensors, ok := parseVerifiedSensors(current.VerifiedResultJSON); ok && snapshotHasReadbackSensors(definition, sensors) {
			observed = sensors
		}
	}
	state, stateErr := c.deriveState(tx, row, plan, cause)
	if stateErr != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{"failure_stage": models.CommandTransactionStateWriting, "failure_message": cause}, now); err != nil {
		return stageOutcome{}, err
	}
	verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
	if evalErr != nil {
		outcome := drivers.CoordinatedOutcomeUnknown
		fieldOutcome := drivers.CoordinatedFieldUnknown
		if len(state.ForwardAttempted) == 0 {
			outcome = drivers.CoordinatedOutcomeFailed
			fieldOutcome = drivers.CoordinatedFieldNotApplied
		}
		verdict = manualVerdict(definition, outcome, joinCause(cause, evalErr.Error()), observed, fieldOutcome)
	}
	return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
}

func (c *Coordinator) finishForwardWrites(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, definition deviceaction.Definition, params json.RawMessage, plan drivers.CoordinatedPlan, baseline []drivers.SensorData, last *models.CommandExecution, now time.Time) (stageOutcome, error) {
	snapshot, okSnap := parseVerifiedSensors(last.VerifiedResultJSON)
	if okSnap && !snapshotHasReadbackSensors(definition, snapshot) {
		okSnap = false
	}
	if !okSnap {
		// All writes ACKed but the final snapshot is missing/unusable: issue a
		// fresh inspect read. Without budget we cannot judge the final state.
		deadline, ok := c.childDeadline(parent.DeadlineAt, now)
		if !ok {
			return c.completeUnknownWithoutRead(tx, row, parent, definition, params, plan, baseline, "final write snapshot is unusable and deadline budget is exhausted", now)
		}
		readDef, ok := c.actions.Get(parent.DeviceType, coordinatedReadActionID)
		if !ok {
			return c.completeUnknownWithoutRead(tx, row, parent, definition, params, plan, baseline, "inspect read action read_eeprom is unavailable", now)
		}
		inspectIndex := row.InspectIndex + 1
		inspectChild, err := c.service.EnqueueInternalChildTx(tx, parent, fmt.Sprintf("inspect:%d", inspectIndex), coordinatedReadActionID, readDef.Version, json.RawMessage(`{}`), deadline)
		if err != nil {
			return c.completeUnknownWithoutRead(tx, row, parent, definition, params, plan, baseline, "inspect read child enqueue failed: "+err.Error(), now)
		}
		if err := c.updateTransaction(tx, row, map[string]interface{}{"state": models.CommandTransactionStateInspect, "inspect_index": inspectIndex, "current_child_command_id": inspectChild.CommandID}, now); err != nil {
			return stageOutcome{}, err
		}
		return stageOutcome{advanced: true}, nil
	}
	state, err := c.deriveState(tx, row, plan, strings.TrimSpace(row.FailureMessage))
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), snapshot, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, snapshot, plan, state)
	if evalErr != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, evalErr.Error(), snapshot, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	if verdict.Outcome == drivers.CoordinatedOutcomeSucceeded {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, snapshot)}, nil
	}
	steps, err := definition.RollbackCoordinatedPlan(params, plan, state.ForwardAttempted, snapshot)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), snapshot, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	if len(steps) == 0 {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	failureCause := "final readback did not match target"
	return c.startRollback(tx, row, parent, definition, params, plan, baseline, snapshot, steps, failureCause, now)
}

func (c *Coordinator) completeUnknownWithoutRead(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, definition deviceaction.Definition, params json.RawMessage, plan drivers.CoordinatedPlan, baseline []drivers.SensorData, cause string, now time.Time) (stageOutcome, error) {
	state, err := c.deriveState(tx, row, plan, cause)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, err.Error()), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{"failure_stage": row.State, "failure_message": cause}, now); err != nil {
		return stageOutcome{}, err
	}
	verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
	if evalErr != nil {
		verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
	}
	return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
}

// startRollback creates the first compensation child and moves the transaction
// to ROLLBACK. When no child can be created (budget/action/enqueue failure) the
// freshest available snapshot classifies the current partial device state.
func (c *Coordinator) startRollback(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, definition deviceaction.Definition, params json.RawMessage, plan drivers.CoordinatedPlan, baseline, observed []drivers.SensorData, steps []drivers.CoordinatedWriteStep, failureCause string, now time.Time) (stageOutcome, error) {
	finishWithoutCompensation := func(cause string) (stageOutcome, error) {
		combined := joinCause(failureCause, cause)
		state, stateErr := c.deriveState(tx, row, plan, combined)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(combined, stateErr.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		if err := c.updateTransaction(tx, row, map[string]interface{}{"failure_stage": models.CommandTransactionStateWriting, "failure_message": combined}, now); err != nil {
			return stageOutcome{}, err
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
		if evalErr != nil {
			outcome := drivers.CoordinatedOutcomeUnknown
			fieldOutcome := drivers.CoordinatedFieldUnknown
			if len(state.ForwardAttempted) == 0 {
				outcome = drivers.CoordinatedOutcomeFailed
				fieldOutcome = drivers.CoordinatedFieldNotApplied
			}
			verdict = manualVerdict(definition, outcome, joinCause(combined, evalErr.Error()), observed, fieldOutcome)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	deadline, ok := c.childDeadline(parent.DeadlineAt, now)
	if !ok {
		return finishWithoutCompensation("deadline budget exhausted before compensation")
	}
	writeDef, err := c.fieldWriteDefinition(parent)
	if err != nil {
		return finishWithoutCompensation(err.Error())
	}
	stepParams, err := fieldWriteParams(steps[0])
	if err != nil {
		return stageOutcome{}, err
	}
	child, err := c.service.EnqueueInternalChildTx(tx, parent, "rollback:1", drivers.InternalSetBatteryVoltageFieldActionID, writeDef.Version, stepParams, deadline)
	if err != nil {
		return finishWithoutCompensation("rollback child enqueue failed: " + err.Error())
	}
	stepsJSON, err := json.Marshal(steps)
	if err != nil {
		return stageOutcome{}, err
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{
		"state":                    models.CommandTransactionStateRollback,
		"rollback_index":           1,
		"rollback_json":            string(stepsJSON),
		"current_child_command_id": child.CommandID,
		"failure_stage":            models.CommandTransactionStateWriting,
		"failure_message":          failureCause,
	}, now); err != nil {
		return stageOutcome{}, err
	}
	return stageOutcome{advanced: true}, nil
}

// --- INSPECT ---

func (c *Coordinator) advanceInspect(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	definition, params, err := c.parentDefinition(parent)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(deviceaction.Definition{}, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	plan, err := parseCoordinatedPlan(row.PlanJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	baseline, err := parseBaselineSensors(row.BaselineJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	inspectIndex := row.InspectIndex
	if inspectIndex < 1 {
		inspectIndex = 1
	}
	child, err := c.currentChild(tx, row, fmt.Sprintf("inspect:%d", inspectIndex))
	if err != nil {
		return stageOutcome{}, err
	}
	if child == nil {
		return stageOutcome{}, fmt.Errorf("inspect child command is missing")
	}
	if !IsTerminal(child.Status) {
		return stageOutcome{}, nil
	}
	baseCause := strings.TrimSpace(row.FailureMessage)
	if child.Status != StatusSucceeded {
		cause := joinCause(baseCause, fmt.Sprintf("inspection read %s: %s", strings.ToLower(child.Status), childFailureCause(tx, child)))
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	observed, okSnap := parseVerifiedSensors(child.VerifiedResultJSON)
	if !okSnap || !snapshotHasReadbackSensors(definition, observed) {
		cause := joinCause(baseCause, "inspection read returned no usable snapshot")
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	state, err := c.deriveState(tx, row, plan, baseCause)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
	if evalErr == nil && verdict.Outcome == drivers.CoordinatedOutcomeSucceeded {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, observed)}, nil
	}
	steps, rollbackErr := definition.RollbackCoordinatedPlan(params, plan, state.ForwardAttempted, observed)
	if rollbackErr != nil {
		outcome := drivers.CoordinatedOutcomeUnknown
		fieldOutcome := drivers.CoordinatedFieldUnknown
		if len(state.ForwardAttempted) == 0 {
			outcome = drivers.CoordinatedOutcomeFailed
			fieldOutcome = drivers.CoordinatedFieldNotApplied
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, outcome, rollbackErr.Error(), observed, fieldOutcome), nil)}, nil
	}
	if len(steps) > 0 {
		deadline, ok := c.childDeadline(parent.DeadlineAt, now)
		if !ok {
			if evalErr != nil {
				return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(baseCause, evalErr.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
			}
			return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
		}
		writeDef, err := c.fieldWriteDefinition(parent)
		if err != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(baseCause, err.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		stepParams, err := fieldWriteParams(steps[0])
		if err != nil {
			return stageOutcome{}, err
		}
		child2, err := c.service.EnqueueInternalChildTx(tx, parent, "rollback:1", drivers.InternalSetBatteryVoltageFieldActionID, writeDef.Version, stepParams, deadline)
		if err != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(baseCause, "rollback child enqueue failed: "+err.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		stepsJSON, err := json.Marshal(steps)
		if err != nil {
			return stageOutcome{}, err
		}
		failureCause := baseCause
		if failureCause == "" {
			failureCause = "final readback did not match target"
		}
		if err := c.updateTransaction(tx, row, map[string]interface{}{
			"state":                    models.CommandTransactionStateRollback,
			"rollback_index":           1,
			"rollback_json":            string(stepsJSON),
			"current_child_command_id": child2.CommandID,
			"failure_stage":            models.CommandTransactionStateWriting,
			"failure_message":          failureCause,
		}, now); err != nil {
			return stageOutcome{}, err
		}
		return stageOutcome{advanced: true}, nil
	}
	if evalErr != nil {
		outcome := drivers.CoordinatedOutcomeUnknown
		fieldOutcome := drivers.CoordinatedFieldUnknown
		if len(state.ForwardAttempted) == 0 {
			outcome = drivers.CoordinatedOutcomeFailed
			fieldOutcome = drivers.CoordinatedFieldNotApplied
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, outcome, evalErr.Error(), observed, fieldOutcome), nil)}, nil
	}
	return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
}

// --- ROLLBACK ---

func (c *Coordinator) advanceRollback(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	definition, params, err := c.parentDefinition(parent)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(deviceaction.Definition{}, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	plan, err := parseCoordinatedPlan(row.PlanJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	baseline, err := parseBaselineSensors(row.BaselineJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	steps, err := parseCoordinatedSteps(row.RollbackJSON)
	if err != nil || len(steps) == 0 || row.RollbackIndex < 1 || row.RollbackIndex > len(steps) {
		message := "coordinated rollback plan is missing or invalid"
		if err != nil {
			message = err.Error()
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, message, nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	child, err := c.currentChild(tx, row, fmt.Sprintf("rollback:%d", row.RollbackIndex))
	if err != nil {
		return stageOutcome{}, err
	}
	if child == nil {
		return stageOutcome{}, fmt.Errorf("rollback child command is missing")
	}
	if !IsTerminal(child.Status) {
		return stageOutcome{}, nil
	}
	cause := joinCause(strings.TrimSpace(row.FailureMessage), c.rollbackFailureSummary(tx, row, steps))
	if row.RollbackIndex < len(steps) {
		// Best effort: continue with the remaining compensation fields even when
		// this one failed. If the budget is exhausted, classify with the latest
		// usable snapshot (or UNKNOWN when none is available).
		deadline, ok := c.childDeadline(parent.DeadlineAt, now)
		if !ok {
			observed := c.usableSnapshot(definition, child)
			state, stateErr := c.deriveState(tx, row, plan, cause)
			if stateErr != nil {
				return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
			}
			verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
			if evalErr != nil {
				verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), observed, drivers.CoordinatedFieldUnknown)
			}
			return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
		}
		writeDef, err := c.fieldWriteDefinition(parent)
		if err != nil {
			observed := c.usableSnapshot(definition, child)
			state, stateErr := c.deriveState(tx, row, plan, joinCause(cause, err.Error()))
			if stateErr != nil {
				return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, err.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
			}
			verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
			if evalErr != nil {
				verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), observed, drivers.CoordinatedFieldUnknown)
			}
			return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
		}
		nextIndex := row.RollbackIndex + 1
		stepParams, err := fieldWriteParams(steps[nextIndex-1])
		if err != nil {
			return stageOutcome{}, err
		}
		nextChild, err := c.service.EnqueueInternalChildTx(tx, parent, fmt.Sprintf("rollback:%d", nextIndex), drivers.InternalSetBatteryVoltageFieldActionID, writeDef.Version, stepParams, deadline)
		if err != nil {
			observed := c.usableSnapshot(definition, child)
			state, stateErr := c.deriveState(tx, row, plan, joinCause(cause, err.Error()))
			if stateErr != nil {
				return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, err.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
			}
			verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
			if evalErr != nil {
				verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), observed, drivers.CoordinatedFieldUnknown)
			}
			return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
		}
		if err := c.updateTransaction(tx, row, map[string]interface{}{"rollback_index": nextIndex, "current_child_command_id": nextChild.CommandID}, now); err != nil {
			return stageOutcome{}, err
		}
		return stageOutcome{advanced: true}, nil
	}
	// All compensation children attempted: F1 comes from the last successful
	// compensation snapshot when usable; otherwise a final fresh read is needed.
	if child.Status == StatusSucceeded {
		if observed, ok := parseVerifiedSensors(child.VerifiedResultJSON); ok && snapshotHasReadbackSensors(definition, observed) {
			state, stateErr := c.deriveState(tx, row, plan, cause)
			if stateErr != nil {
				return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
			}
			verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
			if evalErr != nil {
				verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), observed, drivers.CoordinatedFieldUnknown)
			}
			return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
		}
	}
	deadline, ok := c.childDeadline(parent.DeadlineAt, now)
	if !ok {
		return c.completeUnknownWithoutRead(tx, row, parent, definition, params, plan, baseline, joinCause(cause, "deadline budget exhausted before final read"), now)
	}
	readDef, ok := c.actions.Get(parent.DeviceType, coordinatedReadActionID)
	if !ok {
		return c.completeUnknownWithoutRead(tx, row, parent, definition, params, plan, baseline, joinCause(cause, "final read action read_eeprom is unavailable"), now)
	}
	finalIndex := row.FinalIndex + 1
	finalChild, err := c.service.EnqueueInternalChildTx(tx, parent, fmt.Sprintf("final:%d", finalIndex), coordinatedReadActionID, readDef.Version, json.RawMessage(`{}`), deadline)
	if err != nil {
		return c.completeUnknownWithoutRead(tx, row, parent, definition, params, plan, baseline, joinCause(cause, "final read child enqueue failed: "+err.Error()), now)
	}
	if err := c.updateTransaction(tx, row, map[string]interface{}{"state": models.CommandTransactionStateFinalRead, "final_index": finalIndex, "current_child_command_id": finalChild.CommandID}, now); err != nil {
		return stageOutcome{}, err
	}
	return stageOutcome{advanced: true}, nil
}

// --- FINAL_READ ---

func (c *Coordinator) advanceFinalRead(tx *gorm.DB, row *models.CommandTransaction, parent models.CommandExecution, now time.Time) (stageOutcome, error) {
	definition, params, err := c.parentDefinition(parent)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(deviceaction.Definition{}, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	plan, err := parseCoordinatedPlan(row.PlanJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	baseline, err := parseBaselineSensors(row.BaselineJSON)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	steps, _ := parseCoordinatedSteps(row.RollbackJSON)
	finalIndex := row.FinalIndex
	if finalIndex < 1 {
		finalIndex = 1
	}
	child, err := c.currentChild(tx, row, fmt.Sprintf("final:%d", finalIndex))
	if err != nil {
		return stageOutcome{}, err
	}
	if child == nil {
		return stageOutcome{}, fmt.Errorf("final read child command is missing")
	}
	if !IsTerminal(child.Status) {
		return stageOutcome{}, nil
	}
	baseCause := joinCause(strings.TrimSpace(row.FailureMessage), c.rollbackFailureSummary(tx, row, steps))
	if child.Status != StatusSucceeded {
		cause := joinCause(baseCause, fmt.Sprintf("final read %s: %s", strings.ToLower(child.Status), childFailureCause(tx, child)))
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	observed, okSnap := parseVerifiedSensors(child.VerifiedResultJSON)
	if !okSnap || !snapshotHasReadbackSensors(definition, observed) {
		cause := joinCause(baseCause, "final read returned no usable snapshot")
		state, stateErr := c.deriveState(tx, row, plan, cause)
		if stateErr != nil {
			return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, stateErr.Error()), nil, drivers.CoordinatedFieldUnknown), nil)}, nil
		}
		verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, nil, plan, state)
		if evalErr != nil {
			verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, joinCause(cause, evalErr.Error()), nil, drivers.CoordinatedFieldUnknown)
		}
		return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
	}
	state, err := c.deriveState(tx, row, plan, baseCause)
	if err != nil {
		return stageOutcome{completion: completionWithVerdict(row.CommandID, manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, err.Error(), observed, drivers.CoordinatedFieldUnknown), nil)}, nil
	}
	verdict, evalErr := definition.EvaluateCoordinatedResult(params, baseline, observed, plan, state)
	if evalErr != nil {
		verdict = manualVerdict(definition, drivers.CoordinatedOutcomeUnknown, evalErr.Error(), observed, drivers.CoordinatedFieldUnknown)
	}
	return stageOutcome{completion: completionWithVerdict(row.CommandID, verdict, nil)}, nil
}

// --- state derivation and helpers ---

func (c *Coordinator) deriveState(tx *gorm.DB, row *models.CommandTransaction, plan drivers.CoordinatedPlan, failureCause string) (drivers.CoordinatedExecutionState, error) {
	state := drivers.CoordinatedExecutionState{FailureCause: failureCause}
	var children []models.CommandExecution
	if err := tx.Where("parent_command_id = ?", row.CommandID).Order("created_at ASC, command_id ASC").Find(&children).Error; err != nil {
		return state, err
	}
	childIDs := make([]string, 0, len(children))
	for i := range children {
		childIDs = append(childIDs, children[i].CommandID)
	}
	published := map[string]bool{}
	if len(childIDs) > 0 {
		var attemptIDs []string
		if err := tx.Model(&models.CommandAttempt{}).Where("command_id IN ? AND published_at IS NOT NULL", childIDs).Pluck("command_id", &attemptIDs).Error; err != nil {
			return state, err
		}
		for _, id := range attemptIDs {
			published[id] = true
		}
	}
	rollbackSteps, _ := parseCoordinatedSteps(row.RollbackJSON)
	for i := range children {
		child := &children[i]
		switch {
		case strings.HasPrefix(child.ParentStepKey, "write:"):
			index := parseStepIndex(child.ParentStepKey, "write:")
			if index < 1 || index > len(plan.Forward) {
				continue
			}
			param := plan.Forward[index-1].Param
			if published[child.CommandID] {
				state.ForwardAttempted = appendUniqueString(state.ForwardAttempted, param)
			}
			if child.Status == StatusSucceeded {
				state.ForwardSucceeded = appendUniqueString(state.ForwardSucceeded, param)
			}
			if IsTerminal(child.Status) && child.Status != StatusSucceeded {
				state.ForwardFailed = appendUniqueString(state.ForwardFailed, param)
			}
		case strings.HasPrefix(child.ParentStepKey, "rollback:"):
			index := parseStepIndex(child.ParentStepKey, "rollback:")
			if index < 1 || index > len(rollbackSteps) {
				continue
			}
			param := rollbackSteps[index-1].Param
			if published[child.CommandID] {
				state.RollbackAttempted = appendUniqueString(state.RollbackAttempted, param)
			}
			if child.Status == StatusSucceeded {
				state.RollbackSucceeded = appendUniqueString(state.RollbackSucceeded, param)
			}
		}
	}
	state.Compensation = len(state.RollbackAttempted) > 0
	return state, nil
}

func (c *Coordinator) usableSnapshot(definition deviceaction.Definition, child *models.CommandExecution) []drivers.SensorData {
	if child == nil || child.Status != StatusSucceeded {
		return nil
	}
	sensors, ok := parseVerifiedSensors(child.VerifiedResultJSON)
	if !ok || !snapshotHasReadbackSensors(definition, sensors) {
		return nil
	}
	return sensors
}

func (c *Coordinator) rollbackFailureSummary(tx *gorm.DB, row *models.CommandTransaction, steps []drivers.CoordinatedWriteStep) string {
	if len(steps) == 0 {
		return ""
	}
	var children []models.CommandExecution
	if err := tx.Where("parent_command_id = ? AND parent_step_key LIKE ?", row.CommandID, "rollback:%").Order("created_at ASC, command_id ASC").Find(&children).Error; err != nil {
		return ""
	}
	parts := make([]string, 0)
	for i := range children {
		child := &children[i]
		if child.Status == StatusSucceeded || !IsTerminal(child.Status) {
			continue
		}
		index := parseStepIndex(child.ParentStepKey, "rollback:")
		param := "unknown"
		if index >= 1 && index <= len(steps) {
			param = steps[index-1].Param
		}
		parts = append(parts, fmt.Sprintf("rollback %s %s", param, strings.ToLower(child.Status)))
	}
	return strings.Join(parts, ", ")
}

func childFailureCause(tx *gorm.DB, child *models.CommandExecution) string {
	var inbox models.CommandInbox
	err := tx.Where("command_id = ? AND event_type IN ?", child.CommandID, []string{"final_failed", "unknown"}).Order("received_at DESC").First(&inbox).Error
	if err == nil {
		var payload map[string]interface{}
		if json.Unmarshal([]byte(inbox.PayloadJSON), &payload) == nil {
			for _, key := range []string{"verify_error", "node_error", "side_effect_error"} {
				if value, ok := payload[key].(string); ok && strings.TrimSpace(value) != "" {
					return strings.TrimSpace(value)
				}
			}
		}
	}
	if strings.TrimSpace(child.FinalReason) != "" {
		return strings.TrimSpace(child.FinalReason)
	}
	return child.Status
}

func parseStepIndex(stepKey, prefix string) int {
	if !strings.HasPrefix(stepKey, prefix) {
		return 0
	}
	n, err := strconv.Atoi(strings.TrimPrefix(stepKey, prefix))
	if err != nil || n <= 0 {
		return 0
	}
	return n
}

func appendUniqueString(values []string, value string) []string {
	for _, existing := range values {
		if existing == value {
			return values
		}
	}
	return append(values, value)
}

func joinCause(base, extra string) string {
	base = strings.TrimSpace(base)
	extra = strings.TrimSpace(extra)
	switch {
	case base == "":
		return extra
	case extra == "":
		return base
	default:
		return base + "; " + extra
	}
}

func completionWithVerdict(parentCommandID string, verdict drivers.CoordinatedVerdict, verified []drivers.SensorData) *coordinatedCompletionRequest {
	return &coordinatedCompletionRequest{ParentCommandID: parentCommandID, Verdict: verdict, Verified: verified}
}

func waitTimeoutCompletion(parentCommandID string) *coordinatedCompletionRequest {
	return &coordinatedCompletionRequest{
		ParentCommandID: parentCommandID,
		Verdict: drivers.CoordinatedVerdict{
			Outcome:  drivers.CoordinatedOutcomeFailed,
			Fields:   []drivers.CoordinatedFieldOutcome{},
			Rollback: drivers.CoordinatedRollbackNone,
			Message:  "等待通道超时，未执行任何读写",
		},
		FinalReason: "deadline expired before dispatch",
	}
}

func actionFieldParams(definition deviceaction.Definition) []string {
	if definition.Setting != nil && len(definition.Setting.Fields) > 0 {
		params := make([]string, 0, len(definition.Setting.Fields))
		for _, field := range definition.Setting.Fields {
			if strings.TrimSpace(field.Param) != "" {
				params = append(params, field.Param)
			}
		}
		if len(params) > 0 {
			return params
		}
	}
	params := make([]string, 0, len(definition.InputSchema.Properties))
	for name := range definition.InputSchema.Properties {
		params = append(params, name)
	}
	sort.Strings(params)
	return params
}

func manualVerdict(definition deviceaction.Definition, outcome, message string, observed []drivers.SensorData, fieldOutcome string) drivers.CoordinatedVerdict {
	verdict := drivers.CoordinatedVerdict{
		Outcome: outcome, Rollback: drivers.CoordinatedRollbackNone, Message: message,
		Observed: observed, Fields: []drivers.CoordinatedFieldOutcome{},
	}
	for _, param := range actionFieldParams(definition) {
		verdict.Fields = append(verdict.Fields, drivers.CoordinatedFieldOutcome{Param: param, Outcome: fieldOutcome})
	}
	return verdict
}

func manualVerdictForParent(actions *deviceaction.Registry, parent models.CommandExecution, outcome, message string, observed []drivers.SensorData, fieldOutcome string) drivers.CoordinatedVerdict {
	var definition deviceaction.Definition
	if actions != nil {
		if def, ok := actions.Get(parent.DeviceType, parent.ActionID); ok {
			definition = def
		}
	}
	return manualVerdict(definition, outcome, message, observed, fieldOutcome)
}

var _ = clause.Locking{}
