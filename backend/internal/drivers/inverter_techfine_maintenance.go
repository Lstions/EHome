package drivers

import (
	"fmt"
	"strings"
	"time"
)

// GB3024 维护动作：SON 开机、PF 复位、清除发电量、同步设备时钟。
// 这些动作没有参数；有界计划由 CompileControlActionPlan 按动作 ID 生成。

func techfineMaintenanceActions() []ControlAction {
	return []ControlAction{
		{
			ID: "power_on", Version: 1, Name: "解除远程关机 / 开机", Description: "发送 SON，让逆变器退出远程关机并进入市电模式或电池模式",
			Semantics: "set", Exposure: "configuration", Risk: "high", RiskReason: "会改变逆变器当前运行状态",
			ExecutionShape: "bounded_sequence", Verification: "readback", AtMostOnce: true, MaxSteps: 2,
			Setting: &SettingSpec{Group: "maintenance", Fields: []SettingField{}},
		},
		{
			ID: "reset_system", Version: 1, Name: "系统复位", Description: "发送 PF，逆变器复位并重新启动，复位期间短暂离线",
			Semantics: "reset", Exposure: "configuration", Risk: "critical", RiskReason: "复位会中断当前输出",
			ExecutionShape: "single", Verification: "ack", AtMostOnce: true, MaxSteps: 1,
			// 单步 ACK 不足以证明复位已发生（设计 3.3 要求按观察类校验：设备
			// 离线再上线后读 HSTS/HGEN）。当前命令引擎没有观察类校验，所以该
			// 动作保持“已知但暂不可用”，并给出可读原因，而不是等执行时才拒绝。
			AvailabilityCode:   "observation_pending",
			AvailabilityReason: "系统复位需要设备重启后重新上线的观察类校验，当前命令引擎尚未支持",
			TXData:             techfineSettingFrame("PF"), ReadSize: 256, RXTimeoutMS: 1000,
			Setting: &SettingSpec{Group: "maintenance", Fields: []SettingField{}},
		},
		{
			ID: "clear_energy", Version: 1, Name: "清除发电量", Description: "发送清除发电量指令，日、月、年与累计发电量清零且不可恢复",
			Semantics: "reset", Exposure: "configuration", Risk: "critical", RiskReason: "清除后发电量数据不可恢复",
			ExecutionShape: "bounded_sequence", Verification: "readback", AtMostOnce: true, MaxSteps: 2,
			Setting: &SettingSpec{Group: "maintenance", Fields: []SettingField{}},
		},
		{
			ID: "sync_clock", Version: 1, Name: "同步设备时钟", Description: "将设备时钟设置为服务器当前时间，用于发电量按日/月/年统计",
			Semantics: "set", Exposure: "configuration", Risk: "high", RiskReason: "会改变设备系统时间",
			ExecutionShape: "bounded_sequence", Verification: "readback", AtMostOnce: true, MaxSteps: 2,
			Setting: &SettingSpec{Group: "maintenance", Fields: []SettingField{}},
		},
	}
}

// techfineMaintenancePlan 生成维护动作的有界计划；handled=false 表示不是维护动作。
func techfineMaintenancePlan(actionID string) (CompiledControlPlan, bool, error) {
	switch actionID {
	case "power_on":
		return CompiledControlPlan{AtMostOnce: true, Steps: []CompiledControlPlanStep{
			{ID: "write_on", Kind: "write", TXData: []byte("SON\r"), ReadSize: 256, RXTimeoutMS: 1000, PostTXDelayMS: 500},
			{ID: "readback_status", Kind: "readback", TXData: []byte("HSTS\r"), ReadSize: 256, RXTimeoutMS: 1000, PostTXDelayMS: 100},
		}}, true, nil
	case "clear_energy":
		return CompiledControlPlan{AtMostOnce: true, Steps: []CompiledControlPlanStep{
			{ID: "clear_energy", Kind: "write", TXData: techfineSettingFrame("^S???CLE"), ReadSize: 256, RXTimeoutMS: 1000, PostTXDelayMS: 300},
			{ID: "readback_energy", Kind: "readback", TXData: []byte("HGEN\r"), ReadSize: 256, RXTimeoutMS: 1000, PostTXDelayMS: 100},
		}}, true, nil
	case "sync_clock":
		payload := "^S???DAT" + time.Now().Format("060102150405")
		return CompiledControlPlan{AtMostOnce: true, Steps: []CompiledControlPlanStep{
			{ID: "write_clock", Kind: "write", TXData: techfineSettingFrame(payload), ReadSize: 256, RXTimeoutMS: 1000, PostTXDelayMS: 200},
			{ID: "readback_energy", Kind: "readback", TXData: []byte("HGEN\r"), ReadSize: 256, RXTimeoutMS: 1000, PostTXDelayMS: 100},
		}}, true, nil
	default:
		return CompiledControlPlan{}, false, nil
	}
}

func techfineExpectMaintenanceAck(raw []byte) error {
	text := strings.TrimSpace(strings.Trim(string(raw), "\x00\r\n "))
	if text == "" {
		return fmt.Errorf("empty response, want ACK")
	}
	upper := strings.ToUpper(text)
	if strings.Contains(upper, "NAK") {
		return fmt.Errorf("device returned NAK (%q)", text)
	}
	if strings.HasPrefix(upper, "ACK") || strings.HasPrefix(upper, "(ACK") || strings.HasPrefix(text, "^1") {
		return nil
	}
	return fmt.Errorf("unexpected maintenance response %q, want ACK", text)
}

// verifyTechfineMaintenance 校验维护动作回执；handled=false 表示不是维护动作。
func (d *TechfineInverterDriver) verifyTechfineMaintenance(actionID string, raw []byte) ([]SensorData, bool, error) {
	switch actionID {
	case "reset_system":
		if err := techfineExpectSettingACK(raw); err != nil {
			return nil, true, fmt.Errorf("techfine %s: %w", actionID, err)
		}
		return []SensorData{{Name: "write_ack", Value: 1, Unit: "ack"}}, true, nil
	case "power_on", "clear_energy", "sync_clock":
		steps, err := decodeBatchPlanEnvelope(raw)
		if err != nil {
			return nil, true, err
		}
		if len(steps) != 2 {
			return nil, true, fmt.Errorf("techfine %s: expected 2 responses, got %d", actionID, len(steps))
		}
		if err := techfineExpectMaintenanceAck(steps[0]); err != nil {
			return nil, true, fmt.Errorf("techfine %s write: %w", actionID, err)
		}
		fields, err := techfineSplitFields(steps[1])
		if err != nil {
			return nil, true, fmt.Errorf("techfine %s readback: %w", actionID, err)
		}
		switch actionID {
		case "power_on":
			status, err := d.parseHSTS(fields)
			if err != nil {
				return nil, true, fmt.Errorf("techfine %s readback: %w", actionID, err)
			}
			for _, sensor := range status {
				if sensor.Name == "work_mode" && (sensor.Value == 4 || sensor.Value == 5 || sensor.Value == 6) {
					return nil, true, fmt.Errorf("techfine %s readback: inverter did not leave shutdown/fault mode (work_mode=%.0f)", actionID, sensor.Value)
				}
			}
			return append([]SensorData{{Name: "write_ack", Value: 1, Unit: "ack"}}, status...), true, nil
		case "clear_energy":
			energy, err := d.parseHGEN(fields)
			if err != nil {
				return nil, true, fmt.Errorf("techfine %s readback: %w", actionID, err)
			}
			for _, sensor := range energy {
				if sensor.Value > 0.05 {
					return nil, true, fmt.Errorf("techfine %s readback: %s=%.3f kWh not cleared", actionID, sensor.Name, sensor.Value)
				}
			}
			return append([]SensorData{{Name: "write_ack", Value: 1, Unit: "ack"}}, energy...), true, nil
		case "sync_clock":
			energy, err := d.parseHGEN(fields)
			if err != nil {
				return nil, true, fmt.Errorf("techfine %s readback: %w", actionID, err)
			}
			if len(fields) < 2 {
				return nil, true, fmt.Errorf("techfine %s readback: HGEN missing date/time", actionID)
			}
			// HGEN 的日期是 6 位 YYMMDD（生产样本 261020），时间 HH:MM。
			got, err := time.ParseInLocation("060102 15:04", fields[0]+" "+fields[1], time.Local)
			if err != nil {
				return nil, true, fmt.Errorf("techfine %s readback: device clock %q %q is unreadable", actionID, fields[0], fields[1])
			}
			if diff := time.Since(got); diff > 5*time.Minute || diff < -5*time.Minute {
				return nil, true, fmt.Errorf("techfine %s readback: device clock %s is more than 5 minutes from server time", actionID, got.Format("2006-01-02 15:04"))
			}
			return append([]SensorData{{Name: "write_ack", Value: 1, Unit: "ack"}}, energy...), true, nil
		}
	}
	return nil, false, nil
}
