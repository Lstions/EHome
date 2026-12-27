package commandexec

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"strings"
	"time"
	"unicode/utf8"

	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/metrics"

	"gorm.io/gorm"
	"gorm.io/gorm/clause"
)

type InboxEvent struct {
	EventID, CommandID, EventType, BootID string
	AttemptNo                             uint32
	Payload                               interface{}
	VerifiedResultJSON                    string
	// FailureDetail 是"命令为什么没成功"的**人可读原因**，两种来源：
	//   · 服务端 verifier 把设备的成功回传改判为失败（回读看到什么）；
	//   · 节点自己上报最终失败（error_code 已由 nodemgr 译成中文）。
	// 它不进 command_executions 的 final_reason（那是稳定的原因码，保持
	// final_failed 不变），而是进自动化审计的 detail 与失败通知，让用户看到
	// "哪次回读、看到什么"，而不是一句笼统的"设备上报失败"。
	FailureDetail string
	// FailureSource 声明 FailureDetail 的来源，决定自动化 detail 的归因前缀
	// （见 FailureCauseSource* 常量）。空值 = 服务端 verifier，既有的生产者
	// 不传该字段，语义与历史行一致。
	FailureSource string
}

// InboxFinalizer runs inside the same database transaction that accepts a
// valid inbox event. It is used for device-side final events whose durable
// configuration side effects must not be committed independently.
type InboxFinalizer func(*gorm.DB) error

func (s *Service) RecordInbox(ctx context.Context, event InboxEvent) (*models.CommandExecution, bool, error) {
	return s.recordInbox(ctx, event, nil)
}

func (s *Service) RecordInboxWithFinalizer(ctx context.Context, event InboxEvent, finalizer InboxFinalizer) (*models.CommandExecution, bool, error) {
	return s.recordInbox(ctx, event, finalizer)
}

func (s *Service) recordInbox(ctx context.Context, event InboxEvent, finalizer InboxFinalizer) (*models.CommandExecution, bool, error) {
	if event.EventID == "" || event.CommandID == "" {
		return nil, false, fmt.Errorf("invalid inbox event")
	}
	if event.VerifiedResultJSON != "" && !json.Valid([]byte(event.VerifiedResultJSON)) {
		return nil, false, fmt.Errorf("invalid verified result")
	}
	payload, err := json.Marshal(event.Payload)
	if err != nil {
		return nil, false, err
	}
	var execution models.CommandExecution
	applied := false
	isInternalChild := false
	// automationUpdate 是本事务里回填出的自动化事件投影，事务提交后才交给观察者
	// （WS 广播 / 通知）。零值 = 这条命令不是自动化下发，或已回填过。
	var automationUpdate AutomationEventUpdate
	var acceptDuration time.Duration
	acceptDurationObserved := false
	err = s.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
		receivedAt := s.now()
		inbox := models.CommandInbox{EventID: event.EventID, CommandID: event.CommandID, EventType: event.EventType, AttemptNo: event.AttemptNo, BootID: event.BootID, PayloadJSON: string(payload), ReceivedAt: receivedAt}
		insert := tx.Clauses(clause.OnConflict{DoNothing: true}).Create(&inbox)
		if insert.Error != nil {
			return insert.Error
		}
		if insert.RowsAffected == 0 {
			return nil
		}
		if err := tx.First(&execution, "command_id = ?", event.CommandID).Error; err != nil {
			return err
		}
		isInternalChild = execution.IsInternalChild()
		to := ""
		switch event.EventType {
		case "accepted":
			to = StatusDeviceAccepted
		case "verifying":
			to = StatusVerifying
		case "final_succeeded":
			to = StatusSucceeded
		case "final_failed":
			to = StatusFailed
		case "unknown":
			to = StatusUnknown
		default:
			return fmt.Errorf("unknown inbox event %q", event.EventType)
		}
		if err := validateTransition(execution.Status, to); err != nil {
			return nil
		} // stale/terminal events are recorded but inert
		now := receivedAt
		if to == StatusDeviceAccepted {
			var attempt models.CommandAttempt
			if err := tx.Select("published_at").Where("command_id = ? AND attempt_no = ? AND boot_id = ?", event.CommandID, event.AttemptNo, event.BootID).First(&attempt).Error; err != nil {
				return err
			}
			if attempt.PublishedAt != nil {
				acceptDuration = now.Sub(*attempt.PublishedAt)
				acceptDurationObserved = true
			}
		}
		updates := map[string]interface{}{"status": to}
		if IsTerminal(to) {
			updates["completed_at"] = now
			updates["final_reason"] = event.EventType
			if to == StatusSucceeded && event.VerifiedResultJSON != "" {
				updates["verified_result_json"] = event.VerifiedResultJSON
			}
		}
		result := tx.Model(&models.CommandExecution{}).Where("command_id = ? AND status = ?", execution.CommandID, execution.Status).Updates(updates)
		if result.Error != nil {
			return result.Error
		}
		if result.RowsAffected != 1 {
			return nil
		}
		attemptUpdates := map[string]interface{}{"status": to}
		if IsTerminal(to) {
			attemptUpdates["completed_at"] = now
		}
		attemptResult := tx.Model(&models.CommandAttempt{}).
			Where("command_id = ? AND attempt_no = ? AND boot_id = ?", event.CommandID, event.AttemptNo, event.BootID).
			Updates(attemptUpdates)
		if attemptResult.Error != nil {
			return attemptResult.Error
		}
		if attemptResult.RowsAffected != 1 {
			return fmt.Errorf("command attempt identity not found")
		}
		// Run durable side effects only after both conditional state transitions
		// have succeeded. The transaction still provides atomicity, while this
		// ordering prevents a stale event from applying a config mutation when
		// its command-state UPDATE affects zero rows.
		// Hidden coordinator children never carry user-visible config side effects:
		// the coordinator's own parent completion owns every user-facing action.
		if finalizer != nil && !isInternalChild {
			if err := finalizer(tx); err != nil {
				return err
			}
		}
		if IsTerminal(to) && !isInternalChild {
			// 自动化审计行的终态回填（2026-11-20 生产缺陷修复）。
			//
			// 必须在**同一事务**内：命令终态与自动化审计终态是同一个事实的两面，
			// 分开提交会留下"设备已失败、页面仍显示已执行"的窗口（本缺陷的形态）。
			// 回填失败照常 return err 回滚 —— inbox 事件按 event_id 幂等，设备重传
			// 会重新走完整条路径，不会丢事实。
			update, err := backfillAutomationEventTx(tx, AutomationTerminalEvent{
				CommandID:   execution.CommandID,
				Status:      to,
				FinalReason: event.EventType,
				Cause:       event.FailureDetail,
				CauseSource: event.FailureSource,
			})
			if err != nil {
				return err
			}
			automationUpdate = update
		}
		execution.Status = to
		if IsTerminal(to) {
			execution.CompletedAt = &now
			execution.FinalReason = event.EventType
			if event.FailureDetail != "" {
				execution.FailureDetail = event.FailureDetail
			}
			if to == StatusSucceeded && event.VerifiedResultJSON != "" {
				execution.VerifiedResultJSON = event.VerifiedResultJSON
			}
		}
		applied = true
		return nil
	})
	if err == nil && applied && !isInternalChild {
		metrics.DeviceActionTransitionsTotal.WithLabelValues(execution.Status).Inc()
		if IsTerminal(execution.Status) && !execution.CreatedAt.IsZero() {
			metrics.DeviceActionDuration.Observe(s.now().Sub(execution.CreatedAt).Seconds())
		}
		if execution.Status == StatusDeviceAccepted && acceptDurationObserved && acceptDuration >= 0 {
			metrics.DeviceActionAcceptDuration.Observe(acceptDuration.Seconds())
		}
		// 提交之后才广播/通知：观察者写 WS + 通知，不能处在未提交的事务里。
		s.publishAutomationTerminal(automationUpdate)
	}
	return &execution, applied, err
}

// loadAttemptFinalReasons reads the attempt-scoped rejection causes for the
// given commands. Only rows that actually carry a cause are returned, so a
// missing entry and an empty cause are indistinguishable to the caller — which
// is intended: both mean "the attempt level has nothing to say".
//
// It is read-only and, like every other statement in RecoverExpired, runs
// inside the caller's transaction so the composed reason can never mix a cause
// written by a concurrent dispatcher with a row set selected before it.
func loadAttemptFinalReasons(tx *gorm.DB, commandIDs []string) (map[string]string, error) {
	reasons := map[string]string{}
	if len(commandIDs) == 0 {
		return reasons, nil
	}
	var attempts []models.CommandAttempt
	if err := tx.Select("command_id", "attempt_no", "final_reason").
		Where("command_id IN ? AND final_reason <> ''", commandIDs).
		Order("attempt_no").Find(&attempts).Error; err != nil {
		return nil, err
	}
	for _, attempt := range attempts {
		// Ascending attempt_no: the FIRST attempt that recorded a cause is the one
		// the operator needs, because it is the one that explains why the command
		// never got out. Later attempts overwrite this map entry only if the first
		// one had no cause at all.
		if _, seen := reasons[attempt.CommandID]; seen {
			continue
		}
		if cause := strings.TrimSpace(attempt.FinalReason); cause != "" {
			reasons[attempt.CommandID] = cause
		}
	}
	return reasons, nil
}

// composeDeadlineReason builds the terminal reason for an expired QUEUED
// command, MOST SPECIFIC CAUSE FIRST, and guarantees the result fits the
// command_executions.final_reason column (size:256).
//
// Priority, and the compatibility contract for each branch:
//  1. attempt-scoped cause (command_attempts.final_reason) — the M-3 addition;
//  2. execution-level cause (command_executions.final_reason) — what G5 read;
//  3. neither — the EXACT legacy text "deadline expired before dispatch",
//     byte for byte, with no trailing "; " and no ellipsis.
//
// The budget is applied to the CAUSE, not to the concatenation: clamping the
// whole string would let a long cause push the "deadline expired before
// dispatch" statement off the end, which is the one sentence the operator uses
// to tell "refused" apart from "never dispatched". The suffix is reserved
// first, the cause is clamped into what is left (rune boundaries, so a
// multi-byte cause cannot be cut mid-character), and the result is clamped once
// more as a guard in case the budget arithmetic ever changes.
func composeDeadlineReason(attemptCause, executionCause string) string {
	const deadlineText = "deadline expired before dispatch"
	cause := strings.TrimSpace(attemptCause)
	if cause == "" {
		cause = strings.TrimSpace(executionCause)
	}
	if cause == "" {
		return deadlineText
	}
	suffix := "; " + deadlineText
	causeBudget := FinalReasonColumnRunes - utf8.RuneCountInString(suffix)
	if causeBudget < 1 {
		return clampRunes(deadlineText, FinalReasonColumnRunes)
	}
	return clampRunes(clampRunes(cause, causeBudget)+suffix, FinalReasonColumnRunes)
}

// RecoverExpired never creates a new physical attempt. A lost publication
// lease is made available again only while the execution is still QUEUED;
// anything dispatched past its deadline is conservatively UNKNOWN. It returns
// the changed user-visible executions (parents and ordinary commands; hidden
// coordinator children keep their own evidence but are never returned for WS
// broadcast) so the composition root can publish their terminal state.
//
// Coordinated parents are terminated through the shared completion helper:
// WAITING_CHANNEL parents (still QUEUED, never locked, no children) fail with
// the legacy deadline-before-dispatch reason and release the fairness boundary;
// VERIFYING parents (lock held, children may exist) become UNKNOWN and release
// the channel lock. All paths lock the channels row before command_* rows.
func (s *Service) RecoverExpired(ctx context.Context) ([]models.CommandExecution, error) {
	now := s.now()
	var expired []models.CommandExecution
	var automationUpdates []AutomationEventUpdate
	err := s.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
		// Read-only probe first: discover every channel whose row must be locked
		// before we touch command_* rows (channels -> command_* lock order).
		var probeQueued []models.CommandExecution
		if err := tx.Select("command_id", "node_id", "channel_id", "action_id", "parent_command_id").
			Where("status = ? AND deadline_at < ?", StatusQueued, now).Find(&probeQueued).Error; err != nil {
			return err
		}
		var probeDispatched []models.CommandExecution
		if err := tx.Select("command_id", "node_id", "channel_id", "action_id", "parent_command_id").
			Where("status IN ? AND deadline_at < ?", []string{StatusDispatched, StatusDeviceAccepted, StatusVerifying}, now).Find(&probeDispatched).Error; err != nil {
			return err
		}
		var probeLocked []models.CommandTransaction
		if err := tx.Select("command_id", "node_id", "channel_id").Where("channel_locked = ?", true).Find(&probeLocked).Error; err != nil {
			return err
		}
		type channelKey struct {
			nodeID    string
			channelID uint
		}
		keys := map[channelKey]bool{}
		for _, list := range [][]models.CommandExecution{probeQueued, probeDispatched} {
			for _, item := range list {
				if item.ChannelID != 0 && strings.TrimSpace(item.NodeID) != "" && !deviceaction.IsPeriphAction(item.ActionID) {
					keys[channelKey{item.NodeID, item.ChannelID}] = true
				}
			}
		}
		for _, row := range probeLocked {
			if row.ChannelID != 0 && strings.TrimSpace(row.NodeID) != "" {
				keys[channelKey{row.NodeID, row.ChannelID}] = true
			}
		}
		sortedKeys := make([]channelKey, 0, len(keys))
		for key := range keys {
			sortedKeys = append(sortedKeys, key)
		}
		sort.Slice(sortedKeys, func(i, j int) bool {
			if sortedKeys[i].nodeID != sortedKeys[j].nodeID {
				return sortedKeys[i].nodeID < sortedKeys[j].nodeID
			}
			return sortedKeys[i].channelID < sortedKeys[j].channelID
		})
		for _, key := range sortedKeys {
			if _, err := lockActionChannelTx(tx, key.nodeID, key.channelID); err != nil && !errors.Is(err, gorm.ErrRecordNotFound) {
				return err
			}
		}
		// Lease recovery only touches command_outboxes; safe after channel locks
		// because no further channel row is acquired below.
		if err := tx.Model(&models.CommandOutbox{}).Where("state = ? AND lease_expires_at < ?", "LEASED", now).Updates(map[string]interface{}{"state": "PENDING", "lease_owner": "", "lease_expires_at": nil}).Error; err != nil {
			return err
		}
		// Re-query under the channel locks so a racing worker's terminal transition
		// is observed rather than overwritten.
		var queued []models.CommandExecution
		if err := tx.Where("status = ? AND deadline_at < ?", StatusQueued, now).Order("created_at ASC, command_id ASC").Find(&queued).Error; err != nil {
			return err
		}
		var dispatched []models.CommandExecution
		if err := tx.Where("status IN ? AND deadline_at < ?", []string{StatusDispatched, StatusDeviceAccepted, StatusVerifying}, now).Order("created_at ASC, command_id ASC").Find(&dispatched).Error; err != nil {
			return err
		}
		if len(queued) > 0 {
			commandIDs := make([]string, 0, len(queued))
			for i := range queued {
				commandIDs = append(commandIDs, queued[i].CommandID)
			}
			attemptReasons, err := loadAttemptFinalReasons(tx, commandIDs)
			if err != nil {
				return err
			}
			txRows := map[string]models.CommandTransaction{}
			var rows []models.CommandTransaction
			if err := tx.Where("command_id IN ?", commandIDs).Find(&rows).Error; err != nil {
				return err
			}
			for _, row := range rows {
				txRows[row.CommandID] = row
			}
			for i := range queued {
				item := &queued[i]
				if txRow, ok := txRows[item.CommandID]; ok && !txRow.IsTerminal() && item.ParentCommandID == nil {
					// WAITING_CHANNEL parent timed out before ever acquiring the lock:
					// no read/write/child/outbox exists -> FAILED (not UNKNOWN).
					effects, err := s.applyCoordinatedCompletionTx(tx, coordinatedCompletionRequest{
						ParentCommandID: item.CommandID,
						Verdict: drivers.CoordinatedVerdict{
							Outcome:  drivers.CoordinatedOutcomeFailed,
							Fields:   []drivers.CoordinatedFieldOutcome{},
							Rollback: drivers.CoordinatedRollbackNone,
							Message:  "等待通道超时，未执行任何读写",
						},
						FinalReason: "deadline expired before dispatch",
					})
					if err != nil {
						return err
					}
					if effects.Applied {
						expired = append(expired, effects.Execution)
						if effects.Automation.Applied() {
							automationUpdates = append(automationUpdates, effects.Automation)
						}
					}
					continue
				}
				reason := composeDeadlineReason(attemptReasons[item.CommandID], item.FinalReason)
				result := tx.Model(&models.CommandExecution{}).Where("command_id = ? AND status = ?", item.CommandID, StatusQueued).Updates(map[string]interface{}{"status": StatusFailed, "completed_at": now, "final_reason": reason})
				if result.Error != nil {
					return result.Error
				}
				if result.RowsAffected != 1 {
					continue
				}
				item.FinalReason = reason
				item.Status = StatusFailed
				item.CompletedAt = &now
				if item.IsInternalChild() {
					// Hidden child evidence stays durable; no user automation/metrics.
					continue
				}
				update, err := backfillAutomationEventTx(tx, AutomationTerminalEvent{
					CommandID:   item.CommandID,
					Status:      StatusFailed,
					FinalReason: reason,
				})
				if err != nil {
					return err
				}
				if update.Applied() {
					automationUpdates = append(automationUpdates, update)
				}
				expired = append(expired, *item)
			}
			if err := tx.Model(&models.CommandOutbox{}).Where("command_id IN ? AND state IN ?", commandIDs, []string{"PENDING", "LEASED"}).Updates(map[string]interface{}{"state": "CANCELLED", "processed_at": now, "lease_expires_at": nil}).Error; err != nil {
				return err
			}
		}
		if len(dispatched) > 0 {
			ids := make([]string, 0, len(dispatched))
			for i := range dispatched {
				ids = append(ids, dispatched[i].CommandID)
			}
			txRows := map[string]models.CommandTransaction{}
			var rows []models.CommandTransaction
			if err := tx.Where("command_id IN ?", ids).Find(&rows).Error; err != nil {
				return err
			}
			for _, row := range rows {
				txRows[row.CommandID] = row
			}
			normalOrChild := make([]models.CommandExecution, 0, len(dispatched))
			for i := range dispatched {
				item := &dispatched[i]
				if row, ok := txRows[item.CommandID]; ok && !row.IsTerminal() && item.ParentCommandID == nil {
					// VERIFYING coordinated parent past deadline: lock held and children
					// may exist -> UNKNOWN, release channel_locked.
					effects, err := s.applyCoordinatedCompletionTx(tx, coordinatedCompletionRequest{
						ParentCommandID: item.CommandID,
						Verdict: drivers.CoordinatedVerdict{
							Outcome:  drivers.CoordinatedOutcomeUnknown,
							Fields:   []drivers.CoordinatedFieldOutcome{},
							Rollback: drivers.CoordinatedRollbackNone,
							Message:  "编排执行超过截止时间，结果未知",
						},
						FinalReason: "deadline expired without final evidence",
					})
					if err != nil {
						return err
					}
					if effects.Applied {
						expired = append(expired, effects.Execution)
						if effects.Automation.Applied() {
							automationUpdates = append(automationUpdates, effects.Automation)
						}
					}
					continue
				}
				normalOrChild = append(normalOrChild, *item)
			}
			if len(normalOrChild) > 0 {
				commandIDs := make([]string, 0, len(normalOrChild))
				for i := range normalOrChild {
					commandIDs = append(commandIDs, normalOrChild[i].CommandID)
				}
				withoutEvidenceReason := clampRunes("deadline expired without final evidence", FinalReasonColumnRunes)
				updates := map[string]interface{}{"status": StatusUnknown, "completed_at": now, "final_reason": withoutEvidenceReason}
				if err := tx.Model(&models.CommandExecution{}).Where("command_id IN ? AND status IN ?", commandIDs, []string{StatusDispatched, StatusDeviceAccepted, StatusVerifying}).Updates(updates).Error; err != nil {
					return err
				}
				if err := tx.Model(&models.CommandAttempt{}).Where("command_id IN ? AND status IN ?", commandIDs, []string{StatusDispatched, StatusDeviceAccepted, StatusVerifying}).Updates(map[string]interface{}{"status": StatusUnknown, "completed_at": now}).Error; err != nil {
					return err
				}
				for i := range normalOrChild {
					item := &normalOrChild[i]
					item.Status = StatusUnknown
					item.CompletedAt = &now
					item.FinalReason = withoutEvidenceReason
					if item.IsInternalChild() {
						continue
					}
					update, err := backfillAutomationEventTx(tx, AutomationTerminalEvent{
						CommandID:   item.CommandID,
						Status:      StatusUnknown,
						FinalReason: withoutEvidenceReason,
					})
					if err != nil {
						return err
					}
					if update.Applied() {
						automationUpdates = append(automationUpdates, update)
					}
					expired = append(expired, *item)
				}
			}
		}
		// Clean up orphaned logical channel locks: a terminal transaction or a
		// transaction whose parent execution is already terminal must not keep
		// blocking future dispatches.
		var lockedNow []models.CommandTransaction
		if err := tx.Where("channel_locked = ?", true).Find(&lockedNow).Error; err != nil {
			return err
		}
		for _, row := range lockedNow {
			var execution models.CommandExecution
			execErr := tx.Select("command_id", "status").First(&execution, "command_id = ?", row.CommandID).Error
			if execErr != nil && !errors.Is(execErr, gorm.ErrRecordNotFound) {
				return execErr
			}
			parentTerminal := execErr == nil && IsTerminal(execution.Status)
			if !row.IsTerminal() && !parentTerminal {
				continue
			}
			updates := map[string]interface{}{"channel_locked": false, "updated_at": now}
			if !row.IsTerminal() {
				updates["state"] = transactionStateForParentStatus(execution.Status)
				updates["lease_owner"] = ""
				updates["lease_expires_at"] = nil
				updates["current_child_command_id"] = nil
			}
			if err := tx.Model(&models.CommandTransaction{}).Where("command_id = ?", row.CommandID).Updates(updates).Error; err != nil {
				return err
			}
		}
		return nil
	})
	if err == nil {
		for _, execution := range expired {
			metrics.DeviceActionTransitionsTotal.WithLabelValues(execution.Status).Inc()
			if !execution.CreatedAt.IsZero() {
				metrics.DeviceActionDuration.Observe(now.Sub(execution.CreatedAt).Seconds())
			}
		}
		for _, update := range automationUpdates {
			s.publishAutomationTerminal(update)
		}
	}
	return expired, err
}

var _ = time.Time{}
