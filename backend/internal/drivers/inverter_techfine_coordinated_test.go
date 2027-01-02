package drivers

import (
	"encoding/json"
	"fmt"
	"math"
	"testing"
)

func tfVoltageSensors(charge, floatVoltage, low float64) []SensorData {
	return []SensorData{
		{Name: "eeprom_charge_voltage", Value: charge, Unit: "V"},
		{Name: "eeprom_float_voltage", Value: floatVoltage, Unit: "V"},
		{Name: "eeprom_low_voltage", Value: low, Unit: "V"},
	}
}

func tfProfileParams(t *testing.T, low, charge, floatVoltage float64) json.RawMessage {
	t.Helper()
	return json.RawMessage(fmt.Sprintf("{\"low_voltage\":%.1f,\"charge_voltage\":%.1f,\"float_voltage\":%.1f}", low, charge, floatVoltage))
}

func tfStepParams(t *testing.T, forward []CoordinatedWriteStep) []string {
	t.Helper()
	out := make([]string, 0, len(forward))
	for _, step := range forward {
		out = append(out, step.Param)
	}
	return out
}

func tfApplyVoltageStepForTest(state *tfBatteryVoltageValues, step CoordinatedWriteStep) error {
	if _, ok := tfBatteryVoltageSpec(step.Param); !ok {
		return fmt.Errorf("unknown field %q", step.Param)
	}
	state.set(step.Param, step.Value)
	if !(state.Charge > state.Float) {
		return fmt.Errorf("illegal intermediate state: charge %.2f <= float %.2f", state.Charge, state.Float)
	}
	return nil
}

func TestBatteryVoltageProfileMetadataAndCoordinatedContract(t *testing.T) {
	d := &TechfineInverterDriver{}
	var _ ControlActionCoordinatedCompiler = d
	var profile ControlAction
	var internal ControlAction
	for _, action := range d.ControlActions() {
		switch action.ID {
		case BatteryVoltageProfileActionID:
			profile = action
		case InternalSetBatteryVoltageFieldActionID:
			internal = action
		}
	}
	if profile.ID == "" {
		t.Fatalf("missing %s action", BatteryVoltageProfileActionID)
	}
	if profile.Version != 2 || profile.ExecutionShape != "coordinated_sequence" || profile.Risk != "high" || !profile.AtMostOnce || profile.Internal {
		t.Fatalf("unexpected profile metadata: %+v", profile)
	}
	if profile.Setting == nil || len(profile.Setting.Fields) != 3 || len(profile.Parameters) != 3 {
		t.Fatalf("profile must retain parameters and 3 Setting fields: %+v", profile)
	}
	if profile.MaxSteps != 4 {
		t.Fatalf("profile MaxSteps=%d, want 4", profile.MaxSteps)
	}
	if internal.ID == "" {
		t.Fatalf("missing %s action", InternalSetBatteryVoltageFieldActionID)
	}
	if !internal.Internal || internal.Version != 1 || internal.ExecutionShape != "bounded_sequence" || internal.Risk != "high" || !internal.AtMostOnce || internal.MaxSteps != 2 || internal.Verification != "readback" {
		t.Fatalf("unexpected internal action metadata: %+v", internal)
	}
	if len(internal.Parameters) != 2 || internal.Parameters[0].Name != "field" || internal.Parameters[1].Name != "voltage" {
		t.Fatalf("unexpected internal parameters: %+v", internal.Parameters)
	}
}

func TestBatteryVoltageStaticValidation(t *testing.T) {
	d := &TechfineInverterDriver{}
	valid := []struct {
		name string
		low  float64
		ch   float64
		fl   float64
	}{
		{"nominal", 44.0, 58.4, 58.0},
		{"boundary min", 10.5, 12.1, 12.0},
		{"boundary max", 50.0, 62.0, 61.9},
		{"accident target", 44.0, 56.0, 54.0},
	}
	for _, tc := range valid {
		if err := d.ValidateControlActionCoordinated(BatteryVoltageProfileActionID, tfProfileParams(t, tc.low, tc.ch, tc.fl)); err != nil {
			t.Errorf("%s: valid target rejected: %v", tc.name, err)
		}
	}
	invalid := []string{
		"{\"low_voltage\":44.0,\"charge_voltage\":54.0,\"float_voltage\":54.0}",
		"{\"low_voltage\":44.0,\"charge_voltage\":53.9,\"float_voltage\":54.0}",
		"{\"low_voltage\":10.4,\"charge_voltage\":58.4,\"float_voltage\":58.0}",
		"{\"low_voltage\":50.1,\"charge_voltage\":58.4,\"float_voltage\":58.0}",
		"{\"low_voltage\":44.0,\"charge_voltage\":11.9,\"float_voltage\":12.0}",
		"{\"low_voltage\":44.0,\"charge_voltage\":62.1,\"float_voltage\":60.0}",
		"{\"low_voltage\":44.0,\"charge_voltage\":58.4,\"float_voltage\":62.1}",
		"{\"low_voltage\":44.0,\"charge_voltage\":58.45,\"float_voltage\":58.0}",
		"{\"low_voltage\":44.0,\"charge_voltage\":58.4}",
		"{\"low_voltage\":44.0,\"charge_voltage\":\"58.4\",\"float_voltage\":58.0}",
		"{\"low_voltage\":44.0,\"charge_voltage\":null,\"float_voltage\":58.0}",
		"{}",
		"not-json",
	}
	for _, params := range invalid {
		if err := d.ValidateControlActionCoordinated(BatteryVoltageProfileActionID, json.RawMessage(params)); err == nil {
			t.Errorf("invalid target %s accepted", params)
		}
	}
	if err := d.ValidateControlActionCoordinated("set_work_mode", json.RawMessage(`{"mode":"SUB"}`)); err == nil {
		t.Fatal("non-coordinated action must be rejected by coordinated validator")
	}
	if err := d.ValidateControlActionCoordinated(BatteryVoltageProfileActionID, nil); err == nil {
		t.Fatal("empty params must be rejected")
	}
}

func TestBatteryVoltageCompileOrderAndRollback(t *testing.T) {
	d := &TechfineInverterDriver{}
	cases := []struct {
		name         string
		baseLow      float64
		baseCharge   float64
		baseFloat    float64
		targetLow    float64
		targetCharge float64
		targetFloat  float64
		wantForward  []string
	}{
		{"accident: both down, target charge <= baseline float", 44, 58.4, 58.0, 44, 56.0, 54.0, []string{"float_voltage", "charge_voltage"}},
		{"both up", 44, 58.4, 58.0, 44, 59.0, 58.5, []string{"charge_voltage", "float_voltage"}},
		{"drop but new charge > old float", 44, 58.4, 58.0, 44, 58.2, 54.0, []string{"charge_voltage", "float_voltage"}},
		{"boundary C1 == F0", 44, 58.4, 58.0, 44, 58.0, 54.0, []string{"float_voltage", "charge_voltage"}},
		{"only float", 44, 58.4, 58.0, 44, 58.4, 54.0, []string{"float_voltage"}},
		{"only charge", 44, 58.4, 58.0, 44, 59.0, 58.0, []string{"charge_voltage"}},
		{"low plus both down", 44, 58.4, 58.0, 43, 56.0, 54.0, []string{"low_voltage", "float_voltage", "charge_voltage"}},
		{"only low", 44, 58.4, 58.0, 43, 58.4, 58.0, []string{"low_voltage"}},
		{"no change", 44, 58.4, 58.0, 44, 58.4, 58.0, nil},
		{"boundary low/charge/float min", 10.5, 12.1, 12.0, 10.5, 12.1, 12.0, nil},
	}
	for _, tc := range cases {
		plan, err := d.CompileControlActionCoordinated(BatteryVoltageProfileActionID,
			tfProfileParams(t, tc.targetLow, tc.targetCharge, tc.targetFloat),
			tfVoltageSensors(tc.baseCharge, tc.baseFloat, tc.baseLow))
		if err != nil {
			t.Fatalf("%s: compile: %v", tc.name, err)
		}
		gotForward := tfStepParams(t, plan.Forward)
		if fmt.Sprint(gotForward) != fmt.Sprint(tc.wantForward) {
			t.Errorf("%s: forward=%v, want %v", tc.name, gotForward, tc.wantForward)
		}
		if len(plan.Rollback) != len(plan.Forward) {
			t.Fatalf("%s: rollback length %d != forward %d", tc.name, len(plan.Rollback), len(plan.Forward))
		}
		baseline := tfBatteryVoltageValues{Low: tc.baseLow, Charge: tc.baseCharge, Float: tc.baseFloat}
		for i, step := range plan.Forward {
			reverse := plan.Rollback[len(plan.Rollback)-1-i]
			if reverse.Param != step.Param || !tfBatteryVoltageEqual(reverse.Value, baseline.get(step.Param)) {
				t.Errorf("%s: rollback reverse[%d]=%+v, want %s=%.1f", tc.name, len(plan.Rollback)-1-i, reverse, step.Param, baseline.get(step.Param))
			}
		}
	}
}

func TestBatteryVoltageCompileRejectsMalformedBaseline(t *testing.T) {
	d := &TechfineInverterDriver{}
	params := tfProfileParams(t, 44, 56, 54)
	bad := []struct {
		name string
		obs  []SensorData
	}{
		{"empty", nil},
		{"missing float", []SensorData{{Name: "eeprom_charge_voltage", Value: 58.4}, {Name: "eeprom_low_voltage", Value: 44}}},
		{"duplicate charge", []SensorData{{Name: "eeprom_charge_voltage", Value: 58.4}, {Name: "eeprom_charge_voltage", Value: 58.4}, {Name: "eeprom_float_voltage", Value: 58.0}, {Name: "eeprom_low_voltage", Value: 44}}},
		{"out of range", tfVoltageSensors(99, 58.0, 44)},
		{"over precision", tfVoltageSensors(58.45, 58.0, 44)},
		{"charge <= float", tfVoltageSensors(54.0, 58.0, 44)},
	}
	for _, tc := range bad {
		if _, err := d.CompileControlActionCoordinated(BatteryVoltageProfileActionID, params, tc.obs); err == nil {
			t.Errorf("%s: malformed baseline accepted", tc.name)
		}
	}
}

func TestBatteryVoltageRollbackScope(t *testing.T) {
	d := &TechfineInverterDriver{}
	params := tfProfileParams(t, 44, 56, 54)
	baseline := tfVoltageSensors(58.4, 58.0, 44)
	plan, err := d.CompileControlActionCoordinated(BatteryVoltageProfileActionID, params, baseline)
	if err != nil {
		t.Fatal(err)
	}
	// Forward = [float 54.0, charge 56.0]. Only float was physically attempted.
	observed := tfVoltageSensors(58.4, 54.0, 44)
	steps, err := d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, []string{"float_voltage"}, observed)
	if err != nil {
		t.Fatalf("rollback attempted subset: %v", err)
	}
	if len(steps) != 1 || steps[0].Param != "float_voltage" || !tfBatteryVoltageEqual(steps[0].Value, 58.0) {
		t.Fatalf("rollback steps=%+v, want only float=58.0", steps)
	}
	// External change to the unattempted charge field must NOT be rolled back.
	observedExternal := tfVoltageSensors(56.0, 54.0, 44)
	steps, err = d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, []string{"float_voltage"}, observedExternal)
	if err != nil {
		t.Fatalf("rollback with external change: %v", err)
	}
	if len(steps) != 1 || steps[0].Param != "float_voltage" {
		t.Fatalf("unattempted external field leaked into rollback: %+v", steps)
	}
	// Both attempted and both differ: reverse forward order, baseline values.
	observedBoth := tfVoltageSensors(56.0, 54.0, 44)
	steps, err = d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, []string{"float_voltage", "charge_voltage"}, observedBoth)
	if err != nil {
		t.Fatalf("rollback both: %v", err)
	}
	if len(steps) != 2 || steps[0].Param != "charge_voltage" || !tfBatteryVoltageEqual(steps[0].Value, 58.4) || steps[1].Param != "float_voltage" || !tfBatteryVoltageEqual(steps[1].Value, 58.0) {
		t.Fatalf("rollback both=%+v, want charge=58.4 then float=58.0", steps)
	}
	// Attempted field already at baseline is skipped.
	observedBaseline := tfVoltageSensors(58.4, 58.0, 44)
	steps, err = d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, []string{"float_voltage", "charge_voltage"}, observedBaseline)
	if err != nil || len(steps) != 0 {
		t.Fatalf("baseline fields must not be rolled back: steps=%+v err=%v", steps, err)
	}
	// Unattempted external change on non-managed low field is ignored too.
	observedLowExternal := tfVoltageSensors(58.4, 54.0, 45.0)
	steps, err = d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, []string{"float_voltage"}, observedLowExternal)
	if err != nil || len(steps) != 1 || steps[0].Param != "float_voltage" {
		t.Fatalf("non-managed external change must not rollback: %+v err=%v", steps, err)
	}
	// Malformed observed / tampered plan must fail closed.
	if _, err := d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, []string{"float_voltage"}, tfVoltageSensors(58.4, 58.0, 0)); err == nil {
		t.Fatal("out-of-range current readback must fail")
	}
	badPlan := CoordinatedPlan{Forward: []CoordinatedWriteStep{{Param: "charge_voltage", Value: 56.0}}, Rollback: []CoordinatedWriteStep{{Param: "float_voltage", Value: 58.0}}}
	if _, err := d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, badPlan, []string{"charge_voltage"}, observedBoth); err == nil {
		t.Fatal("tampered rollback plan must fail")
	}
}

func TestBatteryVoltageEvaluateTruthTable(t *testing.T) {
	d := &TechfineInverterDriver{}
	params := tfProfileParams(t, 44, 56, 54) // changes float 58->54, charge 58.4->56
	baseline := tfVoltageSensors(58.4, 58.0, 44)
	plan, err := d.CompileControlActionCoordinated(BatteryVoltageProfileActionID, params, baseline)
	if err != nil {
		t.Fatal(err)
	}
	fields := func(v CoordinatedVerdict) map[string]string {
		out := map[string]string{}
		for _, f := range v.Fields {
			out[f.Param] = f.Outcome
		}
		return out
	}
	type testCase struct {
		name      string
		observed  []SensorData
		state     CoordinatedExecutionState
		outcome   string
		rollback  string
		fieldWant map[string]string
	}
	cases := []testCase{
		{
			name:     "success",
			observed: tfVoltageSensors(56.0, 54.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded: []string{"float_voltage", "charge_voltage"},
			},
			outcome:  "succeeded",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "applied", "float_voltage": "applied",
			},
		},
		{
			name:     "success with external non-managed change",
			observed: tfVoltageSensors(56.0, 54.0, 45),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded: []string{"float_voltage", "charge_voltage"},
			},
			outcome:  "succeeded",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "external_changed", "charge_voltage": "applied", "float_voltage": "applied",
			},
		},
		{
			name:     "all writes succeeded but device stayed baseline, no compensation",
			observed: tfVoltageSensors(58.4, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded: []string{"float_voltage", "charge_voltage"},
				FailureCause:     "readback mismatch",
			},
			outcome:  "failed",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "not_applied",
			},
		},
		{
			name:     "all writes succeeded, readback mismatch, compensation restored baseline",
			observed: tfVoltageSensors(58.4, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted:  []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded:  []string{"float_voltage", "charge_voltage"},
				RollbackAttempted: []string{"float_voltage", "charge_voltage"},
				RollbackSucceeded: []string{"float_voltage", "charge_voltage"},
				Compensation:      true,
				FailureCause:      "readback mismatch",
			},
			outcome:  "rolled_back",
			rollback: "complete",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "rolled_back", "float_voltage": "rolled_back",
			},
		},
		{
			name:     "compensation incomplete",
			observed: tfVoltageSensors(56.0, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted:  []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded:  []string{"float_voltage", "charge_voltage"},
				RollbackAttempted: []string{"float_voltage", "charge_voltage"},
				RollbackSucceeded: []string{"float_voltage", "charge_voltage"},
				Compensation:      true,
			},
			outcome:  "partial",
			rollback: "incomplete",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "rollback_failed", "float_voltage": "rolled_back",
			},
		},
		{
			name:     "two-field forward: first succeeded, second NAK unchanged, compensation first",
			observed: tfVoltageSensors(58.4, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted:  []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded:  []string{"float_voltage"},
				ForwardFailed:     []string{"charge_voltage"},
				RollbackAttempted: []string{"float_voltage"},
				RollbackSucceeded: []string{"float_voltage"},
				Compensation:      true,
				FailureCause:      "device returned NAK",
			},
			outcome:  "rolled_back",
			rollback: "complete",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "rejected", "float_voltage": "rolled_back",
			},
		},
		{
			name:     "failed field changed then rolled back together with first success",
			observed: tfVoltageSensors(58.4, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted:  []string{"float_voltage", "charge_voltage"},
				ForwardSucceeded:  []string{"float_voltage"},
				ForwardFailed:     []string{"charge_voltage"},
				RollbackAttempted: []string{"float_voltage", "charge_voltage"},
				RollbackSucceeded: []string{"float_voltage", "charge_voltage"},
				Compensation:      true,
				FailureCause:      "node success=false after partial readback",
			},
			outcome:  "rolled_back",
			rollback: "complete",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "rolled_back", "float_voltage": "rolled_back",
			},
		},
		{
			name:     "first write rejected, check read baseline, no compensation",
			observed: tfVoltageSensors(58.4, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage"},
				ForwardFailed:    []string{"float_voltage"},
				FailureCause:     "device returned NAK",
			},
			outcome:  "failed",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rejected",
			},
		},
		{
			name:     "unattempted managed field externally changed, attempted field rejected",
			observed: tfVoltageSensors(56.0, 58.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage"},
				ForwardFailed:    []string{"float_voltage"},
				FailureCause:     "device returned NAK",
			},
			outcome:  "failed",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "external_changed", "float_voltage": "rejected",
			},
		},
		{
			name:     "node failed but final readback equals target: never succeeded",
			observed: tfVoltageSensors(56.0, 54.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage", "charge_voltage"},
				ForwardFailed:    []string{"charge_voltage"},
				FailureCause:     "node success=false",
			},
			outcome:  "partial",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "rejected", "float_voltage": "applied",
			},
		},
		{
			name:     "T/A scope: incomplete forward attempt cannot be success",
			observed: tfVoltageSensors(56.0, 54.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage"},
				ForwardSucceeded: []string{"float_voltage"},
			},
			outcome:  "partial",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "external_changed", "float_voltage": "applied",
			},
		},
		{
			name:     "final readback unavailable",
			observed: nil,
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage", "charge_voltage"},
				ForwardFailed:    []string{"charge_voltage"},
				FailureCause:     "readback timeout",
			},
			outcome:  "unknown",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown",
			},
		},
		{
			name:     "rolled_back with external changes to untried and non-managed fields",
			observed: tfVoltageSensors(56.0, 58.0, 45),
			state: CoordinatedExecutionState{
				ForwardAttempted:  []string{"float_voltage"},
				ForwardFailed:     []string{"float_voltage"},
				RollbackAttempted: []string{"float_voltage"},
				RollbackSucceeded: []string{"float_voltage"},
				Compensation:      true,
				FailureCause:      "device returned NAK",
			},
			outcome:  "rolled_back",
			rollback: "complete",
			fieldWant: map[string]string{
				"low_voltage": "external_changed", "charge_voltage": "external_changed", "float_voltage": "rolled_back",
			},
		},
		{
			name:     "no physical compensation leaves managed field changed",
			observed: tfVoltageSensors(58.4, 54.0, 44),
			state: CoordinatedExecutionState{
				ForwardAttempted: []string{"float_voltage"},
				ForwardFailed:    []string{"float_voltage"},
				FailureCause:     "device returned NAK",
			},
			outcome:  "partial",
			rollback: "none",
			fieldWant: map[string]string{
				"low_voltage": "unchanged", "charge_voltage": "not_applied", "float_voltage": "rejected",
			},
		},
		{
			name:     "final readback unreadable after compensation",
			observed: []SensorData{{Name: "eeprom_charge_voltage", Value: 56}},
			state: CoordinatedExecutionState{
				ForwardAttempted:  []string{"float_voltage", "charge_voltage"},
				ForwardFailed:     []string{"charge_voltage"},
				RollbackAttempted: []string{"float_voltage", "charge_voltage"},
				RollbackSucceeded: []string{"float_voltage", "charge_voltage"},
				Compensation:      true,
			},
			outcome:  "unknown",
			rollback: "incomplete",
			fieldWant: map[string]string{
				"low_voltage": "unknown", "charge_voltage": "unknown", "float_voltage": "unknown",
			},
		},
	}
	for _, tc := range cases {
		verdict, err := d.EvaluateControlActionCoordinated(BatteryVoltageProfileActionID, params, baseline, tc.observed, plan, tc.state)
		if err != nil {
			t.Fatalf("%s: evaluate: %v", tc.name, err)
		}
		if verdict.Outcome != tc.outcome || verdict.Rollback != tc.rollback {
			t.Errorf("%s: outcome/rollback=%s/%s, want %s/%s (msg=%s)", tc.name, verdict.Outcome, verdict.Rollback, tc.outcome, tc.rollback, verdict.Message)
		}
		gotFields := fields(verdict)
		for param, want := range tc.fieldWant {
			if gotFields[param] != want {
				t.Errorf("%s: field %s=%q, want %q (all=%v)", tc.name, param, gotFields[param], want, gotFields)
			}
		}
	}

	// Target == baseline: empty plan succeeds with all unchanged; non-managed external change stays visible.
	noopParams := tfProfileParams(t, 44, 58.4, 58.0)
	noopPlan, err := d.CompileControlActionCoordinated(BatteryVoltageProfileActionID, noopParams, baseline)
	if err != nil {
		t.Fatal(err)
	}
	if len(noopPlan.Forward) != 0 || len(noopPlan.Rollback) != 0 {
		t.Fatalf("target==baseline plan must be empty: %+v", noopPlan)
	}
	verdict, err := d.EvaluateControlActionCoordinated(BatteryVoltageProfileActionID, noopParams, baseline, baseline, noopPlan, CoordinatedExecutionState{})
	if err != nil || verdict.Outcome != "succeeded" {
		t.Fatalf("noop evaluate: %+v err=%v", verdict, err)
	}
	verdict, err = d.EvaluateControlActionCoordinated(BatteryVoltageProfileActionID, noopParams, baseline, tfVoltageSensors(58.4, 58.0, 45), noopPlan, CoordinatedExecutionState{})
	if err != nil || verdict.Outcome != "succeeded" || fields(verdict)["low_voltage"] != "external_changed" {
		t.Fatalf("noop with external change: %+v err=%v", verdict, err)
	}

	// Malformed state and tampered plan must return errors (fail-closed).
	badStates := []CoordinatedExecutionState{
		{ForwardAttempted: []string{"bogus"}},
		{ForwardAttempted: []string{"float_voltage"}, ForwardSucceeded: []string{"charge_voltage"}},
		{ForwardAttempted: []string{"float_voltage"}, RollbackAttempted: []string{"charge_voltage"}},
		{ForwardAttempted: []string{"float_voltage"}, RollbackAttempted: []string{"float_voltage"}, Compensation: true, RollbackSucceeded: []string{"charge_voltage"}},
		{Compensation: true},
	}
	for i, state := range badStates {
		if _, err := d.EvaluateControlActionCoordinated(BatteryVoltageProfileActionID, params, baseline, tfVoltageSensors(56, 54, 44), plan, state); err == nil {
			t.Errorf("bad state #%d accepted: %+v", i, state)
		}
	}
	tampered := CoordinatedPlan{
		Forward:  []CoordinatedWriteStep{{Param: "charge_voltage", Value: 56.0}, {Param: "float_voltage", Value: 54.0}},
		Rollback: plan.Rollback,
	}
	if _, err := d.EvaluateControlActionCoordinated(BatteryVoltageProfileActionID, params, baseline, tfVoltageSensors(56, 54, 44), tampered, CoordinatedExecutionState{ForwardAttempted: []string{"charge_voltage", "float_voltage"}, ForwardSucceeded: []string{"charge_voltage", "float_voltage"}}); err == nil {
		t.Fatal("tampered plan order accepted by evaluator")
	}
}

func TestBatteryVoltageCompileAndRollbackExhaustive(t *testing.T) {
	d := &TechfineInverterDriver{}
	// Exhaustive 0.1 V transition grid in a representative voltage window.
	// Every (baseline,target) pair checks: each forward step keeps C>F, final
	// state equals target, and after every possible forward prefix the scoped
	// rollback returns precisely the attempted fields and restores baseline.
	vals := make([]float64, 0, 21)
	for v := 57.0; v <= 59.0001; v += 0.1 {
		vals = append(vals, math.Round(v*10)/10)
	}
	checked := 0
	for _, c0 := range vals {
		for _, f0 := range vals {
			if !(c0 > f0) {
				continue
			}
			base := tfVoltageSensors(c0, f0, 44)
			for _, c1 := range vals {
				for _, f1 := range vals {
					if !(c1 > f1) {
						continue
					}
					params := tfProfileParams(t, 44, c1, f1)
					plan, err := d.CompileControlActionCoordinated(BatteryVoltageProfileActionID, params, base)
					if err != nil {
						t.Fatalf("compile %.1f/%.1f -> %.1f/%.1f: %v", c0, f0, c1, f1, err)
					}
					state := tfBatteryVoltageValues{Low: 44, Charge: c0, Float: f0}
					for i, step := range plan.Forward {
						if err := tfApplyVoltageStepForTest(&state, step); err != nil {
							t.Fatalf("forward %.1f/%.1f -> %.1f/%.1f step %d: %v", c0, f0, c1, f1, i, err)
						}
					}
					if !tfBatteryVoltageEqual(state.Charge, c1) || !tfBatteryVoltageEqual(state.Float, f1) {
						t.Fatalf("final state=%.1f/%.1f, want %.1f/%.1f", state.Charge, state.Float, c1, f1)
					}
					for prefix := 0; prefix <= len(plan.Forward); prefix++ {
						current := tfBatteryVoltageValues{Low: 44, Charge: c0, Float: f0}
						attempted := make([]string, 0, prefix)
						for i := 0; i < prefix; i++ {
							if err := tfApplyVoltageStepForTest(&current, plan.Forward[i]); err != nil {
								t.Fatalf("prefix forward: %v", err)
							}
							attempted = append(attempted, plan.Forward[i].Param)
						}
						steps, err := d.RollbackControlActionCoordinated(BatteryVoltageProfileActionID, params, plan, attempted, tfVoltageSensors(current.Charge, current.Float, current.Low))
						if err != nil {
							t.Fatalf("rollback %.1f/%.1f -> %.1f/%.1f prefix %d: %v", c0, f0, c1, f1, prefix, err)
						}
						for _, step := range steps {
							if err := tfApplyVoltageStepForTest(&current, step); err != nil {
								t.Fatalf("rollback step illegal %.1f/%.1f -> %.1f/%.1f prefix %d: %v", c0, f0, c1, f1, prefix, err)
							}
						}
						if !tfBatteryVoltageEqual(current.Charge, c0) || !tfBatteryVoltageEqual(current.Float, f0) || !tfBatteryVoltageEqual(current.Low, 44) {
							t.Fatalf("rollback %.1f/%.1f -> %.1f/%.1f prefix %d ended %.1f/%.1f", c0, f0, c1, f1, prefix, current.Charge, current.Float)
						}
					}
					checked++
				}
			}
		}
	}
	if checked < 40000 {
		t.Fatalf("exhaustive transition coverage too small: %d", checked)
	}

	// Full-range direction check at 0.1 V granularity for representative
	// baselines/targets (all legal C>F pairs from 12.0 to 62.0).
	full := make([]float64, 0, 501)
	for v := 12.0; v <= 62.0001; v += 0.1 {
		full = append(full, math.Round(v*10)/10)
	}
	fullChecked := 0
	for _, c0 := range full {
		for _, f0 := range full {
			if !(c0 > f0) {
				continue
			}
			for _, target := range [][2]float64{{12.1, 12.0}, {c0, f0 - 0.1}, {62.0, 61.9}} {
				c1, f1 := target[0], target[1]
				if !(c1 > f1) || c1 < 12 || f1 < 12 {
					continue
				}
				plan, err := tfBatteryVoltageCompilePlan(
					tfBatteryVoltageValues{Low: 44, Charge: c1, Float: f1},
					tfBatteryVoltageValues{Low: 44, Charge: c0, Float: f0},
				)
				if err != nil {
					t.Fatalf("full compile %.1f/%.1f -> %.1f/%.1f: %v", c0, f0, c1, f1, err)
				}
				state := tfBatteryVoltageValues{Low: 44, Charge: c0, Float: f0}
				for _, step := range plan.Forward {
					if err := tfApplyVoltageStepForTest(&state, step); err != nil {
						t.Fatalf("full forward %.1f/%.1f -> %.1f/%.1f: %v", c0, f0, c1, f1, err)
					}
				}
				if !tfBatteryVoltageEqual(state.Charge, c1) || !tfBatteryVoltageEqual(state.Float, f1) {
					t.Fatalf("full final state %.1f/%.1f -> %.1f/%.1f = %.1f/%.1f", c0, f0, c1, f1, state.Charge, state.Float)
				}
				fullChecked++
			}
		}
	}
	if fullChecked < 100000 {
		t.Fatalf("full-range coverage too small: %d", fullChecked)
	}

	// Low voltage is always first when changed and last when rolled back.
	lowChecked := 0
	for l0 := 40.0; l0 <= 48.0001; l0 += 0.1 {
		for l1 := 40.0; l1 <= 48.0001; l1 += 0.1 {
			l0r, l1r := math.Round(l0*10)/10, math.Round(l1*10)/10
			plan, err := tfBatteryVoltageCompilePlan(
				tfBatteryVoltageValues{Low: l1r, Charge: 56.0, Float: 54.0},
				tfBatteryVoltageValues{Low: l0r, Charge: 58.4, Float: 58.0},
			)
			if err != nil {
				t.Fatalf("low compile %.1f->%.1f: %v", l0r, l1r, err)
			}
			if !tfBatteryVoltageEqual(l0r, l1r) {
				if len(plan.Forward) != 3 || plan.Forward[0].Param != "low_voltage" || plan.Rollback[len(plan.Rollback)-1].Param != "low_voltage" {
					t.Fatalf("low %.1f->%.1f order=%+v", l0r, l1r, plan)
				}
			}
			lowChecked++
		}
	}
	if lowChecked < 6000 {
		t.Fatalf("low voltage coverage too small: %d", lowChecked)
	}
}

func TestInternalBatteryVoltageFieldAction(t *testing.T) {
	d := &TechfineInverterDriver{}
	planCases := []struct {
		field   string
		voltage float64
		prefix  string
	}{
		{BatteryVoltageFieldLow, 43.0, "PSDV43.0"},
		{BatteryVoltageFieldCharge, 56.0, "PCVV56.0"},
		{BatteryVoltageFieldFloat, 54.0, "PBFT54.0"},
	}
	for _, tc := range planCases {
		params := json.RawMessage(fmt.Sprintf("{\"field\":%q,\"voltage\":%.1f}", tc.field, tc.voltage))
		plan, err := d.CompileControlActionPlan(InternalSetBatteryVoltageFieldActionID, params)
		if err != nil {
			t.Fatalf("%s: compile: %v", tc.field, err)
		}
		if len(plan.Steps) != 2 || !plan.AtMostOnce {
			t.Fatalf("%s: plan=%+v, want exactly 2 steps/AtMostOnce", tc.field, plan)
		}
		if plan.Steps[0].Kind != "write" || plan.Steps[1].Kind != "readback" || string(plan.Steps[1].TXData) != "HEEP1\r" {
			t.Fatalf("%s: plan shape/readback wrong: %+v", tc.field, plan)
		}
		if plan.Steps[0].ReadSize != 0 || plan.Steps[1].ReadSize != 0 || plan.Steps[0].RXTimeoutMS != 1000 || plan.Steps[1].RXTimeoutMS != 1000 || plan.Steps[0].PostTXDelayMS != 100 || plan.Steps[1].PostTXDelayMS != 100 {
			t.Fatalf("%s: step timeouts/readsize wrong: %+v", tc.field, plan.Steps)
		}
		frame := plan.Steps[0].TXData
		if len(frame) != len(tc.prefix)+3 {
			t.Fatalf("%s: write frame len=%d want %d (+2 CRC +CR): %q", tc.field, len(frame), len(tc.prefix)+3, frame)
		}
		if string(frame[:len(tc.prefix)]) != tc.prefix || frame[len(frame)-1] != '\r' {
			t.Fatalf("%s: write frame prefix/CR wrong: %q", tc.field, frame)
		}
		crc := crc16XMODEM([]byte(tc.prefix))
		if frame[len(tc.prefix)] != byte(crc>>8) || frame[len(tc.prefix)+1] != byte(crc) {
			t.Fatalf("%s: CRC bytes wrong: % X want %04X", tc.field, frame[len(tc.prefix):len(tc.prefix)+2], crc)
		}
	}
	// Verify success against the packed HEEP1 fixture (charge=58.4, float=58.0, low=44.0).
	heep1 := []byte("(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 058.4 058.0 044.0 010 0 0 \r")
	verifyCases := []struct {
		field   string
		voltage float64
		sensor  string
	}{
		{BatteryVoltageFieldCharge, 58.4, "eeprom_charge_voltage"},
		{BatteryVoltageFieldFloat, 58.0, "eeprom_float_voltage"},
		{BatteryVoltageFieldLow, 44.0, "eeprom_low_voltage"},
	}
	for _, tc := range verifyCases {
		params := json.RawMessage(fmt.Sprintf("{\"field\":%q,\"voltage\":%.1f}", tc.field, tc.voltage))
		raw := encodeBatchSteps([]byte("(ACK0000\r"), heep1)
		sensors, err := d.VerifyControlAction(InternalSetBatteryVoltageFieldActionID, params, raw)
		if err != nil {
			t.Fatalf("%s: verify success: %v", tc.field, err)
		}
		// packed HEEP1 解析补全 fields[18]/[19] 后快照为 24 个传感器：write_ack + 24 = 25。
		if len(sensors) != 25 || sensors[0].Name != "write_ack" || sensors[0].Value != 1 {
			t.Fatalf("%s: verify must return write_ack + full 24-sensor HEEP1 snapshot: len=%d first=%+v", tc.field, len(sensors), sensors[0])
		}
		found := false
		for _, s := range sensors[1:] {
			if s.Name == tc.sensor && tfBatteryVoltageEqual(s.Value, tc.voltage) {
				found = true
			}
		}
		if !found {
			t.Fatalf("%s: verify snapshot missing target sensor/value", tc.field)
		}
	}
	// NAK, mismatched readback, wrong response count must fail.
	params := json.RawMessage("{\"field\":\"charge_voltage\",\"voltage\":56.0}")
	if _, err := d.VerifyControlAction(InternalSetBatteryVoltageFieldActionID, params, encodeBatchSteps([]byte("(ACK0000\r"), heep1)); err == nil {
		t.Fatal("readback mismatch accepted")
	}
	if _, err := d.VerifyControlAction(InternalSetBatteryVoltageFieldActionID, params, encodeBatchSteps([]byte("NAK\r"), heep1)); err == nil {
		t.Fatal("NAK accepted")
	}
	if _, err := d.VerifyControlAction(InternalSetBatteryVoltageFieldActionID, params, encodeBatchSteps([]byte("(ACK0000\r"))); err == nil {
		t.Fatal("missing readback step accepted")
	}
	if _, err := d.VerifyControlAction(InternalSetBatteryVoltageFieldActionID, params, encodeBatchSteps([]byte("(ACK0000\r"), []byte("(ACK0000\r"), heep1)); err == nil {
		t.Fatal("extra response step accepted")
	}
	badParams := []string{
		"{\"field\":\"bogus\",\"voltage\":56.0}",
		"{\"field\":\"charge_voltage\",\"voltage\":11.9}",
		"{\"field\":\"low_voltage\",\"voltage\":50.1}",
		"{\"field\":\"charge_voltage\",\"voltage\":56.05}",
		"{\"voltage\":56.0}",
		"{\"field\":\"charge_voltage\"}",
	}
	for _, raw := range badParams {
		if _, err := d.CompileControlActionPlan(InternalSetBatteryVoltageFieldActionID, json.RawMessage(raw)); err == nil {
			t.Errorf("bad internal params accepted: %s", raw)
		}
	}
}

func TestV1ActionPlansRemainUnchanged(t *testing.T) {
	d := &TechfineInverterDriver{}
	// set_work_mode 的 POP 码取决于 QPRTL 机型；per-device 机型上下文接入前必须 fail-closed。
	if _, err := d.CompileControlActionPlan("set_work_mode", json.RawMessage(`{"mode":"SBU"}`)); err == nil {
		t.Fatal("set_work_mode must remain gated until per-device machine type context exists")
	}
	power, err := d.CompileControlActionPlan("power_on", nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(power.Steps) != 2 || power.Steps[0].Kind != "write" || power.Steps[1].Kind != "readback" {
		t.Fatalf("power_on plan shape changed: %+v", power)
	}

	// Jiabaida v1 multi-write + finally plans must be untouched by this change.
	bms := &JiabaidaBMSDriver{}
	checks := []struct {
		action string
		params json.RawMessage
	}{
		{"write_protection_parameters", jiabaidaF2TestParams(t)},
		{"write_system_parameters", jiabaidaF3TestParams(t)},
		{"write_sn", json.RawMessage(`{"sn":"BMS-2026-001"}`)},
	}
	for _, tc := range checks {
		plan, err := bms.CompileControlActionPlan(tc.action, tc.params)
		if err != nil {
			t.Fatalf("%s: compile: %v", tc.action, err)
		}
		if !plan.AtMostOnce || !plan.RequiresFinally || len(plan.Steps) != 4 {
			t.Fatalf("%s: plan metadata changed: %+v", tc.action, plan)
		}
		kinds := []string{plan.Steps[0].Kind, plan.Steps[1].Kind, plan.Steps[2].Kind, plan.Steps[3].Kind}
		if fmt.Sprint(kinds) != fmt.Sprint([]string{"write", "write", "readback", "finally"}) {
			t.Fatalf("%s: step kinds changed: %v", tc.action, kinds)
		}
	}
}
