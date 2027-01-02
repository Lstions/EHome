package drivers

import (
	"encoding/json"
	"fmt"
	"math"
	"strconv"
	"strings"
)

// Action and parameter identifiers exported for the backend orchestrator.
const (
	BatteryVoltageProfileActionID          = "set_battery_voltage_profile"
	InternalSetBatteryVoltageFieldActionID = "internal_set_battery_voltage_field"
	BatteryVoltageFieldLow                 = "low_voltage"
	BatteryVoltageFieldCharge              = "charge_voltage"
	BatteryVoltageFieldFloat               = "float_voltage"
	techfineExecutionShapeCoordinated      = "coordinated_sequence"
)

// techfineSetting 描述一条 GB3024 设置/开关动作。动作目录、写帧、回读比对都由这张表派生。
type techfineSetting struct {
	ActionID       string
	Version        int
	ExecutionShape string
	Internal       bool
	Name           string
	Description    string
	Group          string
	Risk           string
	RiskReason     string
	// AvailabilityCode/AvailabilityReason 非空表示动作已知但暂不可用（fail-closed）。
	// 例如 set_work_mode 的 POP 编码依赖 QPRTL 机型，当前没有 per-device 机型上下文。
	AvailabilityCode   string
	AvailabilityReason string
	MaxSteps           uint8
	Params             []ControlParameter
	Fields             []SettingField
	// Encode 返回待发送的 ASCII 负载（不含 CRC 与结尾 CR）。
	// coordinated_sequence 动作没有固定物理计划，Encode 必须为 nil。
	Encode func(vals map[string]json.RawMessage) ([]string, error)
}

func tfEnumField(param, label, sensor string, options []SettingOption) SettingField {
	return SettingField{Param: param, Label: label, ReadbackSensor: sensor, Options: options}
}

func tfNumberField(param, label, sensor, unit string, precision uint8, hint string) SettingField {
	return SettingField{Param: param, Label: label, ReadbackSensor: sensor, Unit: unit, Precision: precision, Hint: hint}
}

func tfBoolField(param, label, sensor, hint string) SettingField {
	return SettingField{Param: param, Label: label, Description: hint, ReadbackSensor: sensor, Hint: hint}
}

func tfSwitchEncode(bit string) func(map[string]json.RawMessage) ([]string, error) {
	return func(vals map[string]json.RawMessage) ([]string, error) {
		enabled, err := tfParamBool(vals, "enabled")
		if err != nil {
			return nil, err
		}
		if enabled {
			return []string{"PE" + bit}, nil
		}
		return []string{"PD" + bit}, nil
	}
}

func tfSwitchSetting(actionID, name, bit, sensor, hint string) techfineSetting {
	// 字段标题用具体功能名（而不是五处都叫“启用”），否则开关分组内只能靠
	// 下方说明文字区分；动作名仍保持“设置 …”的完整动词形式。
	label := strings.TrimPrefix(name, "设置")
	return techfineSetting{
		ActionID: actionID, Name: name, Description: hint, Group: "switch", Risk: "high",
		RiskReason: "会改变逆变器的设备行为开关，需确认后写入", MaxSteps: 2,
		Params: []ControlParameter{{Name: "enabled", Type: "boolean", Required: true}},
		Fields: []SettingField{tfBoolField("enabled", label, sensor, hint)},
		Encode: tfSwitchEncode(bit),
	}
}

var techfineSettings = []techfineSetting{
	{
		ActionID: "set_output_voltage", Name: "设置输出电压", Description: "逆变器输出给负载的交流电压",
		Group: "output", Risk: "high", RiskReason: "会改变输出给负载的电压", MaxSteps: 2,
		Params: []ControlParameter{{Name: "voltage", Type: "string", Required: true, Enum: []string{"220", "230", "240"}}},
		Fields: []SettingField{tfEnumField("voltage", "输出电压", "eeprom_output_voltage", []SettingOption{
			{Value: "220", Label: "220 V"}, {Value: "230", Label: "230 V"}, {Value: "240", Label: "240 V"},
		})},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			voltage, err := tfParamEnum(vals, "voltage", map[string]string{"220": "220", "230": "230", "240": "240"})
			if err != nil {
				return nil, err
			}
			return []string{"V" + voltage}, nil
		},
	},
	{
		ActionID: "set_output_frequency", Name: "设置输出频率", Description: "系统运行频率，仅待机模式或市电输出模式可设置",
		Group: "output", Risk: "high", RiskReason: "会改变输出频率", MaxSteps: 2,
		Params: []ControlParameter{{Name: "frequency", Type: "string", Required: true, Enum: []string{"50", "60"}}},
		Fields: []SettingField{tfEnumField("frequency", "输出频率", "eeprom_output_frequency", []SettingOption{
			{Value: "50", Label: "50 Hz"}, {Value: "60", Label: "60 Hz"},
		})},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			frequency, err := tfParamEnum(vals, "frequency", map[string]string{"50": "50", "60": "60"})
			if err != nil {
				return nil, err
			}
			return []string{"F" + frequency}, nil
		},
	},
	{
		ActionID: "set_work_mode", Name: "设置工作模式", Description: "决定市电、太阳能与电池之间的供电优先级（暂不可用：需要按设备 QPRTL 机型上下文）",
		Group: "output", Risk: "high", RiskReason: "切换工作模式会改变供电来源", MaxSteps: 2,
		AvailabilityCode:   "machine_type_context_required",
		AvailabilityReason: "工作模式 POP 编码取决于 QPRTL 机型；每设备机型上下文尚未接入，写入已禁用",
		Params:             []ControlParameter{{Name: "mode", Type: "string", Required: true, Enum: []string{"UTI", "SUB", "SBU"}}},
		Fields: []SettingField{tfEnumField("mode", "工作模式", "eeprom_work_mode", []SettingOption{
			{Value: "UTI", Label: "市电优先", Description: "优先使用市电，电池作为后备"},
			{Value: "SUB", Label: "太阳能优先", Description: "优先使用太阳能，不足时切换市电"},
			{Value: "SBU", Label: "电池优先", Description: "优先使用电池，电量不足时切换市电"},
		})},
		// 禁用原因：旧固定映射在 HPVINV02（B 型）上把 SBU 编成 POP02（SUF 馈网）。
		// 在按设备保存 QPRTL 机型并接入带设备上下文的编解码前，Encode 必须拒绝。
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			return nil, fmt.Errorf("set_work_mode unavailable: %w (per-device QPRTL machine type context required)", ErrTechfineMachineUnknown)
		},
	},
	{
		ActionID: "set_grid_input_range", Name: "设置市电输入范围", Description: "市电输入允许的电压与频率窗口",
		Group: "output", Risk: "high", RiskReason: "会改变市电输入接受范围", MaxSteps: 2,
		Params: []ControlParameter{{Name: "range", Type: "string", Required: true, Enum: []string{"APL", "UPS"}}},
		Fields: []SettingField{tfEnumField("range", "市电输入范围", "eeprom_grid_input_range", []SettingOption{
			{Value: "APL", Label: "APL 宽范围"}, {Value: "UPS", Label: "UPS 窄范围"},
		})},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			code, err := tfParamEnum(vals, "range", map[string]string{"APL": "00", "UPS": "01"})
			if err != nil {
				return nil, err
			}
			return []string{"PGR" + code}, nil
		},
	},
	{
		ActionID: "set_battery_type", Name: "设置电池类型", Description: "AGM / FLD 使用设备固定充电电压，自定义才可改充电电压三值",
		Group: "battery", Risk: "high", RiskReason: "切换电池类型会改变充电策略", MaxSteps: 2,
		Params: []ControlParameter{{Name: "battery_type", Type: "string", Required: true, Enum: []string{"AGM", "FLD", "USER"}}},
		Fields: []SettingField{tfEnumField("battery_type", "电池类型", "eeprom_battery_type", []SettingOption{
			{Value: "AGM", Label: "AGM 铅酸", Description: "恒压 14.1 V / 浮充 13.5 V（每节）"},
			{Value: "FLD", Label: "FLD 注水", Description: "恒压 14.6 V / 浮充 13.5 V（每节）"},
			{Value: "USER", Label: "自定义", Description: "允许设置充电电压与锁机电压"},
		})},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			code, err := tfParamEnum(vals, "battery_type", map[string]string{"AGM": "00", "FLD": "01", "USER": "02"})
			if err != nil {
				return nil, err
			}
			return []string{"PBT" + code}, nil
		},
	},
	{
		ActionID: "set_total_charge_current", Name: "设置最大充电电流", Description: "电池允许的最大总充电电流",
		Group: "battery", Risk: "high", RiskReason: "会改变电池充电电流上限", MaxSteps: 2,
		Params: []ControlParameter{{Name: "current", Type: "integer", Required: true, Minimum: floatPtr(10), Maximum: floatPtr(80)}},
		Fields: []SettingField{tfNumberField("current", "最大充电电流", "eeprom_max_charge_current", "A", 0, "范围 10–80 A")},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			current, err := tfParamInt(vals, "current", 10, 80)
			if err != nil {
				return nil, err
			}
			return []string{fmt.Sprintf("MNCHGC%03d", current)}, nil
		},
	},
	{
		ActionID: "set_grid_charge_current", Name: "设置市电充电电流", Description: "从市电给电池充电时允许的最大电流",
		Group: "battery", Risk: "high", RiskReason: "会改变市电充电电流上限", MaxSteps: 2,
		Params: []ControlParameter{{Name: "current", Type: "integer", Required: true, Minimum: floatPtr(2), Maximum: floatPtr(60)}},
		Fields: []SettingField{tfNumberField("current", "市电充电电流", "eeprom_grid_charge_current", "A", 0, "范围 2–60 A")},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			current, err := tfParamInt(vals, "current", 2, 60)
			if err != nil {
				return nil, err
			}
			return []string{fmt.Sprintf("MUCHGC%03d", current)}, nil
		},
	},
	{
		ActionID: BatteryVoltageProfileActionID, Version: 2, ExecutionShape: techfineExecutionShapeCoordinated,
		Name: "设置电池电压参数", Description: "整组写入低电锁机、恒压充电与浮充电压，恒压必须高于浮充",
		Group: "battery", Risk: "high", RiskReason: "会改变电池充放电电压保护点", MaxSteps: 4,
		Params: []ControlParameter{
			{Name: "low_voltage", Type: "number", Required: true, Minimum: floatPtr(10.5), Maximum: floatPtr(50.0)},
			{Name: "charge_voltage", Type: "number", Required: true, Minimum: floatPtr(12.0), Maximum: floatPtr(62.0)},
			{Name: "float_voltage", Type: "number", Required: true, Minimum: floatPtr(12.0), Maximum: floatPtr(62.0)},
		},
		Fields: []SettingField{
			{Param: "low_voltage", Label: "低电锁机电压", ReadbackSensor: "eeprom_low_voltage", Unit: "V", Precision: 1, Hint: "电池电压降至该值时逆变器关机", EnabledWhen: &SettingCondition{ReadbackSensor: "eeprom_battery_type", Equals: "USER"}},
			{Param: "charge_voltage", Label: "恒压充电电压", ReadbackSensor: "eeprom_charge_voltage", Unit: "V", Precision: 1, Hint: "必须高于浮充充电电压", EnabledWhen: &SettingCondition{ReadbackSensor: "eeprom_battery_type", Equals: "USER"}},
			{Param: "float_voltage", Label: "浮充充电电压", ReadbackSensor: "eeprom_float_voltage", Unit: "V", Precision: 1, Hint: "必须低于恒压充电电压", EnabledWhen: &SettingCondition{ReadbackSensor: "eeprom_battery_type", Equals: "USER"}},
		},
	},
	{
		ActionID: "set_bms_control", Name: "设置 BMS 控制", Description: "开启后逆变器按 BMS 上报的电压、电流与 SOC 限制充放电",
		Group: "battery", Risk: "high", RiskReason: "关闭 BMS 控制会改变充放电保护策略", MaxSteps: 2,
		Params: []ControlParameter{{Name: "enabled", Type: "boolean", Required: true}},
		Fields: []SettingField{tfBoolField("enabled", "BMS 控制", "eeprom_bms_control", "关闭后不再按 BMS 上报限制执行")},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			enabled, err := tfParamBool(vals, "enabled")
			if err != nil {
				return nil, err
			}
			if enabled {
				return []string{"BMSC01"}, nil
			}
			return []string{"BMSC00"}, nil
		},
	},
	tfSwitchSetting("set_switch_buzzer", "设置蜂鸣器", "a", "eeprom_buzzer", "按键或状态提示时发出蜂鸣声"),
	tfSwitchSetting("set_switch_overload_bypass", "设置市电过载转旁路", "b", "eeprom_overload_bypass", "市电供电时过载后自动切换到旁路输出"),
	tfSwitchSetting("set_switch_overload_restart", "设置过载后自动重启", "u", "eeprom_overload_restart", "输出过载保护后自动尝试重新启动"),
	tfSwitchSetting("set_switch_overtemp_restart", "设置过温后自动重启", "v", "eeprom_overtemp_restart", "设备过温保护后自动尝试重新启动"),
	tfSwitchSetting("set_switch_backlight", "设置 LCD 背光", "x", "eeprom_lcd_backlight", "设备 LCD 屏幕背光"),
	{
		ActionID: InternalSetBatteryVoltageFieldActionID, Version: 1, ExecutionShape: "bounded_sequence", Internal: true,
		Name: "设置单个电池电压字段（内部）", Description: "内部编排用单字段写入；不面向用户目录或外部 API",
		Group: "battery", Risk: "high", RiskReason: "内部单字段写入会改变电池电压保护点", MaxSteps: 2,
		Params: []ControlParameter{
			{Name: "field", Type: "string", Required: true, Enum: []string{BatteryVoltageFieldLow, BatteryVoltageFieldCharge, BatteryVoltageFieldFloat}},
			{Name: "voltage", Type: "number", Required: true, Minimum: floatPtr(10.5), Maximum: floatPtr(62.0)},
		},
		Encode: func(vals map[string]json.RawMessage) ([]string, error) {
			field, err := tfParamString(vals, "field")
			if err != nil {
				return nil, err
			}
			voltage, err := tfBatteryVoltageInternalValue(field, vals)
			if err != nil {
				return nil, err
			}
			payload, err := tfBatteryVoltageWritePayload(field, voltage)
			if err != nil {
				return nil, err
			}
			return []string{payload}, nil
		},
	},
}

var techfineSettingByID map[string]*techfineSetting

func init() {
	techfineSettingByID = make(map[string]*techfineSetting, len(techfineSettings))
	for i := range techfineSettings {
		s := &techfineSettings[i]
		shape := s.ExecutionShape
		if shape == "" {
			shape = "bounded_sequence"
		}
		if s.ActionID == "" || len(s.Params) == 0 || (len(s.Fields) == 0 && !s.Internal) {
			panic("techfine: incomplete setting registry entry at index " + fmt.Sprint(i))
		}
		if shape == techfineExecutionShapeCoordinated {
			if s.Encode != nil || s.Internal {
				panic("techfine: coordinated setting must not have a fixed Encode or Internal flag: " + s.ActionID)
			}
		} else if s.Encode == nil {
			panic("techfine: bounded setting requires Encode: " + s.ActionID)
		}
		if _, dup := techfineSettingByID[s.ActionID]; dup {
			panic("techfine: duplicate setting action ID " + s.ActionID)
		}
		techfineSettingByID[s.ActionID] = s
	}
}

// techfineSettingActions 把设置表派生为动作目录条目；写动作在取得黄金向量前保持 protocol_unverified。
func techfineSettingActions() []ControlAction {
	out := make([]ControlAction, 0, len(techfineSettings))
	for i := range techfineSettings {
		s := &techfineSettings[i]
		version := s.Version
		if version == 0 {
			version = 1
		}
		shape := s.ExecutionShape
		if shape == "" {
			shape = "bounded_sequence"
		}
		out = append(out, ControlAction{
			ID: s.ActionID, Version: version, Name: s.Name, Description: s.Description,
			Semantics: "set", Exposure: "configuration", Risk: s.Risk, RiskReason: s.RiskReason,
			ExecutionShape: shape, Verification: "readback", AtMostOnce: true, MaxSteps: s.MaxSteps,
			Internal:           s.Internal,
			AvailabilityCode:   s.AvailabilityCode,
			AvailabilityReason: s.AvailabilityReason,
			Parameters:         s.Params,
			Setting:            &SettingSpec{Group: s.Group, ReadAction: "read_eeprom", Fields: s.Fields},
		})
	}
	return out
}

// CompileControlAction 满足参数化动作注册接口；GB3024 设置动作全部使用有界计划，单步编译不可用。
func (d *TechfineInverterDriver) CompileControlAction(actionID string, params json.RawMessage) (CompiledControlStep, error) {
	return CompiledControlStep{}, fmt.Errorf("techfine action %q uses a bounded plan; compile with CompileControlActionPlan", actionID)
}

// CompileControlActionPlan 生成 写帧 + HEEP1 回读 的有界计划。
func (d *TechfineInverterDriver) CompileControlActionPlan(actionID string, params json.RawMessage) (CompiledControlPlan, error) {
	if plan, handled, err := techfineMaintenancePlan(actionID); handled {
		return plan, err
	}
	spec, ok := techfineSettingByID[actionID]
	if !ok {
		return CompiledControlPlan{}, fmt.Errorf("techfine: unknown setting action %q", actionID)
	}
	if spec.ExecutionShape == techfineExecutionShapeCoordinated {
		return CompiledControlPlan{}, fmt.Errorf("techfine %s: coordinated_sequence action has no fixed physical plan", actionID)
	}
	if spec.Encode == nil {
		return CompiledControlPlan{}, fmt.Errorf("techfine %s: setting action has no physical plan source", actionID)
	}
	vals, err := decodeTechfineParams(params)
	if err != nil {
		return CompiledControlPlan{}, err
	}
	payloads, err := spec.Encode(vals)
	if err != nil {
		return CompiledControlPlan{}, fmt.Errorf("techfine %s: %w", actionID, err)
	}
	if spec.Internal && len(payloads) != 1 {
		return CompiledControlPlan{}, fmt.Errorf("techfine %s: internal action must compile to exactly one write payload, got %d", actionID, len(payloads))
	}
	steps := make([]CompiledControlPlanStep, 0, len(payloads)+1)
	for i, payload := range payloads {
		steps = append(steps, CompiledControlPlanStep{
			ID: fmt.Sprintf("write_%d", i+1), Kind: "write", TXData: techfineSettingFrame(payload),
			ReadSize: 0, RXTimeoutMS: 1000, PostTXDelayMS: 100,
		})
	}
	steps = append(steps, CompiledControlPlanStep{
		ID: "readback_eeprom", Kind: "readback", TXData: []byte("HEEP1\r"),
		ReadSize: 0, RXTimeoutMS: 1000, PostTXDelayMS: 100,
	})
	if spec.Internal {
		if len(steps) != 2 || steps[0].Kind != "write" || steps[1].Kind != "readback" {
			return CompiledControlPlan{}, fmt.Errorf("techfine %s: internal action plan must be exactly one write + one readback", actionID)
		}
	}
	return CompiledControlPlan{Steps: steps, AtMostOnce: true}, nil
}

func (d *TechfineInverterDriver) verifyTechfineSetting(actionID string, params json.RawMessage, raw []byte) ([]SensorData, error) {
	if actionID == BatteryVoltageProfileActionID {
		return nil, fmt.Errorf("techfine %s: coordinated_sequence action has no single physical verifier", actionID)
	}
	if actionID == InternalSetBatteryVoltageFieldActionID {
		return d.verifyTechfineInternalVoltageField(params, raw)
	}
	spec, ok := techfineSettingByID[actionID]
	if !ok {
		return nil, fmt.Errorf("techfine: unknown setting action %q", actionID)
	}
	vals, err := decodeTechfineParams(params)
	if err != nil {
		return nil, err
	}
	payloads, err := spec.Encode(vals)
	if err != nil {
		return nil, fmt.Errorf("techfine %s: %w", actionID, err)
	}
	steps, err := decodeBatchPlanEnvelope(raw)
	if err != nil {
		return nil, err
	}
	if len(steps) != len(payloads)+1 {
		return nil, fmt.Errorf("techfine %s: expected %d responses, got %d", actionID, len(payloads)+1, len(steps))
	}
	for i := range payloads {
		if err := techfineExpectSettingACK(steps[i]); err != nil {
			return nil, fmt.Errorf("techfine %s write step %d: %w", actionID, i+1, err)
		}
	}
	fields, err := techfineSplitFields(steps[len(steps)-1])
	if err != nil {
		return nil, fmt.Errorf("techfine %s readback: %w", actionID, err)
	}
	snapshot, err := d.parseHEEP1(fields)
	if err != nil {
		return nil, fmt.Errorf("techfine %s readback: %w", actionID, err)
	}
	byName := make(map[string]SensorData, len(snapshot))
	for _, sensor := range snapshot {
		byName[sensor.Name] = sensor
	}
	for _, field := range spec.Fields {
		paramRaw, ok := vals[field.Param]
		if !ok {
			return nil, fmt.Errorf("techfine %s: missing parameter %q", actionID, field.Param)
		}
		sensor, ok := byName[field.ReadbackSensor]
		if !ok {
			return nil, fmt.Errorf("techfine %s: readback sensor %q missing", actionID, field.ReadbackSensor)
		}
		if err := techfineMatchSettingReadback(field.Param, paramRaw, sensor, field.Precision); err != nil {
			return nil, fmt.Errorf("techfine %s readback %s: %w", actionID, field.Param, err)
		}
	}
	out := make([]SensorData, 0, len(snapshot)+1)
	out = append(out, SensorData{Name: "write_ack", Value: 1, Unit: "ack"})
	out = append(out, snapshot...)
	return out, nil
}

func decodeTechfineParams(params json.RawMessage) (map[string]json.RawMessage, error) {
	if len(params) == 0 {
		params = json.RawMessage("{}")
	}
	var vals map[string]json.RawMessage
	if err := json.Unmarshal(params, &vals); err != nil {
		return nil, fmt.Errorf("decode techfine params: %w", err)
	}
	return vals, nil
}

func tfParamString(vals map[string]json.RawMessage, name string) (string, error) {
	raw, ok := vals[name]
	if !ok {
		return "", fmt.Errorf("missing parameter %q", name)
	}
	var value string
	if err := json.Unmarshal(raw, &value); err != nil {
		return "", fmt.Errorf("parameter %q must be a string", name)
	}
	return value, nil
}

func tfParamFloat(vals map[string]json.RawMessage, name string) (float64, error) {
	raw, ok := vals[name]
	if !ok {
		return 0, fmt.Errorf("missing parameter %q", name)
	}
	var value float64
	if err := json.Unmarshal(raw, &value); err != nil || math.IsNaN(value) || math.IsInf(value, 0) {
		return 0, fmt.Errorf("parameter %q must be numeric", name)
	}
	return value, nil
}

func tfParamBool(vals map[string]json.RawMessage, name string) (bool, error) {
	raw, ok := vals[name]
	if !ok {
		return false, fmt.Errorf("missing parameter %q", name)
	}
	var value bool
	if err := json.Unmarshal(raw, &value); err != nil {
		return false, fmt.Errorf("parameter %q must be a boolean", name)
	}
	return value, nil
}

func tfParamEnum(vals map[string]json.RawMessage, name string, mapping map[string]string) (string, error) {
	value, err := tfParamString(vals, name)
	if err != nil {
		return "", err
	}
	code, ok := mapping[value]
	if !ok {
		return "", fmt.Errorf("parameter %q has unsupported value %q", name, value)
	}
	return code, nil
}

func tfParamInt(vals map[string]json.RawMessage, name string, min, max int) (int, error) {
	value, err := tfParamFloat(vals, name)
	if err != nil {
		return 0, err
	}
	if value != math.Trunc(value) {
		return 0, fmt.Errorf("parameter %q must be an integer", name)
	}
	intValue := int(value)
	if intValue < min || intValue > max {
		return 0, fmt.Errorf("parameter %q out of range", name)
	}
	return intValue, nil
}

func tfParamDecimal(vals map[string]json.RawMessage, name string, min, max float64, precision uint8) (float64, error) {
	value, err := tfParamFloat(vals, name)
	if err != nil {
		return 0, err
	}
	if value < min || value > max {
		return 0, fmt.Errorf("parameter %q out of range", name)
	}
	scale := math.Pow10(int(precision))
	if math.Abs(value*scale-math.Round(value*scale)) > 1e-6 {
		return 0, fmt.Errorf("parameter %q has more than %d decimal places", name, precision)
	}
	return value, nil
}

func techfineExpectSettingACK(raw []byte) error {
	text := strings.TrimSpace(strings.Trim(string(raw), "\x00\r\n "))
	if text == "" {
		return fmt.Errorf("empty response, want ACK")
	}
	upper := strings.ToUpper(text)
	if strings.Contains(upper, "NAK") {
		return fmt.Errorf("device returned NAK (%q)", text)
	}
	if strings.HasPrefix(upper, "ACK") || strings.HasPrefix(upper, "(ACK") {
		return nil
	}
	return fmt.Errorf("unexpected response %q, want ACK", text)
}

func techfineMatchSettingReadback(param string, raw json.RawMessage, sensor SensorData, precision uint8) error {
	var boolValue bool
	if err := json.Unmarshal(raw, &boolValue); err == nil {
		want := 0.0
		if boolValue {
			want = 1
		}
		if math.Abs(sensor.Value-want) > 1e-9 {
			return fmt.Errorf("got %.3f want %.3f", sensor.Value, want)
		}
		return nil
	}
	var stringValue string
	if err := json.Unmarshal(raw, &stringValue); err == nil {
		if sensor.StringValue != "" {
			if stringValue != sensor.StringValue {
				return fmt.Errorf("got %q want %q", sensor.StringValue, stringValue)
			}
			return nil
		}
		parsed, err := strconv.ParseFloat(strings.TrimSpace(stringValue), 64)
		if err != nil {
			return fmt.Errorf("cannot compare %q with numeric readback %.3f", stringValue, sensor.Value)
		}
		return techfineCompareReadbackNumbers(param, parsed, sensor.Value, precision)
	}
	var numberValue float64
	if err := json.Unmarshal(raw, &numberValue); err != nil {
		return fmt.Errorf("unsupported parameter value")
	}
	return techfineCompareReadbackNumbers(param, numberValue, sensor.Value, precision)
}

func techfineCompareReadbackNumbers(param string, want, got float64, precision uint8) error {
	tolerance := 1e-6
	if precision > 0 {
		tolerance = 0.5*math.Pow10(-int(precision)) + 1e-9
	}
	if math.Abs(want-got) > tolerance {
		return fmt.Errorf("got %.4f want %.4f", got, want)
	}
	return nil
}
