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

// 真机 2026-12-16 抓包：逆变器固件 0030.02 的 HEEP1 应答是 21 个字段，配置项被打包进
// 两个多位配置串（与 ESun SMT-III 同平台协议一致）。解析结果必须覆盖旧格式全部 22 个传感器。
func TestTechfineHEEP1Packed21FieldFirmware(t *testing.T) {
	frame := []byte("(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 058.4 058.0 044.0 010 0 0 \r")
	fields, err := techfineSplitFields(frame)
	if err != nil {
		t.Fatal(err)
	}
	if len(fields) != 21 {
		t.Fatalf("fixture has %d fields, want 21", len(fields))
	}
	sensors, err := (&TechfineInverterDriver{}).parseHEEP1(fields)
	if err != nil {
		t.Fatalf("parseHEEP1 packed: %v", err)
	}
	// packed 21 字段格式现在额外暴露 fields[18] 并网电流与 fields[19] 并网功能：22 + 2 = 24。
	if len(sensors) != 24 {
		t.Fatalf("got %d sensors, want 24", len(sensors))
	}
	byName := map[string]SensorData{}
	for _, s := range sensors {
		byName[s.Name] = s
	}
	checks := []struct {
		name string
		val  float64
		str  string
	}{
		// 机型码决定标签；无 per-device 机型上下文时只发布原始码，不猜 A/C 枚举。
		{"eeprom_work_mode", 1, ""},
		{"eeprom_max_charge_current", 60, ""},
		{"eeprom_grid_charge_current", 2, ""},
		{"eeprom_grid_input_range", 1, "UPS"},
		{"eeprom_output_mode", 0, "SIG"},
		{"eeprom_battery_type", 2, "USER"},
		{"eeprom_overload_restart", 1, ""},
		{"eeprom_overtemp_restart", 1, ""},
		{"eeprom_output_voltage", 220, ""},
		{"eeprom_output_frequency", 50, ""},
		{"eeprom_charge_priority", 2, ""},
		{"eeprom_buzzer", 1, ""},
		{"eeprom_lcd_backlight", 0, ""},
		{"eeprom_overload_bypass", 1, ""},
		{"eeprom_bms_control", 0, ""},
		{"eeprom_bms_low_soc", 10, ""},
		{"eeprom_bms_mains_return_soc", 20, ""},
		{"eeprom_bms_battery_return_soc", 95, ""},
		{"eeprom_bms_auto_on_soc", 50, ""},
		{"eeprom_charge_voltage", 58.4, ""},
		{"eeprom_float_voltage", 58.0, ""},
		{"eeprom_low_voltage", 44.0, ""},
	}
	for _, c := range checks {
		s, ok := byName[c.name]
		if !ok {
			t.Fatalf("missing sensor %q", c.name)
		}
		if s.Value != c.val || s.StringValue != c.str {
			t.Errorf("%s = {value:%v str:%q}, want {%v %q}", c.name, s.Value, s.StringValue, c.val, c.str)
		}
	}
}

// 输出模式在 packed 格式里是 fields[9]，不是 fields[3] 的第 2 位（那是并网协议）。
// 用只改 fields[9] 的合成帧锁定该槽位，避免两种格式再被映射回错位。
func TestTechfineHEEP1PackedOutputModeUsesToken9(t *testing.T) {
	frame := []byte("(01 060 002 1021111 220 002 1 0 1 4 0 010 020 095 050 058.4 058.0 044.0 010 0 0 \r")
	fields, err := techfineSplitFields(frame)
	if err != nil {
		t.Fatal(err)
	}
	sensors, err := (&TechfineInverterDriver{}).parseHEEP1(fields)
	if err != nil {
		t.Fatalf("parseHEEP1 packed: %v", err)
	}
	for _, s := range sensors {
		if s.Name == "eeprom_output_mode" {
			if s.Value != 4 || s.StringValue != "3P3" {
				t.Fatalf("output_mode = {%v %q}, want {4 3P3} from fields[9]", s.Value, s.StringValue)
			}
			return
		}
	}
	t.Fatal("missing eeprom_output_mode")
}

// 写帧的 CRC 是 2 个原始字节（高字节在前），不是 4 位十六进制 ASCII。
func TestTechfineSettingFrameUsesBinaryCRC(t *testing.T) {
	payload := "PEx"
	frame := techfineSettingFrame(payload)
	if len(frame) != len(payload)+3 {
		t.Fatalf("frame len=%d, want %d: %q", len(frame), len(payload)+3, frame)
	}
	if string(frame[:len(payload)]) != payload || frame[len(frame)-1] != '\r' {
		t.Fatalf("frame=%q, want payload %q + 2-byte CRC + CR", frame, payload)
	}
	crc := crc16XMODEM([]byte(payload))
	if frame[len(payload)] != byte(crc>>8) || frame[len(payload)+1] != byte(crc) {
		t.Fatalf("CRC bytes=% X, want %04X big-endian", frame[len(payload):len(payload)+2], crc)
	}
}

// 有界计划的每一步都必须是变长 ASCII 应答：节点批处理把 read_size 当期望长度
// （收到 >=read_size 才结束），ACK 约 7 B、HEEP1 约 80 B，声明 256 会让写帧即使
// 已被设备执行也报 0x1400 超时。ReadSize 必须为 0（行空闲定帧）。
func TestTechfineBoundedPlansUseLineIdleFraming(t *testing.T) {
	d := &TechfineInverterDriver{}
	if _, err := d.CompileControlActionPlan("set_work_mode", json.RawMessage(`{"mode":"SUB"}`)); err == nil {
		t.Fatal("set_work_mode must remain gated until per-device machine type context exists")
	}
	ids := []string{"set_output_voltage", "set_switch_backlight"}
	params := map[string]string{
		"set_output_voltage":   `{"voltage":"220"}`,
		"set_switch_backlight": `{"enabled":true}`,
	}
	for _, id := range ids {
		plan, err := d.CompileControlActionPlan(id, json.RawMessage(params[id]))
		if err != nil {
			t.Fatalf("%s: %v", id, err)
		}
		if len(plan.Steps) < 2 {
			t.Fatalf("%s: plan has %d steps, want >=2", id, len(plan.Steps))
		}
		for i, step := range plan.Steps {
			if step.ReadSize != 0 {
				t.Errorf("%s step %d (%s): ReadSize=%d, want 0 (line-idle framing)", id, i, step.ID, step.ReadSize)
			}
		}
	}
	for _, id := range []string{"power_on", "clear_energy", "sync_clock"} {
		plan, handled, err := techfineMaintenancePlan(id)
		if err != nil || !handled {
			t.Fatalf("%s: handled=%v err=%v", id, handled, err)
		}
		for i, step := range plan.Steps {
			if step.ReadSize != 0 {
				t.Errorf("%s step %d (%s): ReadSize=%d, want 0 (line-idle framing)", id, i, step.ID, step.ReadSize)
			}
		}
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
	// set_work_mode 的 POP 码取决于机型；当前无 per-device 机型上下文，必须 fail-closed。
	if _, err := d.CompileControlActionPlan("set_work_mode", json.RawMessage(`{"mode":"SBU"}`)); err == nil {
		t.Fatal("set_work_mode must remain gated until per-device machine type context exists")
	}
	plan, err := d.CompileControlActionPlan("set_output_voltage", json.RawMessage(`{"voltage":"230"}`))
	if err != nil {
		t.Fatal(err)
	}
	if len(plan.Steps) != 2 || !plan.AtMostOnce {
		t.Fatalf("unexpected plan: %+v", plan)
	}
	if !strings.HasPrefix(string(plan.Steps[0].TXData), "V230") || !strings.HasSuffix(string(plan.Steps[0].TXData), "\r") {
		t.Fatalf("write frame=%q", plan.Steps[0].TXData)
	}
	if string(plan.Steps[1].TXData) != "HEEP1\r" || plan.Steps[1].Kind != "readback" {
		t.Fatalf("readback step=%+v", plan.Steps[1])
	}
	// set_battery_voltage_profile is now a coordinated_sequence action: the old
	// fixed three-write plan/verifier path must be unreachable. Its safe order is
	// compiled by the driver coordinator against a fresh HEEP1 baseline.
	profileParams := json.RawMessage(`{"low_voltage":44.0,"charge_voltage":56.4,"float_voltage":54.0}`)
	if _, err := d.CompileControlActionPlan("set_battery_voltage_profile", profileParams); err == nil {
		t.Fatal("coordinated battery profile must not compile the old fixed three-write plan")
	}
	if _, err := d.VerifyControlAction("set_battery_voltage_profile", profileParams, encodeBatchSteps([]byte("(ACK0000\r"), []byte("HAVE\r"))); err == nil {
		t.Fatal("coordinated battery profile must not use the old physical verifier")
	}
	if err := d.ValidateControlActionCoordinated("set_battery_voltage_profile", profileParams); err != nil {
		t.Fatalf("valid coordinated profile params rejected: %v", err)
	}
	if err := d.ValidateControlActionCoordinated("set_battery_voltage_profile", json.RawMessage(`{"low_voltage":44.0,"charge_voltage":54.0,"float_voltage":54.0}`)); err == nil {
		t.Fatal("charge_voltage <= float_voltage must be rejected by static validation")
	}
}

func TestTechfineSettingVerifyReadback(t *testing.T) {
	d := &TechfineInverterDriver{}
	heep1 := []byte("(1 060 020 0 2 0 1 230 1 2 1 1 1 0 1 010 020 030 040 56.4 54.0 44.0 O\r")
	batch := encodeBatchSteps([]byte("(ACK0000\r"), heep1)
	if _, err := d.VerifyControlAction("set_work_mode", json.RawMessage(`{"mode":"SUB"}`), batch); err == nil {
		t.Fatal("gated set_work_mode must not pass verification")
	}
	sensors, err := d.VerifyControlAction("set_output_voltage", json.RawMessage(`{"voltage":"230"}`), batch)
	if err != nil {
		t.Fatalf("verify matching readback: %v", err)
	}
	if sensors[0].Name != "write_ack" || sensors[0].Value != 1 {
		t.Fatalf("first sensor=%+v", sensors[0])
	}
	if _, err := d.VerifyControlAction("set_output_voltage", json.RawMessage(`{"voltage":"220"}`), batch); err == nil {
		t.Fatal("mismatched readback must fail")
	}
	if _, err := d.VerifyControlAction("set_output_voltage", json.RawMessage(`{"voltage":"230"}`), encodeBatchSteps([]byte("NAK\r"), heep1)); err == nil {
		t.Fatal("NAK response must fail")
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
