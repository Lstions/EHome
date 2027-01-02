package drivers

import (
	"errors"
	"fmt"
	"strings"
)

// ============================================================================
// Techfine GB3024 机型（QPRTL）与工作模式/优先级编解码
// ============================================================================
//
// 背景（证据见 analysis/EHome_Techfine_能力对照.md §5、
// analysis/solarplug-esphome/docs/protocol/COMPATIBILITY.md 与厂商工具
// TQF-AllInOne/WpfApp1/Command/Comand_GB3024/HEEP1_ViewModel.cs）：
//
//   - QPRTL 应答是机型码字符串（实测 "(HPVINV02"），不是数字；
//   - 机型决定同一个数字码的含义：POP（输出源优先，即 EHome 的 set_work_mode）
//     与 PCP（充电优先，HEEP1 packedB 的充电码）；
//   - 实测 Techfine VMII-6200（QPRTL → (HPVINV02 → 机型 B）的 HEEP1[0] = 1 是
//     SBU（不是 EHome 旧固定码表给出的 SUB），HEEP1 充电码 2 是 OSO（不是 SNU）。
//
// 本文件只提供**纯函数**，不持有任何机型状态。TechfineInverterDriver 是注册表
// 里的全局单例（builtin.go 只注册一次），任何 driver 字段都会让多台逆变器串台；
// 机型必须按 edge device 隔离或由显式配置提供（见
// analysis/EHome_machine_type_design.md）。因此这里依赖机型的编解码在机型未知、
// 码值非法、选项不在该机型码表内时**一律返回 error**：绝不回退到某个机型的码表，
// 也绝不静默编码。

// ErrTechfineMachineUnknown 表示 QPRTL 尚未读取、机型码无法识别或不在已知码表内。
// 按机型编解码遇到它必须失败关闭，不能假设成 B 型码表。
var ErrTechfineMachineUnknown = errors.New("techfine machine type unknown")

// TechfineMachineType 是按 QPRTL 机型码划分的优先级码表族。
//
// 值以 0 为 Unknown，便于零值 fail-closed（未赋值的机型不会被当成已知机型）。
type TechfineMachineType int

const (
	TechfineMachineUnknown TechfineMachineType = iota
	TechfineMachineA
	TechfineMachineB
	TechfineMachineC
	TechfineMachineD
	TechfineMachineF
)

// String 返回稳定的机型标识（"A"/"B"/"C"/"D"/"F"/"unknown"），
// 可用于传感器 StringValue、日志与配置；未知或越界值一律返回 "unknown"。
func (m TechfineMachineType) String() string {
	switch m {
	case TechfineMachineA:
		return "A"
	case TechfineMachineB:
		return "B"
	case TechfineMachineC:
		return "C"
	case TechfineMachineD:
		return "D"
	case TechfineMachineF:
		return "F"
	default:
		return "unknown"
	}
}

// LabelZh 返回面向界面的中文标签。
func (m TechfineMachineType) LabelZh() string {
	switch m {
	case TechfineMachineA:
		return "A 型"
	case TechfineMachineB:
		return "B 型"
	case TechfineMachineC:
		return "C 型"
	case TechfineMachineD:
		return "D 型"
	case TechfineMachineF:
		return "F 型"
	default:
		return "未知机型"
	}
}

// Known 报告机型是否属于已知码表（A/B/C/D/F）。
func (m TechfineMachineType) Known() bool {
	return m == TechfineMachineA || m == TechfineMachineB || m == TechfineMachineC ||
		m == TechfineMachineD || m == TechfineMachineF
}

// TechfineQPRTLInfo 是 QPRTL 应答解析结果。
type TechfineQPRTLInfo struct {
	// Machine 是机型码表族；机型码不在已知列表时为 TechfineMachineUnknown（解析本身仍成功）。
	Machine TechfineMachineType
	// ModelCode 是归一化的原始机型码（去掉开头 '(' 与首尾空白/CR/NUL），例如 "HPVINV02"。
	ModelCode string
}

// TechfineMachineTypeFromQPRTL 把 QPRTL 应答文本（"(HPVINV02" 或已切好的
// "HPVINV02"）映射到机型。映射来自厂商工具 SerialCommunicationService.MachineType 与
// solarplug-esphome 的 machine_type_from_qprtl：
//
//	HPVINV01 → A
//	HPVINV02 / HPVINV05 → B
//	HPVINV03 → C
//	HPVINV04 → D
//	HPVINV08 → F
//	其他（含 HPVINV06 / HPVINV07、LPVINV02、空串、超时占位）→ Unknown
//
// 映射是精确且大小写敏感的：未知/畸形机型码绝不猜测。
func TechfineMachineTypeFromQPRTL(raw string) TechfineMachineType {
	switch normalizeTechfineQPRTLText(raw) {
	case "HPVINV01":
		return TechfineMachineA
	case "HPVINV02", "HPVINV05":
		return TechfineMachineB
	case "HPVINV03":
		return TechfineMachineC
	case "HPVINV04":
		return TechfineMachineD
	case "HPVINV08":
		return TechfineMachineF
	default:
		return TechfineMachineUnknown
	}
}

// normalizeTechfineQPRTLText 去掉首尾的 ASCII 空白/CR/LF/NUL 与开头的 '('。
func normalizeTechfineQPRTLText(raw string) string {
	s := strings.Trim(raw, " \t\r\n\x00")
	s = strings.TrimPrefix(s, "(")
	return strings.Trim(s, " \t\r\n\x00")
}

// isTechfineQPRTLCode 校验 QPRTL 机型码是可打印的字母/数字/下划线/连字符 token，
// 且同时含字母与数字。用于把 QPRTL 与带二进制 CRC 的 PI30 单字段应答区分开：
// 后者（如 QPI/QMOD 原始回包）含有非可打印 CRC 字节，不能落入 ParseData 的单字段兜底。
func isTechfineQPRTLCode(s string) bool {
	if len(s) < 2 || len(s) > 64 {
		return false
	}
	hasLetter, hasDigit := false, false
	for i := 0; i < len(s); i++ {
		c := s[i]
		switch {
		case c >= 'A' && c <= 'Z', c >= 'a' && c <= 'z':
			hasLetter = true
		case c >= '0' && c <= '9':
			hasDigit = true
		case c == '_' || c == '-':
		default:
			return false
		}
	}
	return hasLetter && hasDigit
}

// techfineKnownQPRTLModel 是 ParseData 无上下文兜底使用的严格判据：必须是合法
// 机型码格式且属于已知 QPRTL 机型。未知机型仍可由带命令上下文的 parseQPRTL 解析。
func techfineKnownQPRTLModel(s string) bool {
	return isTechfineQPRTLCode(s) && TechfineMachineTypeFromQPRTL(s).Known()
}

// ParseTechfineQPRTL 解析 QPRTL 原始应答字节：必须以 '(' 开头，且只能包含单个
// 机型码（无空格分隔的额外字段）。CR/LF/NUL 与首尾空白可有可无（ParseDataWithCommand
// / verifier 已在别处校验 CR 结尾）。
//
// 应答合法但机型码未知时返回 Machine=Unknown、ModelCode=原始码、err=nil；
// 帧畸形（空、缺 '('、多字段）返回 error。机型已知与否由调用方通过
// info.Machine.Known() 判断，任何写入都不得在 Unknown 上继续。
func ParseTechfineQPRTL(raw []byte) (TechfineQPRTLInfo, error) {
	text := strings.Trim(string(raw), " \t\r\n\x00")
	if text == "" {
		return TechfineQPRTLInfo{}, fmt.Errorf("techfine QPRTL: empty response")
	}
	if !strings.HasPrefix(text, "(") {
		return TechfineQPRTLInfo{}, fmt.Errorf("techfine QPRTL: response must start with '(', got %q", text)
	}
	code := strings.Trim(strings.TrimPrefix(text, "("), " \t\r\n\x00")
	if code == "" {
		return TechfineQPRTLInfo{}, fmt.Errorf("techfine QPRTL: missing model code")
	}
	if strings.ContainsAny(code, " \t\r\n") {
		return TechfineQPRTLInfo{}, fmt.Errorf("techfine QPRTL: expected a single model code, got %q", code)
	}
	return TechfineQPRTLInfo{
		Machine:   TechfineMachineTypeFromQPRTL(code),
		ModelCode: code,
	}, nil
}

// TechfinePriorityOption 是某机型下可由 EHome 编码的优先级选项。
type TechfinePriorityOption struct {
	// Option 是稳定选项名：输出优先 UTI/SUB/SBU/PEC（F 型另有只读识别的 SUF），
	// 充电优先 CSO/SNU/OSO/SOR（A/C 型另有只读识别的 CUT）。
	Option string
	// Code 是 POP/PCP 指令里的两位十进制码值（0..3）。
	Code int
	// LabelZh 是中文界面标签。
	LabelZh string
}

type techfinePriorityKind int

const (
	techfinePriorityOutput techfinePriorityKind = iota
	techfinePriorityCharge
)

// techfinePriorityEntry 同时描述可写选项与只读识别项：
//   - Offered=true：可编码（EHome 可提供写入）；
//   - Offered=false：仅用于读回识别（如 F 型码 2=SUF、A/C 型充电码 0=CUT），
//     编码时必须拒绝并说明原因（Refusal）。
type techfinePriorityEntry struct {
	Option  string
	Code    int
	LabelZh string
	Offered bool
	Refusal string
}

// 码表来源：analysis/solarplug-esphome/docs/protocol/COMPATIBILITY.md「Model Profile」
// 与 solarplug_codec.cpp 的 output_table / charger_table；厂商工具 HEEP1_ViewModel.cs
// 的 WorkingMode / ChargingPriority / getSelectedToCommad 交叉印证。
var (
	// A/C：0 UTI / 1 SUB / 2 SBU（无 UTI 之外的扩展，无 PEC）。
	techfineOutputPriorityAC = []techfinePriorityEntry{
		{Option: "UTI", Code: 0, LabelZh: "市电优先", Offered: true},
		{Option: "SUB", Code: 1, LabelZh: "太阳能优先", Offered: true},
		{Option: "SBU", Code: 2, LabelZh: "电池优先", Offered: true},
	}
	// B/D：0 SUB / 1 SBU / 3 PEC（没有 UTI，也没有可用的 2；同族固件的 2 是 SUF）。
	techfineOutputPriorityBD = []techfinePriorityEntry{
		{Option: "SUB", Code: 0, LabelZh: "太阳能优先", Offered: true},
		{Option: "SBU", Code: 1, LabelZh: "电池优先", Offered: true},
		{Option: "PEC", Code: 3, LabelZh: "PEC 模式（扩展，CT）", Offered: true},
	}
	// F：0 SUB / 1 SBU / 2 SUF / 3 PEC。2=SUF 只用于读回识别：
	// 参考实现明确标注 SUF（POP02）会向电网馈电、从不提供写入。
	techfineOutputPriorityF = []techfinePriorityEntry{
		{Option: "SUB", Code: 0, LabelZh: "太阳能优先", Offered: true},
		{Option: "SBU", Code: 1, LabelZh: "电池优先", Offered: true},
		{Option: "SUF", Code: 2, LabelZh: "SUF（并网馈电，仅识别）", Offered: false,
			Refusal: "SUF (POP02) feeds power to the grid and is never offered"},
		{Option: "PEC", Code: 3, LabelZh: "PEC 模式（扩展，CT）", Offered: true},
	}
	// A/C 充电优先：1 CSO / 2 SNU / 3 OSO；0=CUT 仅保留读回识别，不提供写入。
	techfineChargePriorityAC = []techfinePriorityEntry{
		{Option: "CSO", Code: 1, LabelZh: "CSO（太阳能优先充电）", Offered: true},
		{Option: "SNU", Code: 2, LabelZh: "SNU（太阳能与市电充电）", Offered: true},
		{Option: "OSO", Code: 3, LabelZh: "OSO（仅太阳能充电）", Offered: true},
		{Option: "CUT", Code: 0, LabelZh: "CUT（仅识别）", Offered: false,
			Refusal: "CUT (PCP00) is not offered on machine type A/C"},
	}
	// B/D/F 充电优先：0 CSO / 1 SNU / 2 OSO / 3 SOR（3 为扩展项）。
	techfineChargePriorityBDF = []techfinePriorityEntry{
		{Option: "CSO", Code: 0, LabelZh: "CSO（太阳能优先充电）", Offered: true},
		{Option: "SNU", Code: 1, LabelZh: "SNU（太阳能与市电充电）", Offered: true},
		{Option: "OSO", Code: 2, LabelZh: "OSO（仅太阳能充电）", Offered: true},
		{Option: "SOR", Code: 3, LabelZh: "SOR（扩展充电优先）", Offered: true},
	}
)

func techfinePriorityTable(machine TechfineMachineType, kind techfinePriorityKind) ([]techfinePriorityEntry, error) {
	switch machine {
	case TechfineMachineA, TechfineMachineC:
		if kind == techfinePriorityOutput {
			return techfineOutputPriorityAC, nil
		}
		return techfineChargePriorityAC, nil
	case TechfineMachineB, TechfineMachineD:
		if kind == techfinePriorityOutput {
			return techfineOutputPriorityBD, nil
		}
		return techfineChargePriorityBDF, nil
	case TechfineMachineF:
		if kind == techfinePriorityOutput {
			return techfineOutputPriorityF, nil
		}
		return techfineChargePriorityBDF, nil
	default:
		return nil, fmt.Errorf("%w: %s（QPRTL 未读取或机型码未识别；禁止回退到其他机型码表）",
			ErrTechfineMachineUnknown, machine)
	}
}

func techfinePriorityKindName(kind techfinePriorityKind) string {
	if kind == techfinePriorityOutput {
		return "output priority"
	}
	return "charge priority"
}

func encodeTechfinePriority(machine TechfineMachineType, kind techfinePriorityKind, option string) (int, error) {
	table, err := techfinePriorityTable(machine, kind)
	if err != nil {
		return 0, err
	}
	name := techfinePriorityKindName(kind)
	want := strings.ToUpper(strings.TrimSpace(option))
	for _, entry := range table {
		if entry.Option != want {
			continue
		}
		if !entry.Offered {
			return 0, fmt.Errorf("techfine machine %s: %s %q (code %d) is not encodable: %s",
				machine, name, entry.Option, entry.Code, entry.Refusal)
		}
		return entry.Code, nil
	}
	return 0, fmt.Errorf("techfine machine %s: %s %q is not defined for this machine type", machine, name, option)
}

func decodeTechfinePriority(machine TechfineMachineType, kind techfinePriorityKind, code int) (string, error) {
	table, err := techfinePriorityTable(machine, kind)
	if err != nil {
		return "", err
	}
	for _, entry := range table {
		if entry.Code == code {
			// 只读识别项（Offered=false）也返回稳定名字，供回读显示/诊断；
			// 是否允许写入由 Encode* 单独拒绝。
			return entry.Option, nil
		}
	}
	return "", fmt.Errorf("techfine machine %s: %s code %d is not defined for this machine type",
		machine, techfinePriorityKindName(kind), code)
}

func techfinePriorityOptions(machine TechfineMachineType, kind techfinePriorityKind) ([]TechfinePriorityOption, error) {
	table, err := techfinePriorityTable(machine, kind)
	if err != nil {
		return nil, err
	}
	out := make([]TechfinePriorityOption, 0, len(table))
	for _, entry := range table {
		if !entry.Offered {
			continue
		}
		out = append(out, TechfinePriorityOption{Option: entry.Option, Code: entry.Code, LabelZh: entry.LabelZh})
	}
	return out, nil
}

// TechfineOutputPriorityOptions 返回该机型下可写入的输出源优先（工作模式）选项，
// 顺序与厂商/参考实现的编码表一致；未知机型返回 ErrTechfineMachineUnknown。
func TechfineOutputPriorityOptions(machine TechfineMachineType) ([]TechfinePriorityOption, error) {
	return techfinePriorityOptions(machine, techfinePriorityOutput)
}

// TechfineChargePriorityOptions 返回该机型下可写入的充电优先选项。
func TechfineChargePriorityOptions(machine TechfineMachineType) ([]TechfinePriorityOption, error) {
	return techfinePriorityOptions(machine, techfinePriorityCharge)
}

// EncodeTechfineOutputPriority 把输出源优先/工作模式选项（EHome 的 set_work_mode）
// 编码为该机型的 POP 码值（0..3）。
//
// 拒绝（返回 error）：机型 Unknown、选项不在该机型码表内（如 B/D 型没有 UTI）、
// 或选项只用于读回识别（F 型的 SUF 对应 POP02，会向电网馈电）。
func EncodeTechfineOutputPriority(machine TechfineMachineType, option string) (int, error) {
	return encodeTechfinePriority(machine, techfinePriorityOutput, option)
}

// DecodeTechfineOutputPriority 把该机型的 POP 码值解码为稳定选项名。
// 码值未在该机型码表中定义或机型 Unknown 时返回 error（不会回退到 A/C 码表）。
// F 型的 2 会解码为 "SUF"（可读回识别，但 EncodeTechfineOutputPriority 拒绝编码）。
func DecodeTechfineOutputPriority(machine TechfineMachineType, code int) (string, error) {
	return decodeTechfinePriority(machine, techfinePriorityOutput, code)
}

// EncodeTechfineChargePriority 把充电优先选项（PCP）编码为该机型的码值（0..3）。
// 拒绝：机型 Unknown、选项不在该机型码表内（如 A/C 型的 SOR、所有机型的 CUT 编码）、
// 或选项只用于读回识别（A/C 型的 CUT）。
func EncodeTechfineChargePriority(machine TechfineMachineType, option string) (int, error) {
	return encodeTechfinePriority(machine, techfinePriorityCharge, option)
}

// DecodeTechfineChargePriority 把该机型 HEEP1 充电码解码为稳定选项名。
// A/C 型的 0 会解码为 "CUT"（可读回识别，但编码被拒绝）；码值未定义或机型 Unknown 报错。
func DecodeTechfineChargePriority(machine TechfineMachineType, code int) (string, error) {
	return decodeTechfinePriority(machine, techfinePriorityCharge, code)
}

// TechfineOutputPriorityFrame 返回不带 CRC/CR 的 ASCII 负载（如 "POP00"），
// 交给 techfineSettingFrame 组帧。非法机型/选项返回 error，不会产生 POP 帧。
func TechfineOutputPriorityFrame(machine TechfineMachineType, option string) (string, error) {
	code, err := EncodeTechfineOutputPriority(machine, option)
	if err != nil {
		return "", err
	}
	return fmt.Sprintf("POP%02d", code), nil
}

// TechfineChargePriorityFrame 返回不带 CRC/CR 的 ASCII 负载（如 "PCP01"）。
func TechfineChargePriorityFrame(machine TechfineMachineType, option string) (string, error) {
	code, err := EncodeTechfineChargePriority(machine, option)
	if err != nil {
		return "", err
	}
	return fmt.Sprintf("PCP%02d", code), nil
}
