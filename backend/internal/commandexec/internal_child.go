package commandexec

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/models"

	"gorm.io/gorm"
)

// EnqueueInternalChildTx persists one hidden/coordinator-owned child command
// with its own outbox and attempt lifecycle. It is only valid inside a caller
// transaction that follows the channels -> command_* lock order: the channels
// row is locked (re-entrantly when the caller already holds it) before any
// idempotency lookup or insert, so ordinary Service.Create boundary snapshots
// and child outboxes serialize on the same row.
//
// The child uses public idempotency columns derived from (parent, stepKey) so
// the unique (parent_command_id, parent_step_key) index is the final guard
// against duplicate physical steps after a worker crash. Confirmation, user
// audit, idempotency replay and user operation metrics are deliberately
// skipped: only the parent command is user-visible.
func (s *Service) EnqueueInternalChildTx(tx *gorm.DB, parent models.CommandExecution, stepKey, actionID string, actionVersion int, params json.RawMessage, deadline time.Time) (*models.CommandExecution, error) {
	if tx == nil {
		return nil, fmt.Errorf("internal child enqueue requires a transaction")
	}
	if s == nil || s.actions == nil {
		return nil, fmt.Errorf("action registry is unavailable")
	}
	if strings.TrimSpace(parent.CommandID) == "" || parent.IsInternalChild() {
		return nil, fmt.Errorf("internal child requires a parent command")
	}
	stepKey = strings.TrimSpace(stepKey)
	if stepKey == "" || len(stepKey) > 64 {
		return nil, fmt.Errorf("invalid internal child step key")
	}
	if deviceaction.IsPeriphAction(actionID) || parent.ChannelID == 0 || strings.TrimSpace(parent.NodeID) == "" {
		return nil, fmt.Errorf("internal child requires a channel-bound action")
	}
	if deviceaction.IsPeriphAction(parent.ActionID) {
		return nil, fmt.Errorf("coordinated parent must be channel-bound")
	}
	// Lock order: channels row before any command_* read/write.
	if _, err := lockActionChannelTx(tx, parent.NodeID, parent.ChannelID); err != nil {
		return nil, err
	}
	var existing models.CommandExecution
	err := tx.Where("parent_command_id = ? AND parent_step_key = ?", parent.CommandID, stepKey).First(&existing).Error
	if err == nil {
		return &existing, nil
	}
	if !errors.Is(err, gorm.ErrRecordNotFound) {
		return nil, err
	}
	definition, ok := s.actions.Get(parent.DeviceType, actionID)
	if !ok || definition.Version != actionVersion {
		return nil, fmt.Errorf("child action %s version %d is unavailable", actionID, actionVersion)
	}
	if !definition.Enabled || !deviceaction.CurrentEngineAllows(definition) {
		return nil, fmt.Errorf("child action %s is not enabled for execution", actionID)
	}
	if !definition.Internal && actionID != coordinatedReadActionID {
		return nil, fmt.Errorf("child action %s may not be enqueued internally", actionID)
	}
	if definition.ExecutionShape == deviceaction.ExecutionShapeCoordinated {
		return nil, fmt.Errorf("child action %s must not be coordinated", actionID)
	}
	canonical, err := deviceaction.CanonicalizeParams(definition.InputSchema, params)
	if err != nil {
		return nil, fmt.Errorf("%w: %v", ErrInvalidParams, err)
	}
	var edge models.EdgeDevice
	if err := tx.Preload("Node").First(&edge, parent.EdgeDeviceID).Error; err != nil {
		return nil, err
	}
	if edge.NodeID != parent.NodeID || edge.Type != parent.DeviceType ||
		edge.DeviceConfigID != parent.DeviceConfigID || edge.ChannelID != parent.ChannelID {
		return nil, fmt.Errorf("child execution target identity changed")
	}
	// Reuse the transport/scheduling gates so a child can never be admitted on
	// an offline node, a disabled channel, a stale manifest or a capability that
	// cannot execute its bounded plan.
	for _, gate := range evaluateActionGates(s, tx, edge, definition, canonical) {
		if !gate.passed {
			return nil, actionUnavailableError(gate)
		}
	}
	now := s.now()
	if deadline.IsZero() || !deadline.After(now) {
		return nil, fmt.Errorf("child command deadline is not in the future")
	}
	if !parent.DeadlineAt.IsZero() && !deadline.Before(parent.DeadlineAt) {
		return nil, fmt.Errorf("child command deadline must be earlier than the parent deadline")
	}
	commandID, err := newCommandID()
	if err != nil {
		return nil, err
	}
	digest := sha256.Sum256(canonical)
	parentID := parent.CommandID
	child := models.CommandExecution{
		CommandID: commandID, EdgeDeviceID: parent.EdgeDeviceID, NodeID: parent.NodeID,
		DeviceType: parent.DeviceType, DeviceConfigID: parent.DeviceConfigID, ChannelID: parent.ChannelID,
		ManifestID: parent.ManifestID, ActionID: definition.ID, ActionVersion: definition.Version,
		CommandEngineRevision: parent.CommandEngineRevision, ActorUserID: parent.ActorUserID,
		IdempotencyScope: "internal:" + parent.CommandID, IdempotencyKey: stepKey,
		RequestHash: hex.EncodeToString(digest[:]), ParamsJSON: string(canonical),
		Status: StatusQueued, DeadlineAt: deadline, CreatedAt: now,
		ParentCommandID: &parentID, ParentStepKey: stepKey,
	}
	// The child execution and its dispatch outbox are one logical record. A
	// caller transaction may still commit after this function returns an error
	// (coordinators turn enqueue failures into terminal outcomes), and SQLite
	// does not abort a transaction on a failed statement, so a bare sequential
	// INSERT pair could leave a QUEUED hidden child with no outbox. Wrap both
	// inserts in a savepoint/nested transaction so any failure rolls back both
	// while leaving the outer transaction usable and its gates/state intact.
	err = tx.Transaction(func(childTx *gorm.DB) error {
		if err := childTx.Create(&child).Error; err != nil {
			return fmt.Errorf("persist internal child command: %w", err)
		}
		outbox := models.CommandOutbox{CommandID: commandID, EventType: "command.dispatch", PayloadJSON: string(canonical), State: "PENDING", CreatedAt: now}
		if err := childTx.Create(&outbox).Error; err != nil {
			return fmt.Errorf("persist internal child outbox: %w", err)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return &child, nil
}
