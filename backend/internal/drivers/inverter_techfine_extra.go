package drivers

import (
	"fmt"
	"strings"
)

// ============================================================================
// 新增 H 系列只读命令解析器：QPRTL / HIMSG2 / HEEP2 / HBMS2
// ============================================================================
//
// 字段表来源：analysis/GB3024_全量只读协议参考.md（实测抓包 + 厂商 GB 工具）。
// 所有解析器都做形状自证（techfineLooksLikeXXX），即使上游把命令上下文给错，
// 错配帧也必须报错而不是按位置产出"看起来合理"的假数据。

// ----------------------------------------------------------------------------
// QPRTL — 协议/机型标识（单字段）
// ----------------------------------------------------------------------------
// 实测应答：(HPVINV02
// 输出 protocol_type 字符串（Value 保持旧 ParseData 单字段行为的 1，StringValue 存原始标识）。
func (d *TechfineInverterDriver) parseQPRTL(fields []string) ([]SensorData, error) {
	if len(fields) != 1 {
		return nil, fmt.Errorf("techfine QPRTL: need exactly 1 field, got %d — 该帧不是协议标识应答", len(fields))
	}
	protocol := strings.TrimSpace(fields[0])
	if protocol == "" {
		return nil, fmt.Errorf("techfine QPRTL: empty protocol type")
	}
	if !isTechfineQPRTLCode(protocol) {
		return nil, fmt.Errorf("techfine QPRTL: protocol type is not a printable model code (len=%d) — 拒绝把带二进制数据的 PI30 单字段应答误当 QPRTL", len(protocol))
	}
	machine := TechfineMachineTypeFromQPRTL(protocol)
	return []SensorData{
		{Name: "protocol_type", Value: 1, StringValue: protocol, Unit: ""},
		{Name: "machine_type", Value: float64(machine), StringValue: machine.String(), Unit: ""},
	}, nil
}

// ----------------------------------------------------------------------------
// HIMSG2 — 额定/能力信息（实测 5 字段）
// ----------------------------------------------------------------------------
// 样本：(06200 07500 06200 06200 000000000000000000000000
//
//	[0] 额定逆变器功率 W
//	[1] 额定 MPPT/PV 功率 W
//	[2] AC 功率能力 W（可能随模式变化）
//	[3] 第四功率值 W（含义待确认）
//	[4] 尾部保留串（全 0）
func techfineLooksLikeHIMSG2(f []string) bool {
	if len(f) != 5 {
		return false
	}
	for i := 0; i < 4; i++ {
		if !isAllDigits(f[i]) {
			return false
		}
	}
	// 第 5 字段是尾部保留串（实测 24 个 0）；要求足够长且为数字，
	// 以区别于其它 5 字段短帧。
	return len(f[4]) >= 8 && isAllDigits(f[4])
}

func (d *TechfineInverterDriver) parseHIMSG2(fields []string) ([]SensorData, error) {
	if !techfineLooksLikeHIMSG2(fields) {
		return nil, fmt.Errorf("techfine HIMSG2: frame does not match the power-info shape (%d fields: %v) — 该帧不是额定/能力应答，拒绝按 HIMSG2 位置解读",
			len(fields), fields)
	}
	var vals [4]float64
	names := [4]string{"rated_inverter_power", "rated_mppt_power", "ac_power_capability", "fourth_power_value"}
	for i := 0; i < 4; i++ {
		v, err := parseRequiredFloat(fields, i, "HIMSG2 "+names[i])
		if err != nil {
			return nil, err
		}
		if err := checkRange(v, 0, maxPower, names[i]); err != nil {
			return nil, err
		}
		vals[i] = v
	}
	return []SensorData{
		{Name: "rated_inverter_power", Value: vals[0], Unit: "W"},
		{Name: "rated_mppt_power", Value: vals[1], Unit: "W"},
		{Name: "ac_power_capability", Value: vals[2], Unit: "W"},
		{Name: "fourth_power_value", Value: vals[3], Unit: "W"},
	}, nil
}

// ----------------------------------------------------------------------------
// HEEP2 — 第二组配置（实测 15 字段；厂商格式 17 字段）
// ----------------------------------------------------------------------------
// 本机样本：(0 044.4 020 063.0 049.0 053.0 0 058.4 060 120 030 0000 0000 00 000000000000000
//
//	[0]  双输出模式（并机模式）0 关 / 1 开
//	[1]  并机模式关闭电压（第二输出关闭电压）V
//	[2]  并机模式关闭 SOC %
//	[3]  电池低电告警电压 V（厂商字段名；对 48V 系统偏高，语义待确认，原样保留）
//	[4]  返回市电模式电压（充电恢复电压）V
//	[5]  返回电池模式电压（回切电压）V
//	[6]  电池均衡模式
//	[7]  电池均衡电压 V
//	[8]  电池均衡时间
//	[9]  电池均衡超时值
//	[10] 电池均衡间隔（天）
//	[11] AC 充电时间窗原始串
//	[12] AC 输出时间窗原始串
//	[13] 恢复第二输出延时（分钟）
//	[14] 本机为 15 位全 0 保留串（厂商格式中同位置字段；忽略）
//	[15] 厂商格式独有：恢复第二输出电池电压（17 字段帧才存在，缺失不伪造）
//	[16] 厂商格式独有：恢复容量百分比/放电时间（SSnnn；缺失不伪造）
func techfineLooksLikeHEEP2(f []string) bool {
	if len(f) < 15 {
		return false
	}
	if !isAllDigits(f[0]) || len(f[0]) > 1 {
		return false
	}
	for _, idx := range []int{1, 3, 4, 5, 7} {
		if !strings.Contains(f[idx], ".") || !isNumericField(f[idx]) {
			return false
		}
	}
	for _, idx := range []int{2, 6, 8, 9, 10, 11, 12, 13} {
		if !isAllDigits(f[idx]) {
			return false
		}
	}
	return true
}

func (d *TechfineInverterDriver) parseHEEP2(fields []string) ([]SensorData, error) {
	if !techfineLooksLikeHEEP2(fields) {
		return nil, fmt.Errorf("techfine HEEP2: frame does not match the second-EEPROM shape (%d fields: %v) — 该帧不是 HEEP2 应答（需要 >=15 字段），拒绝按 HEEP2 位置解读",
			len(fields), fields)
	}

	dualOutputMode, err := techfineHEEP2BoolField(fields, 0, "eeprom2_dual_output_mode")
	if err != nil {
		return nil, err
	}
	secondOffVoltage, err := parseRequiredFloat(fields, 1, "eeprom2_second_output_off_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(secondOffVoltage, 0, 1000, "eeprom2_second_output_off_voltage"); err != nil {
		return nil, err
	}
	secondOffSOC, err := parseRequiredFloat(fields, 2, "eeprom2_second_output_off_soc")
	if err != nil {
		return nil, err
	}
	if err := checkRange(secondOffSOC, 0, 100, "eeprom2_second_output_off_soc"); err != nil {
		return nil, err
	}
	lowAlarmVoltage, err := parseRequiredFloat(fields, 3, "eeprom2_battery_low_alarm_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(lowAlarmVoltage, 0, 1000, "eeprom2_battery_low_alarm_voltage"); err != nil {
		return nil, err
	}
	mainsReturnVoltage, err := parseRequiredFloat(fields, 4, "eeprom2_mains_return_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(mainsReturnVoltage, 0, 1000, "eeprom2_mains_return_voltage"); err != nil {
		return nil, err
	}
	batteryReturnVoltage, err := parseRequiredFloat(fields, 5, "eeprom2_battery_return_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(batteryReturnVoltage, 0, 1000, "eeprom2_battery_return_voltage"); err != nil {
		return nil, err
	}
	balanceMode, err := parseRequiredFloat(fields, 6, "eeprom2_balance_mode")
	if err != nil {
		return nil, err
	}
	if err := checkRange(balanceMode, 0, 100, "eeprom2_balance_mode"); err != nil {
		return nil, err
	}
	balanceVoltage, err := parseRequiredFloat(fields, 7, "eeprom2_balance_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(balanceVoltage, 0, 1000, "eeprom2_balance_voltage"); err != nil {
		return nil, err
	}
	balanceTime, err := parseRequiredFloat(fields, 8, "eeprom2_balance_time")
	if err != nil {
		return nil, err
	}
	if err := checkRange(balanceTime, 0, 100000, "eeprom2_balance_time"); err != nil {
		return nil, err
	}
	balanceTimeout, err := parseRequiredFloat(fields, 9, "eeprom2_balance_timeout")
	if err != nil {
		return nil, err
	}
	if err := checkRange(balanceTimeout, 0, 100000, "eeprom2_balance_timeout"); err != nil {
		return nil, err
	}
	balanceInterval, err := parseRequiredFloat(fields, 10, "eeprom2_balance_interval_days")
	if err != nil {
		return nil, err
	}
	if err := checkRange(balanceInterval, 0, 3650, "eeprom2_balance_interval_days"); err != nil {
		return nil, err
	}
	secondOutputDelay, err := parseRequiredFloat(fields, 13, "eeprom2_second_output_delay")
	if err != nil {
		return nil, err
	}
	if err := checkRange(secondOutputDelay, 0, 100000, "eeprom2_second_output_delay"); err != nil {
		return nil, err
	}

	out := []SensorData{
		{Name: "eeprom2_dual_output_mode", Value: dualOutputMode},
		{Name: "eeprom2_second_output_off_voltage", Value: secondOffVoltage, Unit: "V"},
		{Name: "eeprom2_second_output_off_soc", Value: secondOffSOC, Unit: "%"},
		{Name: "eeprom2_battery_low_alarm_voltage", Value: lowAlarmVoltage, Unit: "V"},
		{Name: "eeprom2_mains_return_voltage", Value: mainsReturnVoltage, Unit: "V"},
		{Name: "eeprom2_battery_return_voltage", Value: batteryReturnVoltage, Unit: "V"},
		{Name: "eeprom2_balance_mode", Value: balanceMode},
		{Name: "eeprom2_balance_voltage", Value: balanceVoltage, Unit: "V"},
		{Name: "eeprom2_balance_time", Value: balanceTime},
		{Name: "eeprom2_balance_timeout", Value: balanceTimeout},
		{Name: "eeprom2_balance_interval_days", Value: balanceInterval, Unit: "天"},
		{Name: "eeprom2_charge_window", Value: 0, StringValue: fields[11]},
		{Name: "eeprom2_output_window", Value: 0, StringValue: fields[12]},
		{Name: "eeprom2_second_output_delay", Value: secondOutputDelay, Unit: "min"},
	}

	// 厂商 17 字段格式：仅当字段真实存在时才产出，缺失不伪造默认值。
	if len(fields) >= 16 {
		recoveryVoltage, err := parseRequiredFloat(fields, 15, "eeprom2_second_output_recovery_voltage")
		if err != nil {
			return nil, err
		}
		if err := checkRange(recoveryVoltage, 0, 1000, "eeprom2_second_output_recovery_voltage"); err != nil {
			return nil, err
		}
		out = append(out, SensorData{Name: "eeprom2_second_output_recovery_voltage", Value: recoveryVoltage, Unit: "V"})
	}
	if len(fields) >= 17 {
		raw := strings.TrimSpace(fields[16])
		if raw == "" {
			return nil, fmt.Errorf("techfine HEEP2: recovery SS field is empty")
		}
		out = append(out, SensorData{Name: "eeprom2_second_output_recovery_ss", Value: 0, StringValue: raw})
	}
	return out, nil
}

// techfineHEEP2BoolField 校验 HEEP2 的 0/1 标志字段（错误信息用 HEEP2 前缀，避免误标成 HEEP1）。
func techfineHEEP2BoolField(fields []string, idx int, what string) (float64, error) {
	value, err := parseRequiredFloat(fields, idx, what)
	if err != nil {
		return 0, err
	}
	if value != 0 && value != 1 {
		return 0, fmt.Errorf("techfine HEEP2: %s=%q must be 0 or 1", what, safeField(fields, idx))
	}
	return value, nil
}

// ----------------------------------------------------------------------------
// HBMS2 — BMS 容量/单体极值（本机 3 字段；厂商参考格式 >=7 字段）
// ----------------------------------------------------------------------------
// 本机样本：(0000.0 0000.0 00000000000000000000000000000000000000000000
//
//	[0] 剩余容量 Ah
//	[1] 标称容量 Ah
//	[2] 显示模式（本机 BMS 未提供时是长全零串，按数字解析为 0）
//	[3] 最高单体电压 mV
//	[4] 最高电压单体位置
//	[5] 最低单体电压 mV
//	[6] 最低电压单体位置
//	[7+] 尾部原始数据（忽略）
//
// 本机 3 字段模式只产出 3 个字段；>=7 字段格式才额外产出 3..6，缺失不伪造。
func techfineLooksLikeHBMS2(f []string) bool {
	if len(f) == 3 {
		return strings.Contains(f[0], ".") && strings.Contains(f[1], ".") &&
			isNumericField(f[0]) && isNumericField(f[1]) &&
			isAllDigits(f[2]) && len(f[2]) >= 8
	}
	if len(f) < 7 {
		return false
	}
	if !strings.Contains(f[0], ".") || !strings.Contains(f[1], ".") ||
		!isNumericField(f[0]) || !isNumericField(f[1]) {
		return false
	}
	// 字段 2 显示模式是短数字（<=3 位）；字段 3/5 是 mV 单体电压（4+ 位）；
	// 字段 4/6 是单体位置。该判据同时把 HOP（f[2] 是 5 位功率）排除在外。
	return isAllDigits(f[2]) && len(f[2]) <= 3 &&
		isAllDigits(f[3]) && len(f[3]) >= 4 &&
		isAllDigits(f[4]) &&
		isAllDigits(f[5]) && len(f[5]) >= 4 &&
		isAllDigits(f[6])
}

func (d *TechfineInverterDriver) parseHBMS2(fields []string) ([]SensorData, error) {
	if !techfineLooksLikeHBMS2(fields) {
		return nil, fmt.Errorf("techfine HBMS2: frame does not match the BMS capacity shape (%d fields: %v) — 需要恰好 3 字段（本机 BMS 未提供）或 >=7 字段的厂商格式，拒绝按 HBMS2 位置解读",
			len(fields), fields)
	}
	remaining, err := parseRequiredFloat(fields, 0, "bms2_remaining_capacity")
	if err != nil {
		return nil, err
	}
	if err := checkRange(remaining, 0, 10000, "bms2_remaining_capacity"); err != nil {
		return nil, err
	}
	nominal, err := parseRequiredFloat(fields, 1, "bms2_nominal_capacity")
	if err != nil {
		return nil, err
	}
	if err := checkRange(nominal, 0, 10000, "bms2_nominal_capacity"); err != nil {
		return nil, err
	}
	displayMode, err := parseRequiredFloat(fields, 2, "bms2_display_mode")
	if err != nil {
		return nil, err
	}
	if err := checkRange(displayMode, 0, 100, "bms2_display_mode"); err != nil {
		return nil, err
	}
	out := []SensorData{
		{Name: "bms2_remaining_capacity", Value: remaining, Unit: "Ah"},
		{Name: "bms2_nominal_capacity", Value: nominal, Unit: "Ah"},
		{Name: "bms2_display_mode", Value: displayMode},
	}
	if len(fields) == 3 {
		return out, nil
	}
	maxCellVoltage, err := parseRequiredFloat(fields, 3, "bms2_max_cell_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(maxCellVoltage, 0, 10000, "bms2_max_cell_voltage"); err != nil {
		return nil, err
	}
	maxCellPosition, err := parseRequiredFloat(fields, 4, "bms2_max_cell_position")
	if err != nil {
		return nil, err
	}
	if err := checkRange(maxCellPosition, 0, 1000, "bms2_max_cell_position"); err != nil {
		return nil, err
	}
	minCellVoltage, err := parseRequiredFloat(fields, 5, "bms2_min_cell_voltage")
	if err != nil {
		return nil, err
	}
	if err := checkRange(minCellVoltage, 0, 10000, "bms2_min_cell_voltage"); err != nil {
		return nil, err
	}
	minCellPosition, err := parseRequiredFloat(fields, 6, "bms2_min_cell_position")
	if err != nil {
		return nil, err
	}
	if err := checkRange(minCellPosition, 0, 1000, "bms2_min_cell_position"); err != nil {
		return nil, err
	}
	out = append(out,
		SensorData{Name: "bms2_max_cell_voltage", Value: maxCellVoltage, Unit: "mV"},
		SensorData{Name: "bms2_max_cell_position", Value: maxCellPosition, Unit: "节"},
		SensorData{Name: "bms2_min_cell_voltage", Value: minCellVoltage, Unit: "mV"},
		SensorData{Name: "bms2_min_cell_position", Value: minCellPosition, Unit: "节"},
	)
	return out, nil
}
