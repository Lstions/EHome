package drivers

import (
	"encoding/hex"
	"strings"
	"testing"
)

// ============================================================================
// PI30 只读协议测试
// ============================================================================
//
// 真机样本来源：analysis/real_inverter_pi30.json 与 analysis/real_inverter_pi30_retry.json
// （2027-01-02，Techfine VMII-6200，2400 8N1）。下列 *_H 常量是抓包里的原始 hex（含 CRC 与 CR）。
// QID / QSID 属于设备身份信息：**不把真实抓包值写进测试**，改为等长（14 / 22 位）全零脱敏帧，
// 由本文件的帧构造器现场生成。
// ============================================================================

// 真机应答原始 hex（CRC 已按调整规则核对）。
const (
	pi30ReplyHexQPI      = "28504933309a0b0d"                       // (PI30
	pi30ReplyHexQMN      = "28564d49492d36323030eb320d"             // (VMII-6200
	pi30ReplyHexQVFW     = "2856455246573a30303033302e30328e1c0d"   // (VERFW:00030.02
	pi30ReplyHexQVFW2    = "285645524657323a30303030302e3030b6db0d" // (VERFW2:00000.00
	pi30ReplyHexQMOD     = "2842e7c90d"                             // (B
	pi30ReplyHexQPIWS    = "283030303030303030303030303030303030303030303030303030303030303030ebe40d"
	pi30ReplyHexQPIGS    = "283232362e342034392e39203231392e382034392e392030323633203031353220303034203338372035312e3330203030322030373120303034322030312e34203232392e322030302e30302030303030302030313031303131302030302030302030303334302030313055f40d"
	pi30ReplyHexQPIRI    = "283232302e302032382e31203232302e302035302e302032382e31203632303020363230302034382e302034392e302034342e302035362e302035352e302032203032203036302031203120322039203031203020302035332e302031203123030d"
	pi30ReplyHexQFLAG    = "28456162757679446a6b787aeeeb0d"                                                       // (EabuvyDjkxz
	pi30ReplyHexQBEQI    = "2830203036302030333020303630203033302035382e343020303030203132302030203030303022ec0d" // (0 060 030 060 030 58.40 000 120 0 0000
	pi30ReplyHexQMCHGCR  = "2830313020303230203033302030343020303530203036302030373020303830914c0d"
	pi30ReplyHexQMUCHGCR = "28303032203031302030323020303330203034302030353020303630ac5f0d"
)

// 真机发送帧（tx_hex）与发送应答样本的负载文本（不含 CRC/CR，仅用于构造畸形帧）。
var pi30CapturedTX = map[string]string{
	"QPI":      "515049beac0d",
	"QMN":      "514d4ebb640d",
	"QVFW":     "5156465762990d",
	"QVFW2":    "5156465732c3f50d",
	"QMOD":     "514d4f4449c10d",
	"QPIWS":    "5150495753b4da0d",
	"QPIGS":    "5150494753b7a90d",
	"QPIRI":    "5150495249f8540d",
	"QFLAG":    "51464c414798740d",
	"QBEQI":    "51424551492ea90d",
	"QMCHGCR":  "514d4348474352d8550d",
	"QMUCHGCR": "514d55434847435226340d",
	"QID":      "514944d6ea0d",
	"QSID":     "51534944bb050d",
}

const (
	pi30QPIGSPayload = "(226.4 49.9 219.8 49.9 0263 0152 004 387 51.30 002 071 0042 01.4 229.2 00.00 00000 01010110 00 00 00340 010"
	pi30QPIRIPayload = "(220.0 28.1 220.0 50.0 28.1 6200 6200 48.0 49.0 44.0 56.0 55.0 2 02 060 1 1 2 9 01 0 0 53.0 1 1"
	pi30QBEQIPayload = "(0 060 030 060 030 58.40 000 120 0 0000"
)

func pi30TestHex(t *testing.T, h string) []byte {
	t.Helper()
	b, err := hex.DecodeString(h)
	if err != nil {
		t.Fatalf("bad fixture hex %q: %v", h, err)
	}
	return b
}

func pi30TestSensor(t *testing.T, data []SensorData, name string) SensorData {
	t.Helper()
	for _, s := range data {
		if s.Name == name {
			return s
		}
	}
	t.Fatalf("missing sensor %q (have %d sensors)", name, len(data))
	return SensorData{}
}

func pi30TestHasSensor(data []SensorData, name string) bool {
	for _, s := range data {
		if s.Name == name {
			return true
		}
	}
	return false
}

func pi30TestFloat(t *testing.T, data []SensorData, name string, want float64) {
	t.Helper()
	s := pi30TestSensor(t, data, name)
	diff := s.Value - want
	if diff < -1e-6 || diff > 1e-6 {
		t.Errorf("sensor %q = %v, want %v", name, s.Value, want)
	}
}

func pi30TestString(t *testing.T, data []SensorData, name, want string) {
	t.Helper()
	s := pi30TestSensor(t, data, name)
	if s.StringValue != want {
		t.Errorf("sensor %q StringValue = %q, want %q", name, s.StringValue, want)
	}
}

func pi30TestFields(t *testing.T, payload string) []string {
	t.Helper()
	if !strings.HasPrefix(payload, "(") {
		t.Fatalf("payload %q must start with (", payload)
	}
	return strings.Fields(payload[1:])
}

func pi30TestJoin(fields []string) string {
	return "(" + strings.Join(fields, " ")
}

// pi30TestReplaceField 返回把负载第 idx 个字段替换为 value 后的完整负载（带开头 '('）。
func pi30TestReplaceField(t *testing.T, payload string, idx int, value string) string {
	t.Helper()
	fields := pi30TestFields(t, payload)
	if idx < 0 || idx >= len(fields) {
		t.Fatalf("field %d out of range for %q", idx, payload)
	}
	fields[idx] = value
	return pi30TestJoin(fields)
}

// pi30TestParseBoth 同时走 WithCommand 与 WithWireHex，断言两条入口结果一致。
func pi30TestParseBoth(t *testing.T, actionID string, raw []byte) []SensorData {
	t.Helper()
	byID, err := ParseTechfinePi30WithCommand(raw, actionID)
	if err != nil {
		t.Fatalf("ParseTechfinePi30WithCommand(%s): %v", actionID, err)
	}
	c, ok := techfinePi30CommandByID[actionID]
	if !ok {
		t.Fatalf("action %q not in PI30 table", actionID)
	}
	byWire, err := ParseTechfinePi30WithWireHex(raw, c.FrameHex)
	if err != nil {
		t.Fatalf("ParseTechfinePi30WithWireHex(%s): %v", actionID, err)
	}
	if len(byID) != len(byWire) {
		t.Fatalf("%s: WithCommand produced %d sensors, WithWireHex produced %d", actionID, len(byID), len(byWire))
	}
	for i := range byID {
		if byID[i] != byWire[i] {
			t.Errorf("%s sensor[%d]: WithCommand=%+v WithWireHex=%+v", actionID, i, byID[i], byWire[i])
		}
	}
	return byID
}

// ============================================================================
// 1. 帧构造 / CRC 字节安全调整
// ============================================================================

func TestTechfinePi30FrameConstructionMatchesCapturedTX(t *testing.T) {
	if len(techfinePi30Commands) != 14 {
		t.Fatalf("PI30 command table has %d entries, want 14", len(techfinePi30Commands))
	}
	if len(pi30CapturedTX) != 14 {
		t.Fatalf("fixture table has %d entries, want 14", len(pi30CapturedTX))
	}
	for i := range techfinePi30Commands {
		c := &techfinePi30Commands[i]
		wantHex, ok := pi30CapturedTX[c.Query]
		if !ok {
			t.Errorf("%s: query %q has no captured tx frame", c.ID, c.Query)
			continue
		}
		frame := TechfinePi30Frame(c.Query)
		if got := hex.EncodeToString(frame); got != wantHex {
			t.Errorf("%s (%s): frame hex = %s, want captured %s", c.ID, c.Query, got, wantHex)
		}
		if got := TechfinePi30FrameHex(c.Query); got != wantHex {
			t.Errorf("%s (%s): FrameHex(%q) = %s, want %s", c.ID, c.Query, c.Query, got, wantHex)
		}
		if string(frame[:len(c.Query)]) != c.Query {
			t.Errorf("%s: frame does not start with ASCII query %q: % x", c.ID, c.Query, frame)
		}
		if len(frame) != len(c.Query)+3 {
			t.Errorf("%s: frame len = %d, want %d (query + 2 CRC + CR)", c.ID, len(frame), len(c.Query)+3)
		}
		if frame[len(frame)-1] != 0x0D {
			t.Errorf("%s: frame does not end with CR: % x", c.ID, frame)
		}
		if strings.HasPrefix(c.Query, "(") {
			t.Errorf("%s: TX query %q must not include '(' (only responses do)", c.ID, c.Query)
		}
		if c.FrameHex != wantHex {
			t.Errorf("%s: table FrameHex=%s, want captured %s", c.ID, c.FrameHex, wantHex)
		}
		if hex.EncodeToString(c.Frame) != wantHex {
			t.Errorf("%s: table Frame=% x, want captured %s", c.ID, c.Frame, wantHex)
		}
	}

	// QPI 发送帧与应答帧的明确向量（用户要求：QPI hex 必须为 28504933309a0b0d 或命令帧 hex）。
	if got := TechfinePi30FrameHex("QPI"); got != "515049beac0d" {
		t.Errorf("TechfinePi30FrameHex(QPI) = %s, want 515049beac0d", got)
	}
	body, err := TechfinePi30StripReply(pi30TestHex(t, pi30ReplyHexQPI))
	if err != nil {
		t.Fatalf("StripReply(QPI real reply): %v", err)
	}
	if string(body) != "(PI30" {
		t.Errorf("QPI reply body = %q, want %q", string(body), "(PI30")
	}
}

// TestTechfinePi30FrameAdjustsReservedCRCBytes 钉住 CRC 字节安全调整（0x28/0x0D/0x0A 各 +1）。
// QGMN 虽然本机超时、不在命令表里，但它的真机 tx_hex 恰好覆盖 0x28 -> 0x29 调整，是最硬的证据。
func TestTechfinePi30FrameAdjustsReservedCRCBytes(t *testing.T) {
	if got := crc16XMODEM([]byte("QGMN")); got != 0x4928 {
		t.Fatalf("crc16(QGMN) = 0x%04X, want 0x4928 (test premise)", got)
	}
	if got := crc16XMODEM([]byte("BC1")); got != 0x0D20 {
		t.Fatalf("crc16(BC1) = 0x%04X, want 0x0D20 (test premise)", got)
	}
	if got := crc16XMODEM([]byte("BC9")); got != 0x8C28 {
		t.Fatalf("crc16(BC9) = 0x%04X, want 0x8C28 (test premise)", got)
	}
	if got := crc16XMODEM([]byte("BBM")); got != 0x810A {
		t.Fatalf("crc16(BBM) = 0x%04X, want 0x810A (test premise)", got)
	}
	cases := []struct {
		payload string
		wantHex string
		why     string
	}{
		{"QGMN", "51474d4e49290d", "真机抓包 tx_hex：低字节 0x28 被调整为 0x29"},
		{"BC1", "4243310e200d", "高字节 0x0D -> 0x0E"},
		{"BC9", "4243398c290d", "低字节 0x28 -> 0x29"},
		{"BBM", "42424d810b0d", "低字节 0x0A -> 0x0B"},
		{"BEN", "42454e29fe0d", "高字节 0x28 -> 0x29"},
		{"QPI", "515049beac0d", "普通 CRC (0xBE 0xAC) 不调整"},
	}
	for _, tc := range cases {
		if got := TechfinePi30FrameHex(tc.payload); got != tc.wantHex {
			t.Errorf("%s (%s): frame hex = %s, want %s", tc.payload, tc.why, got, tc.wantHex)
		}
		frame := TechfinePi30Frame(tc.payload)
		hi, lo := frame[len(frame)-3], frame[len(frame)-2]
		for _, b := range []byte{hi, lo} {
			if b == 0x28 || b == 0x0D || b == 0x0A {
				t.Errorf("%s: wire CRC byte 0x%02X still collides with '('/CR/LF", tc.payload, b)
			}
		}
	}

	// 接收侧同样要求调整后的 CRC：未调整的应答帧必须被拒绝。
	// 负载 "(Q00O" 的原始 CRC 是 0x700D；调整后应为 0x700E。
	if got := crc16XMODEM([]byte("(Q00O")); got != 0x700D {
		t.Fatalf("crc16((Q00O) = 0x%04X, want 0x700D (test premise)", got)
	}
	if got := TechfinePi30FrameHex("(Q00O"); got != "285130304f700e0d" {
		t.Errorf("adjusted reply frame = %s, want 285130304f700e0d", got)
	}
	if _, err := TechfinePi30StripReply(pi30TestHex(t, "285130304f700d0d")); err == nil {
		t.Error("unadjusted reply CRC (raw 0x0D in wire position) must be rejected")
	}
	body, err := TechfinePi30StripReply(TechfinePi30Frame("(Q00O"))
	if err != nil {
		t.Fatalf("StripReply(adjusted (Q00O frame): %v", err)
	}
	if string(body) != "(Q00O" {
		t.Errorf("StripReply body = %q, want %q", string(body), "(Q00O")
	}
}

// ============================================================================
// 2. 命令表 / 查找 / 动作 / 模板
// ============================================================================

func TestTechfinePi30CommandTableAndLookups(t *testing.T) {
	expected := []struct {
		id    string
		query string
	}{
		{"read_pi30_protocol_id", "QPI"},
		{"read_pi30_model", "QMN"},
		{"read_pi30_firmware", "QVFW"},
		{"read_pi30_firmware2", "QVFW2"},
		{"read_pi30_mode", "QMOD"},
		{"read_pi30_warnings", "QPIWS"},
		{"read_pi30_status", "QPIGS"},
		{"read_pi30_ratings", "QPIRI"},
		{"read_pi30_flags", "QFLAG"},
		{"read_pi30_beqi", "QBEQI"},
		{"read_pi30_charge_currents", "QMCHGCR"},
		{"read_pi30_utility_charge_currents", "QMUCHGCR"},
		{"read_pi30_device_id", "QID"},
		{"read_pi30_serial_number", "QSID"},
	}
	if len(techfinePi30Commands) != len(expected) {
		t.Fatalf("PI30 command table has %d entries, want %d", len(techfinePi30Commands), len(expected))
	}
	for i, want := range expected {
		c := &techfinePi30Commands[i]
		if c.ID != want.id || c.Query != want.query {
			t.Errorf("command[%d] = (%s, %s), want (%s, %s)", i, c.ID, c.Query, want.id, want.query)
			continue
		}
		if c.Name == "" || c.Description == "" {
			t.Errorf("%s: Name/Description must not be empty", c.ID)
		}
		if c.Parser == nil {
			t.Errorf("%s: Parser is nil", c.ID)
		}
		if c.MinSensors <= 0 {
			t.Errorf("%s: MinSensors=%d must be > 0", c.ID, c.MinSensors)
		}
		if len(c.Family) != 1 || c.Family[0] != "pi30_" {
			t.Errorf("%s: Family=%v, want [pi30_]", c.ID, c.Family)
		}
		if c.DefaultIntervalMs != 0 {
			t.Errorf("%s: DefaultIntervalMs=%d, want 0 (no default polling for PI30)", c.ID, c.DefaultIntervalMs)
		}
		if c.FrameHex != pi30CapturedTX[c.Query] {
			t.Errorf("%s: FrameHex=%s, want captured %s", c.ID, c.FrameHex, pi30CapturedTX[c.Query])
		}
		if got, ok := techfinePi30CommandByID[c.ID]; !ok || got != c {
			t.Errorf("%s: lookup by ID failed", c.ID)
		}
		if got, ok := techfinePi30CommandByWireHex[c.FrameHex]; !ok || got != c {
			t.Errorf("%s: lookup by wire hex failed", c.ID)
		}
		if got, ok := TechfinePi30ResolveActionID(c.FrameHex); !ok || got != c.ID {
			t.Errorf("ResolveActionID(%s) = (%q, %v), want (%q, true)", c.FrameHex, got, ok, c.ID)
		}
		if got, ok := TechfinePi30ResolveActionID(strings.ToUpper(c.FrameHex)); !ok || got != c.ID {
			t.Errorf("ResolveActionID(uppercase %s) = (%q, %v), want (%q, true)", c.FrameHex, got, ok, c.ID)
		}
		if got, ok := TechfinePi30ResolveActionID("  " + c.FrameHex + "\n"); !ok || got != c.ID {
			t.Errorf("ResolveActionID(whitespace-padded %s) = (%q, %v), want (%q, true)", c.FrameHex, got, ok, c.ID)
		}
	}
	// 本机超时/不支持的命令不得进入表、动作或模板。
	for _, q := range []string{"QGMN", "QVFW3", "QPIGS2", "QDI", "QOPPT", "QCHPT", "QT"} {
		if _, ok := techfinePi30CommandByQuery[q]; ok {
			t.Errorf("unsupported command %s must not be in PI30 table", q)
		}
		if id, ok := TechfinePi30ResolveActionID(TechfinePi30FrameHex(q)); ok {
			t.Errorf("unsupported command %s resolved to action %q", q, id)
		}
	}
	if _, ok := TechfinePi30ResolveActionID(""); ok {
		t.Error("empty write hex must not resolve")
	}
	if _, ok := TechfinePi30ResolveActionID("515049beac"); ok {
		t.Error("CRC-less/truncated frame hex must not resolve")
	}
	if _, ok := TechfinePi30ResolveActionID("QPI"); ok {
		t.Error("bare ASCII query must not resolve as a PI30 frame")
	}
	if _, ok := TechfinePi30ResolveActionID("515049beac0d00"); ok {
		t.Error("frame hex with trailing bytes must not resolve")
	}
}

func TestTechfinePi30ActionsAndTemplatesAreIntegrationReady(t *testing.T) {
	actions := techfinePi30ControlActions()
	if len(actions) != len(techfinePi30Commands) {
		t.Fatalf("PI30 actions = %d, want %d", len(actions), len(techfinePi30Commands))
	}
	for i := range actions {
		a := actions[i]
		c := &techfinePi30Commands[i]
		if a.ID != c.ID || a.Name != c.Name || a.Description != c.Description {
			t.Errorf("action[%d] metadata mismatch: %+v vs command %s", i, a, c.ID)
		}
		if a.Version != 1 || a.Semantics != "read" || a.Risk != "low" || !a.Enabled {
			t.Errorf("%s: action flags mismatch: Version=%d Semantics=%q Risk=%q Enabled=%v", a.ID, a.Version, a.Semantics, a.Risk, a.Enabled)
		}
		if a.ReadSize != 256 || a.RXTimeoutMS != 1000 || a.PostTXDelayMS != 0 {
			t.Errorf("%s: ReadSize=%d RXTimeoutMS=%d PostTXDelayMS=%d, want 256/1000/0", a.ID, a.ReadSize, a.RXTimeoutMS, a.PostTXDelayMS)
		}
		if got := hex.EncodeToString(a.TXData); got != pi30CapturedTX[c.Query] || got != c.FrameHex {
			t.Errorf("%s: TXData hex = %s, want real CRC frame %s", a.ID, got, c.FrameHex)
		}
		if len(a.TXData) != len(c.Query)+3 || a.TXData[len(a.TXData)-1] != 0x0D {
			t.Errorf("%s: TXData is not <query>+CRC+CR: % x", a.ID, a.TXData)
		}
		if a.Parameters != nil || a.Setting != nil || a.AvailabilityCode != "" || a.ExecutionShape != "" {
			t.Errorf("%s: read action carries unexpected control metadata: %+v", a.ID, a)
		}
	}
	templates := techfinePi30CommandTemplates()
	if len(templates) != len(techfinePi30Commands) {
		t.Fatalf("PI30 templates = %d, want %d", len(templates), len(techfinePi30Commands))
	}
	for i := range templates {
		tmpl := templates[i]
		c := &techfinePi30Commands[i]
		if tmpl.ID != c.ID || tmpl.Name != c.Name || tmpl.Description != c.Description {
			t.Errorf("template[%d] metadata mismatch: %+v vs command %s", i, tmpl, c.ID)
		}
		if tmpl.Type != "read" || tmpl.CmdByte != 0 {
			t.Errorf("%s: template Type=%q CmdByte=%d, want read/0", c.ID, tmpl.Type, tmpl.CmdByte)
		}
		if tmpl.WriteData != c.FrameHex || tmpl.WriteData != pi30CapturedTX[c.Query] {
			t.Errorf("%s: template WriteData=%s, want real CRC frame %s", c.ID, tmpl.WriteData, c.FrameHex)
		}
		if tmpl.ReadLength != 0 || tmpl.DelayMs != 0 {
			t.Errorf("%s: ReadLength=%d DelayMs=%d, want 0/0", c.ID, tmpl.ReadLength, tmpl.DelayMs)
		}
		if !tmpl.Schedulable {
			t.Errorf("%s: Schedulable must be true (P2: no third state)", c.ID)
		}
		if tmpl.IntervalMs != 0 || tmpl.IntervalMs != c.DefaultIntervalMs {
			t.Errorf("%s: IntervalMs=%d, want 0 (opt-in polling)", c.ID, tmpl.IntervalMs)
		}
		if _, ok := TechfinePi30ResolveActionID(tmpl.WriteData); !ok {
			t.Errorf("%s: template WriteData cannot be resolved back to a PI30 command", c.ID)
		}
	}
	// 返回的 TXData 必须是独立拷贝，调用方修改不能污染命令表。
	orig := techfinePi30Commands[0].Frame[0]
	actions[0].TXData[0] ^= 0xFF
	if techfinePi30Commands[0].Frame[0] != orig {
		t.Error("mutating ControlAction.TXData changed the shared PI30 command table frame")
	}
}

// ============================================================================
// 3. 应答 CRC 校验 / 截断
// ============================================================================

func TestTechfinePi30ReplyCRCValidation(t *testing.T) {
	validQPI := pi30TestHex(t, pi30ReplyHexQPI)
	body, err := TechfinePi30StripReply(validQPI)
	if err != nil {
		t.Fatalf("StripReply(valid QPI): %v", err)
	}
	if string(body) != "(PI30" {
		t.Errorf("stripped body = %q, want %q", string(body), "(PI30")
	}
	if len(body) != len(validQPI)-3 {
		t.Errorf("stripped len = %d, want %d (payload only)", len(body), len(validQPI)-3)
	}

	// CRC 任一字节翻转都必须拒绝。
	for _, idx := range []int{len(validQPI) - 3, len(validQPI) - 2} {
		bad := append([]byte(nil), validQPI...)
		bad[idx] ^= 0x01
		if _, err := TechfinePi30StripReply(bad); err == nil {
			t.Errorf("CRC byte at %d flipped: StripReply must fail", idx)
		}
		if _, err := ParseTechfinePi30WithCommand(bad, "read_pi30_protocol_id"); err == nil {
			t.Errorf("CRC byte at %d flipped: ParseTechfinePi30WithCommand must fail", idx)
		}
	}
	// 负载被改但 CRC 不变 -> 拒绝。
	badPayload := append([]byte(nil), validQPI...)
	badPayload[1] = 'X'
	if _, err := TechfinePi30StripReply(badPayload); err == nil {
		t.Error("payload changed without CRC update must be rejected")
	}
	// CRC 换位（低字节在前）-> 拒绝。
	swapped := append([]byte(nil), validQPI...)
	n := len(swapped)
	swapped[n-3], swapped[n-2] = swapped[n-2], swapped[n-3]
	if _, err := TechfinePi30StripReply(swapped); err == nil {
		t.Error("byte-swapped CRC must be rejected")
	}

	// 截断/缺 CR/缺 CRC/空帧。
	qPigs := pi30TestHex(t, pi30ReplyHexQPIGS)
	truncated := map[string][]byte{
		"empty":                  nil,
		"just (":                 []byte("("),
		"3 bytes":                []byte{'(', 'P', 'I'},
		"drop CR":                append([]byte(nil), qPigs[:len(qPigs)-1]...),
		"drop CRC low+CR":        append([]byte(nil), qPigs[:len(qPigs)-2]...),
		"drop CRC+CR":            append([]byte(nil), qPigs[:len(qPigs)-3]...),
		"payload+CR without CRC": append(append([]byte(nil), qPigs[:len(qPigs)-3]...), '\r'),
		"cut mid-frame":          append([]byte(nil), qPigs[:10]...),
		"bare CR":                []byte("\r"),
	}
	for name, raw := range truncated {
		if _, err := TechfinePi30StripReply(raw); err == nil {
			t.Errorf("%s: StripReply must reject truncated/malformed frame", name)
		}
		if _, err := ParseTechfinePi30WithCommand(raw, "read_pi30_status"); err == nil {
			t.Errorf("%s: ParseTechfinePi30WithCommand must reject truncated/malformed frame", name)
		}
	}

	// 前缀/可打印性校验（CRC 合法但内容不是 PI30 应答）。
	if _, err := TechfinePi30StripReply(TechfinePi30Frame("PI30")); err == nil {
		t.Error("payload without leading ( must be rejected")
	}
	if _, err := TechfinePi30StripReply(TechfinePi30Frame("(PI3\x0130")); err == nil {
		t.Error("payload containing a non-printable byte must be rejected")
	}

	// 设备显式拒绝：NAK/NOA/ERCRC 即便 CRC 正确也必须报错。
	for _, ack := range []string{"(NAK", "(NAKss", "(NOA", "(ERCRC"} {
		raw := TechfinePi30Frame(ack)
		if _, err := ParseTechfinePi30WithCommand(raw, "read_pi30_status"); err == nil {
			t.Errorf("%s: negative acknowledgement must return an error", ack)
		}
	}

	// 正常 QPIGS 帧：剥离 CRC 后可切出 21 字段并解析出 21 个传感器。
	body, err = TechfinePi30StripReply(qPigs)
	if err != nil {
		t.Fatalf("StripReply(valid QPIGS): %v", err)
	}
	fields, err := techfineSplitFields(body)
	if err != nil {
		t.Fatalf("techfineSplitFields(QPIGS body): %v", err)
	}
	if len(fields) != 21 {
		t.Fatalf("QPIGS body splits into %d fields, want 21", len(fields))
	}
	data, err := ParseTechfinePi30WithCommand(qPigs, "read_pi30_status")
	if err != nil {
		t.Fatalf("valid QPIGS frame rejected: %v", err)
	}
	if len(data) != 21 {
		t.Errorf("QPIGS produced %d sensors, want 21", len(data))
	}
}

// ============================================================================
// 4. 真实抓包解析
// ============================================================================

func TestTechfinePi30RealCaptureParsing(t *testing.T) {
	t.Run("QPI", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_protocol_id", pi30TestHex(t, pi30ReplyHexQPI))
		if len(data) != 1 {
			t.Fatalf("QPI produced %d sensors, want 1", len(data))
		}
		pi30TestString(t, data, "pi30_protocol_id", "PI30")
		pi30TestFloat(t, data, "pi30_protocol_id", 0)
	})
	t.Run("QMN", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_model", pi30TestHex(t, pi30ReplyHexQMN))
		pi30TestString(t, data, "pi30_model", "VMII-6200")
	})
	t.Run("QVFW", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_firmware", pi30TestHex(t, pi30ReplyHexQVFW))
		pi30TestFloat(t, data, "pi30_firmware_version", 30.02)
		pi30TestString(t, data, "pi30_firmware_version", "VERFW:00030.02")
	})
	t.Run("QVFW2", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_firmware2", pi30TestHex(t, pi30ReplyHexQVFW2))
		pi30TestFloat(t, data, "pi30_firmware_version2", 0)
		pi30TestString(t, data, "pi30_firmware_version2", "VERFW2:00000.00")
	})
	t.Run("QMOD", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_mode", pi30TestHex(t, pi30ReplyHexQMOD))
		if len(data) != 1 {
			t.Fatalf("QMOD produced %d sensors, want 1", len(data))
		}
		pi30TestFloat(t, data, "pi30_work_mode", 3)
		pi30TestString(t, data, "pi30_work_mode", "B")
	})
	t.Run("QPIWS", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_warnings", pi30TestHex(t, pi30ReplyHexQPIWS))
		if len(data) != 4 {
			t.Fatalf("QPIWS produced %d sensors, want 4", len(data))
		}
		zeros := strings.Repeat("0", 32)
		pi30TestString(t, data, "pi30_alarm_bits_raw", zeros)
		pi30TestFloat(t, data, "pi30_alarm_active", 0)
		pi30TestFloat(t, data, "pi30_alarm_active_count", 0)
		pi30TestFloat(t, data, "pi30_alarm_bitmask", 0)
		// 非零告警位（合成帧）：验证 32 位数值/计数换算，不臆造位含义。
		payload := "(10000000000000000000000000000001"
		all, err := ParseTechfinePi30WithCommand(TechfinePi30Frame(payload), "read_pi30_warnings")
		if err != nil {
			t.Fatalf("QPIWS synthetic nonzero frame: %v", err)
		}
		pi30TestFloat(t, all, "pi30_alarm_active", 1)
		pi30TestFloat(t, all, "pi30_alarm_active_count", 2)
		pi30TestFloat(t, all, "pi30_alarm_bitmask", 2147483649) // 0x80000001，首字符为最高位
		pi30TestString(t, all, "pi30_alarm_bits_raw", "10000000000000000000000000000001")
	})
	t.Run("QPIGS", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_status", pi30TestHex(t, pi30ReplyHexQPIGS))
		if len(data) != 21 {
			t.Fatalf("QPIGS produced %d sensors, want 21", len(data))
		}
		checks := []struct {
			name string
			want float64
		}{
			{"pi30_grid_voltage", 226.4},
			{"pi30_grid_frequency", 49.9},
			{"pi30_output_voltage", 219.8},
			{"pi30_output_frequency", 49.9},
			{"pi30_output_apparent_power", 263},
			{"pi30_output_active_power", 152},
			{"pi30_output_load_percent", 4},
			{"pi30_bus_voltage", 387},
			{"pi30_battery_voltage", 51.30},
			{"pi30_battery_charge_current", 2},
			{"pi30_battery_capacity", 71},
			{"pi30_inverter_temp", 42},
			{"pi30_pv_input_current", 1.4},
			{"pi30_pv_input_voltage", 229.2},
			{"pi30_scc_battery_voltage", 0},
			{"pi30_battery_discharge_current", 0},
			{"pi30_battery_voltage_offset_fans_on", 0},
			{"pi30_eeprom_version", 0},
			{"pi30_pv_input_power", 340},
		}
		for _, c := range checks {
			pi30TestFloat(t, data, c.name, c.want)
		}
		pi30TestString(t, data, "pi30_device_status_bits_raw", "01010110")
		pi30TestString(t, data, "pi30_device_status_bits2_raw", "010")
		if s := pi30TestSensor(t, data, "pi30_grid_voltage"); s.Unit != "V" {
			t.Errorf("pi30_grid_voltage unit = %q, want V", s.Unit)
		}
		if s := pi30TestSensor(t, data, "pi30_inverter_temp"); s.Unit != "°C" {
			t.Errorf("pi30_inverter_temp unit = %q, want °C", s.Unit)
		}
	})
	t.Run("QPIRI", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_ratings", pi30TestHex(t, pi30ReplyHexQPIRI))
		if len(data) != 25 {
			t.Fatalf("QPIRI produced %d sensors, want 25", len(data))
		}
		checks := []struct {
			name string
			want float64
		}{
			{"pi30_ac_input_voltage_rating", 220.0},
			{"pi30_ac_input_current_rating", 28.1},
			{"pi30_ac_output_voltage_rating", 220.0},
			{"pi30_ac_output_frequency_rating", 50.0},
			{"pi30_ac_output_current_rating", 28.1},
			{"pi30_ac_output_apparent_power_rating", 6200},
			{"pi30_ac_output_active_power_rating", 6200},
			{"pi30_battery_rated_voltage", 48.0},
			{"pi30_battery_recharge_voltage", 49.0},
			{"pi30_battery_under_voltage", 44.0},
			{"pi30_battery_bulk_voltage", 56.0},
			{"pi30_battery_float_voltage", 55.0},
			{"pi30_battery_type", 2},
			{"pi30_max_ac_charging_current", 2},
			{"pi30_max_charging_current", 60},
			{"pi30_input_voltage_range", 1},
			{"pi30_output_source_priority_code", 1},
			{"pi30_charger_source_priority_code", 2},
			{"pi30_parallel_max_units", 9},
			{"pi30_machine_type_code", 1},
			{"pi30_topology_code", 0},
			{"pi30_output_mode_code", 0},
			{"pi30_battery_redischarge_voltage", 53.0},
			{"pi30_pv_ok_condition_for_parallel_code", 1},
			{"pi30_pv_power_balance_code", 1},
		}
		for _, c := range checks {
			pi30TestFloat(t, data, c.name, c.want)
		}
		pi30TestString(t, data, "pi30_battery_type", "USER")
		pi30TestString(t, data, "pi30_input_voltage_range", "UPS")
		// 除两个带标签的枚举字段外，其余字段不应被塞入 StringValue。
		for _, s := range data {
			if s.Name == "pi30_battery_type" || s.Name == "pi30_input_voltage_range" {
				continue
			}
			if s.StringValue != "" {
				t.Errorf("%s: unexpected StringValue %q on numeric field", s.Name, s.StringValue)
			}
		}
	})
	t.Run("QFLAG", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_flags", pi30TestHex(t, pi30ReplyHexQFLAG))
		if len(data) != 11 {
			t.Fatalf("QFLAG produced %d sensors, want 11 (2 raw + 9 flags present in capture)", len(data))
		}
		pi30TestString(t, data, "pi30_flag_enabled_raw", "abuvy")
		pi30TestString(t, data, "pi30_flag_disabled_raw", "jkxz")
		for _, name := range []string{
			"pi30_flag_buzzer", "pi30_flag_overload_bypass", "pi30_flag_overload_restart",
			"pi30_flag_overtemp_restart", "pi30_flag_primary_source_interrupt_alarm",
		} {
			pi30TestFloat(t, data, name, 1)
		}
		for _, name := range []string{
			"pi30_flag_power_saving", "pi30_flag_lcd_reset_to_default",
			"pi30_flag_lcd_backlight", "pi30_flag_record_fault_code",
		} {
			pi30TestFloat(t, data, name, 0)
		}
		// 应答中未出现的字母不得伪造为 0。
		for _, name := range []string{"pi30_flag_solar_feed_to_grid", "pi30_flag_data_log_popup"} {
			if pi30TestHasSensor(data, name) {
				t.Errorf("QFLAG emitted %s although the letter is absent from the reply", name)
			}
		}
	})
	t.Run("QBEQI", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_beqi", pi30TestHex(t, pi30ReplyHexQBEQI))
		if len(data) != 8 {
			t.Fatalf("QBEQI produced %d sensors, want 8", len(data))
		}
		pi30TestFloat(t, data, "pi30_beqi_enabled", 0)
		pi30TestFloat(t, data, "pi30_beqi_duration_min", 60)
		pi30TestFloat(t, data, "pi30_beqi_period_days", 30)
		pi30TestFloat(t, data, "pi30_beqi_max_current", 60)
		pi30TestFloat(t, data, "pi30_beqi_voltage", 58.40)
		pi30TestFloat(t, data, "pi30_beqi_timeout_min", 120)
		pi30TestFloat(t, data, "pi30_beqi_active", 0)
		pi30TestFloat(t, data, "pi30_beqi_elapsed_h", 0)
	})
	t.Run("QMCHGCR", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_charge_currents", pi30TestHex(t, pi30ReplyHexQMCHGCR))
		if len(data) != 4 {
			t.Fatalf("QMCHGCR produced %d sensors, want 4", len(data))
		}
		pi30TestString(t, data, "pi30_mchgcr_allowed_currents", "010 020 030 040 050 060 070 080")
		pi30TestFloat(t, data, "pi30_mchgcr_allowed_current_count", 8)
		pi30TestFloat(t, data, "pi30_mchgcr_allowed_current_min", 10)
		pi30TestFloat(t, data, "pi30_mchgcr_allowed_current_max", 80)
	})
	t.Run("QMUCHGCR", func(t *testing.T) {
		data := pi30TestParseBoth(t, "read_pi30_utility_charge_currents", pi30TestHex(t, pi30ReplyHexQMUCHGCR))
		if len(data) != 4 {
			t.Fatalf("QMUCHGCR produced %d sensors, want 4", len(data))
		}
		pi30TestString(t, data, "pi30_muchgcr_allowed_currents", "002 010 020 030 040 050 060")
		pi30TestFloat(t, data, "pi30_muchgcr_allowed_current_count", 7)
		pi30TestFloat(t, data, "pi30_muchgcr_allowed_current_min", 2)
		pi30TestFloat(t, data, "pi30_muchgcr_allowed_current_max", 60)
	})
	t.Run("QID_QSID_masked", func(t *testing.T) {
		// 真实 QID 为 14 位、QSID 为 22 位（抓包长度）；测试用等长全零脱敏，不写真实序列。
		for _, tc := range []struct {
			actionID string
			sensor   string
			digits   int
		}{
			{"read_pi30_device_id", "pi30_device_id", 14},
			{"read_pi30_serial_number", "pi30_serial_number", 22},
		} {
			zeros := strings.Repeat("0", tc.digits)
			raw := TechfinePi30Frame("(" + zeros)
			data := pi30TestParseBoth(t, tc.actionID, raw)
			if len(data) != 1 {
				t.Fatalf("%s produced %d sensors, want 1", tc.actionID, len(data))
			}
			pi30TestString(t, data, tc.sensor, zeros)
			pi30TestFloat(t, data, tc.sensor, 0)
			c := techfinePi30CommandByID[tc.actionID]
			if got := len(c.Frame); got == 0 {
				t.Fatalf("%s: empty TX frame", tc.actionID)
			}
		}
	})
}

// ============================================================================
// 5. 传感器定义与解析产出必须完全一致
// ============================================================================

func TestTechfinePi30SensorDefinitionsCoverAllParsers(t *testing.T) {
	defs := techfinePi30SensorDefinitions()
	declared := map[string]bool{}
	allowedTypes := map[string]bool{"number": true, "boolean": true, "enum": true, "bitmask": true, "string": true, "raw": true}
	for _, d := range defs {
		if d.Name == "" || d.LabelZh == "" || d.ValueType == "" {
			t.Errorf("incomplete PI30 sensor definition: %+v", d)
		}
		if !strings.HasPrefix(d.Name, "pi30_") {
			t.Errorf("PI30 sensor definition %q must be pi30_ prefixed", d.Name)
		}
		if !allowedTypes[d.ValueType] {
			t.Errorf("PI30 sensor definition %q has invalid ValueType %q", d.Name, d.ValueType)
		}
		if declared[d.Name] {
			t.Errorf("duplicate PI30 sensor definition %q", d.Name)
		}
		declared[d.Name] = true
	}
	produced := map[string]bool{}
	record := func(actionID string, raw []byte) {
		t.Helper()
		data, err := ParseTechfinePi30WithCommand(raw, actionID)
		if err != nil {
			t.Fatalf("%s: %v", actionID, err)
		}
		for _, s := range data {
			produced[s.Name] = true
		}
	}
	realCaptures := []struct {
		actionID string
		replyHex string
	}{
		{"read_pi30_protocol_id", pi30ReplyHexQPI},
		{"read_pi30_model", pi30ReplyHexQMN},
		{"read_pi30_firmware", pi30ReplyHexQVFW},
		{"read_pi30_firmware2", pi30ReplyHexQVFW2},
		{"read_pi30_mode", pi30ReplyHexQMOD},
		{"read_pi30_warnings", pi30ReplyHexQPIWS},
		{"read_pi30_status", pi30ReplyHexQPIGS},
		{"read_pi30_ratings", pi30ReplyHexQPIRI},
		{"read_pi30_flags", pi30ReplyHexQFLAG},
		{"read_pi30_beqi", pi30ReplyHexQBEQI},
		{"read_pi30_charge_currents", pi30ReplyHexQMCHGCR},
		{"read_pi30_utility_charge_currents", pi30ReplyHexQMUCHGCR},
	}
	for _, c := range realCaptures {
		record(c.actionID, pi30TestHex(t, c.replyHex))
	}
	record("read_pi30_device_id", TechfinePi30Frame("("+strings.Repeat("0", 14)))
	record("read_pi30_serial_number", TechfinePi30Frame("("+strings.Repeat("0", 22)))
	// 含全部 11 个已知 QFLAG 字母的合成帧：补齐真机抓包里未出现的 d / l 两个布尔位。
	allFlags := TechfinePi30Frame("(EabdluvyDjkxz")
	record("read_pi30_flags", allFlags)

	for name := range produced {
		if !declared[name] {
			t.Errorf("parser produces %q which is missing from techfinePi30SensorDefinitions", name)
		}
	}
	for name := range declared {
		if !produced[name] {
			t.Errorf("techfinePi30SensorDefinitions declares %q but no PI30 parser path produces it", name)
		}
	}
	// 所有产出的传感器名都必须以 pi30_ 开头（Family 前缀）。
	for name := range produced {
		if !strings.HasPrefix(name, "pi30_") {
			t.Errorf("produced sensor %q is not pi30_ prefixed", name)
		}
	}
	// QFLAG 全字母合成帧：2 个原始串 + 11 个布尔位。
	allFlagsData, err := ParseTechfinePi30WithCommand(allFlags, "read_pi30_flags")
	if err != nil {
		t.Fatalf("all-flags QFLAG frame: %v", err)
	}
	if len(allFlagsData) != 13 {
		t.Errorf("all-flags QFLAG produced %d sensors, want 13", len(allFlagsData))
	}
}

// ============================================================================
// 6. 畸形帧 / 错型帧拒绝
// ============================================================================

func TestTechfinePi30RejectsMalformedFramesAndWrongShapes(t *testing.T) {
	expectError := func(t *testing.T, actionID, payload, why string) {
		t.Helper()
		raw := TechfinePi30Frame(payload)
		data, err := ParseTechfinePi30WithCommand(raw, actionID)
		if err == nil {
			t.Errorf("%s (%s): payload %q must fail, got %d sensors", actionID, why, payload, len(data))
		}
		if data != nil {
			t.Errorf("%s (%s): error path returned %d sensors; must be nil", actionID, why, len(data))
		}
	}

	qPigsFields := pi30TestFields(t, pi30QPIGSPayload)
	qPiriFields := pi30TestFields(t, pi30QPIRIPayload)
	qbeqiFields := pi30TestFields(t, pi30QBEQIPayload)
	tooLongList := make([]string, 0, 65)
	for i := 1; i <= 65; i++ {
		tooLongList = append(tooLongList, "0"+string(rune('0'+i/10))+string(rune('0'+i%10)))
	}

	cases := []struct {
		actionID string
		payload  string
		why      string
	}{
		// QPI
		{"read_pi30_protocol_id", "(QMN", "QPI 只接受 PI30"},
		{"read_pi30_protocol_id", "(PI300", "QPI 必须精确 PI30"},
		{"read_pi30_protocol_id", "(PI30 EXTRA", "QPI 必须单字段"},
		// QMN
		{"read_pi30_model", "(PI30", "PI30 不是机型"},
		{"read_pi30_model", "(VERFW:00030.02", "版本串不是机型"},
		{"read_pi30_model", "(" + strings.Repeat("0", 8), "纯数字不是机型"},
		{"read_pi30_model", "(ABCDEFGH", "纯字母不是机型"},
		{"read_pi30_model", "(" + strings.Repeat("A", 32) + "1", "机型超过 32 字符"},
		// QVFW / QVFW2
		{"read_pi30_firmware", "(VERFW2:00000.00", "QVFW 不接受 VERFW2 前缀"},
		{"read_pi30_firmware", "(VERFW:abc", "版本号必须是 digits.digits"},
		{"read_pi30_firmware", "(VERFW:00030", "版本号缺小数部分"},
		{"read_pi30_firmware", "(VERFW:00030.02 EXTRA", "版本必须单字段"},
		{"read_pi30_firmware2", "(VERFW:00030.02", "QVFW2 不接受 VERFW 前缀"},
		{"read_pi30_firmware2", "(VERFW2:00000", "版本号缺小数部分"},
		// QMOD
		{"read_pi30_mode", "(Z", "未知工作模式码"},
		{"read_pi30_mode", "(BB", "QMOD 必须单字段"},
		{"read_pi30_mode", "( ", "QMOD 空应答"},
		// QPIWS
		{"read_pi30_warnings", "(" + strings.Repeat("0", 31), "告警位必须 32 位"},
		{"read_pi30_warnings", "(" + strings.Repeat("0", 33), "告警位必须 32 位"},
		{"read_pi30_warnings", "(" + strings.Repeat("0", 31) + "2", "告警位必须是 0/1"},
		{"read_pi30_warnings", "(" + strings.Repeat("0", 15) + " " + strings.Repeat("0", 16), "告警位被拆成两个字段"},
		// QPIGS
		{"read_pi30_status", pi30TestJoin(qPigsFields[:20]), "QPIGS 只有 20 字段 -> 截断"},
		{"read_pi30_status", pi30TestJoin(append(append([]string(nil), qPigsFields...), "0")), "QPIGS 多 1 字段"},
		{"read_pi30_status", pi30TestReplaceField(t, pi30QPIGSPayload, 0, "abc"), "QPIGS 非数字字段"},
		{"read_pi30_status", pi30TestReplaceField(t, pi30QPIGSPayload, 0, "NaN"), "QPIGS NaN 字段"},
		{"read_pi30_status", pi30TestReplaceField(t, pi30QPIGSPayload, 17, "00.0.0"), "QPIGS 非法小数格式"},
		{"read_pi30_status", pi30TestReplaceField(t, pi30QPIGSPayload, 16, "01210110"), "QPIGS 状态位串含 2"},
		{"read_pi30_status", pi30TestReplaceField(t, pi30QPIGSPayload, 20, "0a1"), "QPIGS 状态位串 2 含字母"},
		// QPIRI
		{"read_pi30_ratings", pi30TestJoin(qPiriFields[:24]), "QPIRI 只有 24 字段 -> 截断"},
		{"read_pi30_ratings", pi30TestJoin(append(append([]string(nil), qPiriFields...), "1")), "QPIRI 多 1 字段"},
		{"read_pi30_ratings", pi30TestReplaceField(t, pi30QPIRIPayload, 12, "9"), "电池类型码越界"},
		{"read_pi30_ratings", pi30TestReplaceField(t, pi30QPIRIPayload, 15, "2"), "市电输入范围码越界"},
		{"read_pi30_ratings", pi30TestReplaceField(t, pi30QPIRIPayload, 13, "abc"), "QPIRI 非数字字段"},
		{"read_pi30_ratings", pi30TestReplaceField(t, pi30QPIRIPayload, 0, "NaN"), "QPIRI NaN 字段"},
		// QFLAG
		{"read_pi30_flags", "(XabuvyDjkxz", "QFLAG 必须以 E 开头"},
		{"read_pi30_flags", "(E", "QFLAG 无任何标志字母"},
		{"read_pi30_flags", "(ED", "QFLAG 无任何标志字母"},
		{"read_pi30_flags", "(EabuvyDjkxzD", "QFLAG 多个 D 分隔符"},
		{"read_pi30_flags", "(EaaDjk", "QFLAG 启用段字母重复"},
		{"read_pi30_flags", "(EabDab", "QFLAG 字母同时出现在启用/禁用段"},
		{"read_pi30_flags", "(EabuvyDjkxz1", "QFLAG 非字母字符"},
		// QBEQI
		{"read_pi30_beqi", pi30TestJoin(qbeqiFields[:9]), "QBEQI 只有 9 字段 -> 截断"},
		{"read_pi30_beqi", pi30TestReplaceField(t, pi30QBEQIPayload, 0, "2"), "QBEQI 字段 0 非 0/1"},
		{"read_pi30_beqi", pi30TestReplaceField(t, pi30QBEQIPayload, 8, "2"), "QBEQI 字段 8 非 0/1"},
		{"read_pi30_beqi", pi30TestReplaceField(t, pi30QBEQIPayload, 1, "60"), "QBEQI 字段 1 非 3 位数字"},
		{"read_pi30_beqi", pi30TestReplaceField(t, pi30QBEQIPayload, 5, "58.4"), "QBEQI 电压非 dd.dd"},
		{"read_pi30_beqi", pi30TestReplaceField(t, pi30QBEQIPayload, 9, "000"), "QBEQI 字段 9 非 4 位数字"},
		{"read_pi30_beqi", pi30TestReplaceField(t, pi30QBEQIPayload, 6, "00"), "QBEQI 保留字段 6 非 3 位数字"},
		// QMCHGCR / QMUCHGCR
		{"read_pi30_charge_currents", "(000 010", "电流 0 不是合法选项"},
		{"read_pi30_charge_currents", "(010 010", "电流选项重复"},
		{"read_pi30_charge_currents", "(10 020", "电流选项非 3 位数字"},
		{"read_pi30_charge_currents", "(010.0 020", "电流选项含小数"},
		{"read_pi30_charge_currents", "(abc", "电流列表含字母"},
		{"read_pi30_charge_currents", pi30TestJoin(tooLongList), "电流选项超过 64 个"},
		{"read_pi30_utility_charge_currents", "(002 010 020 030 040 050 06", "市电电流选项非 3 位数字"},
		{"read_pi30_utility_charge_currents", "(002 002", "市电电流选项重复"},
		// QID / QSID
		{"read_pi30_device_id", "(1234abc", "QID 含非数字"},
		{"read_pi30_device_id", "(" + strings.Repeat("0", 7), "QID 过短"},
		{"read_pi30_device_id", "(" + strings.Repeat("0", 21), "QID 过长"},
		{"read_pi30_device_id", "(" + strings.Repeat("0", 32), "32 位 QPIWS 形状不得被当成 QID"},
		{"read_pi30_serial_number", "(" + strings.Repeat("0", 14), "14 位 QID 形状不得被当成 QSID"},
		{"read_pi30_serial_number", "(" + strings.Repeat("0", 25), "QSID 过长"},
		{"read_pi30_serial_number", "(abc", "QSID 含字母"},
	}
	for _, tc := range cases {
		t.Run(tc.actionID+"/"+tc.why, func(t *testing.T) {
			expectError(t, tc.actionID, tc.payload, tc.why)
		})
	}

	// 未登记的 actionID / write hex。
	validQPI := pi30TestHex(t, pi30ReplyHexQPI)
	if _, err := ParseTechfinePi30WithCommand(validQPI, "read_pi30_unknown"); err == nil {
		t.Error("unknown PI30 action ID must fail")
	}
	if _, err := ParseTechfinePi30WithCommand(validQPI, "read_status"); err == nil {
		t.Error("non-PI30 action ID (H-series) must fail in PI30 parser")
	}
	for _, badHex := range []string{"", "00", "515049beac", "QPI", "515049beac0d00", "zz"} {
		if _, err := ParseTechfinePi30WithWireHex(validQPI, badHex); err == nil {
			t.Errorf("ParseTechfinePi30WithWireHex(%q) must fail", badHex)
		}
	}

	// 跨命令错配：把一条命令的真实应答喂给另一条命令的解析器，必须拒绝（不能产出假字段）。
	cross := []struct {
		name     string
		replyHex string
		actionID string
	}{
		{"QPI -> status", pi30ReplyHexQPI, "read_pi30_status"},
		{"QMN -> status", pi30ReplyHexQMN, "read_pi30_status"},
		{"QPI -> firmware", pi30ReplyHexQPI, "read_pi30_firmware"},
		{"QMN -> firmware", pi30ReplyHexQMN, "read_pi30_firmware"},
		{"QVFW -> model", pi30ReplyHexQVFW, "read_pi30_model"},
		{"QFLAG -> model", pi30ReplyHexQFLAG, "read_pi30_model"},
		{"QMOD -> protocol_id", pi30ReplyHexQMOD, "read_pi30_protocol_id"},
		{"QPIGS -> ratings", pi30ReplyHexQPIGS, "read_pi30_ratings"},
		{"QPIRI -> status", pi30ReplyHexQPIRI, "read_pi30_status"},
		{"QPIGS -> beqi", pi30ReplyHexQPIGS, "read_pi30_beqi"},
		{"QBEQI -> charge_currents", pi30ReplyHexQBEQI, "read_pi30_charge_currents"},
		{"QMCHGCR -> beqi", pi30ReplyHexQMCHGCR, "read_pi30_beqi"},
		{"QPIWS -> device_id", pi30ReplyHexQPIWS, "read_pi30_device_id"},
		{"QPIWS -> flags", pi30ReplyHexQPIWS, "read_pi30_flags"},
		{"QPIGS -> warnings", pi30ReplyHexQPIGS, "read_pi30_warnings"},
	}
	for _, tc := range cross {
		t.Run("cross/"+tc.name, func(t *testing.T) {
			if data, err := ParseTechfinePi30WithCommand(pi30TestHex(t, tc.replyHex), tc.actionID); err == nil {
				t.Errorf("%s: mismatched frame accepted, produced %d sensors", tc.name, len(data))
			}
		})
	}
	// 注：QMCHGCR 与 QMUCHGCR 的应答形状同构（都是正整数电流列表），无法仅凭形状互斥；
	// 由动作 ID / 发送帧上下文区分（与 H 系列 HPV/HPVB 同理）。ParseData 不得用于 PI30 无上下文嗅探。
}

// TestTechfinePi30RejectsCorruptCRCForEveryCommand 对每条真实抓包应答做 CRC 位翻转，
// 验证所有命令都经过 CRC 校验而不是只有某个入口。
func TestTechfinePi30RejectsCorruptCRCForEveryCommand(t *testing.T) {
	for _, tc := range []struct {
		actionID string
		replyHex string
	}{
		{"read_pi30_protocol_id", pi30ReplyHexQPI},
		{"read_pi30_model", pi30ReplyHexQMN},
		{"read_pi30_firmware", pi30ReplyHexQVFW},
		{"read_pi30_firmware2", pi30ReplyHexQVFW2},
		{"read_pi30_mode", pi30ReplyHexQMOD},
		{"read_pi30_warnings", pi30ReplyHexQPIWS},
		{"read_pi30_status", pi30ReplyHexQPIGS},
		{"read_pi30_ratings", pi30ReplyHexQPIRI},
		{"read_pi30_flags", pi30ReplyHexQFLAG},
		{"read_pi30_beqi", pi30ReplyHexQBEQI},
		{"read_pi30_charge_currents", pi30ReplyHexQMCHGCR},
		{"read_pi30_utility_charge_currents", pi30ReplyHexQMUCHGCR},
	} {
		raw := pi30TestHex(t, tc.replyHex)
		if _, err := ParseTechfinePi30WithCommand(raw, tc.actionID); err != nil {
			t.Errorf("%s: valid capture rejected: %v", tc.actionID, err)
			continue
		}
		bad := append([]byte(nil), raw...)
		bad[len(bad)-2] ^= 0x01 // 翻转 CRC 低字节
		if data, err := ParseTechfinePi30WithCommand(bad, tc.actionID); err == nil {
			t.Errorf("%s: corrupted CRC accepted, produced %d sensors", tc.actionID, len(data))
		}
		// 去掉末尾 CR 的截断帧也必须拒绝。
		if _, err := ParseTechfinePi30WithCommand(raw[:len(raw)-1], tc.actionID); err == nil {
			t.Errorf("%s: CR-truncated frame accepted", tc.actionID)
		}
	}
}
