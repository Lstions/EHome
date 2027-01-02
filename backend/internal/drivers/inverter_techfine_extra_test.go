package drivers

import (
	"encoding/hex"
	"encoding/json"
	"strings"
	"testing"
)

// ============================================================================
// H 系列只读补全 —— 真实抓包样本表驱动测试（2027-01-02 实测，只读抓取）
// ============================================================================

// 新增命令必须追加在注册表末尾（前 11 条顺序与 ID 不变，command_index 不漂移）。
func TestTechfineExtraCommandsAppendedAtEnd(t *testing.T) {
	wantOrder := []string{
		"read_status", "read_grid", "read_output", "read_battery", "read_pv1",
		"read_pv2", "read_temperature", "read_energy", "read_bms", "read_eeprom",
		"read_version", "read_protocol_type", "read_power_info", "read_eeprom2", "read_bms2",
	}
	if len(techfineCommands) != len(wantOrder) {
		t.Fatalf("registry has %d commands, want %d", len(techfineCommands), len(wantOrder))
	}
	for i, want := range wantOrder {
		if techfineCommands[i].ID != want {
			t.Fatalf("command[%d].ID=%q, want %q（顺序不可重排，只能末尾追加）", i, techfineCommands[i].ID, want)
		}
	}
	wantWire := map[string]string{
		"read_protocol_type": "QPRTL\r",
		"read_power_info":    "HIMSG2\r",
		"read_eeprom2":       "HEEP2\r",
		"read_bms2":          "HBMS2\r",
	}
	for _, id := range []string{"read_protocol_type", "read_power_info", "read_eeprom2", "read_bms2"} {
		c, ok := techfineCommandByID[id]
		if !ok {
			t.Fatalf("missing new command %q", id)
		}
		if c.Wire != wantWire[id] {
			t.Errorf("%s wire=%q, want %q", id, c.Wire, wantWire[id])
		}
		if c.DefaultIntervalMs != 0 {
			t.Errorf("%s default interval=%d, want 0（新命令默认不自动轮询）", id, c.DefaultIntervalMs)
		}
	}
}

func TestTechfineExtraQPRTLStringProtocol(t *testing.T) {
	d := &TechfineInverterDriver{}
	raw := []byte("(HPVINV02\r")
	for _, path := range []struct {
		name  string
		parse func() ([]SensorData, error)
	}{
		{"command", func() ([]SensorData, error) { return d.ParseDataWithCommand(raw, asciiToHex("QPRTL\r")) }},
		{"verify", func() ([]SensorData, error) {
			return d.VerifyControlAction("read_protocol_type", json.RawMessage("{}"), raw)
		}},
		{"ParseData", func() ([]SensorData, error) { return d.ParseData(raw) }},
	} {
		data, err := path.parse()
		if err != nil {
			t.Fatalf("%s: parse QPRTL real sample: %v", path.name, err)
		}
		if len(data) != 2 {
			t.Fatalf("%s: got %d sensors, want 2: %v", path.name, len(data), data)
		}
		byName := map[string]SensorData{}
		for _, s := range data {
			byName[s.Name] = s
		}
		s, ok := byName["protocol_type"]
		if !ok || s.StringValue != "HPVINV02" {
			t.Errorf("%s: protocol_type={value:%v string:%q}, want string HPVINV02", path.name, s.Value, s.StringValue)
		}
		if s.Value != 1 {
			t.Errorf("%s: protocol_type Value=%v, want 1（保留旧单字段行为兼容）", path.name, s.Value)
		}
		m, ok := byName["machine_type"]
		if !ok || m.StringValue != "B" || m.Value != float64(TechfineMachineB) {
			t.Errorf("%s: machine_type=%+v, want B/%v", path.name, m, float64(TechfineMachineB))
		}
	}
	// 多字段帧不得被当成 QPRTL。
	if _, err := d.ParseDataWithCommand([]byte("(06200 07500 06200 06200 000000000000000000000000\r"), asciiToHex("QPRTL\r")); err == nil {
		t.Fatal("multi-field frame accepted as QPRTL")
	}
}

func TestTechfineExtraHIMSG2RealSample(t *testing.T) {
	d := &TechfineInverterDriver{}
	raw := []byte("(06200 07500 06200 06200 000000000000000000000000\r")
	data, err := d.VerifyControlAction("read_power_info", json.RawMessage("{}"), raw)
	if err != nil {
		t.Fatalf("verify HIMSG2 real sample: %v", err)
	}
	if len(data) != 4 {
		t.Fatalf("got %d sensors, want 4: %v", len(data), data)
	}
	assertFloat(t, data, "rated_inverter_power", 6200, 0.001)
	assertFloat(t, data, "rated_mppt_power", 7500, 0.001)
	assertFloat(t, data, "ac_power_capability", 6200, 0.001)
	assertFloat(t, data, "fourth_power_value", 6200, 0.001)

	// 截断 / 错配帧必须拒绝。
	for _, bad := range []string{
		"(06200 07500 06200 06200\r",
		"(217.5 50.0 00652 00612 010 030 06200 004.9 00790\r",
		"(230.0 50.0 184 253 47 53\r",
	} {
		if _, err := d.ParseDataWithCommand([]byte(bad), asciiToHex("HIMSG2\r")); err == nil {
			t.Errorf("HIMSG2 parser accepted wrong-shape frame %q", bad)
		}
	}
}

func TestTechfineExtraHEEP2Real15FieldSample(t *testing.T) {
	d := &TechfineInverterDriver{}
	// 本机实测 15 字段（字段 14 为全 0 长保留串；厂商 [15]/[16] 缺失）。
	raw := []byte("(0 044.4 020 063.0 049.0 053.0 0 058.4 060 120 030 0000 0000 00 000000000000000\r")
	data, err := d.VerifyControlAction("read_eeprom2", json.RawMessage("{}"), raw)
	if err != nil {
		t.Fatalf("verify HEEP2 real sample: %v", err)
	}
	if len(data) != 14 {
		t.Fatalf("got %d sensors, want 14: %v", len(data), data)
	}
	checks := map[string]float64{
		"eeprom2_dual_output_mode":          0,
		"eeprom2_second_output_off_voltage": 44.4,
		"eeprom2_second_output_off_soc":     20,
		"eeprom2_battery_low_alarm_voltage": 63.0,
		"eeprom2_mains_return_voltage":      49.0,
		"eeprom2_battery_return_voltage":    53.0,
		"eeprom2_balance_mode":              0,
		"eeprom2_balance_voltage":           58.4,
		"eeprom2_balance_time":              60,
		"eeprom2_balance_timeout":           120,
		"eeprom2_balance_interval_days":     30,
		"eeprom2_second_output_delay":       0,
	}
	for name, want := range checks {
		assertFloat(t, data, name, want, 0.001)
	}
	assertString(t, data, "eeprom2_charge_window", "0000")
	assertString(t, data, "eeprom2_output_window", "0000")
	// 本机 15 字段帧没有厂商 [15]/[16]：缺失不伪造。
	for _, name := range []string{"eeprom2_second_output_recovery_voltage", "eeprom2_second_output_recovery_ss"} {
		if findSensor(data, name) != nil {
			t.Errorf("15-field HEEP2 frame must not fabricate %s", name)
		}
	}
}

func TestTechfineExtraHEEP2Vendor17FieldSample(t *testing.T) {
	d := &TechfineInverterDriver{}
	// 在本机 15 字段后追加厂商格式的 [15] 恢复电压与 [16] SSnnn，共 17 字段。
	raw := []byte("(0 044.4 020 063.0 049.0 053.0 0 058.4 060 120 030 0000 0000 00 000000000000000 051.2 SS080\r")
	data, err := d.VerifyControlAction("read_eeprom2", json.RawMessage("{}"), raw)
	if err != nil {
		t.Fatalf("verify HEEP2 vendor 17-field sample: %v", err)
	}
	if len(data) != 16 {
		t.Fatalf("got %d sensors, want 16 (14 base + 2 vendor): %v", len(data), data)
	}
	assertFloat(t, data, "eeprom2_second_output_recovery_voltage", 51.2, 0.001)
	assertString(t, data, "eeprom2_second_output_recovery_ss", "SS080")
	// 17 字段不得被误拒，也不得丢失前 14 个字段。
	assertFloat(t, data, "eeprom2_second_output_delay", 0, 0.001)

	// 16 字段（只有 [15]、缺 [16]）也应可解析且不伪造 SS。
	raw16 := []byte("(0 044.4 020 063.0 049.0 053.0 0 058.4 060 120 030 0000 0000 00 000000000000000 051.2\r")
	data16, err := d.VerifyControlAction("read_eeprom2", json.RawMessage("{}"), raw16)
	if err != nil {
		t.Fatalf("verify HEEP2 16-field sample: %v", err)
	}
	if len(data16) != 15 {
		t.Fatalf("got %d sensors, want 15: %v", len(data16), data16)
	}
	if findSensor(data16, "eeprom2_second_output_recovery_ss") != nil {
		t.Fatal("16-field HEEP2 frame must not fabricate recovery SS")
	}

	// 长度不足 / 错配帧必须拒绝。
	for _, bad := range []string{
		"(0 044.4 020 063.0 049.0 053.0 0 058.4 060 120 030 0000 0000 00\r",
		"(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 056.0 055.0 044.0 010 0 0\r",
		"(213.0 49.9 280 170 65 40 +00000 0000000000000000\r",
	} {
		if _, err := d.ParseDataWithCommand([]byte(bad), asciiToHex("HEEP2\r")); err == nil {
			t.Errorf("HEEP2 parser accepted wrong-shape frame %q", bad)
		}
	}
}

func TestTechfineExtraHBMS2Real3FieldSample(t *testing.T) {
	d := &TechfineInverterDriver{}
	raw := []byte("(0000.0 0000.0 00000000000000000000000000000000000000000000\r")
	data, err := d.VerifyControlAction("read_bms2", json.RawMessage("{}"), raw)
	if err != nil {
		t.Fatalf("verify HBMS2 real 3-field sample: %v", err)
	}
	if len(data) != 3 {
		t.Fatalf("got %d sensors, want 3: %v", len(data), data)
	}
	assertFloat(t, data, "bms2_remaining_capacity", 0, 0.001)
	assertFloat(t, data, "bms2_nominal_capacity", 0, 0.001)
	assertFloat(t, data, "bms2_display_mode", 0, 0.001)
	for _, name := range []string{
		"bms2_max_cell_voltage", "bms2_max_cell_position",
		"bms2_min_cell_voltage", "bms2_min_cell_position",
	} {
		if findSensor(data, name) != nil {
			t.Errorf("3-field HBMS2 frame must not fabricate %s", name)
		}
	}
}

func TestTechfineExtraHBMS2Vendor7FieldSample(t *testing.T) {
	d := &TechfineInverterDriver{}
	raw := []byte("(0123.4 0200.0 01 03350 08 03200 12 0000\r")
	data, err := d.VerifyControlAction("read_bms2", json.RawMessage("{}"), raw)
	if err != nil {
		t.Fatalf("verify HBMS2 vendor sample: %v", err)
	}
	if len(data) != 7 {
		t.Fatalf("got %d sensors, want 7: %v", len(data), data)
	}
	assertFloat(t, data, "bms2_remaining_capacity", 123.4, 0.001)
	assertFloat(t, data, "bms2_nominal_capacity", 200.0, 0.001)
	assertFloat(t, data, "bms2_display_mode", 1, 0.001)
	assertFloat(t, data, "bms2_max_cell_voltage", 3350, 0.001)
	assertFloat(t, data, "bms2_max_cell_position", 8, 0.001)
	assertFloat(t, data, "bms2_min_cell_voltage", 3200, 0.001)
	assertFloat(t, data, "bms2_min_cell_position", 12, 0.001)

	// 4~6 字段（厂商格式半截）必须拒绝，不得崩溃。
	for _, bad := range []string{
		"(0123.4 0200.0 01 03350\r",
		"(0123.4 0200.0 01 03350 08 03200\r",
		"(120.5 08.0 00960\r",
		"(217.5 50.0 00652 00612 010 030 06200 004.9 00790\r",
		"(213.0 49.9 280 170 65 40 +00000 0000000000000000\r",
	} {
		if _, err := d.ParseDataWithCommand([]byte(bad), asciiToHex("HBMS2\r")); err == nil {
			t.Errorf("HBMS2 parser accepted wrong-shape frame %q", bad)
		}
	}
}

// 已存在解析器的字段补全：真实样本逐值验证 + 旧字段保持。
func TestTechfineExtraExistingParserFieldCompletions(t *testing.T) {
	d := &TechfineInverterDriver{}

	t.Run("HOP", func(t *testing.T) {
		raw := []byte("(219.7 49.9 00285 00163 004 005 06200 004.6 00227\r")
		data, err := d.VerifyControlAction("read_output", json.RawMessage("{}"), raw)
		if err != nil {
			t.Fatalf("verify HOP: %v", err)
		}
		// 旧 5 字段不变
		assertFloat(t, data, "output_voltage", 219.7, 0.01)
		assertFloat(t, data, "output_frequency", 49.9, 0.01)
		assertFloat(t, data, "output_apparent_power", 285, 0.01)
		assertFloat(t, data, "output_active_power", 163, 0.01)
		assertFloat(t, data, "output_load_percent", 4, 0.01)
		// 新增字段 5/6/7
		assertFloat(t, data, "output_dc_component", 5, 0.01)
		assertFloat(t, data, "output_internal_power", 6200, 0.01)
		assertFloat(t, data, "output_inductor_current", 4.6, 0.01)
	})

	t.Run("HGRID", func(t *testing.T) {
		raw := []byte("(228.4 49.9 280 170 65 40 +00000 0000000000000000\r")
		data, err := d.VerifyControlAction("read_grid", json.RawMessage("{}"), raw)
		if err != nil {
			t.Fatalf("verify HGRID: %v", err)
		}
		assertFloat(t, data, "grid_voltage", 228.4, 0.01)
		assertFloat(t, data, "grid_frequency", 49.9, 0.01)
		assertFloat(t, data, "grid_loss_voltage_high", 280, 0.01)
		assertFloat(t, data, "grid_loss_voltage_low", 170, 0.01)
		assertFloat(t, data, "grid_loss_frequency_high", 65, 0.01)
		assertFloat(t, data, "grid_loss_frequency_low", 40, 0.01)
	})

	t.Run("HBAT", func(t *testing.T) {
		raw := []byte("(04 051.2 070 000 00000 388 110007200000000000000\r")
		data, err := d.VerifyControlAction("read_battery", json.RawMessage("{}"), raw)
		if err != nil {
			t.Fatalf("verify HBAT: %v", err)
		}
		assertFloat(t, data, "battery_voltage", 51.2, 0.01)
		assertFloat(t, data, "battery_capacity", 70, 0.01)
		assertFloat(t, data, "battery_charge_current", 0, 0.01)
		assertFloat(t, data, "battery_discharge_current", 0, 0.01)
		assertFloat(t, data, "bus_voltage", 388, 0.01)
		assertFloat(t, data, "battery_string_count", 4, 0.01)
		assertString(t, data, "battery_flags", "110007200000000000000")
	})

	t.Run("HGEN", func(t *testing.T) {
		raw := []byte("(270102 06:55 02.560 0011.7 0011.7 000005166.3 000000000000\r")
		data, err := d.VerifyControlAction("read_energy", json.RawMessage("{}"), raw)
		if err != nil {
			t.Fatalf("verify HGEN: %v", err)
		}
		assertFloat(t, data, "daily_energy", 2.56, 0.001)
		assertFloat(t, data, "monthly_energy", 11.7, 0.001)
		assertFloat(t, data, "yearly_energy", 11.7, 0.001)
		assertFloat(t, data, "total_energy", 5166.3, 0.001)
		assertString(t, data, "system_date", "270102")
		assertString(t, data, "system_time", "06:55")
		// 日期/时间为字符串型（Value=0），不得干扰 clear_energy 的 Value>0.05 校验。
		for _, name := range []string{"system_date", "system_time"} {
			if s := findSensor(data, name); s == nil || s.Value != 0 {
				t.Errorf("%s Value=%v, want 0 (string sensor)", name, s)
			}
		}
	})

	t.Run("HSTS", func(t *testing.T) {
		raw := []byte("(00 B010000000000 102110021000000000000\r")
		data, err := d.VerifyControlAction("read_status", json.RawMessage("{}"), raw)
		if err != nil {
			t.Fatalf("verify HSTS: %v", err)
		}
		// 旧 14 字段保持
		assertFloat(t, data, "fault_code", 0, 0.01)
		assertFloat(t, data, "work_mode", 3, 0.01)
		assertFloat(t, data, "alarm_output", 1, 0.01)
		// 扩展串 "10211002100..." 前 11 位：1,0,2,1,1,0,0,2,1,0,0
		assertFloat(t, data, "status_parallel_count", 1, 0.01)
		assertFloat(t, data, "status_grid_tie_flag", 0, 0.01)
		assertFloat(t, data, "status_parallel_role", 2, 0.01)
		assertFloat(t, data, "status_main_relay", 1, 0.01)
		assertFloat(t, data, "status_second_output", 1, 0.01)
		assertFloat(t, data, "status_bms_comm_fault", 0, 0.01)
		assertFloat(t, data, "status_temp_sensor_fault", 0, 0.01)
		assertFloat(t, data, "status_led_ac", 2, 0.01)
		assertFloat(t, data, "status_led_inverter", 1, 0.01)
		assertFloat(t, data, "status_led_charge", 0, 0.01)
		assertFloat(t, data, "status_led_alarm", 0, 0.01)
	})

	t.Run("HSTS_legacy_2field_still_accepted", func(t *testing.T) {
		data, err := d.VerifyControlAction("read_status", json.RawMessage("{}"), []byte("(00 P000000000000\r"))
		if err != nil {
			t.Fatalf("legacy 2-field HSTS rejected: %v", err)
		}
		if len(data) != 14 {
			t.Fatalf("legacy HSTS got %d sensors, want 14", len(data))
		}
		if s := findSensor(data, "status_parallel_count"); s != nil {
			t.Fatal("legacy 2-field HSTS must not fabricate status_* fields")
		}
	})

	t.Run("HEEP1_packed_grid_tie_fields", func(t *testing.T) {
		raw := []byte("(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 056.0 055.0 044.0 010 0 0\r")
		data, err := d.VerifyControlAction("read_eeprom", json.RawMessage("{}"), raw)
		if err != nil {
			t.Fatalf("verify packed HEEP1: %v", err)
		}
		assertFloat(t, data, "eeprom_grid_tie_current", 10, 0.01)
		assertFloat(t, data, "eeprom_grid_tie_function", 0, 0.01)
		// 旧 field 0..17 输出保持不变（抽查）。
		assertFloat(t, data, "eeprom_work_mode", 1, 0.01)
		assertFloat(t, data, "eeprom_charge_voltage", 56.0, 0.01)
		assertFloat(t, data, "eeprom_low_voltage", 44.0, 0.01)

		// fields[19]=1 → 并网功能开启。
		rawOn := []byte("(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 056.0 055.0 044.0 010 1 0\r")
		dataOn, err := d.VerifyControlAction("read_eeprom", json.RawMessage("{}"), rawOn)
		if err != nil {
			t.Fatalf("verify packed HEEP1 with grid tie on: %v", err)
		}
		assertFloat(t, dataOn, "eeprom_grid_tie_function", 1, 0.01)
	})
}

// 核心字段非法必须整帧拒绝（核心是控制/告警语义的基线，不能静默补零）。
// HSTS 扩展状态串和 HEEP1 packed 的 fields[18]/[19] 属可选增强字段，
// 其容错行为由 TestTechfineMalformedExtendedFieldsDegradeGracefully 单独钉住。
func TestTechfineExtraMalformedCoreFieldsRejected(t *testing.T) {
	d := &TechfineInverterDriver{}
	cases := []struct {
		cmd  string
		wire string
		raw  string
		why  string
	}{
		{"read_grid", "HGRID\r", "(228.4 49.9 280 170 65 XX +00000 0000000000000000\r", "HGRID 丢失频率低点非数字"},
		{"read_output", "HOP\r", "(219.7 49.9 00285 00163 004 005 XX 004.6 00227\r", "HOP 内部字段非数字"},
		{"read_battery", "HBAT\r", "(0X 051.2 070 000 00000 388 110007200000000000000\r", "HBAT 电池串数非数字"},
		{"read_energy", "HGEN\r", "(27X102 06:55 02.560 0011.7 0011.7 000005166.3 000000000000\r", "HGEN 日期非 6 位数字"},
		{"read_energy", "HGEN\r", "(270102 6:55 02.560 0011.7 0011.7 000005166.3 000000000000\r", "HGEN 时间非 HH:MM"},
		// HEEP1 packed 核心字段（工作模式原始码、输出电压等）非法仍须整帧拒绝。
		{"read_eeprom", "HEEP1\r", "(X 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 056.0 055.0 044.0 010 0 0\r", "HEEP1 工作模式码非数字"},
		{"read_eeprom", "HEEP1\r", "(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 05X.0 055.0 044.0 010 0 0\r", "HEEP1 充电电压非数字"},
	}
	for _, tc := range cases {
		if data, err := d.ParseDataWithCommand([]byte(tc.raw), asciiToHex(tc.wire)); err == nil {
			t.Errorf("%s：必须拒绝，却返回 %v", tc.why, data)
		}
	}
	// 直接调用解析器（非 hex 路径）同样拒绝。
	if _, err := d.parseHEEP2([]string{"0", "044.4", "020", "063.0", "049.0", "053.0", "0", "058.4", "060", "120", "030", "0000", "0000", "00"}); err == nil {
		t.Error("HEEP2 14-field frame must be rejected (missing trailing reserved field)")
	}
	if _, err := d.parseHBMS2([]string{"0000.0", "0000.0"}); err == nil {
		t.Error("HBMS2 2-field frame must be rejected")
	}
	if _, err := d.parseQPRTL([]string{"HPVINV02", "EXTRA"}); err == nil {
		t.Error("QPRTL must reject multi-field input")
	}
}

// 兼容性（审查 M2/M3）：可选扩展字段格式异常时只跳过该扩展传感器，
// 不得让整帧失败、连带核心读数与设置回读一起丢失。
func TestTechfineMalformedExtendedFieldsDegradeGracefully(t *testing.T) {
	d := &TechfineInverterDriver{}

	// HSTS 扩展状态串属于可选增强：不足 11 位或含非数字时，保留 14 个核心
	// 故障/模式/告警传感器，跳过全部 status_* 扩展项。
	for _, raw := range []string{
		"(00 B010000000000 1021\r",
		"(00 B010000000000 1021100210X\r",
	} {
		data, err := d.VerifyControlAction("read_status", json.RawMessage("{}"), []byte(raw))
		if err != nil {
			t.Fatalf("HSTS malformed optional tail %q rejected whole frame: %v", raw, err)
		}
		if len(data) != 14 {
			t.Errorf("HSTS malformed optional tail: got %d sensors, want 14 core sensors", len(data))
		}
		assertFloat(t, data, "fault_code", 0, 0.01)
		assertFloat(t, data, "work_mode", 3, 0.01)
		assertFloat(t, data, "alarm_output", 1, 0.01)
		for _, s := range data {
			if strings.HasPrefix(s.Name, "status_") {
				t.Errorf("malformed extended status must not emit %q", s.Name)
			}
		}
	}

	// HEEP1 packed 并网字段：电流非数字只跳过 current，功能仍读取；
	// 功能非 0/1 只跳过 function，电流仍读取；基础设置传感器始终保留。
	base := []string{"1", "060", "002", "1021111", "220", "002", "1", "0", "1", "0", "0", "010", "020", "095", "050", "056.0", "055.0", "044.0"}
	checkBase := func(t *testing.T, data []SensorData) {
		t.Helper()
		assertFloat(t, data, "eeprom_charge_voltage", 56.0, 0.01)
		assertFloat(t, data, "eeprom_float_voltage", 55.0, 0.01)
		assertFloat(t, data, "eeprom_low_voltage", 44.0, 0.01)
		if s := findSensor(data, "eeprom_work_mode"); s == nil || s.Value != 1 {
			t.Errorf("eeprom_work_mode = %+v, want raw code 1", s)
		}
	}

	badCurrent := append(append([]string(nil), base...), "01X", "0", "0")
	data, err := d.parseHEEP1Packed(badCurrent)
	if err != nil {
		t.Fatalf("HEEP1 malformed optional grid-tie current rejected whole frame: %v", err)
	}
	checkBase(t, data)
	if s := findSensor(data, "eeprom_grid_tie_current"); s != nil {
		t.Errorf("malformed grid-tie current must not emit a sensor: %+v", s)
	}
	if s := findSensor(data, "eeprom_grid_tie_function"); s == nil || s.Value != 0 {
		t.Errorf("valid grid-tie function lost after skipping malformed current: %+v", s)
	}

	badFunction := append(append([]string(nil), base...), "010", "2", "0")
	data, err = d.parseHEEP1Packed(badFunction)
	if err != nil {
		t.Fatalf("HEEP1 malformed optional grid-tie function rejected whole frame: %v", err)
	}
	checkBase(t, data)
	if s := findSensor(data, "eeprom_grid_tie_function"); s != nil {
		t.Errorf("malformed grid-tie function must not emit a sensor: %+v", s)
	}
	if s := findSensor(data, "eeprom_grid_tie_current"); s == nil || s.Value != 10 {
		t.Errorf("valid grid-tie current lost after skipping malformed function: %+v", s)
	}
}

// 新增传感器的中文标签/单位/类型必须声明完整（与既有风格一致，不允许幽灵/空标签）。
func TestTechfineExtraNewSensorDefinitions(t *testing.T) {
	defs := (&TechfineInverterDriver{}).GetSensorDefinitions()
	byName := map[string]SensorData{}
	for _, def := range defs {
		if _, dup := byName[def.Name]; dup {
			t.Errorf("duplicate sensor definition %q", def.Name)
		}
		byName[def.Name] = def
	}
	wantLabels := map[string]string{
		"grid_loss_voltage_high":            "市电丢失电压高点",
		"grid_loss_voltage_low":             "市电丢失电压低点",
		"grid_loss_frequency_high":          "市电丢失频率高点",
		"grid_loss_frequency_low":           "市电丢失频率低点",
		"output_dc_component":               "输出直流分量",
		"output_inductor_current":           "电感电流",
		"battery_string_count":              "电池串数（每串 12V）",
		"battery_flags":                     "电池打包标志原始串",
		"system_date":                       "系统日期（YYMMDD）",
		"system_time":                       "系统时间（HH:MM）",
		"protocol_type":                     "协议/机型标识",
		"rated_inverter_power":              "额定逆变器功率",
		"rated_mppt_power":                  "额定 MPPT 功率",
		"ac_power_capability":               "AC 功率能力",
		"fourth_power_value":                "第四功率值（含义待确认）",
		"eeprom_grid_tie_current":           "并网电流（单位待确认）",
		"eeprom_grid_tie_function":          "并网功能",
		"eeprom2_dual_output_mode":          "双输出/并机模式",
		"eeprom2_battery_low_alarm_voltage": "电池低电告警电压（语义待确认）",
		"eeprom2_second_output_recovery_ss": "恢复容量百分比/放电时间原始串（SSnnn）",
		"bms2_remaining_capacity":           "BMS 剩余容量",
		"bms2_max_cell_voltage":             "BMS 最高单体电压",
	}
	for name, label := range wantLabels {
		def, ok := byName[name]
		if !ok {
			t.Errorf("missing sensor definition %q", name)
			continue
		}
		if def.LabelZh != label {
			t.Errorf("%s LabelZh=%q, want %q", name, def.LabelZh, label)
		}
		if def.ValueType == "" {
			t.Errorf("%s has empty ValueType", name)
		}
	}
	wantUnits := map[string]string{
		"grid_loss_voltage_high":                 "V",
		"grid_loss_voltage_low":                  "V",
		"grid_loss_frequency_high":               "Hz",
		"grid_loss_frequency_low":                "Hz",
		"output_inductor_current":                "A",
		"battery_string_count":                   "节",
		"rated_inverter_power":                   "W",
		"rated_mppt_power":                       "W",
		"ac_power_capability":                    "W",
		"fourth_power_value":                     "W",
		"eeprom2_second_output_off_voltage":      "V",
		"eeprom2_second_output_off_soc":          "%",
		"eeprom2_balance_voltage":                "V",
		"eeprom2_balance_interval_days":          "天",
		"eeprom2_second_output_recovery_voltage": "V",
		"bms2_remaining_capacity":                "Ah",
		"bms2_max_cell_voltage":                  "mV",
	}
	for name, unit := range wantUnits {
		def, ok := byName[name]
		if !ok {
			continue
		}
		if def.Unit != unit {
			t.Errorf("%s Unit=%q, want %q", name, def.Unit, unit)
		}
	}
	// 新名称不得与既有传感器冲突：逐个检查名称唯一性已在上方完成；
	// 另检查 HIMSG2/HEEP2/HBMS2 的批量传感器都有定义。
	for _, prefix := range []string{"rated_", "ac_power_", "fourth_power_", "eeprom2_", "bms2_", "status_"} {
		found := false
		for name := range byName {
			if strings.HasPrefix(name, prefix) {
				found = true
				break
			}
		}
		if !found {
			t.Errorf("no sensor definitions for prefix %q", prefix)
		}
	}
}

// 确保 New command 的 wire 帧（发送 hex）可被注册表反查，且不影响旧 11 条 wire。
func TestTechfineExtraWireLookup(t *testing.T) {
	for wire, wantID := range map[string]string{
		"QPRTL\r":  "read_protocol_type",
		"HIMSG2\r": "read_power_info",
		"HEEP2\r":  "read_eeprom2",
		"HBMS2\r":  "read_bms2",
	} {
		cmd, ok := techfineCommandByWire(hex.EncodeToString([]byte(wire)))
		if !ok || cmd.ID != wantID {
			t.Errorf("wire %q lookup=%v/%v, want %q", wire, cmd, ok, wantID)
		}
	}
}

// 回归（审查 M1）：无命令上下文时，PI30 单字段应答带二进制 CRC，绝不能被 QPRTL
// 的旧“任意单字段”形状规则误接（否则绕过 CRC 校验并产出垃圾 protocol_type）。
func TestTechfinePi30RepliesNotMisclassifiedAsQPRTLWithoutContext(t *testing.T) {
	d := &TechfineInverterDriver{}
	for _, rawHex := range []string{
		"28504933309a0b0d",               // QPI: (PI30 + CRC 9a 0b + CR
		"2842e7c90d",                     // QMOD: (B + CRC e7 c9 + CR
		"28456162757679446a6b787aeeeb0d", // QFLAG: (EabuvyDjkxz + CRC ee eb + CR
	} {
		raw, err := hex.DecodeString(rawHex)
		if err != nil {
			t.Fatalf("bad fixture hex %q: %v", rawHex, err)
		}
		if data, err := d.ParseData(raw); err == nil {
			t.Errorf("ParseData accepted PI30 reply %s as %+v; must fail closed", rawHex, data)
		}
		// 未登记的 ASCII 命令上下文（不能解析成 PI30 的 CRC wire）回落到形状判定，也必须拒绝。
		if data, err := d.ParseDataWithCommand(raw, hex.EncodeToString([]byte("QPI\r"))); err == nil {
			t.Errorf("unregistered ASCII command context accepted PI30 reply %s as %+v", rawHex, data)
		}
	}
	// 合法 QPRTL（含已知机型）在无上下文时仍必须能走旧兼容路径。
	data, err := d.ParseData([]byte("(HPVINV02\r"))
	if err != nil {
		t.Fatalf("ParseData rejected valid QPRTL: %v", err)
	}
	if len(data) != 2 || data[1].Name != "machine_type" || data[1].StringValue != "B" {
		t.Fatalf("ParseData QPRTL result = %+v, want protocol_type + machine_type B", data)
	}
}
