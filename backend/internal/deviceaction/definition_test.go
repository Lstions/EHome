package deviceaction

import (
	"encoding/json"
	"fmt"
	"testing"

	"ehome/backend/internal/drivers"
)

type testActionDriver struct{}

func (testActionDriver) DeviceType() string                             { return "test-action" }
func (testActionDriver) DeviceName() string                             { return "test" }
func (testActionDriver) OEM() string                                    { return "test" }
func (testActionDriver) Category() string                               { return "test" }
func (testActionDriver) HardwareTypes() []string                        { return []string{"uart"} }
func (testActionDriver) GetSensorDefinitions() []drivers.SensorData     { return nil }
func (testActionDriver) ParseData([]byte) ([]drivers.SensorData, error) { return nil, nil }
func (testActionDriver) ControlActions() []drivers.ControlAction {
	return []drivers.ControlAction{{ID: "read", Version: 1, Name: "read", Description: "test", Semantics: "read", Risk: "low", TXData: []byte{1}, RXTimeoutMS: 1}}
}

type verifiedSetDriver struct{ testActionDriver }

func (verifiedSetDriver) DeviceType() string { return "verified-set" }
func (verifiedSetDriver) ControlActions() []drivers.ControlAction {
	return []drivers.ControlAction{{ID: "set_mode", Version: 1, Name: "set", Description: "test", Semantics: "set", Risk: "medium", Enabled: true, TXData: []byte{0xaa}, ReadSize: 1, RXTimeoutMS: 1}}
}
func (verifiedSetDriver) VerifyControlAction(actionID string, params json.RawMessage, raw []byte) ([]drivers.SensorData, error) {
	if actionID != "set_mode" || string(params) != "{}" || len(raw) != 1 || raw[0] != 0x06 {
		return nil, fmt.Errorf("unexpected verifier input")
	}
	return []drivers.SensorData{{Name: "mode_ack", Value: 1, Unit: "ack"}}, nil
}

func TestNewBuiltInRegistryUsesInjectedDriverRegistry(t *testing.T) {
	driverRegistry := drivers.NewRegistry()
	driverRegistry.Register(testActionDriver{})
	registry := NewBuiltInRegistry(driverRegistry)
	if _, ok := registry.Get("test-action", "read"); !ok {
		t.Fatal("injected driver action is missing")
	}
	if items := registry.List("prs3001"); len(items) != 0 {
		t.Fatalf("unregistered driver leaked into catalog: %+v", items)
	}
}

// TestBuiltInReadActionIsEnabledAndRolloutToggleStillWorks pins the policy
// after the 2026-10-03 change (was: ...StartsDisabledUntilHardwareGate).
//
// Why the expected value flipped.  PRS3001 read_rainfall carries no
// AvailabilityCode and no AvailabilityReason -- it was a bare Enabled:false,
// i.e. a development rollout flag, not an evidence gate.  Meanwhile
// GetCommandTemplates() declares the IDENTICAL frame
// (010300000002C40B, ReadLength 9, Schedulable true, IntervalMs 5000), so the
// exact same read has always been executed by the sampler every 5 seconds;
// only the manual operation was blocked, surfacing to the user as
// "action is not enabled for rollout" with no way to turn it on.
//
// The freeze that must NOT be lifted is the fail-closed one, and it is
// asserted separately below: an action carrying an AvailabilityCode stays
// disabled no matter what the driver literal says.  Reads are side-effect
// free, so enabling them cannot corrupt device state; reset/set writes can,
// and they remain gated.
//
// Per docs/设计/设备指令与操作体系演进方案.md §4.2 item 3, an unfreeze must
// flip the guarded assertion in the same change -- this is that flip.
func TestBuiltInReadActionIsEnabledAndRolloutToggleStillWorks(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	definition, ok := registry.Get("prs3001", "read_rainfall")
	if !ok {
		t.Fatal("built-in read action is missing")
	}
	if !definition.Enabled {
		t.Fatal("a side-effect-free read with no AvailabilityCode must be usable by default")
	}
	// The rollout primitive must keep working in both directions.
	if err := registry.SetEnabled("prs3001", "read_rainfall", false); err != nil {
		t.Fatal(err)
	}
	definition, _ = registry.Get("prs3001", "read_rainfall")
	if definition.Enabled {
		t.Fatal("explicit rollout disable did not take effect")
	}
	if err := registry.SetEnabled("prs3001", "read_rainfall", true); err != nil {
		t.Fatal(err)
	}
	definition, _ = registry.Get("prs3001", "read_rainfall")
	if !definition.Enabled {
		t.Fatal("explicit rollout enable did not take effect")
	}
}

// TestAvailabilityCodeActionsStayDisabled is the guard rail that replaces the
// old blanket "reads start disabled" rule: what must fail closed is an action
// whose evidence is explicitly missing, regardless of Semantics.  Without this
// assertion the enablement change above could silently drift into enabling a
// frozen write.
func TestAvailabilityCodeActionsStayDisabled(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	for _, tc := range []struct{ deviceType, actionID string }{
		{"prs3001", "reset_rainfall"},
		{"sn3001_rain", "clear_rainfall_write"},
	} {
		definition, ok := registry.Get(tc.deviceType, tc.actionID)
		if !ok {
			t.Fatalf("%s/%s is missing from the catalog", tc.deviceType, tc.actionID)
		}
		if definition.AvailabilityCode == "" {
			t.Fatalf("%s/%s no longer carries an AvailabilityCode; if the gate was lifted, update the ledger and this test together", tc.deviceType, tc.actionID)
		}
		if definition.Enabled {
			t.Fatalf("%s/%s carries AvailabilityCode %q yet is enabled: fail-closed was violated", tc.deviceType, tc.actionID, definition.AvailabilityCode)
		}
	}
}

// TestCurrentEngineAllowsMultiStepReads pins the gate hole fixed 2026-09-23:
// a read whose plan is bounded_sequence (enter protected mode -> read -> leave)
// matched neither the single-step read branch nor the set/reset branch, so it
// was rejected as "requires the future high-risk command engine".  The two
// jiabaida factory-mode reads are exactly this shape and were unavailable in
// the catalog while every other action worked.
func TestCurrentEngineAllowsMultiStepReads(t *testing.T) {
	base := Definition{
		ID: "read_block", Semantics: "read", Risk: "medium",
		ExecutionShape: "bounded_sequence", Verification: "readback",
		Transport: ChannelCmdV2Adapter,
	}
	withVerifier := base
	withVerifier.verifier = func(json.RawMessage, []byte) ([]drivers.SensorData, error) { return nil, nil }

	if !CurrentEngineAllows(withVerifier) {
		t.Error("bounded multi-step readback-verified read must be allowed")
	}

	// Every escape hatch must independently re-close the gate.
	cases := []struct {
		name string
		mut  func(d Definition) Definition
	}{
		{"no verifier", func(d Definition) Definition { d.verifier = nil; return d }},
		{"not readback", func(d Definition) Definition { d.Verification = "ack"; return d }},
		{"at most once", func(d Definition) Definition { d.AtMostOnce = true; return d }},
		{"single step but not low risk", func(d Definition) Definition {
			d.ExecutionShape, d.Risk = "single", "high"
			return d
		}},
	}
	for _, tc := range cases {
		if CurrentEngineAllows(tc.mut(withVerifier)) {
			t.Errorf("%s: gate must stay closed", tc.name)
		}
	}

	// The real catalogue must expose both factory-mode reads through this gate.
	registry := NewBuiltInRegistry(nil)
	for _, id := range []string{"read_protection_parameters", "read_system_parameters"} {
		def, ok := registry.Get("jiabaida_bms", id)
		if !ok {
			t.Fatalf("%s missing from catalogue", id)
		}
		if !CurrentEngineAllows(def) {
			t.Errorf("%s must pass the engine gate: shape=%s semantics=%s verification=%s verifier=%v",
				id, def.ExecutionShape, def.Semantics, def.Verification, def.verifier != nil)
		}
	}
}

// TestTechfineReadActionsExcludeUnverifiedWrites asserts the property that
// actually protects the inverter: the catalog contains reachable, side-effect-free
// reads (H series + PI30, 29 in total) and no unverified write.
//
// 2026-10-03: the eleven were previously pinned as DISABLED here.  That made
// this test lock a rollout flag instead of the safety property, and the
// deployment consequence was eleven operations shown to the user as
// "action is not enabled for rollout" with no way to enable them.  Reads
// cannot corrupt inverter state, so they are now enabled; the write exclusion
// below is what must never regress.
func TestTechfineReadActionsExcludeUnverifiedWrites(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	definitions := registry.List("techfine_inverter")
	readCount := 0
	for _, definition := range definitions {
		if definition.Semantics != "read" {
			// reset_system 是已知但尚不可安全开放的能力：它需要“设备复位后重新
			// 上线”的观察类校验，当前通道命令引擎不具备。它必须显式处于
			// gated（Enabled=false + AvailabilityCode），而不是像此前那样
			// Enabled=true 却永远被 CurrentEngineAllows 拒绝（对用户是死按钮）。
			if definition.ID == "reset_system" {
				if definition.Enabled || definition.AvailabilityCode == "" || definition.AvailabilityReason == "" || definition.verifier == nil {
					t.Fatalf("reset_system must be explicitly gated until observation verification exists: %+v", definition)
				}
				continue
			}
			if definition.ID == "set_work_mode" {
				// POP 码取决于 QPRTL 机型；per-device 机型上下文接入前必须保持 gated，
				// 不能用全局默认码表写入（B 型的 SBU 若按旧表编成 POP02 会变成 SUF 馈网）。
				if definition.Enabled || definition.AvailabilityCode != "machine_type_context_required" || definition.AvailabilityReason == "" {
					t.Fatalf("set_work_mode must be gated on machine_type_context_required: %+v", definition)
				}
				continue
			}
			if definition.ExecutionShape == ExecutionShapeCoordinated {
				// The battery voltage profile is a server-orchestrated parent: its
				// execution chain is the trusted coordinator, not a single physical
				// verifier or plan compiler (the old three-write plan is closed).
				if definition.AvailabilityCode != "" || !definition.Enabled || definition.coordinator == nil || definition.verifier != nil || definition.planCompiler != nil || definition.compiler != nil || !CurrentEngineAllows(definition) {
					t.Fatalf("coordinated Techfine write has invalid execution chain: %+v", definition)
				}
				continue
			}
			if definition.AvailabilityCode != "" || !definition.Enabled || definition.verifier == nil || !CurrentEngineAllows(definition) {
				t.Fatalf("Techfine write must be registered with a verifier and enabled: %+v", definition)
			}
			continue
		}
		readCount++
		if !definition.Enabled {
			t.Fatalf("Techfine action must be an enabled read: %+v", definition)
		}
		if definition.Risk != "low" || definition.AvailabilityCode != "" {
			t.Fatalf("Techfine read must stay low-risk and ungated: %+v", definition)
		}
		// The engine gate must still admit it -- an action that is "enabled" but
		// rejected by the deployed engine would be exactly the same dead end the
		// enablement change was made to remove.
		if !CurrentEngineAllows(definition) {
			t.Fatalf("Techfine read is enabled but the engine gate rejects it: %+v", definition)
		}
	}
	if readCount != 29 {
		t.Fatalf("got %d Techfine enabled read actions, want 29", readCount)
	}
}

func TestSetActionRequiresTrustedVerifier(t *testing.T) {
	registry := NewRegistry()
	err := registry.Register(Definition{ID: "unsafe_set", Version: 1, Name: "unsafe", DeviceType: "test", Semantics: "set", Risk: "medium", Enabled: false, Transport: ChannelCmdV2Adapter, SingleStep: SingleStep{TXData: []byte{1}, RXTimeoutMS: 1}})
	if err == nil {
		t.Fatal("set action without a verifier was registered")
	}
}

func TestJiabaidaReadActionsExcludeBMSWrites(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	definitions := registry.List("jiabaida_bms")
	// T1 (2026-09-23): the catalogue is pinned at exactly 28 actions, all enabled.
	// 2026-10-16: 26 -> 28，新增 read_internal_resistance / read_sn，
	// 供参数表单的「读取」回填 write_internal_resistance / write_sn。
	// A loose lower bound would let an action disappear unnoticed; an exact count
	// plus the per-action asserts below make both "vanished" and "silently
	// re-gated" fail here instead of in production.
	if len(definitions) != 28 {
		t.Fatalf("got %d Jiabaida actions, want exactly 28", len(definitions))
	}
	// Every jiabaida action must be reachable: no AvailabilityCode may survive,
	// and Enabled must be true.  (deviceaction recomputes Enabled for set/reset
	// only; read actions pass their driver literal through unchanged, which is
	// why this layer alone is not sufficient evidence -- see the driver-level
	// TestJiabaidaFormerlyGuardedActionsAreEnabledAtDriverLayer.)
	enabledCount, withAvailability := 0, 0
	for _, definition := range definitions {
		if !definition.Enabled {
			t.Fatalf("jiabaida action %q is not enabled: %+v", definition.ID, definition)
		}
		if definition.AvailabilityCode != "" {
			t.Fatalf("jiabaida action %q still carries AvailabilityCode=%q: %+v", definition.ID, definition.AvailabilityCode, definition)
		}
		enabledCount++
		if definition.AvailabilityCode != "" {
			withAvailability++
		}
		// Reproducible per-action statistics: run with -v to print the whole
		// enabled set (used to report the T1 rollout denominator).
		t.Logf("jiabaida action %-32s semantics=%-6s enabled=%v availability=%q shape=%s verification=%s",
			definition.ID, definition.Semantics, definition.Enabled, definition.AvailabilityCode,
			definition.ExecutionShape, definition.Verification)
	}
	t.Logf("STATISTICS: definitions=%d enabled=%d withAvailabilityCode=%d", len(definitions), enabledCount, withAvailability)
	var mos, restart bool
	// V19 write/test capabilities.  Until 2026-09-23 these were guarded
	// fail-closed entries (Enabled=false + AvailabilityCode="protocol_unverified");
	// T1 lifted that gate, so every one of them must now be Enabled with NO
	// AvailabilityCode.  The guard that remains is structural: each must still
	// declare the bounded_sequence execution shape, and at-most-once ones must
	// still carry high/critical risk.  Any other non-read action would leak an
	// unverified BMS write.
	guardedWrites := map[string]bool{
		"read_protection_parameters": true, "read_system_parameters": true,
		"write_protection_parameters": true, "write_system_parameters": true,
		"test_charge_mos": true, "test_discharge_mos": true,
		"force_balance": true, "find_car": true, "clear_alarm": true,
		"auto_test_edv": true, "write_custom_attributes": true,
		"write_internal_resistance": true, "set_static_correction_time": true,
		"set_report_interval": true, "set_charge_time_window": true,
		"set_discharge_time_limit": true, "write_sn": true,
	}
	for _, definition := range definitions {
		if definition.ID == "set_mos_policy" {
			mos = true
			if !definition.Enabled || definition.ExecutionShape != "bounded_sequence" || !definition.AtMostOnce || definition.Verification != "readback" || definition.AvailabilityCode != "" {
				t.Fatalf("MOS policy must be default-enabled bounded action: %+v", definition)
			}
		}
		if definition.ID == "bms_restart" {
			restart = true
			// T1 (2026-09-23) lifted the protocol_unverified gate, so restart is
			// now enabled.  Risk and Verification stay pinned: restart is the one
			// critical action whose success may NOT be inferred from an ACK.
			if !definition.Enabled || definition.Risk != "critical" || definition.Verification != "observation" {
				t.Fatalf("BMS restart must be enabled critical observation action: %+v", definition)
			}
		}
		if guardedWrites[definition.ID] {
			if !definition.Enabled || definition.AvailabilityCode != "" || definition.ExecutionShape != "bounded_sequence" {
				t.Fatalf("V19 write capability must be enabled and bounded: %+v", definition)
			}
			if definition.AtMostOnce && definition.Risk != "high" && definition.Risk != "critical" {
				t.Fatalf("at-most-once capability %q must be high/critical risk: %+v", definition.ID, definition)
			}
			continue
		}
		if definition.ID != "set_mos_policy" && definition.ID != "bms_restart" && definition.Semantics != "read" {
			t.Fatalf("unexpected Jiabaida action: %+v", definition)
		}
		if definition.ID == "close_discharge_mos" || definition.ID == "close_charge_mos" || definition.ID == "release_mos" {
			t.Fatalf("unverified BMS write leaked into the catalog: %+v", definition)
		}
	}
	if !mos || !restart {
		t.Fatal("guarded BMS capabilities are missing")
	}
}

func TestBoundedPlanDefinitionIsNeverFlattenedIntoSingleStep(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	definition, ok := registry.Get("sn3001_rain", "reset_rainfall")
	if !ok || definition.ExecutionShape != "bounded_sequence" || !definition.AtMostOnce || definition.Verification != "readback" {
		t.Fatalf("rain reset metadata missing: %+v", definition)
	}
	if _, err := definition.Compile(json.RawMessage(`{}`)); err == nil {
		t.Fatal("unavailable bounded reset must not compile as a single physical step")
	}
	// Default-enablement principle: the bounded reset carries a trusted
	// verifier + readback declaration, so its plan compiler must be
	// reachable at runtime without any environment allowlist.
	if _, err := definition.CompilePlan(json.RawMessage(`{}`)); err != nil {
		t.Fatalf("default-enabled bounded reset must compile a plan: %v", err)
	}
}

func TestBuiltInRainResetPlanCompilerIsRegistered(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	definition, ok := registry.Get("sn3001_rain", "reset_rainfall")
	if !ok {
		t.Fatal("SN-3001 reset action is missing")
	}
	if definition.AvailabilityCode != "" || definition.MaxSteps != 3 {
		t.Fatalf("unexpected reset gate: %+v", definition)
	}
}

func TestBuiltInSetActionUsesTrustedVerifier(t *testing.T) {
	driverRegistry := drivers.NewRegistry()
	driverRegistry.Register(verifiedSetDriver{})
	registry := NewBuiltInRegistry(driverRegistry)
	definition, ok := registry.Get("verified-set", "set_mode")
	if !ok {
		t.Fatal("verified set action is missing")
	}
	if definition.Enabled {
		t.Fatal("current single-step/RAM engine must force setters disabled")
	}
	if err := registry.SetEnabled("verified-set", "set_mode", true); err == nil {
		t.Fatal("current engine accepted setter rollout")
	}
	result, err := definition.Verify(json.RawMessage(`{}`), []byte{0x06})
	if err != nil || len(result) != 1 || result[0].Name != "mode_ack" {
		t.Fatalf("trusted verifier result=%+v err=%v", result, err)
	}
}

// TestBuiltInSN3001SettersEnabledByDefault verifies the default-enabled
// principle: SN-3001 set actions that carry a trusted verifier and a
// declared readback reconciliation (address/baud via lifecycle side effect)
// start enabled without any environment-variable allowlist.
func TestBuiltInSN3001SettersEnabledByDefault(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	for _, actionID := range []string{"set_rain_sensitivity", "set_device_address", "set_baud_rate"} {
		def, ok := registry.Get("sn3001_rain", actionID)
		if !ok {
			t.Fatalf("SN-3001 %s is missing", actionID)
		}
		if !def.Enabled {
			t.Fatalf("SN-3001 %s must be enabled by default (implemented + trusted verifier + readback reconciliation)", actionID)
		}
		if def.AvailabilityCode != "" {
			t.Fatalf("SN-3001 %s must not carry an availability gate", actionID)
		}
	}
	// set_rain_sensitivity is the bounded write+readback workflow.
	def, ok := registry.Get("sn3001_rain", "set_rain_sensitivity")
	if !ok || def.ExecutionShape != "bounded_sequence" || def.MaxSteps != 2 {
		t.Fatalf("set_rain_sensitivity must be bounded_sequence, got %+v", def)
	}
	// set_device_address / set_baud_rate stay single-step because the
	// communication parameter domain changes; lifecycle readback applies.
	for _, actionID := range []string{"set_device_address", "set_baud_rate"} {
		def, _ := registry.Get("sn3001_rain", actionID)
		if def.ExecutionShape != "single" || def.Verification != "readback" {
			t.Fatalf("%s must be single-step readback-verified, got %+v", actionID, def)
		}
	}
}

type testCoordinatedCompiler struct{}

func (testCoordinatedCompiler) ValidateControlActionCoordinated(string, json.RawMessage) error {
	return nil
}
func (testCoordinatedCompiler) CompileControlActionCoordinated(string, json.RawMessage, []drivers.SensorData) (drivers.CoordinatedPlan, error) {
	return drivers.CoordinatedPlan{}, nil
}
func (testCoordinatedCompiler) RollbackControlActionCoordinated(string, json.RawMessage, drivers.CoordinatedPlan, []string, []drivers.SensorData) ([]drivers.CoordinatedWriteStep, error) {
	return nil, nil
}
func (testCoordinatedCompiler) EvaluateControlActionCoordinated(string, json.RawMessage, []drivers.SensorData, []drivers.SensorData, drivers.CoordinatedPlan, drivers.CoordinatedExecutionState) (drivers.CoordinatedVerdict, error) {
	return drivers.CoordinatedVerdict{Outcome: drivers.CoordinatedOutcomeSucceeded, Rollback: drivers.CoordinatedRollbackNone}, nil
}

func testInternalPlanDefinition() Definition {
	return Definition{
		ID: "internal_test", Version: 1, DeviceType: "test", Semantics: "set", Risk: "high",
		ExecutionShape: "bounded_sequence", Verification: "readback", AtMostOnce: true, MaxSteps: 4,
		Transport: ChannelCmdV2Adapter, Internal: true,
		verifier: func(json.RawMessage, []byte) ([]drivers.SensorData, error) { return nil, nil },
	}
}

func testPlanStep(kind string) PlanStep {
	return PlanStep{ID: "step_" + kind, Kind: kind, SingleStep: SingleStep{TXData: []byte{1}, RXTimeoutMS: 1}}
}

func TestTechfineCoordinatedAndInternalDefinitions(t *testing.T) {
	registry := NewBuiltInRegistry(nil)
	profile, ok := registry.Get("techfine_inverter", drivers.BatteryVoltageProfileActionID)
	if !ok {
		t.Fatal("coordinated battery profile missing from catalog")
	}
	if profile.Version != 2 || profile.ExecutionShape != ExecutionShapeCoordinated || profile.Internal || !profile.AtMostOnce || profile.Verification != "readback" {
		t.Fatalf("unexpected profile metadata: %+v", profile)
	}
	if !profile.Enabled || !CurrentEngineAllows(profile) || profile.coordinator == nil || profile.verifier != nil || profile.compiler != nil || profile.planCompiler != nil || profile.planAddrCompiler != nil {
		t.Fatalf("profile execution chain is not coordinator-only: %+v", profile)
	}
	if profile.Setting == nil || len(profile.Setting.Fields) != 3 {
		t.Fatalf("profile Setting metadata lost: %+v", profile.Setting)
	}
	for name, call := range map[string]func() error{
		"Compile":     func() error { _, err := profile.Compile(nil); return err },
		"CompilePlan": func() error { _, err := profile.CompilePlan(nil); return err },
		"Verify":      func() error { _, err := profile.Verify(nil, []byte("(ACK\r")); return err },
	} {
		if err := call(); err == nil {
			t.Errorf("coordinated profile must not support old %s path", name)
		}
	}
	validParams := json.RawMessage(`{"low_voltage":44.0,"charge_voltage":56.0,"float_voltage":54.0}`)
	invalidParams := json.RawMessage(`{"low_voltage":44.0,"charge_voltage":54.0,"float_voltage":54.0}`)
	if err := profile.ValidateCoordinatedParams(validParams); err != nil {
		t.Fatalf("valid coordinated params rejected: %v", err)
	}
	if err := profile.ValidateCoordinatedParams(invalidParams); err == nil {
		t.Fatal("invalid coordinated params (charge <= float) accepted")
	}
	baseline := []drivers.SensorData{
		{Name: "eeprom_charge_voltage", Value: 58.4},
		{Name: "eeprom_float_voltage", Value: 58.0},
		{Name: "eeprom_low_voltage", Value: 44.0},
	}
	plan, err := profile.CompileCoordinatedPlan(validParams, baseline)
	if err != nil {
		t.Fatalf("CompileCoordinatedPlan: %v", err)
	}
	if len(plan.Forward) != 2 || plan.Forward[0].Param != "float_voltage" || plan.Forward[1].Param != "charge_voltage" {
		t.Fatalf("unexpected profile forward order: %+v", plan)
	}
	if len(plan.Rollback) != 2 || plan.Rollback[0].Param != "charge_voltage" || plan.Rollback[1].Param != "float_voltage" {
		t.Fatalf("unexpected profile rollback order: %+v", plan)
	}
	observedAfterFloat := []drivers.SensorData{
		{Name: "eeprom_charge_voltage", Value: 58.4},
		{Name: "eeprom_float_voltage", Value: 54.0},
		{Name: "eeprom_low_voltage", Value: 44.0},
	}
	rollback, err := profile.RollbackCoordinatedPlan(validParams, plan, []string{"float_voltage"}, observedAfterFloat)
	if err != nil {
		t.Fatalf("RollbackCoordinatedPlan: %v", err)
	}
	if len(rollback) != 1 || rollback[0].Param != "float_voltage" || rollback[0].Value != 58.0 {
		t.Fatalf("unexpected scoped rollback: %+v", rollback)
	}
	targetObserved := []drivers.SensorData{
		{Name: "eeprom_charge_voltage", Value: 56.0},
		{Name: "eeprom_float_voltage", Value: 54.0},
		{Name: "eeprom_low_voltage", Value: 44.0},
	}
	verdict, err := profile.EvaluateCoordinatedResult(validParams, baseline, targetObserved, plan, drivers.CoordinatedExecutionState{
		ForwardAttempted: []string{"float_voltage", "charge_voltage"},
		ForwardSucceeded: []string{"float_voltage", "charge_voltage"},
	})
	if err != nil || verdict.Outcome != drivers.CoordinatedOutcomeSucceeded || verdict.Rollback != drivers.CoordinatedRollbackNone {
		t.Fatalf("unexpected profile evaluation: %+v err=%v", verdict, err)
	}

	internal, ok := registry.Get("techfine_inverter", drivers.InternalSetBatteryVoltageFieldActionID)
	if !ok {
		t.Fatal("hidden internal single-field action missing from registry")
	}
	if !internal.Internal || internal.ExecutionShape != "bounded_sequence" || internal.Version != 1 || internal.Risk != "high" || !internal.AtMostOnce || !internal.Enabled || internal.AvailabilityCode != "" {
		t.Fatalf("unexpected internal definition: %+v", internal)
	}
	if internal.verifier == nil || internal.planCompiler == nil || internal.coordinator != nil || !CurrentEngineAllows(internal) {
		t.Fatalf("internal definition execution chain invalid: %+v", internal)
	}
	internalPlan, err := internal.CompilePlan(json.RawMessage(`{"field":"charge_voltage","voltage":56.0}`))
	if err != nil {
		t.Fatalf("internal CompilePlan: %v", err)
	}
	if len(internalPlan.Steps) != 2 || internalPlan.Steps[0].Kind != "write" || internalPlan.Steps[1].Kind != "readback" {
		t.Fatalf("internal plan shape wrong: %+v", internalPlan)
	}
	if _, err := internal.Compile(json.RawMessage(`{"field":"charge_voltage","voltage":56.0}`)); err == nil {
		t.Fatal("internal action must not compile as a single physical step")
	}
	seenInternal := false
	for _, def := range registry.List("techfine_inverter") {
		if def.ID == drivers.InternalSetBatteryVoltageFieldActionID && def.Internal {
			seenInternal = true
		}
	}
	if !seenInternal {
		t.Fatal("Definition.Internal was not propagated to the registry entry")
	}
}

func TestInternalActionPlanShapeEnforced(t *testing.T) {
	// Valid internal dynamic compiler: exactly one write + one readback.
	valid := testInternalPlanDefinition()
	valid.planCompiler = func(json.RawMessage) (BoundedPlan, error) {
		return BoundedPlan{AtMostOnce: true, Steps: []PlanStep{testPlanStep("write"), testPlanStep("readback")}}, nil
	}
	if plan, err := valid.CompilePlan(nil); err != nil || len(plan.Steps) != 2 {
		t.Fatalf("valid internal plan rejected: plan=%+v err=%v", plan, err)
	}

	// Two writes + readback: passes generic bounded validation (MaxSteps=4) but
	// must be rejected by the internal shape guard.
	badShape := testInternalPlanDefinition()
	badShape.planCompiler = func(json.RawMessage) (BoundedPlan, error) {
		return BoundedPlan{AtMostOnce: true, Steps: []PlanStep{testPlanStep("write"), testPlanStep("write"), testPlanStep("readback")}}, nil
	}
	if _, err := badShape.CompilePlan(nil); err == nil {
		t.Fatal("internal action with two writes was accepted")
	}

	// Addressed dynamic compiler must enforce the same shape.
	badAddr := testInternalPlanDefinition()
	badAddr.planAddrCompiler = func(json.RawMessage, uint8) (BoundedPlan, error) {
		return BoundedPlan{AtMostOnce: true, Steps: []PlanStep{testPlanStep("write"), testPlanStep("write"), testPlanStep("readback")}}, nil
	}
	if _, err := badAddr.CompilePlanForAddress(nil, "1"); err == nil {
		t.Fatal("addressed internal action with two writes was accepted")
	}

	// Static internal plan is checked at Register.
	badStatic := testInternalPlanDefinition()
	badStatic.MaxSteps = 4
	badStatic.Plan = BoundedPlan{AtMostOnce: true, Steps: []PlanStep{testPlanStep("write"), testPlanStep("write"), testPlanStep("readback")}}
	if err := NewRegistry().Register(badStatic); err == nil {
		t.Fatal("static internal plan with two writes was registered")
	}

	// Internal action must be a bounded set/reset action with verifier + plan source.
	badInternal := []Definition{
		func() Definition { d := testInternalPlanDefinition(); d.ExecutionShape = "single"; return d }(),
		func() Definition { d := testInternalPlanDefinition(); d.Semantics = "read"; return d }(),
		func() Definition { d := testInternalPlanDefinition(); d.verifier = nil; return d }(),
		func() Definition { d := testInternalPlanDefinition(); return d }(), // no plan source
	}
	for i, def := range badInternal {
		if err := NewRegistry().Register(def); err == nil {
			t.Errorf("invalid internal definition #%d was registered: %+v", i, def)
		}
	}
	validStatic := testInternalPlanDefinition()
	validStatic.Plan = BoundedPlan{AtMostOnce: true, Steps: []PlanStep{testPlanStep("write"), testPlanStep("readback")}}
	if err := NewRegistry().Register(validStatic); err != nil {
		t.Fatalf("valid static internal definition rejected: %v", err)
	}
}

func TestCoordinatedDefinitionValidationAndEngineGate(t *testing.T) {
	base := Definition{
		ID: "coord", Version: 2, DeviceType: "test", Semantics: "set", Risk: "high",
		ExecutionShape: ExecutionShapeCoordinated, Verification: "readback", AtMostOnce: true,
		MaxSteps: 4, Transport: ChannelCmdV2Adapter, coordinator: testCoordinatedCompiler{},
	}
	if err := NewRegistry().Register(base); err != nil {
		t.Fatalf("valid coordinated definition rejected: %v", err)
	}
	if !CurrentEngineAllows(base) {
		t.Fatal("coordinated set action with trusted coordinator must be allowed by engine gate")
	}
	mutants := []struct {
		name string
		mut  func(Definition) Definition
	}{
		{"no coordinator", func(d Definition) Definition { d.coordinator = nil; return d }},
		{"plan compiler bound", func(d Definition) Definition {
			d.planCompiler = func(json.RawMessage) (BoundedPlan, error) { return BoundedPlan{}, nil }
			return d
		}},
		{"single compiler bound", func(d Definition) Definition {
			d.compiler = func(json.RawMessage) (SingleStep, error) { return SingleStep{}, nil }
			return d
		}},
		{"not at most once", func(d Definition) Definition { d.AtMostOnce = false; return d }},
		{"not readback", func(d Definition) Definition { d.Verification = "ack"; return d }},
		{"read semantics", func(d Definition) Definition { d.Semantics = "read"; return d }},
		{"internal coordinated", func(d Definition) Definition { d.Internal = true; return d }},
	}
	for _, tc := range mutants {
		def := tc.mut(base)
		if err := NewRegistry().Register(def); err == nil {
			t.Errorf("%s: invalid coordinated definition was registered", tc.name)
		}
	}
	if CurrentEngineAllows(mutants[0].mut(base)) || CurrentEngineAllows(mutants[3].mut(base)) || CurrentEngineAllows(mutants[4].mut(base)) {
		t.Fatal("engine gate accepted a coordinated definition missing coordinator/at-most-once/readback")
	}
	// Validation methods must fail closed when no coordinator is bound.
	var unbound Definition
	if unbound.ValidateCoordinatedParams(nil) == nil {
		t.Fatal("unbound definition accepted coordinated params")
	}
	if _, err := unbound.CompileCoordinatedPlan(nil, nil); err == nil {
		t.Fatal("unbound definition compiled a coordinated plan")
	}
	if _, err := unbound.RollbackCoordinatedPlan(nil, drivers.CoordinatedPlan{}, nil, nil); err == nil {
		t.Fatal("unbound definition rolled back")
	}
	if _, err := unbound.EvaluateCoordinatedResult(nil, nil, nil, drivers.CoordinatedPlan{}, drivers.CoordinatedExecutionState{}); err == nil {
		t.Fatal("unbound definition evaluated a coordinated result")
	}
	// Non-coordinated definitions must not accept coordinated methods.
	plain := base
	plain.ExecutionShape = "bounded_sequence"
	if plain.ValidateCoordinatedParams(nil) == nil {
		t.Fatal("bounded_sequence definition accepted coordinated params")
	}
}
