package drivers

import (
	"errors"
	"strconv"
	"testing"
)

// ============================================================================
// Techfine 机型（QPRTL）与工作模式/优先级编解码测试
// ============================================================================
// 所有测试名以 TestTechfineMachine 开头，可用
//   go test ./internal/drivers -run TechfineMachine -count=1
// 单独运行。事实来源：analysis/solarplug-esphome/docs/protocol/COMPATIBILITY.md
// “Model Profile” 与厂商工具 HEEP1_ViewModel.cs（SerialCommunicationService.MachineType）。

func TestTechfineMachineTypeFromQPRTLMapping(t *testing.T) {
	cases := []struct {
		raw  string
		want TechfineMachineType
		code string
	}{
		{"(HPVINV01\r", TechfineMachineA, "HPVINV01"},
		{"(HPVINV02\r", TechfineMachineB, "HPVINV02"},
		{"(HPVINV03\r", TechfineMachineC, "HPVINV03"},
		{"(HPVINV04\r", TechfineMachineD, "HPVINV04"},
		{"(HPVINV05\r", TechfineMachineB, "HPVINV05"},
		{"(HPVINV08\r", TechfineMachineF, "HPVINV08"},
		{"HPVINV02", TechfineMachineB, "HPVINV02"},
		{" (HPVINV08\r\n", TechfineMachineF, "HPVINV08"},
		// 未知/未收录的机型码必须落到 Unknown，不能猜测。
		{"(HPVINV06\r", TechfineMachineUnknown, "HPVINV06"},
		{"(HPVINV07\r", TechfineMachineUnknown, "HPVINV07"},
		{"(LPVINV02\r", TechfineMachineUnknown, "LPVINV02"},
		{"(VQ3024\r", TechfineMachineUnknown, "VQ3024"},
		{"(POW-HVM6.2KP\r", TechfineMachineUnknown, "POW-HVM6.2KP"},
		{"", TechfineMachineUnknown, ""},
		{"(\r", TechfineMachineUnknown, ""},
		{"(hpvinv02\r", TechfineMachineUnknown, "hpvinv02"}, // 大小写敏感，不静默糊弄
	}
	for _, c := range cases {
		if got := TechfineMachineTypeFromQPRTL(c.raw); got != c.want {
			t.Errorf("TechfineMachineTypeFromQPRTL(%q) = %v, want %v", c.raw, got, c.want)
		}
		if c.want != TechfineMachineUnknown && !c.want.Known() {
			t.Errorf("machine %v should be Known()", c.want)
		}
	}

	labels := []struct {
		machine TechfineMachineType
		str     string
		labelZh string
		known   bool
	}{
		{TechfineMachineA, "A", "A 型", true},
		{TechfineMachineB, "B", "B 型", true},
		{TechfineMachineC, "C", "C 型", true},
		{TechfineMachineD, "D", "D 型", true},
		{TechfineMachineF, "F", "F 型", true},
		{TechfineMachineUnknown, "unknown", "未知机型", false},
		{TechfineMachineType(99), "unknown", "未知机型", false},
		{TechfineMachineType(-1), "unknown", "未知机型", false},
	}
	for _, l := range labels {
		if got := l.machine.String(); got != l.str {
			t.Errorf("machine %d String() = %q, want %q", int(l.machine), got, l.str)
		}
		if got := l.machine.LabelZh(); got != l.labelZh {
			t.Errorf("machine %d LabelZh() = %q, want %q", int(l.machine), got, l.labelZh)
		}
		if got := l.machine.Known(); got != l.known {
			t.Errorf("machine %d Known() = %v, want %v", int(l.machine), got, l.known)
		}
	}
}

func TestTechfineMachineParseQPRTL(t *testing.T) {
	info, err := ParseTechfineQPRTL([]byte("(HPVINV02\r"))
	if err != nil {
		t.Fatalf("ParseTechfineQPRTL: %v", err)
	}
	if info.Machine != TechfineMachineB || info.ModelCode != "HPVINV02" {
		t.Fatalf("got {%v %q}, want {B HPVINV02}", info.Machine, info.ModelCode)
	}

	// 合法应答但机型未知：解析成功，Machine=Unknown，ModelCode 保留原始码。
	info, err = ParseTechfineQPRTL([]byte("(HPVINV07\r"))
	if err != nil {
		t.Fatalf("ParseTechfineQPRTL unknown code: %v", err)
	}
	if info.Machine != TechfineMachineUnknown || info.ModelCode != "HPVINV07" {
		t.Fatalf("got {%v %q}, want {unknown HPVINV07}", info.Machine, info.ModelCode)
	}

	// ParseTechfineQPRTL 严格要求响应帧以 '(' 开头；已切好的裸机型码由
	// TechfineMachineTypeFromQPRTL 处理（不用于帧解析）。
	if _, err := ParseTechfineQPRTL([]byte("HPVINV08")); err == nil {
		t.Fatal("ParseTechfineQPRTL(bare code) = nil error, want missing-'(' error")
	}
	if got := TechfineMachineTypeFromQPRTL("HPVINV08"); got != TechfineMachineF {
		t.Fatalf("TechfineMachineTypeFromQPRTL(HPVINV08) = %v, want F", got)
	}

	for _, raw := range []string{"", "(\r", "HPVINV02\r", "(HPVINV02 123\r", "(  \r", "(HPVINV02\x00\r"} {
		if raw == "(HPVINV02\x00\r" {
			// NUL 属于允许的尾部控制字符。
			if _, err := ParseTechfineQPRTL([]byte(raw)); err != nil {
				t.Errorf("ParseTechfineQPRTL(%q) unexpected error: %v", raw, err)
			}
			continue
		}
		if _, err := ParseTechfineQPRTL([]byte(raw)); err == nil {
			t.Errorf("ParseTechfineQPRTL(%q) = nil error, want malformed-frame error", raw)
		}
	}
}

func TestTechfineMachineOutputPriorityCodes(t *testing.T) {
	type mapping struct {
		option string
		code   int
	}
	groups := []struct {
		name             string
		machines         []TechfineMachineType
		valid            []mapping
		invalidCodes     []int
		undefinedOptions []string
		refusedOptions   []string
		decodeOnly       []mapping
	}{
		{
			name:             "A/C",
			machines:         []TechfineMachineType{TechfineMachineA, TechfineMachineC},
			valid:            []mapping{{"UTI", 0}, {"SUB", 1}, {"SBU", 2}},
			invalidCodes:     []int{-1, 3, 4},
			undefinedOptions: []string{"PEC", "SUF"},
		},
		{
			name:             "B/D",
			machines:         []TechfineMachineType{TechfineMachineB, TechfineMachineD},
			valid:            []mapping{{"SUB", 0}, {"SBU", 1}, {"PEC", 3}},
			invalidCodes:     []int{-1, 2, 4},
			undefinedOptions: []string{"UTI", "SUF"},
		},
		{
			name:             "F",
			machines:         []TechfineMachineType{TechfineMachineF},
			valid:            []mapping{{"SUB", 0}, {"SBU", 1}, {"PEC", 3}},
			invalidCodes:     []int{-1, 4},
			undefinedOptions: []string{"UTI"},
			refusedOptions:   []string{"SUF"},
			decodeOnly:       []mapping{{"SUF", 2}},
		},
	}
	for _, g := range groups {
		for _, m := range g.machines {
			for _, v := range g.valid {
				code, err := EncodeTechfineOutputPriority(m, v.option)
				if err != nil {
					t.Errorf("%s/%s: Encode(%q) error: %v", g.name, m, v.option, err)
					continue
				}
				if code != v.code {
					t.Errorf("%s/%s: Encode(%q) = %d, want %d", g.name, m, v.option, code, v.code)
				}
				option, err := DecodeTechfineOutputPriority(m, v.code)
				if err != nil || option != v.option {
					t.Errorf("%s/%s: Decode(%d) = %q,%v, want %q", g.name, m, v.code, option, err, v.option)
				}
			}
			for _, code := range g.invalidCodes {
				if option, err := DecodeTechfineOutputPriority(m, code); err == nil {
					t.Errorf("%s/%s: Decode(%d) = %q,nil, want error", g.name, m, code, option)
				}
			}
			for _, option := range g.undefinedOptions {
				if code, err := EncodeTechfineOutputPriority(m, option); err == nil {
					t.Errorf("%s/%s: Encode(%q) = %d,nil, want error", g.name, m, option, code)
				}
			}
			for _, option := range g.refusedOptions {
				if code, err := EncodeTechfineOutputPriority(m, option); err == nil {
					t.Errorf("%s/%s: Encode(%q) = %d,nil, want refusal", g.name, m, option, code)
				}
			}
			for _, v := range g.decodeOnly {
				option, err := DecodeTechfineOutputPriority(m, v.code)
				if err != nil || option != v.option {
					t.Errorf("%s/%s: Decode(%d) = %q,%v, want %q (decode-only)", g.name, m, v.code, option, err, v.option)
				}
			}
		}
	}

	// 选项输入只做首尾空白与大小写归一，不改变码表语义。
	if code, err := EncodeTechfineOutputPriority(TechfineMachineB, " sbu "); err != nil || code != 1 {
		t.Errorf("Encode(B, \" sbu \") = %d,%v, want 1", code, err)
	}
}

func TestTechfineMachineChargePriorityCodes(t *testing.T) {
	type mapping struct {
		option string
		code   int
	}
	groups := []struct {
		name             string
		machines         []TechfineMachineType
		valid            []mapping
		invalidCodes     []int
		undefinedOptions []string
		refusedOptions   []string
		decodeOnly       []mapping
	}{
		{
			name:     "A/C",
			machines: []TechfineMachineType{TechfineMachineA, TechfineMachineC},
			// 0=CUT 不提供写入（COMPATIBILITY: 1 CSO, 2 SNU, 3 OSO）。
			valid:            []mapping{{"CSO", 1}, {"SNU", 2}, {"OSO", 3}},
			invalidCodes:     []int{-1, 4},
			undefinedOptions: []string{"SOR"},
			refusedOptions:   []string{"CUT"},
			decodeOnly:       []mapping{{"CUT", 0}},
		},
		{
			name:     "B/D/F",
			machines: []TechfineMachineType{TechfineMachineB, TechfineMachineD, TechfineMachineF},
			// 0 CSO, 1 SNU, 2 OSO, 3 SOR（扩展）。
			valid:            []mapping{{"CSO", 0}, {"SNU", 1}, {"OSO", 2}, {"SOR", 3}},
			invalidCodes:     []int{-1, 4},
			undefinedOptions: []string{"CUT", "SUR"},
		},
	}
	for _, g := range groups {
		for _, m := range g.machines {
			for _, v := range g.valid {
				code, err := EncodeTechfineChargePriority(m, v.option)
				if err != nil {
					t.Errorf("%s/%s: EncodeCharge(%q) error: %v", g.name, m, v.option, err)
					continue
				}
				if code != v.code {
					t.Errorf("%s/%s: EncodeCharge(%q) = %d, want %d", g.name, m, v.option, code, v.code)
				}
				option, err := DecodeTechfineChargePriority(m, v.code)
				if err != nil || option != v.option {
					t.Errorf("%s/%s: DecodeCharge(%d) = %q,%v, want %q", g.name, m, v.code, option, err, v.option)
				}
			}
			for _, code := range g.invalidCodes {
				if option, err := DecodeTechfineChargePriority(m, code); err == nil {
					t.Errorf("%s/%s: DecodeCharge(%d) = %q,nil, want error", g.name, m, code, option)
				}
			}
			for _, option := range g.undefinedOptions {
				if code, err := EncodeTechfineChargePriority(m, option); err == nil {
					t.Errorf("%s/%s: EncodeCharge(%q) = %d,nil, want error", g.name, m, option, code)
				}
			}
			for _, option := range g.refusedOptions {
				if code, err := EncodeTechfineChargePriority(m, option); err == nil {
					t.Errorf("%s/%s: EncodeCharge(%q) = %d,nil, want refusal", g.name, m, option, code)
				}
			}
			for _, v := range g.decodeOnly {
				option, err := DecodeTechfineChargePriority(m, v.code)
				if err != nil || option != v.option {
					t.Errorf("%s/%s: DecodeCharge(%d) = %q,%v, want %q (decode-only)", g.name, m, v.code, option, err, v.option)
				}
			}
		}
	}
}

func TestTechfineMachinePriorityOptions(t *testing.T) {
	cases := []struct {
		machine TechfineMachineType
		output  []string
		charge  []string
	}{
		{TechfineMachineA, []string{"UTI", "SUB", "SBU"}, []string{"CSO", "SNU", "OSO"}},
		{TechfineMachineC, []string{"UTI", "SUB", "SBU"}, []string{"CSO", "SNU", "OSO"}},
		{TechfineMachineB, []string{"SUB", "SBU", "PEC"}, []string{"CSO", "SNU", "OSO", "SOR"}},
		{TechfineMachineD, []string{"SUB", "SBU", "PEC"}, []string{"CSO", "SNU", "OSO", "SOR"}},
		// F 型可写选项不含 SUF（仅读回识别）。
		{TechfineMachineF, []string{"SUB", "SBU", "PEC"}, []string{"CSO", "SNU", "OSO", "SOR"}},
	}
	for _, c := range cases {
		outOpts, err := TechfineOutputPriorityOptions(c.machine)
		if err != nil {
			t.Fatalf("%s: TechfineOutputPriorityOptions: %v", c.machine, err)
		}
		if len(outOpts) != len(c.output) {
			t.Errorf("%s: output options = %+v, want %v", c.machine, outOpts, c.output)
		}
		for i, want := range c.output {
			if outOpts[i].Option != want {
				t.Errorf("%s: output option[%d] = %q, want %q", c.machine, i, outOpts[i].Option, want)
			}
			code, err := EncodeTechfineOutputPriority(c.machine, outOpts[i].Option)
			if err != nil || code != outOpts[i].Code {
				t.Errorf("%s: option %q code %d inconsistent with Encode (%d,%v)", c.machine, outOpts[i].Option, outOpts[i].Code, code, err)
			}
			if outOpts[i].LabelZh == "" {
				t.Errorf("%s: output option %q has empty LabelZh", c.machine, outOpts[i].Option)
			}
		}
		chargeOpts, err := TechfineChargePriorityOptions(c.machine)
		if err != nil {
			t.Fatalf("%s: TechfineChargePriorityOptions: %v", c.machine, err)
		}
		if len(chargeOpts) != len(c.charge) {
			t.Errorf("%s: charge options = %+v, want %v", c.machine, chargeOpts, c.charge)
		}
		for i, want := range c.charge {
			if chargeOpts[i].Option != want {
				t.Errorf("%s: charge option[%d] = %q, want %q", c.machine, i, chargeOpts[i].Option, want)
			}
			code, err := EncodeTechfineChargePriority(c.machine, chargeOpts[i].Option)
			if err != nil || code != chargeOpts[i].Code {
				t.Errorf("%s: charge option %q code %d inconsistent with Encode (%d,%v)", c.machine, chargeOpts[i].Option, chargeOpts[i].Code, code, err)
			}
		}
	}
}

func TestTechfineMachinePriorityFrames(t *testing.T) {
	cases := []struct {
		machine TechfineMachineType
		option  string
		frame   string
	}{
		{TechfineMachineA, "UTI", "POP00"},
		{TechfineMachineA, "SUB", "POP01"},
		{TechfineMachineA, "SBU", "POP02"},
		{TechfineMachineB, "SUB", "POP00"},
		{TechfineMachineB, "SBU", "POP01"},
		{TechfineMachineB, "PEC", "POP03"},
		{TechfineMachineF, "SUB", "POP00"},
		{TechfineMachineF, "SBU", "POP01"},
		{TechfineMachineF, "PEC", "POP03"},
	}
	for _, c := range cases {
		got, err := TechfineOutputPriorityFrame(c.machine, c.option)
		if err != nil || got != c.frame {
			t.Errorf("%s/%s: frame = %q,%v, want %q", c.machine, c.option, got, err, c.frame)
		}
	}
	chargeCases := []struct {
		machine TechfineMachineType
		option  string
		frame   string
	}{
		{TechfineMachineA, "CSO", "PCP01"},
		{TechfineMachineA, "SNU", "PCP02"},
		{TechfineMachineA, "OSO", "PCP03"},
		{TechfineMachineB, "CSO", "PCP00"},
		{TechfineMachineB, "SNU", "PCP01"},
		{TechfineMachineB, "OSO", "PCP02"},
		{TechfineMachineB, "SOR", "PCP03"},
		{TechfineMachineF, "OSO", "PCP02"},
	}
	for _, c := range chargeCases {
		got, err := TechfineChargePriorityFrame(c.machine, c.option)
		if err != nil || got != c.frame {
			t.Errorf("%s/%s: frame = %q,%v, want %q", c.machine, c.option, got, err, c.frame)
		}
	}
	// 危险组合绝不能被编码：F 型 SUF / B 型不存在 POP02=SBU 的映射。
	if frame, err := TechfineOutputPriorityFrame(TechfineMachineF, "SUF"); err == nil {
		t.Errorf("F/SUF encoded as %q, must be refused (POP02 feeds the grid)", frame)
	}
	if _, err := TechfineOutputPriorityFrame(TechfineMachineB, "UTI"); err == nil {
		t.Error("B/UTI must be refused (B has no UTI code)")
	}
	if _, err := TechfineChargePriorityFrame(TechfineMachineA, "CUT"); err == nil {
		t.Error("A/CUT must be refused (CUT is not offered)")
	}
	if _, err := TechfineChargePriorityFrame(TechfineMachineA, "SOR"); err == nil {
		t.Error("A/SOR must be refused (A/C has no SOR)")
	}
}

// 2027-01-02 实测：QPRTL → (HPVINV02（机型 B），HEEP1 样本
// (1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 056.0 055.0 044.0 010 0 0。
// 字段 0 = 1 在 B 型是 SBU、充电码 2 在 B 型是 OSO；EHome 当前 parseHEEP1Packed 用固定
// A/C 码表会显示成 SUB / SNU。本用例锁定正确的机型映射，防止再次按 A/C 码表误读/误写。
func TestTechfineMachineMeasuredDeviceReadback(t *testing.T) {
	info, err := ParseTechfineQPRTL([]byte("(HPVINV02\r"))
	if err != nil {
		t.Fatalf("ParseTechfineQPRTL: %v", err)
	}
	if info.Machine != TechfineMachineB {
		t.Fatalf("QPRTL (HPVINV02 => %v, want B", info.Machine)
	}

	fields, err := techfineSplitFields([]byte("(1 060 002 1021111 220 002 1 0 1 0 0 010 020 095 050 058.4 058.0 044.0 010 0 0 \r"))
	if err != nil {
		t.Fatalf("techfineSplitFields: %v", err)
	}
	if len(fields) != 21 {
		t.Fatalf("fixture has %d fields, want 21", len(fields))
	}

	workCode, err := strconv.Atoi(fields[0])
	if err != nil {
		t.Fatalf("HEEP1[0] = %q is not an integer: %v", fields[0], err)
	}
	if workCode != 1 {
		t.Fatalf("HEEP1[0] = %d, fixture expects 1", workCode)
	}
	mode, err := DecodeTechfineOutputPriority(info.Machine, workCode)
	if err != nil || mode != "SBU" {
		t.Fatalf("DecodeTechfineOutputPriority(B, 1) = %q,%v, want SBU", mode, err)
	}
	// 旧代码（固定 A/C 码表）会得到 SUB —— 这正是必须修复的错读。
	legacyMode, err := DecodeTechfineOutputPriority(TechfineMachineA, workCode)
	if err != nil || legacyMode != "SUB" {
		t.Fatalf("DecodeTechfineOutputPriority(A, 1) = %q,%v, want SUB (legacy A/C table)", legacyMode, err)
	}
	// 旧 set_work_mode 的 SBU 是 POP02；B 型必须编码成 POP01，绝不能落到 POP02。
	if frame, err := TechfineOutputPriorityFrame(info.Machine, "SBU"); err != nil || frame != "POP01" {
		t.Fatalf("TechfineOutputPriorityFrame(B, SBU) = %q,%v, want POP01", frame, err)
	}
	if _, err := EncodeTechfineOutputPriority(info.Machine, "UTI"); err == nil {
		t.Fatal("EncodeTechfineOutputPriority(B, UTI) succeeded, want error (B has no UTI)")
	}

	// HEEP1 packedB（fields[5] = "002"）末位是充电优先码：B 型 2 = OSO。
	packedB := fields[5]
	if len(packedB) != 3 {
		t.Fatalf("HEEP1 packedB = %q, want 3 digits", packedB)
	}
	chargeCode := int(packedB[len(packedB)-1] - '0')
	if chargeCode != 2 {
		t.Fatalf("HEEP1 charge code = %d, fixture expects 2", chargeCode)
	}
	charge, err := DecodeTechfineChargePriority(info.Machine, chargeCode)
	if err != nil || charge != "OSO" {
		t.Fatalf("DecodeTechfineChargePriority(B, 2) = %q,%v, want OSO", charge, err)
	}
	legacyCharge, err := DecodeTechfineChargePriority(TechfineMachineA, chargeCode)
	if err != nil || legacyCharge != "SNU" {
		t.Fatalf("DecodeTechfineChargePriority(A, 2) = %q,%v, want SNU (legacy A/C table)", legacyCharge, err)
	}
}

func TestTechfineMachineUnknownFailsClosed(t *testing.T) {
	unknowns := []TechfineMachineType{TechfineMachineUnknown, TechfineMachineType(-1), TechfineMachineType(99)}
	for _, m := range unknowns {
		if _, err := EncodeTechfineOutputPriority(m, "SBU"); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: EncodeOutput err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := DecodeTechfineOutputPriority(m, 1); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: DecodeOutput err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := EncodeTechfineChargePriority(m, "CSO"); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: EncodeCharge err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := DecodeTechfineChargePriority(m, 0); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: DecodeCharge err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := TechfineOutputPriorityOptions(m); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: OutputOptions err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := TechfineChargePriorityOptions(m); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: ChargeOptions err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := TechfineOutputPriorityFrame(m, "SBU"); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: OutputFrame err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if _, err := TechfineChargePriorityFrame(m, "CSO"); !errors.Is(err, ErrTechfineMachineUnknown) {
			t.Errorf("%v: ChargeFrame err = %v, want ErrTechfineMachineUnknown", m, err)
		}
		if m.Known() {
			t.Errorf("%v: Known() = true, want false", m)
		}
	}
}
