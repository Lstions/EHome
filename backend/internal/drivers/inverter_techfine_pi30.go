package drivers

// ============================================================================
// Techfine PI30 只读协议支持（带 CRC16/XMODEM 的 ASCII 查询）
// ============================================================================
//
// 本文件是自包含的 PI30 只读支持：帧构造、CRC 校验、命令表、解析器、动作/模板/
// 传感器定义。共享文件（inverter_techfine.go / registry.go / settings.go / crc.go）
// 由 Lead 集成，本文件不改动它们。
//
// ## 帧格式（2027-01-02 真机抓包逐帧验证）
//
//   查询帧：ASCII 命令字面量（无 '('） + 2 字节 CRC + 0x0D
//   应答帧：'(' + ASCII 负载 + 2 字节 CRC + 0x0D
//
//   CRC：CRC-16/XMODEM（poly=0x1021, init=0x0000, 不反转, xorout=0），高字节在前、
//   低字节在后。**字节安全调整**：CRC 的高字节或低字节若为 0x28 / 0x0D / 0x0A，
//   则该字节 +1 后再上线（避免与 '('、CR、LF 混淆）。发送和接收两侧都按此规则。
//   证据：QGMN 抓包 tx_hex = 51474d4e49290d，crc16("QGMN")=0x4928，低字节 0x28 被
//   调整为 0x29；全部 14 条本机可应答命令的应答帧 CRC 均已按「调整后 CRC」验证通过。
//
// 注意：现有 techfineSettingFrame 使用未做字节安全调整的 CRC，本文件自带的
// techfinePi30WireCRC / TechfinePi30Frame 才是 PI30 正确逻辑；未修改现有函数。
//
// ## 本机支持的命令（全部只读，均已抓包验证应答 CRC）
//
//   QPI -> 协议标识 "(PI30"                 QMN -> 机型 "(VMII-6200"
//   QID -> 设备 ID（14 位数字）              QSID -> 扩展序列号（22 位数字）
//   QVFW -> 主固件 "(VERFW:00030.02"         QVFW2 -> 第二固件 "(VERFW2:00000.00"
//   QMOD -> 工作模式 "(B"                    QPIWS -> 32 位告警位串
//   QPIGS -> 实时状态 21 字段                QPIRI -> 额定/设置 25 字段
//   QFLAG -> 能力标志字母集合                QBEQI -> 电池均衡/充电参数
//   QMCHGCR -> 允许的最大充电电流列表        QMUCHGCR -> 允许的市电充电电流列表
//
// 本机超时（不支持）的命令**不加入**本表：QGMN、QVFW3、QPIGS2、QDI、QOPPT、QCHPT、QT。
//
// ## 隐私
//  QID / QSID 属于设备身份信息，统一以 StringValue 保存；解析错误信息只报告长度/格式，
//  不回显原始序列号。测试中 QID/QSID 一律使用等长全零脱敏帧，不写真实序列。
//
// ## 字段表
//
// ### QPIGS（21 字段，零基下标）—— 样本：
//   (226.4 49.9 219.8 49.9 0263 0152 004 387 51.30 002 071 0042 01.4 229.2 00.00
//    00000 01010110 00 00 00340 010
//   0  pi30_grid_voltage                    V    市电电压                 226.4
//   1  pi30_grid_frequency                  Hz   市电频率                 49.9
//   2  pi30_output_voltage                  V    输出电压                 219.8
//   3  pi30_output_frequency                Hz   输出频率                 49.9
//   4  pi30_output_apparent_power           VA   输出视在功率             263
//   5  pi30_output_active_power             W    输出有功功率             152
//   6  pi30_output_load_percent             %    输出负载率               4
//   7  pi30_bus_voltage                     V    母线电压                 387
//   8  pi30_battery_voltage                 V    电池电压                 51.30
//   9  pi30_battery_charge_current          A    电池充电电流             2
//   10 pi30_battery_capacity                %    电池容量                 71
//   11 pi30_inverter_temp                    °C   逆变器散热器温度         42
//   12 pi30_pv_input_current                A    PV 输入电流              1.4
//   13 pi30_pv_input_voltage                V    PV 输入电压              229.2
//   14 pi30_scc_battery_voltage             V    SCC 电池电压             0.00
//   15 pi30_battery_discharge_current       A    电池放电电流             0
//   16 pi30_device_status_bits_raw          -    设备状态位串 1（8 位）   01010110
//   17 pi30_battery_voltage_offset_fans_on  V    风扇启动电池电压偏移     00
//   18 pi30_eeprom_version                  -    EEPROM 版本              00
//   19 pi30_pv_input_power                  W    PV 输入功率              340
//   20 pi30_device_status_bits2_raw         -    设备状态位串 2（3 位）   010
//
// ### QPIRI（25 字段，零基下标）—— 样本：
//   (220.0 28.1 220.0 50.0 28.1 6200 6200 48.0 49.0 44.0 56.0 55.0 2 02 060 1 1
//    2 9 01 0 0 53.0 1 1
//   0  pi30_ac_input_voltage_rating              V    市电输入额定电压       220.0
//   1  pi30_ac_input_current_rating              A    市电输入额定电流       28.1
//   2  pi30_ac_output_voltage_rating             V    输出额定电压           220.0
//   3  pi30_ac_output_frequency_rating           Hz   输出额定频率           50.0
//   4  pi30_ac_output_current_rating             A    输出额定电流           28.1
//   5  pi30_ac_output_apparent_power_rating      VA   输出额定视在功率       6200
//   6  pi30_ac_output_active_power_rating        W    输出额定有功功率       6200
//   7  pi30_battery_rated_voltage                V    电池额定电压           48.0
//   8  pi30_battery_recharge_voltage             V    电池回充电压           49.0
//   9  pi30_battery_under_voltage                V    电池欠压点             44.0
//   10 pi30_battery_bulk_voltage                 V    电池强充/恒压电压      56.0
//   11 pi30_battery_float_voltage                V    电池浮充电压           55.0
//   12 pi30_battery_type                         -    电池类型 2=USER        2 ("USER")
//   13 pi30_max_ac_charging_current              A    市电最大充电电流       02
//   14 pi30_max_charging_current                 A    最大总充电电流         060
//   15 pi30_input_voltage_range                  -    市电输入范围 1=UPS     1 ("UPS")
//   16 pi30_output_source_priority_code          -    输出源优先码（0 市电/1 光伏/2 SBU） 1
//   17 pi30_charger_source_priority_code         -    充电源优先码（0 市电/1 光伏/2 光伏+市电/3 仅光伏） 2
//   18 pi30_parallel_max_units                   -    最大并联台数           9
//   19 pi30_machine_type_code                    -    机型码                 01
//   20 pi30_topology_code                        -    拓扑码                 0
//   21 pi30_output_mode_code                     -    输出模式码             0
//   22 pi30_battery_redischarge_voltage          V    电池回切电压           53.0
//   23 pi30_pv_ok_condition_for_parallel_code    -    并机 PV 条件码         1
//   24 pi30_pv_power_balance_code                -    PV 功率平衡码          1
//   说明：电池类型 0=AGM / 1=FLD / 2=USER；输入范围 0=APL / 1=UPS（StringValue 同步给出）。
//   16/17 仅输出数值码（标准 PI30 语义，避免与 H 系列的 UTI/SUB/SBU、CUT/CSO/SNU/OSO
//   标签混用而误导）；19 机型码为厂商码，未做语义映射。
//
// ### QMOD（1 字段）：P=上电 0, S=待机 1, L=市电 2, B=电池 3, F=故障 4, D=关机 5, X=测试 6
//   输出 pi30_work_mode：Value=数值码，StringValue=字母（样本 "(B" -> 3 / "B"）。
//
// ### QPIWS（1 字段，32 位 0/1 串）：
//   pi30_alarm_bits_raw（StringValue 原串）、pi30_alarm_active（任一 1）、
//   pi30_alarm_active_count（1 的个数）、pi30_alarm_bitmask（按原串二进制解析，首字符为最高位）。
//   未在代码中臆造 32 个告警位的具体含义，保留原串供上层映射。
//
// ### QFLAG（1 字段，形如 "E<启用字母>D<禁用字母>"，样本 "EabuvyDjkxz"）：
//   pi30_flag_enabled_raw / pi30_flag_disabled_raw 保留原字母串；已知字母布尔位：
//   a=pi30_flag_buzzer, b=pi30_flag_overload_bypass, d=pi30_flag_solar_feed_to_grid,
//   j=pi30_flag_power_saving, k=pi30_flag_lcd_reset_to_default, l=pi30_flag_data_log_popup,
//   u=pi30_flag_overload_restart, v=pi30_flag_overtemp_restart, x=pi30_flag_lcd_backlight,
//   y=pi30_flag_primary_source_interrupt_alarm, z=pi30_flag_record_fault_code。
//   仅输出应答中出现的已知字母（1=启用 / 0=禁用）；未出现的不伪造为 0。
//
// ### QBEQI（10 字段，样本 "0 060 030 060 030 58.40 000 120 0 0000"）：
//   0 pi30_beqi_enabled（0/1）          1 pi30_beqi_duration_min（min，060）
//   2 pi30_beqi_period_days（d，030）    3 pi30_beqi_max_current（A，060）
//   4 保留（3 位数字，只校验形状不输出） 5 pi30_beqi_voltage（V，58.40）
//   6 保留（3 位数字，只校验形状不输出） 7 pi30_beqi_timeout_min（min，120）
//   8 pi30_beqi_active（0/1）            9 pi30_beqi_elapsed_h（h，0000）
//   语义取自参考实现（ha-eybond-local parse_qbeqi_sample），本机未逐项验证；
//   按参考实现的严格形状（[01] 3位×3 3位 dd.dd 3位 3位 [01] 4位）校验，避免错帧。
//
// ### QMCHGCR（样本 8 个三位数电流："010 020 030 040 050 060 070 080"）/
// ### QMUCHGCR（样本 7 个："002 010 020 030 040 050 060"）：
//   pi30_mchgcr_allowed_currents（StringValue 原序空格分隔列表）、
//   pi30_mchgcr_allowed_current_count / _min / _max；
//   pi30_muchgcr_* 同理。列表仅按线上顺序保留，不推导连续范围。
//   两个列表形状同构（与 H 系列 HPV/HPVB 类似），只能靠命令上下文区分；
//   ParseData 无上下文的形状嗅探不得用于 PI30。
//
// ## 默认轮询
//  所有 PI30 命令的 DefaultIntervalMs 均为 0（不默认轮询）：当前采集板已按 H 系列命令
//  轮询同一台逆变器，2400bps 串口不应因新增模板而默认增加流量；需要时由用户按需开启。
// ============================================================================

import (
	"encoding/hex"
	"fmt"
	"math"
	"strconv"
	"strings"
)

// ============================================================================
// PI30 帧构造与应答 CRC 校验
// ============================================================================

// techfinePi30CR 是 PI30 帧结束符（CR）。
const techfinePi30CR = '\r'

// techfinePi30AdjustCRCByte 实现 PI30 的 CRC 字节安全调整：
// CRC 高/低字节若等于 '(' (0x28)、CR (0x0D)、LF (0x0A)，上线前该字节 +1。
func techfinePi30AdjustCRCByte(b byte) byte {
	switch b {
	case 0x28, 0x0D, 0x0A:
		return b + 1
	}
	return b
}

// techfinePi30WireCRC 返回按 PI30 规则调整后的线上 CRC 两字节（高字节在前）。
// 复用现有 crc16XMODEM，不修改其实现。
func techfinePi30WireCRC(payload []byte) [2]byte {
	crc := crc16XMODEM(payload)
	return [2]byte{
		techfinePi30AdjustCRCByte(byte(crc >> 8)),
		techfinePi30AdjustCRCByte(byte(crc)),
	}
}

// TechfinePi30Frame 构造一条 PI30 查询帧：payload（ASCII 命令字面量，不含 '('、CRC、CR）
// + 2 字节调整后 CRC（高字节在前）+ CR。
func TechfinePi30Frame(payload string) []byte {
	crc := techfinePi30WireCRC([]byte(payload))
	frame := make([]byte, 0, len(payload)+3)
	frame = append(frame, payload...)
	frame = append(frame, crc[0], crc[1], techfinePi30CR)
	return frame
}

// TechfinePi30FrameHex 返回 TechfinePi30Frame(payload) 的小写十六进制（CommandTemplate.WriteData 编码）。
func TechfinePi30FrameHex(payload string) string {
	return hex.EncodeToString(TechfinePi30Frame(payload))
}

// TechfinePi30StripReply 校验并剥离一条 PI30 应答帧的结尾 CRC 与 CR。
//
// 输入必须形如：'(' + ASCII 负载 + 2 字节调整后 CRC + '\r'。成功时返回含开头 '('、
// 不含 CRC 与 CR 的负载（可直接交给 techfineSplitFields）。
// 以下情况一律返回错误（fail-closed，绝不静默采信）：空帧/过短、末尾不是 CR、
// CRC 不匹配（含未做字节安全调整的 CRC）、负载非 '(' 开头、负载含不可打印字节。
func TechfinePi30StripReply(raw []byte) ([]byte, error) {
	// 最短合法帧 = '(' + 至少 1 字节负载? 最低限度是 '(' + 2 CRC + CR = 4 字节。
	if len(raw) < 4 {
		return nil, fmt.Errorf("PI30 response too short (%d bytes, need >=4: '(' + 2-byte CRC + CR) — 截断帧拒绝采信", len(raw))
	}
	if raw[len(raw)-1] != techfinePi30CR {
		return nil, fmt.Errorf("PI30 response is not CR-terminated (len=%d, tail=0x%02X) — 截断或畸形帧拒绝采信", len(raw), raw[len(raw)-1])
	}
	body := raw[:len(raw)-3]
	got := [2]byte{raw[len(raw)-3], raw[len(raw)-2]}
	want := techfinePi30WireCRC(body)
	if got != want {
		return nil, fmt.Errorf("PI30 CRC16/XMODEM mismatch: frame carries %02x%02x, payload requires %02x%02x — 错帧/截断帧拒绝采信",
			got[0], got[1], want[0], want[1])
	}
	if len(body) == 0 || body[0] != '(' {
		return nil, fmt.Errorf("PI30 response payload must start with '(' (len=%d) — 不是 PI30 应答帧", len(body))
	}
	for i, b := range body {
		if b < 0x20 || b > 0x7E {
			return nil, fmt.Errorf("PI30 response payload contains non-printable byte 0x%02X at offset %d — 拒绝采信", b, i)
		}
	}
	return body, nil
}

// techfinePi30IsNegativeReply 判断剥掉 CRC 后的负载是否是设备显式拒绝（NAK/NOA/ERCRC）。
func techfinePi30IsNegativeReply(body []byte) bool {
	if len(body) < 2 || body[0] != '(' {
		return false
	}
	text := string(body[1:])
	for _, p := range []string{"NAK", "NOA", "ERCRC"} {
		if strings.HasPrefix(text, p) {
			return true
		}
	}
	return false
}

// ============================================================================
// 命令表（自包含，Lead 负责接入 registry / actions / templates / definitions）
// ============================================================================

// techfinePi30Command 描述一条 PI30 只读命令。字段与共享 techfineCommand 对齐，
// 但另带 ASCII 查询字面量 Query、带 CRC 的发送帧 FrameHex/Frame；Wire 不适用于本类型
// （PI30 帧含二进制 CRC 字节，不能用 'ASCII + CR' 表示）。
type techfinePi30Command struct {
	// ID 同时是 ControlAction.ID 与 CommandTemplate.ID —— 与现有注册表同一命名空间。
	ID          string
	Name        string
	Description string
	// Query 是 ASCII 命令字面量（不含 '('、CRC 和 CR），例如 "QPI"。
	Query string
	// FrameHex 是实际发送帧的小写十六进制：Query + 调整后 CRC(2) + 0x0D。
	FrameHex string
	// Frame 是实际发送的原始字节（init 时由 Query 构造并与 FrameHex 互验）。
	Frame  []byte
	Parser techfineParserFunc
	// MinSensors 是完整形状应答的最少产出数。
	MinSensors int
	// Family 是该命令应答允许出现的传感器名前缀；本文件所有传感器均以 "pi30_" 开头。
	Family []string
	// DefaultIntervalMs 是轮询模板的默认周期；0 = 默认不轮询。
	DefaultIntervalMs int
}

// techfinePi30Commands 是 PI30 只读命令的唯一真相源（顺序稳定，Lead 追加到注册表末尾时
// 请保持此顺序；不要重排已有命令）。
var techfinePi30Commands = []techfinePi30Command{
	{
		ID: "read_pi30_protocol_id", Name: "读取 PI30 协议标识", Query: "QPI",
		FrameHex:    "515049beac0d",
		Description: "PI30 协议标识查询 (QPI)：本机应答 (PI30；带 CRC16/XMODEM 帧",
		Parser:      (*TechfineInverterDriver).parsePi30QPI,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_model", Name: "读取 PI30 机型", Query: "QMN",
		FrameHex:    "514d4ebb640d",
		Description: "PI30 机型字符串查询 (QMN)：本机应答 (VMII-6200；带 CRC16/XMODEM 帧",
		Parser:      (*TechfineInverterDriver).parsePi30QMN,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_firmware", Name: "读取 PI30 主固件版本", Query: "QVFW",
		FrameHex:    "5156465762990d",
		Description: "PI30 主固件版本查询 (QVFW)：本机应答 (VERFW:00030.02",
		Parser:      (*TechfineInverterDriver).parsePi30QVFW,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_firmware2", Name: "读取 PI30 第二固件版本", Query: "QVFW2",
		FrameHex:    "5156465732c3f50d",
		Description: "PI30 第二固件版本查询 (QVFW2)：本机应答 (VERFW2:00000.00",
		Parser:      (*TechfineInverterDriver).parsePi30QVFW2,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_mode", Name: "读取 PI30 工作模式", Query: "QMOD",
		FrameHex:    "514d4f4449c10d",
		Description: "PI30 工作模式查询 (QMOD)：P/S/L/B/F/D/X 单字母",
		Parser:      (*TechfineInverterDriver).parsePi30QMOD,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_warnings", Name: "读取 PI30 告警位", Query: "QPIWS",
		FrameHex:    "5150495753b4da0d",
		Description: "PI30 32 位告警位串查询 (QPIWS)：保留原串与数值掩码",
		Parser:      (*TechfineInverterDriver).parsePi30QPIWS,
		MinSensors:  4,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_status", Name: "读取 PI30 实时状态", Query: "QPIGS",
		FrameHex:    "5150494753b7a90d",
		Description: "PI30 实时状态总帧 (QPIGS, 21 字段)：市电/输出/电池/PV/状态位",
		Parser:      (*TechfineInverterDriver).parsePi30QPIGS,
		MinSensors:  21,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_ratings", Name: "读取 PI30 额定与设置参数", Query: "QPIRI",
		FrameHex:    "5150495249f8540d",
		Description: "PI30 额定/设置参数 (QPIRI, 25 字段)：额定电压/功率、电池与充电参数",
		Parser:      (*TechfineInverterDriver).parsePi30QPIRI,
		MinSensors:  25,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_flags", Name: "读取 PI30 能力标志", Query: "QFLAG",
		FrameHex:    "51464c414798740d",
		Description: "PI30 能力标志查询 (QFLAG)：启用/禁用字母集合与已知功能布尔位",
		Parser:      (*TechfineInverterDriver).parsePi30QFLAG,
		MinSensors:  2,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_beqi", Name: "读取 PI30 电池均衡参数", Query: "QBEQI",
		FrameHex:    "51424551492ea90d",
		Description: "PI30 电池均衡/充电参数查询 (QBEQI, 10 字段)",
		Parser:      (*TechfineInverterDriver).parsePi30QBEQI,
		MinSensors:  8,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_charge_currents", Name: "读取 PI30 允许的充电电流列表", Query: "QMCHGCR",
		FrameHex:    "514d4348474352d8550d",
		Description: "PI30 允许的最大充电电流可选值列表 (QMCHGCR)：保留线上顺序",
		Parser:      (*TechfineInverterDriver).parsePi30QMCHGCR,
		MinSensors:  4,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_utility_charge_currents", Name: "读取 PI30 允许的市电充电电流列表", Query: "QMUCHGCR",
		FrameHex:    "514d55434847435226340d",
		Description: "PI30 允许的市电充电电流可选值列表 (QMUCHGCR)：保留线上顺序",
		Parser:      (*TechfineInverterDriver).parsePi30QMUCHGCR,
		MinSensors:  4,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_device_id", Name: "读取 PI30 设备 ID", Query: "QID",
		FrameHex:    "514944d6ea0d",
		Description: "PI30 设备 ID 查询 (QID)：字符串值；身份信息，仅在需要时读取",
		Parser:      (*TechfineInverterDriver).parsePi30QID,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
	{
		ID: "read_pi30_serial_number", Name: "读取 PI30 扩展序列号", Query: "QSID",
		FrameHex:    "51534944bb050d",
		Description: "PI30 扩展序列号查询 (QSID)：字符串值；身份信息，仅在需要时读取",
		Parser:      (*TechfineInverterDriver).parsePi30QSID,
		MinSensors:  1,
		Family:      []string{"pi30_"},
	},
}

var (
	// 以下 map 在 init 期建立：解析路径只做查表。
	techfinePi30CommandByID      map[string]*techfinePi30Command
	techfinePi30CommandByWireHex map[string]*techfinePi30Command
	techfinePi30CommandByQuery   map[string]*techfinePi30Command
)

func init() {
	techfinePi30CommandByID = make(map[string]*techfinePi30Command, len(techfinePi30Commands))
	techfinePi30CommandByWireHex = make(map[string]*techfinePi30Command, len(techfinePi30Commands))
	techfinePi30CommandByQuery = make(map[string]*techfinePi30Command, len(techfinePi30Commands))
	for i := range techfinePi30Commands {
		c := &techfinePi30Commands[i]
		if c.ID == "" || c.Name == "" || c.Description == "" || c.Query == "" || c.FrameHex == "" || c.Parser == nil || c.MinSensors <= 0 || len(c.Family) == 0 {
			panic("techfine pi30: incomplete command registry entry at index " + fmt.Sprint(i))
		}
		// 帧必须由本文件的构造器从 Query 派生，且与表里声明的 hex 完全一致（抓包常量）。
		frame := TechfinePi30Frame(c.Query)
		if hex.EncodeToString(frame) != c.FrameHex {
			panic("techfine pi30: command " + c.ID + " FrameHex " + c.FrameHex + " does not match constructed frame " + hex.EncodeToString(frame))
		}
		c.Frame = frame
		if _, dup := techfinePi30CommandByID[c.ID]; dup {
			panic("techfine pi30: duplicate command ID " + c.ID)
		}
		if _, dup := techfinePi30CommandByWireHex[c.FrameHex]; dup {
			panic("techfine pi30: duplicate wire frame for command " + c.ID)
		}
		if _, dup := techfinePi30CommandByQuery[c.Query]; dup {
			panic("techfine pi30: duplicate query literal for command " + c.ID)
		}
		techfinePi30CommandByID[c.ID] = c
		techfinePi30CommandByWireHex[c.FrameHex] = c
		techfinePi30CommandByQuery[c.Query] = c
	}
}

// TechfinePi30ResolveActionID 把 CommandTemplate.WriteData / ConfigTemplate.WriteData 的
// 十六进制发送帧映射回 PI30 动作 ID。只接受**带 CRC 的完整发送帧 hex**（大小写、首尾空白宽容），
// 不接受裸 ASCII 命令名：PI30 模板的 WriteData 必须是带 CRC 的真实帧。
func TechfinePi30ResolveActionID(writeDataHex string) (string, bool) {
	key := strings.ToLower(strings.TrimSpace(writeDataHex))
	c, ok := techfinePi30CommandByWireHex[key]
	if !ok {
		return "", false
	}
	return c.ID, true
}

// techfinePi30ControlActions 从 PI30 命令表派生 ControlAction，形状与 techfineReadAction 一致：
// Semantics=read, Risk=low, Enabled=true, TXData=真实带 CRC 帧, ReadSize=256, RXTimeoutMS=1000。
// Lead 在 TechfineInverterDriver.ControlActions() 中把它 append 到只读动作段（设置/维护动作之前）。
func techfinePi30ControlActions() []ControlAction {
	out := make([]ControlAction, 0, len(techfinePi30Commands))
	for i := range techfinePi30Commands {
		c := &techfinePi30Commands[i]
		out = append(out, ControlAction{
			ID: c.ID, Version: 1, Name: c.Name, Description: c.Description,
			Semantics: "read", Risk: "low", Enabled: true,
			TXData: append([]byte(nil), c.Frame...), ReadSize: 256, RXTimeoutMS: 1000,
		})
	}
	return out
}

// techfinePi30CommandTemplates 从 PI30 命令表派生轮询模板：
// Type=read, WriteData=带 CRC 帧 hex, ReadLength=0（行空闲定帧）, DelayMs=0, Schedulable=true,
// IntervalMs=DefaultIntervalMs（当前全部为 0 = 默认不轮询）。
func techfinePi30CommandTemplates() []CommandTemplate {
	out := make([]CommandTemplate, 0, len(techfinePi30Commands))
	for i := range techfinePi30Commands {
		c := &techfinePi30Commands[i]
		out = append(out, CommandTemplate{
			ID: c.ID, Name: c.Name, Type: "read", CmdByte: 0,
			WriteData: c.FrameHex, ReadLength: 0, DelayMs: 0,
			IntervalMs: c.DefaultIntervalMs, Schedulable: true, Description: c.Description,
		})
	}
	return out
}

// ============================================================================
// 解析入口
// ============================================================================

// ParseTechfinePi30WithCommand 按动作 ID 解析一条 PI30 应答。
//
// 流程：校验并剥离应答 CRC+CR -> 拒绝 NAK/NOA/ERCRC -> techfineSplitFields -> 命令专属解析器
// -> 传感器族/最少数量校验。CRC 错、截断、非 '(' 开头、字段数不符或字段格式不符一律返回 error，
// 不会产出「看起来合理」的假数据。
func ParseTechfinePi30WithCommand(raw []byte, actionID string) ([]SensorData, error) {
	cmd, ok := techfinePi30CommandByID[actionID]
	if !ok {
		return nil, fmt.Errorf("techfine pi30: unknown command action %q", actionID)
	}
	return techfineParsePi30Reply(cmd, raw)
}

// ParseTechfinePi30WithWireHex 按发送帧 hex（CommandTemplate.WriteData）解析 PI30 应答。
// 供 Lead 在 ParseDataWithCommand(raw, commandWriteData) 中调用。
func ParseTechfinePi30WithWireHex(raw []byte, writeDataHex string) ([]SensorData, error) {
	actionID, ok := TechfinePi30ResolveActionID(writeDataHex)
	if !ok {
		return nil, fmt.Errorf("techfine pi30: unknown command frame hex %q", writeDataHex)
	}
	return ParseTechfinePi30WithCommand(raw, actionID)
}

func techfineParsePi30Reply(cmd *techfinePi30Command, raw []byte) ([]SensorData, error) {
	body, err := TechfinePi30StripReply(raw)
	if err != nil {
		return nil, fmt.Errorf("techfine pi30 %s (%s): %w", cmd.ID, cmd.Query, err)
	}
	if techfinePi30IsNegativeReply(body) {
		return nil, fmt.Errorf("techfine pi30 %s (%s): inverter replied %q — 设备拒绝或错误应答，拒绝采信", cmd.ID, cmd.Query, string(body))
	}
	fields, err := techfineSplitFields(body)
	if err != nil {
		return nil, fmt.Errorf("techfine pi30 %s (%s): %w", cmd.ID, cmd.Query, err)
	}
	sensors, err := cmd.Parser(&TechfineInverterDriver{}, fields)
	if err != nil {
		return nil, err
	}
	if len(sensors) == 0 {
		return nil, fmt.Errorf("techfine pi30 %s (%s): parser produced no sensor values", cmd.ID, cmd.Query)
	}
	for _, sd := range sensors {
		if !sensorNameMatchesFamily(sd.Name, cmd.Family) {
			return nil, fmt.Errorf("techfine pi30 %s: parser produced %q which does not belong to family %v", cmd.ID, sd.Name, cmd.Family)
		}
	}
	if len(sensors) < cmd.MinSensors {
		return nil, fmt.Errorf("techfine pi30 %s (%s): response yielded only %d sensor values, expected at least %d — 帧形状不完整，拒绝采信",
			cmd.ID, cmd.Query, len(sensors), cmd.MinSensors)
	}
	return sensors, nil
}

// ============================================================================
// 字段解析辅助
// ============================================================================

// pi30RequireFieldCount 要求恰好 want 个字段（PI30 各命令字段数固定；多/少都视为错帧）。
func pi30RequireFieldCount(fields []string, want int, what string) error {
	if len(fields) != want {
		return fmt.Errorf("techfine pi30 %s: expected exactly %d fields, got %d — 帧形状不符，拒绝按位置猜测", what, want, len(fields))
	}
	return nil
}

// pi30SingleToken 取单字段应答（去掉 '(' 后只有一个空白分隔 token）。
func pi30SingleToken(fields []string, what string) (string, error) {
	if len(fields) != 1 {
		return "", fmt.Errorf("techfine pi30 %s: expected exactly 1 field, got %d", what, len(fields))
	}
	if fields[0] == "" {
		return "", fmt.Errorf("techfine pi30 %s: empty response token", what)
	}
	return fields[0], nil
}

// pi30ParseNumericField 把 fields[i] 解析为有限浮点数；非数字语法（含 NaN/Inf/hex）一律报错。
func pi30ParseNumericField(fields []string, i int, what string) (float64, error) {
	if i < 0 || i >= len(fields) {
		return 0, fmt.Errorf("techfine pi30 %s: missing field %d (frame has %d fields)", what, i, len(fields))
	}
	raw := fields[i]
	if !isNumericField(raw) {
		return 0, fmt.Errorf("techfine pi30 %s: field %d (%q) is not numeric — 拒绝猜测性补零", what, i, raw)
	}
	v, err := strconv.ParseFloat(raw, 64)
	if err != nil || math.IsNaN(v) || math.IsInf(v, 0) {
		return 0, fmt.Errorf("techfine pi30 %s: field %d (%q) is not a finite decimal number — 拒绝采信", what, i, raw)
	}
	return v, nil
}

// pi30ParseIntField 把 fields[i] 解析为非负十进制整数（用于代码/枚举/计数位）。
func pi30ParseIntField(fields []string, i int, what string) (int, error) {
	if i < 0 || i >= len(fields) {
		return 0, fmt.Errorf("techfine pi30 %s: missing field %d (frame has %d fields)", what, i, len(fields))
	}
	raw := fields[i]
	if !isAllDigits(raw) {
		return 0, fmt.Errorf("techfine pi30 %s: field %d (%q) is not an unsigned integer", what, i, raw)
	}
	v, err := strconv.Atoi(raw)
	if err != nil {
		return 0, fmt.Errorf("techfine pi30 %s: field %d (%q) overflows integer: %v", what, i, raw, err)
	}
	return v, nil
}

// pi30FixedDigits 判断 s 是否恰好是 n 个十进制数字。
func pi30FixedDigits(s string, n int) bool {
	return len(s) == n && isAllDigits(s)
}

// pi30LooksLikeVersionNumber 判断 s 是否是 "digits.digits" 形式的版本号（至少各一位数字）。
func pi30LooksLikeVersionNumber(s string) bool {
	dot := strings.IndexByte(s, '.')
	if dot <= 0 || dot >= len(s)-1 || strings.IndexByte(s[dot+1:], '.') >= 0 {
		return false
	}
	return isAllDigits(s[:dot]) && isAllDigits(s[dot+1:])
}

// ============================================================================
// 身份类解析器
// ============================================================================

// parsePi30QPI 解析 "(PI30"。只接受精确的 PI30 协议标识，避免把任何单 token 帧当协议号。
func (d *TechfineInverterDriver) parsePi30QPI(fields []string) ([]SensorData, error) {
	f, err := pi30SingleToken(fields, "QPI")
	if err != nil {
		return nil, err
	}
	if f != "PI30" {
		return nil, fmt.Errorf("techfine pi30 QPI: protocol identifier is not \"PI30\" — 该帧不是 QPI 应答，拒绝采信")
	}
	return []SensorData{{Name: "pi30_protocol_id", Value: 0, StringValue: f, Unit: ""}}, nil
}

// parsePi30QMN 解析机型（本机 "VMII-6200"）。要求是可打印 ASCII 的型号形串（同时含字母与数字、
// 不含冒号、不是 "PI30"），以降低与 QPI/QVFW 等文本应答混淆的可能。
func (d *TechfineInverterDriver) parsePi30QMN(fields []string) ([]SensorData, error) {
	model := strings.Join(fields, " ")
	if model == "" || len(model) > 32 {
		return nil, fmt.Errorf("techfine pi30 QMN: model field length %d is not 1..32", len(model))
	}
	hasLetter, hasDigit := false, false
	for i := 0; i < len(model); i++ {
		b := model[i]
		if b < 0x20 || b > 0x7E || b == ':' {
			return nil, fmt.Errorf("techfine pi30 QMN: model field contains invalid byte 0x%02X at offset %d", b, i)
		}
		if (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') {
			hasLetter = true
		}
		if b >= '0' && b <= '9' {
			hasDigit = true
		}
	}
	if !hasLetter || !hasDigit || model == "PI30" {
		return nil, fmt.Errorf("techfine pi30 QMN: response %q is not a model identifier (need letters+digits, no colon) — 错型应答拒绝采信", model)
	}
	return []SensorData{{Name: "pi30_model", Value: 0, StringValue: model, Unit: ""}}, nil
}

// parsePi30QID 解析 14 位设备 ID（本机抓包长度 14；接受 8..20 位纯数字）。
// 原始值只进 StringValue；错误信息不输出原始内容。
func (d *TechfineInverterDriver) parsePi30QID(fields []string) ([]SensorData, error) {
	f, err := pi30SingleToken(fields, "QID")
	if err != nil {
		return nil, err
	}
	if !isAllDigits(f) || len(f) < 8 || len(f) > 20 {
		return nil, fmt.Errorf("techfine pi30 QID: device ID must be 8..20 ASCII digits, got %d bytes — 内容不回显以免泄露设备身份", len(f))
	}
	return []SensorData{{Name: "pi30_device_id", Value: 0, StringValue: f, Unit: ""}}, nil
}

// parsePi30QSID 解析 22 位扩展序列号（本机抓包长度 22；接受 15..24 位纯数字）。
// 原始值只进 StringValue；错误信息不输出原始内容。
func (d *TechfineInverterDriver) parsePi30QSID(fields []string) ([]SensorData, error) {
	f, err := pi30SingleToken(fields, "QSID")
	if err != nil {
		return nil, err
	}
	if !isAllDigits(f) || len(f) < 15 || len(f) > 24 {
		return nil, fmt.Errorf("techfine pi30 QSID: extended serial must be 15..24 ASCII digits, got %d bytes — 内容不回显以免泄露设备身份", len(f))
	}
	return []SensorData{{Name: "pi30_serial_number", Value: 0, StringValue: f, Unit: ""}}, nil
}

// parsePi30QVFW 解析 "(VERFW:00030.02"：Value=30.02，StringValue=完整 "VERFW:00030.02"。
func (d *TechfineInverterDriver) parsePi30QVFW(fields []string) ([]SensorData, error) {
	return pi30VersionSensor(fields, "VERFW:", "QVFW", "pi30_firmware_version")
}

// parsePi30QVFW2 解析 "(VERFW2:00000.00"：Value=0.00，StringValue=完整 "VERFW2:00000.00"。
func (d *TechfineInverterDriver) parsePi30QVFW2(fields []string) ([]SensorData, error) {
	return pi30VersionSensor(fields, "VERFW2:", "QVFW2", "pi30_firmware_version2")
}

func pi30VersionSensor(fields []string, prefix, what, sensor string) ([]SensorData, error) {
	f, err := pi30SingleToken(fields, what)
	if err != nil {
		return nil, err
	}
	if !strings.HasPrefix(f, prefix) {
		return nil, fmt.Errorf("techfine pi30 %s: response does not start with %q — 该帧不是 %s 应答", what, prefix, what)
	}
	num := strings.TrimPrefix(f, prefix)
	if !pi30LooksLikeVersionNumber(num) {
		return nil, fmt.Errorf("techfine pi30 %s: version token %q is not digits.digits", what, num)
	}
	v, err := strconv.ParseFloat(num, 64)
	if err != nil || math.IsNaN(v) || math.IsInf(v, 0) {
		return nil, fmt.Errorf("techfine pi30 %s: version token %q is not a finite number: %v", what, num, err)
	}
	return []SensorData{{Name: sensor, Value: v, StringValue: f, Unit: ""}}, nil
}

// ============================================================================
// QMOD / QPIWS / QFLAG 解析器
// ============================================================================

// techfinePi30ModeCodes：QMOD 字母 -> 数值码（与 HSTS 的 workModeMap 保持一致）。
var techfinePi30ModeCodes = map[string]float64{
	"P": 0, // 上电
	"S": 1, // 待机
	"L": 2, // 市电
	"B": 3, // 电池
	"F": 4, // 故障
	"D": 5, // 关机
	"X": 6, // 测试
}

// parsePi30QMOD 解析 "(B"：输出 pi30_work_mode（Value=数值码，StringValue=字母）。
func (d *TechfineInverterDriver) parsePi30QMOD(fields []string) ([]SensorData, error) {
	f, err := pi30SingleToken(fields, "QMOD")
	if err != nil {
		return nil, err
	}
	code, ok := techfinePi30ModeCodes[f]
	if !ok {
		return nil, fmt.Errorf("techfine pi30 QMOD: unknown operating mode code %q (expected P/S/L/B/F/D/X)", f)
	}
	return []SensorData{{Name: "pi30_work_mode", Value: code, StringValue: f, Unit: ""}}, nil
}

// parsePi30QPIWS 解析 32 位告警位串（本机样本 32 个 0）。
// 输出原串与数值（位掩码按二进制原串解析，首字符为最高位），不臆造各位含义。
func (d *TechfineInverterDriver) parsePi30QPIWS(fields []string) ([]SensorData, error) {
	bits, err := pi30SingleToken(fields, "QPIWS")
	if err != nil {
		return nil, err
	}
	if len(bits) != 32 || !isAllBinary(bits) {
		return nil, fmt.Errorf("techfine pi30 QPIWS: warning field must be exactly 32 binary digits, got %d chars — 帧形状不符拒绝采信", len(bits))
	}
	active := 0
	count := 0
	for i := 0; i < len(bits); i++ {
		if bits[i] == '1' {
			count++
		}
	}
	if count > 0 {
		active = 1
	}
	mask, err := strconv.ParseUint(bits, 2, 32)
	if err != nil {
		return nil, fmt.Errorf("techfine pi30 QPIWS: cannot convert warning bits to uint32: %v", err)
	}
	return []SensorData{
		{Name: "pi30_alarm_bits_raw", Value: 0, StringValue: bits, Unit: ""},
		{Name: "pi30_alarm_active", Value: float64(active), Unit: ""},
		{Name: "pi30_alarm_active_count", Value: float64(count), Unit: ""},
		{Name: "pi30_alarm_bitmask", Value: float64(mask), Unit: ""},
	}, nil
}

// techfinePi30FlagSpec 是 QFLAG 已知字母到传感器名的映射（顺序固定，保证输出稳定）。
var techfinePi30FlagSpec = []struct {
	letter string
	name   string
}{
	{"a", "pi30_flag_buzzer"},
	{"b", "pi30_flag_overload_bypass"},
	{"d", "pi30_flag_solar_feed_to_grid"},
	{"j", "pi30_flag_power_saving"},
	{"k", "pi30_flag_lcd_reset_to_default"},
	{"l", "pi30_flag_data_log_popup"},
	{"u", "pi30_flag_overload_restart"},
	{"v", "pi30_flag_overtemp_restart"},
	{"x", "pi30_flag_lcd_backlight"},
	{"y", "pi30_flag_primary_source_interrupt_alarm"},
	{"z", "pi30_flag_record_fault_code"},
}

// parsePi30QFLAG 解析 "(E<启用字母>D<禁用字母>"（样本 "EabuvyDjkxz"）。
// 输出启用/禁用原始字母串 + 应答中出现的已知功能布尔位（1=启用，0=禁用）；未出现的字母不伪造。
func (d *TechfineInverterDriver) parsePi30QFLAG(fields []string) ([]SensorData, error) {
	text, err := pi30SingleToken(fields, "QFLAG")
	if err != nil {
		return nil, err
	}
	if len(text) < 2 || text[0] != 'E' {
		return nil, fmt.Errorf("techfine pi30 QFLAG: response must be 'E' + flag letters [+ 'D' + disabled letters] — 帧形状不符")
	}
	rest := text[1:]
	for i := 0; i < len(rest); i++ {
		c := rest[i]
		if !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
			return nil, fmt.Errorf("techfine pi30 QFLAG: flag string contains non-letter byte 0x%02X at offset %d", c, i+1)
		}
	}
	enabled := rest
	disabled := ""
	if idx := strings.IndexByte(rest, 'D'); idx >= 0 {
		enabled = rest[:idx]
		disabled = rest[idx+1:]
		if strings.IndexByte(disabled, 'D') >= 0 {
			return nil, fmt.Errorf("techfine pi30 QFLAG: flag string contains more than one 'D' delimiter")
		}
	}
	if len(enabled)+len(disabled) == 0 {
		return nil, fmt.Errorf("techfine pi30 QFLAG: response carries no capability flag letters")
	}
	// 同一字母不能同时出现在启用与禁用段，也不能重复出现（语义矛盾）。
	seen := make(map[byte]byte, len(enabled)+len(disabled))
	for i := 0; i < len(enabled); i++ {
		if _, dup := seen[enabled[i]]; dup {
			return nil, fmt.Errorf("techfine pi30 QFLAG: duplicate capability letter %q", string(enabled[i]))
		}
		seen[enabled[i]] = 'E'
	}
	for i := 0; i < len(disabled); i++ {
		if _, dup := seen[disabled[i]]; dup {
			return nil, fmt.Errorf("techfine pi30 QFLAG: duplicate capability letter %q", string(disabled[i]))
		}
		seen[disabled[i]] = 'D'
	}
	out := []SensorData{
		{Name: "pi30_flag_enabled_raw", Value: 0, StringValue: enabled, Unit: ""},
		{Name: "pi30_flag_disabled_raw", Value: 0, StringValue: disabled, Unit: ""},
	}
	for _, spec := range techfinePi30FlagSpec {
		state, present := seen[spec.letter[0]]
		if !present {
			continue
		}
		value := 0.0
		if state == 'E' {
			value = 1
		}
		out = append(out, SensorData{Name: spec.name, Value: value, Unit: ""})
	}
	return out, nil
}

// ============================================================================
// QPIGS / QPIRI 解析器
// ============================================================================

// parsePi30QPIGS 解析 21 字段实时状态帧（字段表见文件头）。
// 严格 21 字段；前 16 个与 17..19 字段必须是十进制数；16/20 字段必须是非空 0/1 串。
func (d *TechfineInverterDriver) parsePi30QPIGS(fields []string) ([]SensorData, error) {
	const what = "QPIGS"
	if err := pi30RequireFieldCount(fields, 21, what); err != nil {
		return nil, err
	}
	numeric := []struct {
		name string
		unit string
	}{
		{"pi30_grid_voltage", "V"},
		{"pi30_grid_frequency", "Hz"},
		{"pi30_output_voltage", "V"},
		{"pi30_output_frequency", "Hz"},
		{"pi30_output_apparent_power", "VA"},
		{"pi30_output_active_power", "W"},
		{"pi30_output_load_percent", "%"},
		{"pi30_bus_voltage", "V"},
		{"pi30_battery_voltage", "V"},
		{"pi30_battery_charge_current", "A"},
		{"pi30_battery_capacity", "%"},
		{"pi30_inverter_temp", "\u00b0C"},
		{"pi30_pv_input_current", "A"},
		{"pi30_pv_input_voltage", "V"},
		{"pi30_scc_battery_voltage", "V"},
		{"pi30_battery_discharge_current", "A"},
	}
	out := make([]SensorData, 0, 21)
	for i := range numeric {
		v, err := pi30ParseNumericField(fields, i, what)
		if err != nil {
			return nil, err
		}
		out = append(out, SensorData{Name: numeric[i].name, Value: v, Unit: numeric[i].unit})
	}
	status1 := fields[16]
	if status1 == "" || len(status1) > 32 || !isAllBinary(status1) {
		return nil, fmt.Errorf("techfine pi30 QPIGS: field 16 (%q) must be a non-empty 0/1 status bit string", status1)
	}
	out = append(out, SensorData{Name: "pi30_device_status_bits_raw", Value: 0, StringValue: status1, Unit: ""})
	tailNumeric := []struct {
		index int
		name  string
		unit  string
	}{
		{17, "pi30_battery_voltage_offset_fans_on", "V"},
		{18, "pi30_eeprom_version", ""},
		{19, "pi30_pv_input_power", "W"},
	}
	for _, n := range tailNumeric {
		v, err := pi30ParseNumericField(fields, n.index, what)
		if err != nil {
			return nil, err
		}
		out = append(out, SensorData{Name: n.name, Value: v, Unit: n.unit})
	}
	status2 := fields[20]
	if status2 == "" || len(status2) > 32 || !isAllBinary(status2) {
		return nil, fmt.Errorf("techfine pi30 QPIGS: field 20 (%q) must be a non-empty 0/1 status bit string", status2)
	}
	out = append(out, SensorData{Name: "pi30_device_status_bits2_raw", Value: 0, StringValue: status2, Unit: ""})
	return out, nil
}

// 电池类型 / 市电输入范围的代码标签（与 HEEP1 的 eeprom_* 标签风格一致）。
var (
	techfinePi30BatteryTypeLabels = []string{"AGM", "FLD", "USER"}
	techfinePi30InputRangeLabels  = []string{"APL", "UPS"}
)

// parsePi30QPIRI 解析 25 字段额定/设置参数帧（字段表见文件头）。
// 严格 25 字段；所有字段必须可解析；电池类型/输入范围枚举越界报错。
func (d *TechfineInverterDriver) parsePi30QPIRI(fields []string) ([]SensorData, error) {
	const what = "QPIRI"
	if err := pi30RequireFieldCount(fields, 25, what); err != nil {
		return nil, err
	}
	// 字段顺序与文件头字段表一一对应。enum 指向标签表；nil 表示纯数值字段。
	numeric := []struct {
		name string
		unit string
		enum []string
	}{
		{"pi30_ac_input_voltage_rating", "V", nil},
		{"pi30_ac_input_current_rating", "A", nil},
		{"pi30_ac_output_voltage_rating", "V", nil},
		{"pi30_ac_output_frequency_rating", "Hz", nil},
		{"pi30_ac_output_current_rating", "A", nil},
		{"pi30_ac_output_apparent_power_rating", "VA", nil},
		{"pi30_ac_output_active_power_rating", "W", nil},
		{"pi30_battery_rated_voltage", "V", nil},
		{"pi30_battery_recharge_voltage", "V", nil},
		{"pi30_battery_under_voltage", "V", nil},
		{"pi30_battery_bulk_voltage", "V", nil},
		{"pi30_battery_float_voltage", "V", nil},
		{"pi30_battery_type", "", techfinePi30BatteryTypeLabels},
		{"pi30_max_ac_charging_current", "A", nil},
		{"pi30_max_charging_current", "A", nil},
		{"pi30_input_voltage_range", "", techfinePi30InputRangeLabels},
		{"pi30_output_source_priority_code", "", nil},
		{"pi30_charger_source_priority_code", "", nil},
		{"pi30_parallel_max_units", "", nil},
		{"pi30_machine_type_code", "", nil},
		{"pi30_topology_code", "", nil},
		{"pi30_output_mode_code", "", nil},
		{"pi30_battery_redischarge_voltage", "V", nil},
		{"pi30_pv_ok_condition_for_parallel_code", "", nil},
		{"pi30_pv_power_balance_code", "", nil},
	}
	if len(numeric) != 25 {
		return nil, fmt.Errorf("techfine pi30 QPIRI: internal field table has %d entries, want 25", len(numeric))
	}
	out := make([]SensorData, 0, 25)
	for i := range numeric {
		spec := numeric[i]
		if spec.enum != nil {
			code, err := pi30ParseIntField(fields, i, what)
			if err != nil {
				return nil, err
			}
			if code < 0 || code >= len(spec.enum) {
				return nil, fmt.Errorf("techfine pi30 QPIRI: %s code %d out of range 0..%d — 枚举越界拒绝采信", spec.name, code, len(spec.enum)-1)
			}
			out = append(out, SensorData{Name: spec.name, Value: float64(code), StringValue: spec.enum[code], Unit: spec.unit})
			continue
		}
		v, err := pi30ParseNumericField(fields, i, what)
		if err != nil {
			return nil, err
		}
		out = append(out, SensorData{Name: spec.name, Value: v, Unit: spec.unit})
	}
	return out, nil
}

// ============================================================================
// QBEQI / QMCHGCR / QMUCHGCR 解析器
// ============================================================================

// parsePi30QBEQI 解析 10 字段电池均衡/充电参数帧。
// 按参考实现的严格形状校验：
//
//	[01] [0-9]{3} [0-9]{3} [0-9]{3} [0-9]{3} [0-9]{2}\.[0-9]{2} [0-9]{3} [0-9]{3} [01] [0-9]{4}
//
// 字段 4 与 6 只校验形状、不赋予语义；语义取自参考实现，本机未逐项验证。
func (d *TechfineInverterDriver) parsePi30QBEQI(fields []string) ([]SensorData, error) {
	const what = "QBEQI"
	if err := pi30RequireFieldCount(fields, 10, what); err != nil {
		return nil, err
	}
	if fields[0] != "0" && fields[0] != "1" {
		return nil, fmt.Errorf("techfine pi30 QBEQI: field 0 (%q) must be 0 or 1", fields[0])
	}
	if fields[8] != "0" && fields[8] != "1" {
		return nil, fmt.Errorf("techfine pi30 QBEQI: field 8 (%q) must be 0 or 1", fields[8])
	}
	for _, idx := range []int{1, 2, 3, 4, 6, 7} {
		if !pi30FixedDigits(fields[idx], 3) {
			return nil, fmt.Errorf("techfine pi30 QBEQI: field %d (%q) is not exactly 3 digits", idx, fields[idx])
		}
	}
	if !pi30FixedDigits(fields[9], 4) {
		return nil, fmt.Errorf("techfine pi30 QBEQI: field 9 (%q) is not exactly 4 digits", fields[9])
	}
	v := fields[5]
	if len(v) != 5 || v[2] != '.' || !isAllDigits(v[:2]) || !isAllDigits(v[3:]) {
		return nil, fmt.Errorf("techfine pi30 QBEQI: field 5 (%q) is not dd.dd decimal", v)
	}
	voltage, err := pi30ParseNumericField(fields, 5, what)
	if err != nil {
		return nil, err
	}
	ints := make([]int, 10)
	for _, idx := range []int{0, 1, 2, 3, 7, 8, 9} {
		iv, err := pi30ParseIntField(fields, idx, what)
		if err != nil {
			return nil, err
		}
		ints[idx] = iv
	}
	return []SensorData{
		{Name: "pi30_beqi_enabled", Value: float64(ints[0]), Unit: ""},
		{Name: "pi30_beqi_duration_min", Value: float64(ints[1]), Unit: "min"},
		{Name: "pi30_beqi_period_days", Value: float64(ints[2]), Unit: "d"},
		{Name: "pi30_beqi_max_current", Value: float64(ints[3]), Unit: "A"},
		{Name: "pi30_beqi_voltage", Value: voltage, Unit: "V"},
		{Name: "pi30_beqi_timeout_min", Value: float64(ints[7]), Unit: "min"},
		{Name: "pi30_beqi_active", Value: float64(ints[8]), Unit: ""},
		{Name: "pi30_beqi_elapsed_h", Value: float64(ints[9]), Unit: "h"},
	}, nil
}

// parsePi30QMCHGCR 解析 "(010 020 ... 080"：允许的最大充电电流可选值列表。
func (d *TechfineInverterDriver) parsePi30QMCHGCR(fields []string) ([]SensorData, error) {
	return pi30ParseChargeCurrentList(fields, "QMCHGCR", "pi30_mchgcr")
}

// parsePi30QMUCHGCR 解析 "(002 010 ... 060"：允许的市电充电电流可选值列表。
func (d *TechfineInverterDriver) parsePi30QMUCHGCR(fields []string) ([]SensorData, error) {
	return pi30ParseChargeCurrentList(fields, "QMUCHGCR", "pi30_muchgcr")
}

// pi30ParseChargeCurrentList 解析充电电流可选值列表：
// 1..64 个三位正整数（按线上顺序、无重复、保留三位前导零的原始串）；
// 输出 allowed_currents（StringValue 原序空格分隔）+ count / min / max。
// 不推导连续范围；两个命令形状同构，必须靠动作上下文区分。
func pi30ParseChargeCurrentList(fields []string, what, prefix string) ([]SensorData, error) {
	if len(fields) < 1 || len(fields) > 64 {
		return nil, fmt.Errorf("techfine pi30 %s: expected 1..64 charge-current options, got %d", what, len(fields))
	}
	seen := make(map[int]bool, len(fields))
	minVal, maxVal := 0, 0
	for i, f := range fields {
		if !pi30FixedDigits(f, 3) {
			return nil, fmt.Errorf("techfine pi30 %s: option %d (%q) is not exactly 3 digits", what, i, f)
		}
		v, err := strconv.Atoi(f)
		if err != nil {
			return nil, fmt.Errorf("techfine pi30 %s: option %d (%q) is not an integer: %v", what, i, f, err)
		}
		if v <= 0 {
			return nil, fmt.Errorf("techfine pi30 %s: option %d (%q) must be a positive current in A", what, i, f)
		}
		if seen[v] {
			return nil, fmt.Errorf("techfine pi30 %s: duplicate charge-current option %d", what, v)
		}
		seen[v] = true
		if i == 0 || v < minVal {
			minVal = v
		}
		if i == 0 || v > maxVal {
			maxVal = v
		}
	}
	return []SensorData{
		{Name: prefix + "_allowed_currents", Value: 0, StringValue: strings.Join(fields, " "), Unit: ""},
		{Name: prefix + "_allowed_current_count", Value: float64(len(fields)), Unit: ""},
		{Name: prefix + "_allowed_current_min", Value: float64(minVal), Unit: "A"},
		{Name: prefix + "_allowed_current_max", Value: float64(maxVal), Unit: "A"},
	}, nil
}

// ============================================================================
// 传感器定义（Lead 追加到 TechfineInverterDriver.GetSensorDefinitions）
// ============================================================================

// techfinePi30SensorDefinitions 返回 PI30 解析器可能产出的全部传感器定义。
// 所有名称以 pi30_ 开头，与 H 系列传感器不冲突；LabelZh 标注「（PI30）」便于区分。
func techfinePi30SensorDefinitions() []SensorData {
	return []SensorData{
		// 身份/版本
		{Name: "pi30_protocol_id", Unit: "", LabelZh: "PI30 协议标识", ValueType: "string"},
		{Name: "pi30_model", Unit: "", LabelZh: "PI30 机型", ValueType: "string"},
		{Name: "pi30_firmware_version", Unit: "", LabelZh: "PI30 主固件版本", ValueType: "string"},
		{Name: "pi30_firmware_version2", Unit: "", LabelZh: "PI30 第二固件版本", ValueType: "string"},
		{Name: "pi30_device_id", Unit: "", LabelZh: "PI30 设备 ID", ValueType: "string"},
		{Name: "pi30_serial_number", Unit: "", LabelZh: "PI30 扩展序列号", ValueType: "string"},
		// QMOD
		{Name: "pi30_work_mode", Unit: "", LabelZh: "PI30 工作模式", ValueType: "enum"},
		// QPIWS
		{Name: "pi30_alarm_bits_raw", Unit: "", LabelZh: "PI30 告警位串（32 位）", ValueType: "string"},
		{Name: "pi30_alarm_active", Unit: "", LabelZh: "PI30 存在告警", ValueType: "boolean"},
		{Name: "pi30_alarm_active_count", Unit: "", LabelZh: "PI30 告警位数量", ValueType: "number"},
		{Name: "pi30_alarm_bitmask", Unit: "", LabelZh: "PI30 告警位掩码", ValueType: "bitmask"},
		// QPIGS
		{Name: "pi30_grid_voltage", Unit: "V", LabelZh: "市电电压（PI30）", ValueType: "number"},
		{Name: "pi30_grid_frequency", Unit: "Hz", LabelZh: "市电频率（PI30）", ValueType: "number"},
		{Name: "pi30_output_voltage", Unit: "V", LabelZh: "输出电压（PI30）", ValueType: "number"},
		{Name: "pi30_output_frequency", Unit: "Hz", LabelZh: "输出频率（PI30）", ValueType: "number"},
		{Name: "pi30_output_apparent_power", Unit: "VA", LabelZh: "输出视在功率（PI30）", ValueType: "number"},
		{Name: "pi30_output_active_power", Unit: "W", LabelZh: "输出有功功率（PI30）", ValueType: "number"},
		{Name: "pi30_output_load_percent", Unit: "%", LabelZh: "输出负载率（PI30）", ValueType: "number"},
		{Name: "pi30_bus_voltage", Unit: "V", LabelZh: "母线电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_voltage", Unit: "V", LabelZh: "电池电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_charge_current", Unit: "A", LabelZh: "电池充电电流（PI30）", ValueType: "number"},
		{Name: "pi30_battery_capacity", Unit: "%", LabelZh: "电池容量（PI30）", ValueType: "number"},
		{Name: "pi30_inverter_temp", Unit: "\u00b0C", LabelZh: "逆变器散热器温度（PI30）", ValueType: "number"},
		{Name: "pi30_pv_input_current", Unit: "A", LabelZh: "光伏输入电流（PI30）", ValueType: "number"},
		{Name: "pi30_pv_input_voltage", Unit: "V", LabelZh: "光伏输入电压（PI30）", ValueType: "number"},
		{Name: "pi30_scc_battery_voltage", Unit: "V", LabelZh: "SCC 电池电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_discharge_current", Unit: "A", LabelZh: "电池放电电流（PI30）", ValueType: "number"},
		{Name: "pi30_device_status_bits_raw", Unit: "", LabelZh: "设备状态位串 1（PI30）", ValueType: "string"},
		{Name: "pi30_battery_voltage_offset_fans_on", Unit: "V", LabelZh: "风扇启动电池电压偏移（PI30）", ValueType: "number"},
		{Name: "pi30_eeprom_version", Unit: "", LabelZh: "EEPROM 版本（PI30）", ValueType: "number"},
		{Name: "pi30_pv_input_power", Unit: "W", LabelZh: "光伏输入功率（PI30）", ValueType: "number"},
		{Name: "pi30_device_status_bits2_raw", Unit: "", LabelZh: "设备状态位串 2（PI30）", ValueType: "string"},
		// QPIRI
		{Name: "pi30_ac_input_voltage_rating", Unit: "V", LabelZh: "市电输入额定电压（PI30）", ValueType: "number"},
		{Name: "pi30_ac_input_current_rating", Unit: "A", LabelZh: "市电输入额定电流（PI30）", ValueType: "number"},
		{Name: "pi30_ac_output_voltage_rating", Unit: "V", LabelZh: "输出额定电压（PI30）", ValueType: "number"},
		{Name: "pi30_ac_output_frequency_rating", Unit: "Hz", LabelZh: "输出额定频率（PI30）", ValueType: "number"},
		{Name: "pi30_ac_output_current_rating", Unit: "A", LabelZh: "输出额定电流（PI30）", ValueType: "number"},
		{Name: "pi30_ac_output_apparent_power_rating", Unit: "VA", LabelZh: "输出额定视在功率（PI30）", ValueType: "number"},
		{Name: "pi30_ac_output_active_power_rating", Unit: "W", LabelZh: "输出额定有功功率（PI30）", ValueType: "number"},
		{Name: "pi30_battery_rated_voltage", Unit: "V", LabelZh: "电池额定电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_recharge_voltage", Unit: "V", LabelZh: "电池回充电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_under_voltage", Unit: "V", LabelZh: "电池欠压点（PI30）", ValueType: "number"},
		{Name: "pi30_battery_bulk_voltage", Unit: "V", LabelZh: "电池强充/恒压电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_float_voltage", Unit: "V", LabelZh: "电池浮充电压（PI30）", ValueType: "number"},
		{Name: "pi30_battery_type", Unit: "", LabelZh: "电池类型（PI30）", ValueType: "enum"},
		{Name: "pi30_max_ac_charging_current", Unit: "A", LabelZh: "市电最大充电电流（PI30）", ValueType: "number"},
		{Name: "pi30_max_charging_current", Unit: "A", LabelZh: "最大总充电电流（PI30）", ValueType: "number"},
		{Name: "pi30_input_voltage_range", Unit: "", LabelZh: "市电输入范围（PI30）", ValueType: "enum"},
		{Name: "pi30_output_source_priority_code", Unit: "", LabelZh: "输出源优先码（PI30）", ValueType: "enum"},
		{Name: "pi30_charger_source_priority_code", Unit: "", LabelZh: "充电源优先码（PI30）", ValueType: "enum"},
		{Name: "pi30_parallel_max_units", Unit: "", LabelZh: "最大并联台数（PI30）", ValueType: "number"},
		{Name: "pi30_machine_type_code", Unit: "", LabelZh: "机型码（PI30）", ValueType: "enum"},
		{Name: "pi30_topology_code", Unit: "", LabelZh: "拓扑码（PI30）", ValueType: "enum"},
		{Name: "pi30_output_mode_code", Unit: "", LabelZh: "输出模式码（PI30）", ValueType: "enum"},
		{Name: "pi30_battery_redischarge_voltage", Unit: "V", LabelZh: "电池回切电压（PI30）", ValueType: "number"},
		{Name: "pi30_pv_ok_condition_for_parallel_code", Unit: "", LabelZh: "并机 PV 条件码（PI30）", ValueType: "enum"},
		{Name: "pi30_pv_power_balance_code", Unit: "", LabelZh: "PV 功率平衡码（PI30）", ValueType: "enum"},
		// QFLAG
		{Name: "pi30_flag_enabled_raw", Unit: "", LabelZh: "PI30 已启用能力标志串", ValueType: "string"},
		{Name: "pi30_flag_disabled_raw", Unit: "", LabelZh: "PI30 已禁用能力标志串", ValueType: "string"},
		{Name: "pi30_flag_buzzer", Unit: "", LabelZh: "蜂鸣器允许（QFLAG a）", ValueType: "boolean"},
		{Name: "pi30_flag_overload_bypass", Unit: "", LabelZh: "过载转旁路允许（QFLAG b）", ValueType: "boolean"},
		{Name: "pi30_flag_solar_feed_to_grid", Unit: "", LabelZh: "光伏馈网允许（QFLAG d）", ValueType: "boolean"},
		{Name: "pi30_flag_power_saving", Unit: "", LabelZh: "节能模式允许（QFLAG j）", ValueType: "boolean"},
		{Name: "pi30_flag_lcd_reset_to_default", Unit: "", LabelZh: "LCD 恢复默认允许（QFLAG k）", ValueType: "boolean"},
		{Name: "pi30_flag_data_log_popup", Unit: "", LabelZh: "数据记录弹窗允许（QFLAG l）", ValueType: "boolean"},
		{Name: "pi30_flag_overload_restart", Unit: "", LabelZh: "过载重启允许（QFLAG u）", ValueType: "boolean"},
		{Name: "pi30_flag_overtemp_restart", Unit: "", LabelZh: "过温重启允许（QFLAG v）", ValueType: "boolean"},
		{Name: "pi30_flag_lcd_backlight", Unit: "", LabelZh: "LCD 背光允许（QFLAG x）", ValueType: "boolean"},
		{Name: "pi30_flag_primary_source_interrupt_alarm", Unit: "", LabelZh: "主电源中断告警允许（QFLAG y）", ValueType: "boolean"},
		{Name: "pi30_flag_record_fault_code", Unit: "", LabelZh: "故障码记录允许（QFLAG z）", ValueType: "boolean"},
		// QBEQI
		{Name: "pi30_beqi_enabled", Unit: "", LabelZh: "电池均衡模式使能（QBEQI）", ValueType: "boolean"},
		{Name: "pi30_beqi_duration_min", Unit: "min", LabelZh: "电池均衡时长（QBEQI）", ValueType: "number"},
		{Name: "pi30_beqi_period_days", Unit: "d", LabelZh: "电池均衡周期（QBEQI）", ValueType: "number"},
		{Name: "pi30_beqi_max_current", Unit: "A", LabelZh: "电池均衡最大电流（QBEQI）", ValueType: "number"},
		{Name: "pi30_beqi_voltage", Unit: "V", LabelZh: "电池均衡电压（QBEQI）", ValueType: "number"},
		{Name: "pi30_beqi_timeout_min", Unit: "min", LabelZh: "电池均衡超时（QBEQI）", ValueType: "number"},
		{Name: "pi30_beqi_active", Unit: "", LabelZh: "电池均衡进行中（QBEQI）", ValueType: "boolean"},
		{Name: "pi30_beqi_elapsed_h", Unit: "h", LabelZh: "电池均衡已进行时长（QBEQI）", ValueType: "number"},
		// QMCHGCR
		{Name: "pi30_mchgcr_allowed_currents", Unit: "", LabelZh: "允许的最大充电电流列表（QMCHGCR）", ValueType: "string"},
		{Name: "pi30_mchgcr_allowed_current_count", Unit: "", LabelZh: "最大充电电流可选值数量（QMCHGCR）", ValueType: "number"},
		{Name: "pi30_mchgcr_allowed_current_min", Unit: "A", LabelZh: "最大充电电流可选最小值（QMCHGCR）", ValueType: "number"},
		{Name: "pi30_mchgcr_allowed_current_max", Unit: "A", LabelZh: "最大充电电流可选最大值（QMCHGCR）", ValueType: "number"},
		// QMUCHGCR
		{Name: "pi30_muchgcr_allowed_currents", Unit: "", LabelZh: "允许的市电充电电流列表（QMUCHGCR）", ValueType: "string"},
		{Name: "pi30_muchgcr_allowed_current_count", Unit: "", LabelZh: "市电充电电流可选值数量（QMUCHGCR）", ValueType: "number"},
		{Name: "pi30_muchgcr_allowed_current_min", Unit: "A", LabelZh: "市电充电电流可选最小值（QMUCHGCR）", ValueType: "number"},
		{Name: "pi30_muchgcr_allowed_current_max", Unit: "A", LabelZh: "市电充电电流可选最大值（QMUCHGCR）", ValueType: "number"},
	}
}
