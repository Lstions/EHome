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
	"ehome/backend/testutil"

	"gorm.io/gorm"
)

const coordinatedTestBootID = "boot-coord"

func setupCoordinatedEnv(t *testing.T) (*Service, *Coordinator, *models.EdgeDevice, *gorm.DB) {
	t.Helper()
	db := testutil.OpenTestDB(t)
	now := time.Now().UTC()
	reported := now.Add(-time.Minute)
	node := models.Node{
		NodeID: "node-coord", Name: "inverter", Status: "online",
		ConfigVersion: "manifest-coord", ConfigStatus: "applied", ConfigSyncState: "in_sync",
		BootID: coordinatedTestBootID, ResourceReportedAt: &reported, CommandEngineRevision: 1,
		CommandEngineCapabilities: `{"supports_channel_cmd_v2":true,"supports_bounded_batch":true,"supports_finally":true,"max_batch_steps":4,"max_tx_bytes":128,"max_rx_bytes":256,"max_step_timeout_ms":30000}`,
	}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	channel := models.Channel{NodeID: node.NodeID, HardwareType: "uart", BusType: "UART", Enabled: true}
	if err := db.Create(&channel).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&node).Update("hardware_info", fmt.Sprintf(`{"channels":[{"id":%d,"enabled":true}]}`, channel.ID)).Error; err != nil {
		t.Fatal(err)
	}
	edge := models.EdgeDevice{Name: "inverter-dev", NodeID: node.NodeID, ChannelID: channel.ID, DeviceConfigID: 1, Type: "techfine_inverter", Enabled: true, Status: "active"}
	if err := db.Create(&edge).Error; err != nil {
		t.Fatal(err)
	}
	subject := models.SystemAdminSubjectKey
	if err := db.Create(&models.User{ID: 7, Username: "coord-operator", PasswordHash: "hash", Enabled: true, SubjectKey: &subject, SessionVersion: 1, LastLoginAt: &now}).Error; err != nil {
		t.Fatal(err)
	}
	actions := deviceaction.NewBuiltInRegistry(nil)
	service := NewService(db, actions)
	service.SetDispatchEnabled(true)
	coord := NewCoordinator(db, service, actions)
	coord.owner = "test-coordinator"
	return service, coord, &edge, db
}

func createCoordinatedParent(t *testing.T, s *Service, edge *models.EdgeDevice, params, key string) *models.CommandExecution {
	t.Helper()
	grant, err := s.IssueConfirmation(context.Background(), ConfirmationInput{
		EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
		Params: json.RawMessage(params), Reason: "coordinated test", SourceIP: "127.0.0.1",
	})
	if err != nil {
		t.Fatalf("issue confirmation: %v", err)
	}
	execution, replayed, err := s.Create(context.Background(), CreateInput{
		EdgeDeviceID: edge.ID, ActorUserID: 7, ActionID: drivers.BatteryVoltageProfileActionID,
		Params: json.RawMessage(params), IdempotencyKey: key, ConfirmationToken: grant.Token,
		Reason: "coordinated test", SourceIP: "127.0.0.1",
	})
	if err != nil || replayed {
		t.Fatalf("create coordinated parent: err=%v replayed=%v", err, replayed)
	}
	return execution
}

func targetParams(charge, float, low float64) string {
	return fmt.Sprintf(`{"low_voltage":%.1f,"charge_voltage":%.1f,"float_voltage":%.1f}`, low, charge, float)
}

func reloadExecution(t *testing.T, db *gorm.DB, commandID string) *models.CommandExecution {
	t.Helper()
	var execution models.CommandExecution
	if err := db.Preload("ManualResolution").First(&execution, "command_id = ?", commandID).Error; err != nil {
		t.Fatalf("reload execution %s: %v", commandID, err)
	}
	return &execution
}

func reloadTransactionRow(t *testing.T, db *gorm.DB, parentID string) models.CommandTransaction {
	t.Helper()
	var row models.CommandTransaction
	if err := db.First(&row, "command_id = ?", parentID).Error; err != nil {
		t.Fatalf("reload transaction %s: %v", parentID, err)
	}
	return row
}

func childByStep(t *testing.T, db *gorm.DB, parentID, stepKey string) *models.CommandExecution {
	t.Helper()
	var child models.CommandExecution
	err := db.First(&child, "parent_command_id = ? AND parent_step_key = ?", parentID, stepKey).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return nil
	}
	if err != nil {
		t.Fatalf("load child %s/%s: %v", parentID, stepKey, err)
	}
	return &child
}

func listChildren(t *testing.T, db *gorm.DB, parentID string) []models.CommandExecution {
	t.Helper()
	var children []models.CommandExecution
	if err := db.Where("parent_command_id = ?", parentID).Order("created_at ASC, command_id ASC").Find(&children).Error; err != nil {
		t.Fatal(err)
	}
	return children
}

func childStepKeys(children []models.CommandExecution) []string {
	keys := make([]string, 0, len(children))
	for i := range children {
		keys = append(keys, children[i].ParentStepKey)
	}
	return keys
}

func countRows(t *testing.T, db *gorm.DB, model interface{}, query string, args ...interface{}) int64 {
	t.Helper()
	var count int64
	q := db.Model(model)
	if query != "" {
		q = q.Where(query, args...)
	}
	if err := q.Count(&count).Error; err != nil {
		t.Fatal(err)
	}
	return count
}

func voltageSensors(charge, float, low float64) []drivers.SensorData {
	return []drivers.SensorData{
		{Name: "eeprom_charge_voltage", Value: charge, Unit: "V"},
		{Name: "eeprom_float_voltage", Value: float, Unit: "V"},
		{Name: "eeprom_low_voltage", Value: low, Unit: "V"},
	}
}

func boolPtr(value bool) *bool { return &value }

func seedChildAttempt(t *testing.T, db *gorm.DB, child *models.CommandExecution) {
	t.Helper()
	published := time.Now().UTC().Add(-time.Second)
	if err := db.Model(&models.CommandOutbox{}).Where("command_id = ?", child.CommandID).
		Updates(map[string]interface{}{"state": "PROCESSED", "processed_at": published}).Error; err != nil {
		t.Fatal(err)
	}
	var existing models.CommandAttempt
	if err := db.First(&existing, "command_id = ? AND attempt_no = ?", child.CommandID, 1).Error; err == nil {
		if err := db.Model(&models.CommandAttempt{}).Where("command_id = ? AND attempt_no = ?", child.CommandID, 1).
			Updates(map[string]interface{}{"status": StatusDispatched, "boot_id": coordinatedTestBootID, "published_at": published}).Error; err != nil {
			t.Fatal(err)
		}
	} else if errors.Is(err, gorm.ErrRecordNotFound) {
		attempt := models.CommandAttempt{
			CommandID: child.CommandID, AttemptNo: 1, Status: StatusDispatched,
			EnvelopeID: child.CommandID + ":1", WireDigest: "digest-test", BootID: coordinatedTestBootID,
			FencingToken: 1, CreatedAt: published, PublishedAt: &published,
		}
		if err := db.Create(&attempt).Error; err != nil {
			t.Fatal(err)
		}
	} else {
		t.Fatal(err)
	}
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", child.CommandID).Update("status", StatusDispatched).Error; err != nil {
		t.Fatal(err)
	}
}

func succeedChildWithJSON(t *testing.T, s *Service, db *gorm.DB, child *models.CommandExecution, verifiedJSON string) {
	t.Helper()
	seedChildAttempt(t, db, child)
	updated, applied, err := s.RecordInbox(context.Background(), InboxEvent{
		EventID: child.CommandID + ":final", CommandID: child.CommandID, EventType: "final_succeeded",
		AttemptNo: 1, BootID: coordinatedTestBootID, Payload: map[string]interface{}{"error_code": 0},
		VerifiedResultJSON: verifiedJSON,
	})
	if err != nil || !applied || updated.Status != StatusSucceeded {
		t.Fatalf("succeed child %s: err=%v applied=%v status=%s", child.CommandID, err, applied, updated.Status)
	}
}

func succeedChildWithSensors(t *testing.T, s *Service, db *gorm.DB, child *models.CommandExecution, sensors []drivers.SensorData, writeAck bool) {
	t.Helper()
	payload := sensors
	if writeAck {
		payload = append([]drivers.SensorData{{Name: "write_ack", Value: 1, Unit: "ack"}}, sensors...)
	}
	raw, err := json.Marshal(payload)
	if err != nil {
		t.Fatal(err)
	}
	succeedChildWithJSON(t, s, db, child, string(raw))
}

func failChildWithAttempt(t *testing.T, s *Service, db *gorm.DB, child *models.CommandExecution, detail string) {
	t.Helper()
	if detail == "" {
		detail = "device returned NAK"
	}
	seedChildAttempt(t, db, child)
	updated, applied, err := s.RecordInbox(context.Background(), InboxEvent{
		EventID: child.CommandID + ":final", CommandID: child.CommandID, EventType: "final_failed",
		AttemptNo: 1, BootID: coordinatedTestBootID,
		Payload:       map[string]interface{}{"verify_error": detail},
		FailureDetail: detail,
		FailureSource: FailureCauseSourceVerifier,
	})
	if err != nil || !applied || updated.Status != StatusFailed {
		t.Fatalf("fail child %s: err=%v applied=%v status=%s", child.CommandID, err, applied, updated.Status)
	}
}

func unknownChildWithAttempt(t *testing.T, s *Service, db *gorm.DB, child *models.CommandExecution, detail string) {
	t.Helper()
	seedChildAttempt(t, db, child)
	updated, applied, err := s.RecordInbox(context.Background(), InboxEvent{
		EventID: child.CommandID + ":unknown", CommandID: child.CommandID, EventType: "unknown",
		AttemptNo: 1, BootID: coordinatedTestBootID, Payload: map[string]interface{}{},
		FailureDetail: detail,
	})
	if err != nil || !applied || updated.Status != StatusUnknown {
		t.Fatalf("unknown child %s: err=%v applied=%v status=%s", child.CommandID, err, applied, updated.Status)
	}
}

func failChildWithoutAttempt(t *testing.T, db *gorm.DB, child *models.CommandExecution) {
	t.Helper()
	now := time.Now().UTC()
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", child.CommandID).Updates(map[string]interface{}{"status": StatusFailed, "completed_at": now, "final_reason": "dispatch rejected: test"}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&models.CommandOutbox{}).Where("command_id = ?", child.CommandID).Updates(map[string]interface{}{"state": "CANCELLED", "processed_at": now}).Error; err != nil {
		t.Fatal(err)
	}
}

func cancelChildWithoutAttempt(t *testing.T, db *gorm.DB, child *models.CommandExecution) {
	t.Helper()
	now := time.Now().UTC()
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", child.CommandID).Updates(map[string]interface{}{"status": StatusCancelled, "completed_at": now, "final_reason": "cancelled by test"}).Error; err != nil {
		t.Fatal(err)
	}
}

type writeSimBehavior struct {
	outcome      string // "" success, "failed", "unknown", "reject", "cancelled"
	apply        *bool
	failDetail   string
	verifiedJSON string
	sensors      []drivers.SensorData
}

type readSimBehavior struct {
	outcome      string // "" success, "failed", "unknown", "reject", "cancelled"
	failDetail   string
	verifiedJSON string
	sensors      []drivers.SensorData
}

// coordSim simulates the physical device and child command responses while the
// real coordinator state machine advances.
type coordSim struct {
	t                  *testing.T
	s                  *Service
	db                 *gorm.DB
	coord              *Coordinator
	edge               *models.EdgeDevice
	parentID           string
	charge, float, low float64
	writeBehaviors     map[string]writeSimBehavior
	readBehaviors      map[string]readSimBehavior
	writeEvents        []string
	readEvents         []string
	onWrite            func(sim *coordSim, stepKey string)
	onRead             func(sim *coordSim, stepKey string)
}

func newCoordSim(t *testing.T, s *Service, coord *Coordinator, edge *models.EdgeDevice, db *gorm.DB, parentID string, charge, float, low float64) *coordSim {
	return &coordSim{
		t: t, s: s, db: db, coord: coord, edge: edge, parentID: parentID,
		charge: charge, float: float, low: low,
		writeBehaviors: map[string]writeSimBehavior{}, readBehaviors: map[string]readSimBehavior{},
	}
}

func (sim *coordSim) parent() *models.CommandExecution {
	return reloadExecution(sim.t, sim.db, sim.parentID)
}

func (sim *coordSim) txRow() models.CommandTransaction {
	return reloadTransactionRow(sim.t, sim.db, sim.parentID)
}

func (sim *coordSim) sensors() []drivers.SensorData {
	return voltageSensors(sim.charge, sim.float, sim.low)
}

func (sim *coordSim) setField(field string, voltage float64) {
	switch field {
	case "charge_voltage":
		sim.charge = voltage
	case "float_voltage":
		sim.float = voltage
	case "low_voltage":
		sim.low = voltage
	default:
		sim.t.Fatalf("unknown voltage field %q", field)
	}
}

func (sim *coordSim) run() {
	sim.t.Helper()
	for step := 0; step < 150; step++ {
		var child models.CommandExecution
		err := sim.db.Where("parent_command_id = ? AND status NOT IN ?", sim.parentID, terminalExecutionStatuses()).
			Order("created_at ASC, command_id ASC").First(&child).Error
		if err == nil {
			sim.respond(&child)
			continue
		}
		if !errors.Is(err, gorm.ErrRecordNotFound) {
			sim.t.Fatalf("load pending child: %v", err)
		}
		if IsTerminal(sim.parent().Status) {
			return
		}
		processed, err := sim.coord.ProcessOnce(context.Background())
		if err != nil {
			sim.t.Fatalf("ProcessOnce: %v", err)
		}
		if processed {
			continue
		}
		if IsTerminal(sim.parent().Status) {
			return
		}
		sim.t.Fatalf("coordinator stalled: parent=%s tx=%+v", sim.parent().Status, sim.txRow())
	}
	sim.t.Fatalf("coordinator simulation did not terminate")
}

func (sim *coordSim) respond(child *models.CommandExecution) {
	sim.t.Helper()
	key := child.ParentStepKey
	if strings.HasPrefix(key, "write:") || strings.HasPrefix(key, "rollback:") {
		sim.respondWrite(child, key)
		return
	}
	sim.respondRead(child, key)
}

func (sim *coordSim) respondWrite(child *models.CommandExecution, key string) {
	sim.t.Helper()
	var params struct {
		Field   string  `json:"field"`
		Voltage float64 `json:"voltage"`
	}
	if err := json.Unmarshal([]byte(child.ParamsJSON), &params); err != nil {
		sim.t.Fatalf("decode child params %s: %v", key, err)
	}
	if sim.onWrite != nil {
		sim.onWrite(sim, key)
	}
	sim.writeEvents = append(sim.writeEvents, fmt.Sprintf("%s %s=%.1f", key, params.Field, params.Voltage))
	behavior, ok := sim.writeBehaviors[key]
	if !ok {
		behavior = writeSimBehavior{}
	}
	switch behavior.outcome {
	case "":
		apply := true
		if behavior.apply != nil {
			apply = *behavior.apply
		}
		if apply {
			sim.setField(params.Field, params.Voltage)
		}
		if behavior.verifiedJSON != "" {
			succeedChildWithJSON(sim.t, sim.s, sim.db, child, behavior.verifiedJSON)
			return
		}
		sensors := behavior.sensors
		if sensors == nil {
			sensors = sim.sensors()
		}
		succeedChildWithSensors(sim.t, sim.s, sim.db, child, sensors, true)
	case "failed":
		if behavior.apply != nil && *behavior.apply {
			sim.setField(params.Field, params.Voltage)
		}
		failChildWithAttempt(sim.t, sim.s, sim.db, child, behavior.failDetail)
	case "unknown":
		if behavior.apply != nil && *behavior.apply {
			sim.setField(params.Field, params.Voltage)
		}
		unknownChildWithAttempt(sim.t, sim.s, sim.db, child, behavior.failDetail)
	case "reject":
		failChildWithoutAttempt(sim.t, sim.db, child)
	case "cancelled":
		cancelChildWithoutAttempt(sim.t, sim.db, child)
	default:
		sim.t.Fatalf("unknown write behavior %q for %s", behavior.outcome, key)
	}
}

func (sim *coordSim) respondRead(child *models.CommandExecution, key string) {
	sim.t.Helper()
	if sim.onRead != nil {
		sim.onRead(sim, key)
	}
	sim.readEvents = append(sim.readEvents, key)
	behavior, ok := sim.readBehaviors[key]
	if !ok {
		behavior = readSimBehavior{}
	}
	switch behavior.outcome {
	case "":
		if behavior.verifiedJSON != "" {
			succeedChildWithJSON(sim.t, sim.s, sim.db, child, behavior.verifiedJSON)
			return
		}
		sensors := behavior.sensors
		if sensors == nil {
			sensors = sim.sensors()
		}
		succeedChildWithSensors(sim.t, sim.s, sim.db, child, sensors, false)
	case "failed":
		failChildWithAttempt(sim.t, sim.s, sim.db, child, behavior.failDetail)
	case "unknown":
		unknownChildWithAttempt(sim.t, sim.s, sim.db, child, behavior.failDetail)
	case "reject":
		failChildWithoutAttempt(sim.t, sim.db, child)
	case "cancelled":
		cancelChildWithoutAttempt(sim.t, sim.db, child)
	default:
		sim.t.Fatalf("unknown read behavior %q for %s", behavior.outcome, key)
	}
}

func parseResultDetail(t *testing.T, execution *models.CommandExecution) models.ResultDetail {
	t.Helper()
	detail, ok := models.ParseResultDetailJSON(execution.ResultDetailJSON)
	if !ok {
		t.Fatalf("result_detail_json is invalid: %q", execution.ResultDetailJSON)
	}
	return detail
}

func fieldOutcomeByParam(detail models.ResultDetail) map[string]string {
	out := map[string]string{}
	for _, field := range detail.Fields {
		out[field.Param] = field.Outcome
	}
	return out
}

func readbackBySensor(detail models.ResultDetail) map[string]float64 {
	out := map[string]float64{}
	for _, item := range detail.Readback {
		out[item.Name] = item.Value
	}
	return out
}

func requireFieldOutcomes(t *testing.T, detail models.ResultDetail, want map[string]string) {
	t.Helper()
	got := fieldOutcomeByParam(detail)
	for param, outcome := range want {
		if got[param] != outcome {
			t.Errorf("field %s outcome=%q, want %q (all=%v)", param, got[param], outcome, got)
		}
	}
}

func requireReadback(t *testing.T, detail models.ResultDetail, charge, float, low float64) {
	t.Helper()
	got := readbackBySensor(detail)
	want := map[string]float64{"eeprom_charge_voltage": charge, "eeprom_float_voltage": float, "eeprom_low_voltage": low}
	for name, value := range want {
		actual, ok := got[name]
		if !ok || actual != value {
			t.Errorf("readback %s=%v (present=%v), want %v (all=%v)", name, actual, ok, value, got)
		}
	}
}

func requireNoReadback(t *testing.T, detail models.ResultDetail) {
	t.Helper()
	if len(detail.Readback) != 0 {
		t.Errorf("result detail unexpectedly has readback: %+v", detail.Readback)
	}
}

func requireVerifiedSensors(t *testing.T, execution *models.CommandExecution, charge, float, low float64, wantWriteAck bool) {
	t.Helper()
	var sensors []drivers.SensorData
	if err := json.Unmarshal([]byte(execution.VerifiedResultJSON), &sensors); err != nil {
		t.Fatalf("verified_result_json is invalid: %v (%q)", err, execution.VerifiedResultJSON)
	}
	values := map[string]float64{}
	ack := false
	for _, sensor := range sensors {
		if sensor.Name == "write_ack" {
			ack = sensor.Value == 1
			continue
		}
		values[sensor.Name] = sensor.Value
	}
	if values["eeprom_charge_voltage"] != charge || values["eeprom_float_voltage"] != float || values["eeprom_low_voltage"] != low {
		t.Errorf("verified sensors=%v, want charge=%v float=%v low=%v", values, charge, float, low)
	}
	if wantWriteAck && !ack {
		t.Errorf("verified result missing write_ack: %q", execution.VerifiedResultJSON)
	}
}

func TestCoordinatorSuccessPaths(t *testing.T) {
	cases := []struct {
		name       string
		baseCharge float64
		baseFloat  float64
		baseLow    float64
		charge     float64
		float      float64
		low        float64
		wantWrites []string
		wantFields map[string]string
	}{
		{"simultaneous decrease", 58.4, 58.0, 44.0, 56.0, 54.0, 44.0, []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=56.0"}, map[string]string{"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "applied"}},
		{"simultaneous increase", 58.4, 58.0, 44.0, 59.0, 58.5, 44.0, []string{"write:1 charge_voltage=59.0", "write:2 float_voltage=58.5"}, map[string]string{"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "applied"}},
		{"decrease with target charge above baseline float", 58.4, 58.0, 44.0, 58.2, 54.0, 44.0, []string{"write:1 charge_voltage=58.2", "write:2 float_voltage=54.0"}, map[string]string{"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "applied"}},
		{"boundary target charge equals baseline float", 58.4, 58.0, 44.0, 58.0, 54.0, 44.0, []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=58.0"}, map[string]string{"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "applied"}},
		{"float only", 58.4, 58.0, 44.0, 58.4, 54.0, 44.0, []string{"write:1 float_voltage=54.0"}, map[string]string{"low_voltage": "unchanged", "charge_voltage": "unchanged", "float_voltage": "applied"}},
		{"charge only", 58.4, 58.0, 44.0, 59.0, 58.0, 44.0, []string{"write:1 charge_voltage=59.0"}, map[string]string{"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "unchanged"}},
		{"low only", 58.4, 58.0, 44.0, 58.4, 58.0, 43.0, []string{"write:1 low_voltage=43.0"}, map[string]string{"low_voltage": "applied", "charge_voltage": "unchanged", "float_voltage": "unchanged"}},
		{"low with both decrease", 58.4, 58.0, 44.0, 56.0, 54.0, 43.0, []string{"write:1 low_voltage=43.0", "write:2 float_voltage=54.0", "write:3 charge_voltage=56.0"}, map[string]string{"low_voltage": "applied", "charge_voltage": "applied", "float_voltage": "applied"}},
		{"target equals baseline", 58.4, 58.0, 44.0, 58.4, 58.0, 44.0, nil, map[string]string{"low_voltage": "unchanged", "charge_voltage": "unchanged", "float_voltage": "unchanged"}},
	}
	for i, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			s, coord, edge, db := setupCoordinatedEnv(t)
			parent := createCoordinatedParent(t, s, edge, targetParams(tc.charge, tc.float, tc.low), fmt.Sprintf("coord-success-%02d", i))
			if parent.Status != StatusQueued {
				t.Fatalf("parent status=%s, want QUEUED", parent.Status)
			}
			tx := reloadTransactionRow(t, db, parent.CommandID)
			if tx.State != models.CommandTransactionStateWaitingChannel || tx.ChannelLocked {
				t.Fatalf("unexpected initial transaction: %+v", tx)
			}
			var observed []models.CommandExecution
			s.SetOperationObserver(func(execution models.CommandExecution) { observed = append(observed, execution) })
			sim := newCoordSim(t, s, coord, edge, db, parent.CommandID, tc.baseCharge, tc.baseFloat, tc.baseLow)
			sim.run()
			final := sim.parent()
			if final.Status != StatusSucceeded || final.FinalReason != "final_succeeded" || final.CompletedAt == nil {
				t.Fatalf("parent final=%+v", final)
			}
			tx = sim.txRow()
			if tx.State != models.CommandTransactionStateDone || tx.ChannelLocked || tx.LeaseOwner != "" {
				t.Fatalf("transaction final=%+v", tx)
			}
			detail := parseResultDetail(t, final)
			if detail.Outcome != drivers.CoordinatedOutcomeSucceeded || detail.Rollback != drivers.CoordinatedRollbackNone {
				t.Fatalf("detail outcome/rollback=%s/%s", detail.Outcome, detail.Rollback)
			}
			requireFieldOutcomes(t, detail, tc.wantFields)
			requireReadback(t, detail, tc.charge, tc.float, tc.low)
			if len(tc.wantWrites) > 0 {
				requireVerifiedSensors(t, final, tc.charge, tc.float, tc.low, true)
			} else {
				requireVerifiedSensors(t, final, tc.charge, tc.float, tc.low, false)
			}
			if len(sim.writeEvents) != len(tc.wantWrites) {
				t.Fatalf("write events=%v, want %v", sim.writeEvents, tc.wantWrites)
			}
			for j := range tc.wantWrites {
				if sim.writeEvents[j] != tc.wantWrites[j] {
					t.Errorf("write event %d=%q, want %q (all=%v)", j, sim.writeEvents[j], tc.wantWrites[j], sim.writeEvents)
				}
			}
			children := listChildren(t, db, parent.CommandID)
			wantChildCount := 1 + len(tc.wantWrites)
			if len(children) != wantChildCount {
				t.Fatalf("child count=%d, want %d (steps=%v)", len(children), wantChildCount, childStepKeys(children))
			}
			if children[0].ParentStepKey != coordinatedBaselineStepKey {
				t.Fatalf("first child step=%s", children[0].ParentStepKey)
			}
			for idx := range children {
				child := children[idx]
				if child.ParentCommandID == nil || *child.ParentCommandID != parent.CommandID {
					t.Errorf("child %s parent link missing", child.CommandID)
				}
				if !child.DeadlineAt.Before(parent.DeadlineAt) || !child.DeadlineAt.After(parent.CreatedAt) {
					t.Errorf("child %s deadline=%v outside parent window (%v..%v)", child.ParentStepKey, child.DeadlineAt, parent.CreatedAt, parent.DeadlineAt)
				}
				if idx > 0 && child.ActionID != drivers.InternalSetBatteryVoltageFieldActionID {
					t.Errorf("write child %s action=%s", child.ParentStepKey, child.ActionID)
				}
			}
			if got := countRows(t, db, &models.CommandOutbox{}, "command_id = ?", parent.CommandID); got != 0 {
				t.Fatalf("parent has %d outbox rows, want 0", got)
			}
			if got := countRows(t, db, &models.CommandAttempt{}, "command_id = ?", parent.CommandID); got != 0 {
				t.Fatalf("parent has %d attempts, want 0", got)
			}
			if got := countRows(t, db, &models.CommandInbox{}, "command_id = ?", parent.CommandID); got != 0 {
				t.Fatalf("parent has %d inbox rows, want 0", got)
			}
			if len(observed) != 2 || observed[0].Status != StatusVerifying || observed[1].Status != StatusSucceeded {
				t.Fatalf("operation observer events=%+v", observed)
			}
			// A completed parent must be idempotent for RecoverExpired and ProcessOnce.
			expired, err := s.RecoverExpired(context.Background())
			if err != nil || len(expired) != 0 {
				t.Fatalf("RecoverExpired after success: expired=%+v err=%v", expired, err)
			}
			if processed, err := coord.ProcessOnce(context.Background()); err != nil || processed {
				t.Fatalf("ProcessOnce after success: processed=%v err=%v", processed, err)
			}
		})
	}
}

func TestCoordinatorTruthTable(t *testing.T) {
	baseCharge, baseFloat, baseLow := 58.4, 58.0, 44.0
	targetCharge, targetFloat, targetLow := 56.0, 54.0, 44.0
	type resultExpectation struct {
		parentStatus string
		finalReason  string
		outcome      string
		rollback     string
		fields       map[string]string
		readback     *[3]float64
		wantWrites   []string
		wantReads    []string
		wantChildren []string
	}
	cases := []struct {
		name       string
		configure  func(sim *coordSim)
		baseCharge float64
		baseFloat  float64
		baseLow    float64
		target     string
		expect     resultExpectation
	}{
		{
			name: "row1 baseline read failed",
			configure: func(sim *coordSim) {
				sim.readBehaviors["read:baseline"] = readSimBehavior{outcome: "failed", failDetail: "HEEP1 timeout"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:    map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"},
				wantReads: []string{"read:baseline"}, wantChildren: []string{coordinatedBaselineStepKey},
			},
		},
		{
			name: "row2 baseline read unknown",
			configure: func(sim *coordSim) {
				sim.readBehaviors["read:baseline"] = readSimBehavior{outcome: "unknown", failDetail: "no final"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusUnknown, finalReason: "unknown", outcome: drivers.CoordinatedOutcomeUnknown, rollback: drivers.CoordinatedRollbackNone,
				fields:    map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"},
				wantReads: []string{"read:baseline"}, wantChildren: []string{coordinatedBaselineStepKey},
			},
		},
		{
			name: "row3 baseline compile validation failed",
			configure: func(sim *coordSim) {
				sim.readBehaviors["read:baseline"] = readSimBehavior{sensors: voltageSensors(54.0, 58.0, 44.0)}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:    map[string]string{"low_voltage": "not_applied", "charge_voltage": "not_applied", "float_voltage": "not_applied"},
				readback:  &[3]float64{54.0, 58.0, 44.0},
				wantReads: []string{"read:baseline"}, wantChildren: []string{coordinatedBaselineStepKey},
			},
		},
		{
			name: "row6 all writes ACK but readback stayed at baseline",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{sensors: voltageSensors(58.4, 58.0, 44.0), apply: boolPtr(false)}
				sim.writeBehaviors["write:2"] = writeSimBehavior{sensors: voltageSensors(58.4, 58.0, 44.0), apply: boolPtr(false)}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "not_applied"},
				readback:     &[3]float64{58.4, 58.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=56.0"},
				wantReads:    []string{"read:baseline"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "write:2"},
			},
		},
		{
			name: "row7 all writes ACK but readback mismatch triggers rollback",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:2"] = writeSimBehavior{sensors: voltageSensors(57.0, 54.0, 44.0), apply: boolPtr(false)}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeRolledBack, rollback: drivers.CoordinatedRollbackComplete,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "rolled_back", "float_voltage": "rolled_back"},
				readback:     &[3]float64{58.4, 58.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=56.0", "rollback:1 charge_voltage=58.4", "rollback:2 float_voltage=58.0"},
				wantReads:    []string{"read:baseline"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "write:2", "rollback:1", "rollback:2"},
			},
		},
		{
			name: "row10 forward FAILED, inspection read baseline, no rollback",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rejected"},
				readback:     &[3]float64{58.4, 58.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1"},
			},
		},
		{
			name: "row17 node rejected but device reached target, rollback",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed", apply: boolPtr(true)}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeRolledBack, rollback: drivers.CoordinatedRollbackComplete,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rolled_back"},
				readback:     &[3]float64{58.4, 58.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "rollback:1 float_voltage=58.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1", "rollback:1"},
			},
		},
		{
			name: "row12 compensation failed and final readback readable -> partial",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed", apply: boolPtr(true)}
				sim.writeBehaviors["rollback:1"] = writeSimBehavior{outcome: "failed"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomePartial, rollback: drivers.CoordinatedRollbackIncomplete,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rollback_failed"},
				readback:     &[3]float64{58.4, 54.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "rollback:1 float_voltage=58.0"},
				wantReads:    []string{"read:baseline", "inspect:1", "final:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1", "rollback:1", "final:1"},
			},
		},
		{
			name: "row13 compensation attempted but final readback unavailable -> unknown",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed", apply: boolPtr(true)}
				sim.writeBehaviors["rollback:1"] = writeSimBehavior{outcome: "failed"}
				sim.readBehaviors["final:1"] = readSimBehavior{outcome: "failed"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusUnknown, finalReason: "unknown", outcome: drivers.CoordinatedOutcomeUnknown, rollback: drivers.CoordinatedRollbackIncomplete,
				fields:       map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"},
				wantWrites:   []string{"write:1 float_voltage=54.0", "rollback:1 float_voltage=58.0"},
				wantReads:    []string{"read:baseline", "inspect:1", "final:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1", "rollback:1", "final:1"},
			},
		},
		{
			name: "row14 forward failed and inspection read failed -> unknown",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed"}
				sim.readBehaviors["inspect:1"] = readSimBehavior{outcome: "failed"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusUnknown, finalReason: "unknown", outcome: drivers.CoordinatedOutcomeUnknown, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"},
				wantWrites:   []string{"write:1 float_voltage=54.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1"},
			},
		},
		{
			name: "row15 forward failed without physical attempt -> failed",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "reject"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "not_applied"},
				readback:     &[3]float64{58.4, 58.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1"},
			},
		},
		{
			name: "row16 all writes succeeded but snapshot missing -> inspect repair succeeds",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:2"] = writeSimBehavior{verifiedJSON: `[{"name":"write_ack","value":1}]`}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusSucceeded, finalReason: "final_succeeded", outcome: drivers.CoordinatedOutcomeSucceeded, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "applied"},
				readback:     &[3]float64{56.0, 54.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=56.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "write:2", "inspect:1"},
			},
		},
		{
			name: "row16 snapshot missing and repair read failed -> unknown",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:2"] = writeSimBehavior{verifiedJSON: `[{"name":"write_ack","value":1}]`}
				sim.readBehaviors["inspect:1"] = readSimBehavior{outcome: "failed"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusUnknown, finalReason: "unknown", outcome: drivers.CoordinatedOutcomeUnknown, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"},
				wantWrites:   []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=56.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "write:2", "inspect:1"},
			},
		},
		{
			name: "row20 compensation had no physical attempt -> partial without fictional rollback",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed", apply: boolPtr(true)}
				sim.writeBehaviors["rollback:1"] = writeSimBehavior{outcome: "reject"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomePartial, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rejected"},
				readback:     &[3]float64{58.4, 54.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "rollback:1 float_voltage=58.0"},
				wantReads:    []string{"read:baseline", "inspect:1", "final:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1", "rollback:1", "final:1"},
			},
		},
		{
			name: "forward write UNKNOWN then inspection baseline -> failed",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "unknown", failDetail: "no final"}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rejected"},
				readback:     &[3]float64{58.4, 58.0, 44.0},
				wantWrites:   []string{"write:1 float_voltage=54.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1"},
			},
		},
		{
			name: "baseline read empty snapshot -> failed",
			configure: func(sim *coordSim) {
				sim.readBehaviors["read:baseline"] = readSimBehavior{verifiedJSON: `[]`}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown"},
				wantReads:    []string{"read:baseline"},
				wantChildren: []string{coordinatedBaselineStepKey},
			},
		},
		{
			name: "row18 external change on unmanaged field still succeeds",
			configure: func(sim *coordSim) {
				sim.onWrite = func(sim *coordSim, stepKey string) {
					if stepKey == "write:2" {
						sim.low = 43.0
					}
				}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusSucceeded, finalReason: "final_succeeded", outcome: drivers.CoordinatedOutcomeSucceeded, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "external_changed", "charge_voltage": "applied", "float_voltage": "applied"},
				readback:     &[3]float64{56.0, 54.0, 43.0},
				wantWrites:   []string{"write:1 float_voltage=54.0", "write:2 charge_voltage=56.0"},
				wantReads:    []string{"read:baseline"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "write:2"},
			},
		},
		{
			name: "external change on unattempted and unmanaged fields never rolls back",
			configure: func(sim *coordSim) {
				sim.writeBehaviors["write:1"] = writeSimBehavior{outcome: "failed"}
				sim.onRead = func(sim *coordSim, stepKey string) {
					if stepKey == "inspect:1" {
						sim.charge = 59.0
						sim.low = 43.0
					}
				}
			},
			baseCharge: baseCharge, baseFloat: baseFloat, baseLow: baseLow,
			target: targetParams(targetCharge, targetFloat, targetLow),
			expect: resultExpectation{
				parentStatus: StatusFailed, finalReason: "final_failed", outcome: drivers.CoordinatedOutcomeFailed, rollback: drivers.CoordinatedRollbackNone,
				fields:       map[string]string{"low_voltage": "external_changed", "charge_voltage": "external_changed", "float_voltage": "rejected"},
				readback:     &[3]float64{59.0, 58.0, 43.0},
				wantWrites:   []string{"write:1 float_voltage=54.0"},
				wantReads:    []string{"read:baseline", "inspect:1"},
				wantChildren: []string{coordinatedBaselineStepKey, "write:1", "inspect:1"},
			},
		},
	}
	for i, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			s, coord, edge, db := setupCoordinatedEnv(t)
			parent := createCoordinatedParent(t, s, edge, tc.target, fmt.Sprintf("coord-truth-%03d", i))
			sim := newCoordSim(t, s, coord, edge, db, parent.CommandID, tc.baseCharge, tc.baseFloat, tc.baseLow)
			tc.configure(sim)
			sim.run()
			final := sim.parent()
			if final.Status != tc.expect.parentStatus || final.FinalReason != tc.expect.finalReason {
				t.Fatalf("parent status/finalReason=%s/%s, want %s/%s (detail=%s)", final.Status, final.FinalReason, tc.expect.parentStatus, tc.expect.finalReason, final.ResultDetailJSON)
			}
			tx := sim.txRow()
			wantTxState := models.CommandTransactionStateFailed
			if tc.expect.parentStatus == StatusSucceeded {
				wantTxState = models.CommandTransactionStateDone
			} else if tc.expect.parentStatus == StatusUnknown {
				wantTxState = models.CommandTransactionStateUnknown
			}
			if tx.State != wantTxState || tx.ChannelLocked || tx.LeaseOwner != "" {
				t.Fatalf("transaction final=%+v, want state=%s locked=false", tx, wantTxState)
			}
			detail := parseResultDetail(t, final)
			if detail.Outcome != tc.expect.outcome || detail.Rollback != tc.expect.rollback {
				t.Fatalf("result detail outcome/rollback=%s/%s, want %s/%s (message=%s)", detail.Outcome, detail.Rollback, tc.expect.outcome, tc.expect.rollback, detail.Message)
			}
			requireFieldOutcomes(t, detail, tc.expect.fields)
			if tc.expect.readback != nil {
				requireReadback(t, detail, tc.expect.readback[0], tc.expect.readback[1], tc.expect.readback[2])
			}
			if len(sim.writeEvents) != len(tc.expect.wantWrites) {
				t.Fatalf("write events=%v, want %v", sim.writeEvents, tc.expect.wantWrites)
			}
			for j := range tc.expect.wantWrites {
				if sim.writeEvents[j] != tc.expect.wantWrites[j] {
					t.Errorf("write event %d=%q, want %q (all=%v)", j, sim.writeEvents[j], tc.expect.wantWrites[j], sim.writeEvents)
				}
			}
			if len(sim.readEvents) != len(tc.expect.wantReads) {
				t.Fatalf("read events=%v, want %v", sim.readEvents, tc.expect.wantReads)
			}
			for j := range tc.expect.wantReads {
				if sim.readEvents[j] != tc.expect.wantReads[j] {
					t.Errorf("read event %d=%q, want %q (all=%v)", j, sim.readEvents[j], tc.expect.wantReads[j], sim.readEvents)
				}
			}
			children := listChildren(t, db, parent.CommandID)
			if strings.Join(childStepKeys(children), ",") != strings.Join(tc.expect.wantChildren, ",") {
				t.Fatalf("children=%v, want %v", childStepKeys(children), tc.expect.wantChildren)
			}
			if strings.Contains(tc.expect.outcome, "unknown") || tc.expect.parentStatus == StatusFailed || tc.expect.parentStatus == StatusUnknown {
				// failure_detail fallback must be available through Service.Get/List.
				if tc.expect.outcome != drivers.CoordinatedOutcomeSucceeded {
					loaded, err := s.Get(context.Background(), parent.CommandID)
					if err != nil {
						t.Fatalf("Get parent: %v", err)
					}
					if loaded.FailureDetail == "" || loaded.FailureDetail != detail.Message {
						t.Errorf("failure_detail=%q, want result_detail.message %q", loaded.FailureDetail, detail.Message)
					}
				}
			}
		})
	}
}
