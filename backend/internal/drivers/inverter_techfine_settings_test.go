package drivers

import (
	"encoding/binary"
	"encoding/json"
	"strings"
	"testing"
)

func TestCRC16XMODEMKnownVector(t *testing.T) {
	if got := crc16XMODEM([]byte("123456789")); got != 0x31C3 {
		t.Fatalf("CRC-16/XMODEM(123456789)=0x%04X, want 0x31C3", got)
	}
}

func TestTechfineHEEP1FullParse(t *testing.T) {
	frame := []byte("(1 060 020 0 2 0 1 230 1 2 1 1 1 0 1 010 020 030 040 56.4 54.0 44.0 O\r")
	fields, err := techfineSplitFields(frame)
	if err != nil {
		t.Fatal(err)
	}
	sensors, err := (&TechfineInverterDriver{}).parseHEEP1(fields)
	if err != nil {
		t.Fatal(err)
	}
	if len(sensors) != 22 {
		t.Fatalf("got %d sensors, want 22", len(sensors))
	}
	byName := map[string]SensorData{}
	for _, s := range sensors {
		byName[s.Name] = s
	}
	if got := byName["eeprom_battery_type"].StringValue; got != "USER" {
		t.Fatalf("battery_type string=%q, want USER", got)
	}
	if got := byName["eeprom_charge_voltage"].Value; got != 56.4 {
		t.Fatalf("charge_voltage=%v, want 56.4", got)
	}
	if got := byName["eeprom_grid_charge_current"].Value; got != 20 {
		t.Fatalf("grid_charge_current=%v, want 20", got)
	}
	if _, err := (&TechfineInverterDriver{}).parseHEEP1(fields[:15]); err == nil {
		t.Fatal("short HEEP1 frame must be rejected")
	}
}

func encodeBatchSteps(steps ...[]byte) []byte {
	out := []byte{byte(len(steps))}
	for i, step := range steps {
		out = append(out, byte(i+1))
		var length [2]byte
		binary.LittleEndian.PutUint16(length[:], uint16(len(step)))
		out = append(out, length[:]...)
		out = append(out, step...)
	}
	return out
}

func TestTechfineSettingPlanCompile(t *testing.T) {
	d := &TechfineInverterDriver{}
	plan, err := d.CompileControlActionPlan("set_work_mode", json.RawMessage(`{"mode":"SBU"}`))
	if err != nil {
		t.Fatal(err)
	}
	if len(plan.Steps) != 2 || !plan.AtMostOnce {
		t.Fatalf("unexpected plan: %+v", plan)
	}
	if !strings.HasPrefix(string(plan.Steps[0].TXData), "POP02") || !strings.HasSuffix(string(plan.Steps[0].TXData), "\r") {
		t.Fatalf("write frame=%q", plan.Steps[0].TXData)
	}
	if string(plan.Steps[1].TXData) != "HEEP1\r" || plan.Steps[1].Kind != "readback" {
		t.Fatalf("readback step=%+v", plan.Steps[1])
	}
	if _, err := d.CompileControlActionPlan("set_work_mode", json.RawMessage(`{"mode":"BAD"}`)); err == nil {
		t.Fatal("invalid enum must be rejected")
	}
	profile, err := d.CompileControlActionPlan("set_battery_voltage_profile", json.RawMessage(`{"low_voltage":44.0,"charge_voltage":56.4,"float_voltage":54.0}`))
	if err != nil {
		t.Fatal(err)
	}
	if len(profile.Steps) != 4 {
		t.Fatalf("battery profile steps=%d, want 4", len(profile.Steps))
	}
	if _, err := d.CompileControlActionPlan("set_battery_voltage_profile", json.RawMessage(`{"low_voltage":44.0,"charge_voltage":54.0,"float_voltage":54.0}`)); err == nil {
		t.Fatal("charge_voltage <= float_voltage must be rejected")
	}
}

func TestTechfineSettingVerifyReadback(t *testing.T) {
	d := &TechfineInverterDriver{}
	heep1 := []byte("(1 060 020 0 2 0 1 230 1 2 1 1 1 0 1 010 020 030 040 56.4 54.0 44.0 O\r")
	batch := encodeBatchSteps([]byte("(ACK0000\r"), heep1)
	sensors, err := d.VerifyControlAction("set_work_mode", json.RawMessage(`{"mode":"SUB"}`), batch)
	if err != nil {
		t.Fatalf("verify matching readback: %v", err)
	}
	if sensors[0].Name != "write_ack" || sensors[0].Value != 1 {
		t.Fatalf("first sensor=%+v", sensors[0])
	}
	if _, err := d.VerifyControlAction("set_work_mode", json.RawMessage(`{"mode":"UTI"}`), batch); err == nil {
		t.Fatal("mismatched readback must fail")
	}
	if _, err := d.VerifyControlAction("set_work_mode", json.RawMessage(`{"mode":"SUB"}`), encodeBatchSteps([]byte("NAK\r"), heep1)); err == nil {
		t.Fatal("NAK response must fail")
	}
	if _, err := d.VerifyControlAction("set_output_voltage", json.RawMessage(`{"voltage":"230"}`), batch); err != nil {
		t.Fatalf("voltage readback compare: %v", err)
	}
}

func TestTechfineMaintenanceActionsRegistered(t *testing.T) {
	d := &TechfineInverterDriver{}
	byID := map[string]ControlAction{}
	for _, action := range d.ControlActions() {
		byID[action.ID] = action
	}
	for _, id := range []string{"power_on", "reset_system", "clear_energy", "sync_clock"} {
		action, ok := byID[id]
		if !ok {
			t.Fatalf("missing maintenance action %q", id)
		}
		if action.Setting == nil || action.Setting.Group != "maintenance" {
			t.Fatalf("maintenance action %q missing maintenance setting: %+v", id, action.Setting)
		}
	}
	plan, err := d.CompileControlActionPlan("power_on", nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(plan.Steps) != 2 || string(plan.Steps[0].TXData) != "SON\r" || string(plan.Steps[1].TXData) != "HSTS\r" {
		t.Fatalf("unexpected power_on plan: %+v", plan)
	}
}

func TestTechfineMaintenanceVerify(t *testing.T) {
	d := &TechfineInverterDriver{}
	hsts := []byte(techfineCanonicalFrames["read_status"])
	if _, err := d.VerifyControlAction("power_on", nil, encodeBatchSteps([]byte("ACK\r"), hsts)); err != nil {
		t.Fatalf("verify power_on: %v", err)
	}
	if _, err := d.VerifyControlAction("reset_system", nil, []byte("(ACK0000\r")); err != nil {
		t.Fatalf("verify reset_system: %v", err)
	}
	if _, err := d.VerifyControlAction("clear_energy", nil, encodeBatchSteps([]byte("^1  ^A\r"), []byte("(202602 12:00 0.000 0.000 0.000 0.000\r"))); err != nil {
		t.Fatalf("verify clear_energy: %v", err)
	}
}
