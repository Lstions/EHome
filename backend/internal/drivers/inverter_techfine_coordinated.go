package drivers

import (
	"encoding/json"
	"fmt"
	"math"
	"strings"
)

var _ ControlActionCoordinatedCompiler = (*TechfineInverterDriver)(nil)

// tfBatteryVoltageFieldSpec is the single source of truth for the three
// GB3024 battery voltage fields: action parameter, HEEP1 readback sensor,
// device write prefix and the existing backend parameter range/precision.
type tfBatteryVoltageFieldSpec struct {
	Param  string
	Sensor string
	Prefix string
	Min    float64
	Max    float64
}

var tfBatteryVoltageFieldSpecs = []tfBatteryVoltageFieldSpec{
	{BatteryVoltageFieldLow, "eeprom_low_voltage", "PSDV", 10.5, 50.0},
	{BatteryVoltageFieldCharge, "eeprom_charge_voltage", "PCVV", 12.0, 62.0},
	{BatteryVoltageFieldFloat, "eeprom_float_voltage", "PBFT", 12.0, 62.0},
}

func tfBatteryVoltageSpec(param string) (tfBatteryVoltageFieldSpec, bool) {
	for _, spec := range tfBatteryVoltageFieldSpecs {
		if spec.Param == param {
			return spec, true
		}
	}
	return tfBatteryVoltageFieldSpec{}, false
}

type tfBatteryVoltageValues struct {
	Low    float64
	Charge float64
	Float  float64
}

func (v tfBatteryVoltageValues) get(param string) float64 {
	switch param {
	case BatteryVoltageFieldLow:
		return v.Low
	case BatteryVoltageFieldCharge:
		return v.Charge
	case BatteryVoltageFieldFloat:
		return v.Float
	default:
		return 0
	}
}

func (v *tfBatteryVoltageValues) set(param string, value float64) {
	switch param {
	case BatteryVoltageFieldLow:
		v.Low = value
	case BatteryVoltageFieldCharge:
		v.Charge = value
	case BatteryVoltageFieldFloat:
		v.Float = value
	}
}

func tfBatteryVoltageEqual(a, b float64) bool {
	return math.Abs(a-b) <= 1e-6
}

func tfBatteryVoltageValidateValue(spec tfBatteryVoltageFieldSpec, value float64) error {
	if math.IsNaN(value) || math.IsInf(value, 0) {
		return fmt.Errorf("%s must be a finite number", spec.Param)
	}
	if value < spec.Min || value > spec.Max {
		return fmt.Errorf("%s %.1f out of range [%.1f, %.1f]", spec.Param, value, spec.Min, spec.Max)
	}
	scaled := value * 10
	if math.Abs(scaled-math.Round(scaled)) > 1e-6 {
		return fmt.Errorf("%s %.3f has more than 1 decimal place", spec.Param, value)
	}
	return nil
}

func tfBatteryVoltageValidateValues(values tfBatteryVoltageValues, requireOrder bool) error {
	for _, spec := range tfBatteryVoltageFieldSpecs {
		if err := tfBatteryVoltageValidateValue(spec, values.get(spec.Param)); err != nil {
			return err
		}
	}
	if requireOrder && values.Charge <= values.Float {
		return fmt.Errorf("charge_voltage %.1f must be greater than float_voltage %.1f", values.Charge, values.Float)
	}
	return nil
}

func tfBatteryVoltageTargetFromValues(vals map[string]json.RawMessage) (tfBatteryVoltageValues, error) {
	var out tfBatteryVoltageValues
	for _, spec := range tfBatteryVoltageFieldSpecs {
		value, err := tfParamDecimal(vals, spec.Param, spec.Min, spec.Max, 1)
		if err != nil {
			return tfBatteryVoltageValues{}, err
		}
		out.set(spec.Param, value)
	}
	if out.Charge <= out.Float {
		return tfBatteryVoltageValues{}, fmt.Errorf("techfine: charge_voltage must be greater than float_voltage")
	}
	return out, nil
}

func tfBatteryVoltageTargetFromParams(params json.RawMessage) (tfBatteryVoltageValues, error) {
	vals, err := decodeTechfineParams(params)
	if err != nil {
		return tfBatteryVoltageValues{}, err
	}
	return tfBatteryVoltageTargetFromValues(vals)
}

func tfBatteryVoltageInternalValue(field string, vals map[string]json.RawMessage) (float64, error) {
	spec, ok := tfBatteryVoltageSpec(field)
	if !ok {
		return 0, fmt.Errorf("field %q must be one of %q, %q, %q", field, BatteryVoltageFieldLow, BatteryVoltageFieldCharge, BatteryVoltageFieldFloat)
	}
	return tfParamDecimal(vals, "voltage", spec.Min, spec.Max, 1)
}

func tfBatteryVoltageWritePayload(field string, value float64) (string, error) {
	spec, ok := tfBatteryVoltageSpec(field)
	if !ok {
		return "", fmt.Errorf("unknown battery voltage field %q", field)
	}
	if err := tfBatteryVoltageValidateValue(spec, value); err != nil {
		return "", err
	}
	return fmt.Sprintf("%s%.1f", spec.Prefix, value), nil
}

// tfBatteryVoltageSnapshotFromSensors extracts the three managed voltage
// readbacks. Duplicate, missing, non-finite, out-of-range or over-precision
// values fail closed; the HEEP1 verifier remains responsible for frame shape.
func tfBatteryVoltageSnapshotFromSensors(observed []SensorData, requireOrder bool) (tfBatteryVoltageValues, error) {
	byName := make(map[string]float64, 3)
	for _, sensor := range observed {
		for _, spec := range tfBatteryVoltageFieldSpecs {
			if sensor.Name != spec.Sensor {
				continue
			}
			if _, dup := byName[sensor.Name]; dup {
				return tfBatteryVoltageValues{}, fmt.Errorf("duplicate readback sensor %q", sensor.Name)
			}
			byName[sensor.Name] = sensor.Value
		}
	}
	var out tfBatteryVoltageValues
	for _, spec := range tfBatteryVoltageFieldSpecs {
		value, ok := byName[spec.Sensor]
		if !ok {
			return tfBatteryVoltageValues{}, fmt.Errorf("readback sensor %q missing", spec.Sensor)
		}
		if err := tfBatteryVoltageValidateValue(spec, value); err != nil {
			return tfBatteryVoltageValues{}, fmt.Errorf("readback sensor %q: %w", spec.Sensor, err)
		}
		out.set(spec.Param, value)
	}
	if requireOrder && out.Charge <= out.Float {
		return tfBatteryVoltageValues{}, fmt.Errorf("baseline charge_voltage %.1f must be greater than float_voltage %.1f", out.Charge, out.Float)
	}
	return out, nil
}

func tfBatteryVoltageBaselineFromSensors(observed []SensorData) (tfBatteryVoltageValues, error) {
	return tfBatteryVoltageSnapshotFromSensors(observed, true)
}

// tfBatteryVoltageCompilePlan computes the safe Forward order and the baseline
// reverse Rollback plan. Low voltage (when changed) is always first. When both
// charge and float change: charge first iff target charge > baseline float;
// otherwise float first. This is provably safe for every legal forward prefix.
func tfBatteryVoltageCompilePlan(target, baseline tfBatteryVoltageValues) (CoordinatedPlan, error) {
	if err := tfBatteryVoltageValidateValues(target, true); err != nil {
		return CoordinatedPlan{}, err
	}
	if err := tfBatteryVoltageValidateValues(baseline, true); err != nil {
		return CoordinatedPlan{}, err
	}
	forward := make([]CoordinatedWriteStep, 0, 3)
	if !tfBatteryVoltageEqual(target.Low, baseline.Low) {
		forward = append(forward, CoordinatedWriteStep{Param: BatteryVoltageFieldLow, Value: target.Low})
	}
	chargeChanged := !tfBatteryVoltageEqual(target.Charge, baseline.Charge)
	floatChanged := !tfBatteryVoltageEqual(target.Float, baseline.Float)
	switch {
	case chargeChanged && floatChanged:
		if target.Charge > baseline.Float {
			forward = append(forward,
				CoordinatedWriteStep{Param: BatteryVoltageFieldCharge, Value: target.Charge},
				CoordinatedWriteStep{Param: BatteryVoltageFieldFloat, Value: target.Float},
			)
		} else {
			forward = append(forward,
				CoordinatedWriteStep{Param: BatteryVoltageFieldFloat, Value: target.Float},
				CoordinatedWriteStep{Param: BatteryVoltageFieldCharge, Value: target.Charge},
			)
		}
	case chargeChanged:
		forward = append(forward, CoordinatedWriteStep{Param: BatteryVoltageFieldCharge, Value: target.Charge})
	case floatChanged:
		forward = append(forward, CoordinatedWriteStep{Param: BatteryVoltageFieldFloat, Value: target.Float})
	}
	rollback := make([]CoordinatedWriteStep, 0, len(forward))
	for i := len(forward) - 1; i >= 0; i-- {
		rollback = append(rollback, CoordinatedWriteStep{
			Param: forward[i].Param,
			Value: baseline.get(forward[i].Param),
		})
	}
	return CoordinatedPlan{Forward: forward, Rollback: rollback}, nil
}

func tfBatteryVoltagePlansEqual(a, b CoordinatedPlan) bool {
	if len(a.Forward) != len(b.Forward) || len(a.Rollback) != len(b.Rollback) {
		return false
	}
	for i := range a.Forward {
		if a.Forward[i].Param != b.Forward[i].Param || !tfBatteryVoltageEqual(a.Forward[i].Value, b.Forward[i].Value) {
			return false
		}
	}
	for i := range a.Rollback {
		if a.Rollback[i].Param != b.Rollback[i].Param || !tfBatteryVoltageEqual(a.Rollback[i].Value, b.Rollback[i].Value) {
			return false
		}
	}
	return true
}

// tfBatteryVoltageBaselineFromPlan reconstructs the baseline from the frozen
// plan's Rollback values and verifies that the plan is complete and matches the
// target/ordering rules. Rollback/Evaluate accept only such a verified plan.
func tfBatteryVoltageBaselineFromPlan(plan CoordinatedPlan, target tfBatteryVoltageValues) (tfBatteryVoltageValues, error) {
	if len(plan.Forward) != len(plan.Rollback) {
		return tfBatteryVoltageValues{}, fmt.Errorf("coordinated plan has mismatched forward/rollback lengths")
	}
	seen := make(map[string]bool, len(plan.Forward))
	baseline := target
	for i, step := range plan.Forward {
		spec, ok := tfBatteryVoltageSpec(step.Param)
		if !ok {
			return tfBatteryVoltageValues{}, fmt.Errorf("coordinated plan contains unknown field %q", step.Param)
		}
		if seen[step.Param] {
			return tfBatteryVoltageValues{}, fmt.Errorf("coordinated plan repeats field %q", step.Param)
		}
		seen[step.Param] = true
		if !tfBatteryVoltageEqual(step.Value, target.get(step.Param)) {
			return tfBatteryVoltageValues{}, fmt.Errorf("coordinated plan target for %s is %.1f, want %.1f", step.Param, step.Value, target.get(step.Param))
		}
		reverse := plan.Rollback[len(plan.Rollback)-1-i]
		if reverse.Param != step.Param {
			return tfBatteryVoltageValues{}, fmt.Errorf("coordinated rollback order is not the reverse of forward at %s", step.Param)
		}
		if err := tfBatteryVoltageValidateValue(spec, reverse.Value); err != nil {
			return tfBatteryVoltageValues{}, fmt.Errorf("coordinated baseline for %s: %w", step.Param, err)
		}
		baseline.set(step.Param, reverse.Value)
	}
	expected, err := tfBatteryVoltageCompilePlan(target, baseline)
	if err != nil {
		return tfBatteryVoltageValues{}, err
	}
	if !tfBatteryVoltagePlansEqual(plan, expected) {
		return tfBatteryVoltageValues{}, fmt.Errorf("coordinated plan does not match the safe order for its target/baseline")
	}
	return baseline, nil
}

func (d *TechfineInverterDriver) ValidateControlActionCoordinated(actionID string, params json.RawMessage) error {
	if actionID != BatteryVoltageProfileActionID {
		return fmt.Errorf("techfine: action %q is not a coordinated action", actionID)
	}
	_, err := tfBatteryVoltageTargetFromParams(params)
	return err
}

func (d *TechfineInverterDriver) CompileControlActionCoordinated(actionID string, params json.RawMessage, observed []SensorData) (CoordinatedPlan, error) {
	if actionID != BatteryVoltageProfileActionID {
		return CoordinatedPlan{}, fmt.Errorf("techfine: action %q is not a coordinated action", actionID)
	}
	target, err := tfBatteryVoltageTargetFromParams(params)
	if err != nil {
		return CoordinatedPlan{}, fmt.Errorf("techfine %s: %w", actionID, err)
	}
	baseline, err := tfBatteryVoltageBaselineFromSensors(observed)
	if err != nil {
		return CoordinatedPlan{}, fmt.Errorf("techfine %s baseline: %w", actionID, err)
	}
	plan, err := tfBatteryVoltageCompilePlan(target, baseline)
	if err != nil {
		return CoordinatedPlan{}, fmt.Errorf("techfine %s: %w", actionID, err)
	}
	return plan, nil
}

func (d *TechfineInverterDriver) RollbackControlActionCoordinated(actionID string, params json.RawMessage, plan CoordinatedPlan, forwardAttempted []string, observed []SensorData) ([]CoordinatedWriteStep, error) {
	if actionID != BatteryVoltageProfileActionID {
		return nil, fmt.Errorf("techfine: action %q is not a coordinated action", actionID)
	}
	target, err := tfBatteryVoltageTargetFromParams(params)
	if err != nil {
		return nil, fmt.Errorf("techfine %s: %w", actionID, err)
	}
	if _, err := tfBatteryVoltageBaselineFromPlan(plan, target); err != nil {
		return nil, fmt.Errorf("techfine %s plan: %w", actionID, err)
	}
	current, err := tfBatteryVoltageSnapshotFromSensors(observed, false)
	if err != nil {
		return nil, fmt.Errorf("techfine %s current readback: %w", actionID, err)
	}
	attempted := make(map[string]bool, len(forwardAttempted))
	for _, param := range forwardAttempted {
		if _, ok := tfBatteryVoltageSpec(param); ok {
			attempted[param] = true
		}
	}
	out := make([]CoordinatedWriteStep, 0, len(plan.Rollback))
	for _, step := range plan.Rollback {
		if !attempted[step.Param] {
			continue
		}
		if !tfBatteryVoltageEqual(current.get(step.Param), step.Value) {
			out = append(out, CoordinatedWriteStep{Param: step.Param, Value: step.Value})
		}
	}
	return out, nil
}

func (d *TechfineInverterDriver) EvaluateControlActionCoordinated(actionID string, params json.RawMessage, baseline, observed []SensorData, plan CoordinatedPlan, state CoordinatedExecutionState) (CoordinatedVerdict, error) {
	if actionID != BatteryVoltageProfileActionID {
		return CoordinatedVerdict{}, fmt.Errorf("techfine: action %q is not a coordinated action", actionID)
	}
	return tfBatteryVoltageEvaluate(params, baseline, observed, plan, state)
}

func tfBatteryVoltageFieldSet(fields []string) (map[string]bool, error) {
	out := make(map[string]bool, len(fields))
	for _, param := range fields {
		if _, ok := tfBatteryVoltageSpec(param); !ok {
			return nil, fmt.Errorf("unknown battery voltage field %q", param)
		}
		out[param] = true
	}
	return out, nil
}

func tfBatteryVoltageRequireSubset(name string, subset, superset map[string]bool) error {
	for param := range subset {
		if !superset[param] {
			return fmt.Errorf("%s contains %q which is outside the managed/attempted set", name, param)
		}
	}
	return nil
}

func tfBatteryVoltageAllManaged(set, managed map[string]bool) bool {
	for param := range managed {
		if !set[param] {
			return false
		}
	}
	return true
}

func tfBatteryVoltageWithCause(message, cause string) string {
	cause = strings.TrimSpace(cause)
	if cause == "" {
		return message
	}
	return message + ": " + cause
}

func tfBatteryVoltageEvaluate(params json.RawMessage, baselineSensors, observed []SensorData, plan CoordinatedPlan, state CoordinatedExecutionState) (CoordinatedVerdict, error) {
	target, err := tfBatteryVoltageTargetFromParams(params)
	if err != nil {
		return CoordinatedVerdict{}, err
	}
	baseline, err := tfBatteryVoltageBaselineFromSensors(baselineSensors)
	if err != nil {
		return CoordinatedVerdict{}, fmt.Errorf("baseline: %w", err)
	}
	expected, err := tfBatteryVoltageCompilePlan(target, baseline)
	if err != nil {
		return CoordinatedVerdict{}, err
	}
	if !tfBatteryVoltagePlansEqual(plan, expected) {
		return CoordinatedVerdict{}, fmt.Errorf("coordinated plan does not match target/baseline")
	}

	managed := make(map[string]bool, len(plan.Forward))
	for _, step := range plan.Forward {
		managed[step.Param] = true
	}
	attempted, err := tfBatteryVoltageFieldSet(state.ForwardAttempted)
	if err != nil {
		return CoordinatedVerdict{}, fmt.Errorf("forward attempted: %w", err)
	}
	succeeded, err := tfBatteryVoltageFieldSet(state.ForwardSucceeded)
	if err != nil {
		return CoordinatedVerdict{}, fmt.Errorf("forward succeeded: %w", err)
	}
	failed, err := tfBatteryVoltageFieldSet(state.ForwardFailed)
	if err != nil {
		return CoordinatedVerdict{}, fmt.Errorf("forward failed: %w", err)
	}
	rollbackAttempted, err := tfBatteryVoltageFieldSet(state.RollbackAttempted)
	if err != nil {
		return CoordinatedVerdict{}, fmt.Errorf("rollback attempted: %w", err)
	}
	rollbackSucceeded, err := tfBatteryVoltageFieldSet(state.RollbackSucceeded)
	if err != nil {
		return CoordinatedVerdict{}, fmt.Errorf("rollback succeeded: %w", err)
	}
	if err := tfBatteryVoltageRequireSubset("forward attempted", attempted, managed); err != nil {
		return CoordinatedVerdict{}, err
	}
	if err := tfBatteryVoltageRequireSubset("forward succeeded", succeeded, managed); err != nil {
		return CoordinatedVerdict{}, err
	}
	if err := tfBatteryVoltageRequireSubset("forward succeeded", succeeded, attempted); err != nil {
		return CoordinatedVerdict{}, err
	}
	if err := tfBatteryVoltageRequireSubset("forward failed", failed, managed); err != nil {
		return CoordinatedVerdict{}, err
	}
	if err := tfBatteryVoltageRequireSubset("rollback attempted", rollbackAttempted, attempted); err != nil {
		return CoordinatedVerdict{}, err
	}
	if err := tfBatteryVoltageRequireSubset("rollback succeeded", rollbackSucceeded, rollbackAttempted); err != nil {
		return CoordinatedVerdict{}, err
	}
	compensated := state.Compensation || len(rollbackAttempted) > 0
	if compensated && len(attempted) == 0 {
		return CoordinatedVerdict{}, fmt.Errorf("compensation claimed without any physically attempted forward field")
	}

	finalReadable := false
	var current tfBatteryVoltageValues
	if len(observed) > 0 {
		if values, parseErr := tfBatteryVoltageSnapshotFromSensors(observed, false); parseErr == nil {
			current = values
			finalReadable = true
		}
	}
	observedCopy := cloneSensorData(observed)
	verdict := CoordinatedVerdict{Fields: make([]CoordinatedFieldOutcome, 0, len(tfBatteryVoltageFieldSpecs)), Observed: observedCopy}
	failureCause := strings.TrimSpace(state.FailureCause)

	allAttempted := tfBatteryVoltageAllManaged(attempted, managed)
	allSucceeded := tfBatteryVoltageAllManaged(succeeded, managed)
	allFailed := len(failed) > 0
	allTarget := finalReadable
	if allTarget {
		for param := range managed {
			if !tfBatteryVoltageEqual(current.get(param), target.get(param)) {
				allTarget = false
				break
			}
		}
	}
	success := allAttempted && allSucceeded && !allFailed && !compensated && failureCause == "" && finalReadable && allTarget

	fieldOutcome := func(param string) string {
		inManaged := managed[param]
		inAttempted := attempted[param]
		if finalReadable {
			if success {
				if inManaged {
					return CoordinatedFieldApplied
				}
				if !tfBatteryVoltageEqual(current.get(param), baseline.get(param)) {
					return CoordinatedFieldExternalChanged
				}
				return CoordinatedFieldUnchanged
			}
			if !inManaged {
				if !tfBatteryVoltageEqual(current.get(param), baseline.get(param)) {
					return CoordinatedFieldExternalChanged
				}
				return CoordinatedFieldUnchanged
			}
			if !inAttempted {
				if !tfBatteryVoltageEqual(current.get(param), baseline.get(param)) {
					return CoordinatedFieldExternalChanged
				}
				return CoordinatedFieldNotApplied
			}
			// A failed forward write that never changed the field must stay
			// rejected even when another field triggered compensation. Only a
			// field that actually entered rollback can be reported as rolled_back.
			if failed[param] && !(compensated && rollbackAttempted[param]) {
				return CoordinatedFieldRejected
			}
			if compensated && rollbackAttempted[param] {
				if tfBatteryVoltageEqual(current.get(param), baseline.get(param)) {
					return CoordinatedFieldRolledBack
				}
				return CoordinatedFieldRollbackFailed
			}
			if failed[param] {
				return CoordinatedFieldRejected
			}
			if tfBatteryVoltageEqual(current.get(param), target.get(param)) {
				return CoordinatedFieldApplied
			}
			return CoordinatedFieldNotApplied
		}
		return CoordinatedFieldUnknown
	}
	for _, spec := range tfBatteryVoltageFieldSpecs {
		verdict.Fields = append(verdict.Fields, CoordinatedFieldOutcome{Param: spec.Param, Outcome: fieldOutcome(spec.Param)})
	}

	if success {
		verdict.Outcome = CoordinatedOutcomeSucceeded
		verdict.Rollback = CoordinatedRollbackNone
		verdict.Message = "battery voltage profile applied"
		return verdict, nil
	}

	if !finalReadable {
		verdict.Outcome = CoordinatedOutcomeUnknown
		verdict.Rollback = CoordinatedRollbackNone
		if compensated {
			verdict.Rollback = CoordinatedRollbackIncomplete
		}
		verdict.Message = tfBatteryVoltageWithCause("final device readback unavailable; outcome unknown", failureCause)
		return verdict, nil
	}

	attemptedAtBaseline := true
	for param := range attempted {
		if !tfBatteryVoltageEqual(current.get(param), baseline.get(param)) {
			attemptedAtBaseline = false
			break
		}
	}
	switch {
	case compensated && attemptedAtBaseline:
		verdict.Outcome = CoordinatedOutcomeRolledBack
		verdict.Rollback = CoordinatedRollbackComplete
		verdict.Message = tfBatteryVoltageWithCause("write failed; managed fields restored to baseline", failureCause)
	case compensated:
		verdict.Outcome = CoordinatedOutcomePartial
		verdict.Rollback = CoordinatedRollbackIncomplete
		verdict.Message = tfBatteryVoltageWithCause("write failed; managed fields were not fully restored to baseline", failureCause)
	case attemptedAtBaseline:
		verdict.Outcome = CoordinatedOutcomeFailed
		verdict.Rollback = CoordinatedRollbackNone
		verdict.Message = tfBatteryVoltageWithCause("write failed; no attempted managed field remains changed", failureCause)
	default:
		verdict.Outcome = CoordinatedOutcomePartial
		verdict.Rollback = CoordinatedRollbackNone
		verdict.Message = tfBatteryVoltageWithCause("write failed; device may be partially updated", failureCause)
	}
	return verdict, nil
}

func cloneSensorData(in []SensorData) []SensorData {
	if len(in) == 0 {
		return nil
	}
	out := make([]SensorData, len(in))
	copy(out, in)
	return out
}

// verifyTechfineInternalVoltageField verifies the hidden single-field child:
// exactly one write ACK plus one HEEP1 readback whose target field matches the
// requested value. The successful projection is write_ack + the full HEEP1
// snapshot so the coordinator can inspect all three fields.
func (d *TechfineInverterDriver) verifyTechfineInternalVoltageField(params json.RawMessage, raw []byte) ([]SensorData, error) {
	vals, err := decodeTechfineParams(params)
	if err != nil {
		return nil, err
	}
	field, err := tfParamString(vals, "field")
	if err != nil {
		return nil, err
	}
	voltage, err := tfBatteryVoltageInternalValue(field, vals)
	if err != nil {
		return nil, err
	}
	spec, _ := tfBatteryVoltageSpec(field)
	steps, err := decodeBatchPlanEnvelope(raw)
	if err != nil {
		return nil, err
	}
	if len(steps) != 2 {
		return nil, fmt.Errorf("techfine %s: expected 2 responses, got %d", InternalSetBatteryVoltageFieldActionID, len(steps))
	}
	if err := techfineExpectSettingACK(steps[0]); err != nil {
		return nil, fmt.Errorf("techfine %s write: %w", InternalSetBatteryVoltageFieldActionID, err)
	}
	fields, err := techfineSplitFields(steps[1])
	if err != nil {
		return nil, fmt.Errorf("techfine %s readback: %w", InternalSetBatteryVoltageFieldActionID, err)
	}
	snapshot, err := d.parseHEEP1(fields)
	if err != nil {
		return nil, fmt.Errorf("techfine %s readback: %w", InternalSetBatteryVoltageFieldActionID, err)
	}
	found := false
	var got float64
	for _, sensor := range snapshot {
		if sensor.Name != spec.Sensor {
			continue
		}
		if found {
			return nil, fmt.Errorf("techfine %s readback: duplicate sensor %q", InternalSetBatteryVoltageFieldActionID, spec.Sensor)
		}
		found = true
		got = sensor.Value
	}
	if !found {
		return nil, fmt.Errorf("techfine %s readback: sensor %q missing", InternalSetBatteryVoltageFieldActionID, spec.Sensor)
	}
	if err := techfineCompareReadbackNumbers(field, voltage, got, 1); err != nil {
		return nil, fmt.Errorf("techfine %s readback %s: %w", InternalSetBatteryVoltageFieldActionID, field, err)
	}
	out := make([]SensorData, 0, len(snapshot)+1)
	out = append(out, SensorData{Name: "write_ack", Value: 1, Unit: "ack"})
	out = append(out, snapshot...)
	return out, nil
}
