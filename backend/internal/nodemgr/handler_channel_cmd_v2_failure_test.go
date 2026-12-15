package nodemgr

// handler_channel_cmd_v2_failure_test.go —— 节点最终失败错误码可读化 + 归因契约的回归锁。
//
// 缺陷形态（2026-12-15 生产）：BMS MOS 控制报 1005（最终响应超 128 B），但写步骤
// 已经执行；服务端 FailureDetail 为空，automation detail 落到「未记录判定原因」，
// 现场只能看到「显示失败、实际已开关」。
//
// 本文件钉三件事：
//   ① 节点失败（success=false）必须把 error_code 译成中文 FailureDetail，并带原码；
//   ② 服务端 verifier 失败仍显示「服务端回读校验未通过」（不因本次改动失去归因）；
//   ③ accepted 事件不产生任何失败原因（不污染正常路径）。

import (
	"encoding/hex"
	"encoding/json"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/parser"
	"ehome/backend/testutil"
)

func TestChannelCmdV2FailureTextMapping(t *testing.T) {
	cases := []struct {
		name    string
		code    uint32
		want    []string
		notWant []string
	}{
		{name: "final overflow 1005", code: 1005, want: []string{"128 字节", "写入步骤可能已经执行", "1005", "V2_ERR_FINAL_OVERFLOW"}, notWant: []string{"256 字节"}},
		{name: "final queue overflow 0x1005", code: 0x1005, want: []string{"256 字节", "0x1005", "非十进制 1005"}, notWant: []string{"128 字节", "error_code=1005"}},
		{name: "suspend 1007", code: 1007, want: []string{"配置变更", "挂起", "可能尚未执行", "1007"}, notWant: []string{"批次未跑完"}},
		{name: "single-step rx timeout 0x01", code: 0x01, want: []string{"超时", "0x01"}},
		{name: "single-step rx overflow 0x02", code: 0x02, want: []string{"溢出", "0x02"}},
		{name: "single-step short read 0x03", code: 0x03, want: []string{"过短", "0x03"}},
		{name: "malformed 1002", code: 1002, want: []string{"格式非法", "1002"}},
		{name: "collision 1003", code: 1003, want: []string{"冲突", "1003"}},
		{name: "busy 1004", code: 1004, want: []string{"节点忙", "1004"}},
		{name: "expired 1006", code: 1006, want: []string{"过期", "1006"}},
		{name: "unsupported 1001", code: 1001, want: []string{"不支持", "1001"}},
		{name: "no channel ctx 4", code: 4, want: []string{"通道不可用", "error_code=4"}},
		{name: "step rx timeout first step", code: 0x1400, want: []string{"第 1 步", "step 0", "超时", "0x1400"}},
		{name: "step rx timeout fourth step", code: 0x1403, want: []string{"第 4 步", "step 3", "超时", "0x1403"}},
		{name: "step tx error", code: 0x1201, want: []string{"第 2 步", "发送失败", "0x1201"}},
		{name: "step plan invalid", code: 0x1100, want: []string{"第 1 步", "plan", "0x1100"}},
		{name: "step encode overflow", code: 0x1302, want: []string{"第 3 步", "256 字节", "0x1302"}},
		// bus_worker 把 bus_dma_* 返回的 esp_err_t 直接强转成 (uint32_t)。
		{name: "esp fail 0xFFFFFFFF", code: 0xFFFFFFFF, want: []string{"ESP_FAIL", "0xFFFFFFFF"}},
		{name: "esp no mem", code: 0x101, want: []string{"ESP_ERR_NO_MEM", "内存不足", "0x101"}},
		{name: "esp invalid arg", code: 0x102, want: []string{"ESP_ERR_INVALID_ARG", "0x102"}},
		{name: "esp invalid state", code: 0x103, want: []string{"ESP_ERR_INVALID_STATE", "0x103"}},
		{name: "esp invalid size", code: 0x104, want: []string{"ESP_ERR_INVALID_SIZE", "0x104"}},
		{name: "esp not found", code: 0x105, want: []string{"ESP_ERR_NOT_FOUND", "0x105"}},
		{name: "esp not supported", code: 0x106, want: []string{"ESP_ERR_NOT_SUPPORTED", "0x106"}},
		{name: "esp timeout", code: 0x107, want: []string{"ESP_ERR_TIMEOUT", "0x107"}},
		{name: "esp invalid response", code: 0x108, want: []string{"ESP_ERR_INVALID_RESPONSE", "0x108"}},
		{name: "esp invalid crc", code: 0x109, want: []string{"ESP_ERR_INVALID_CRC", "0x109"}},
		// 未识别码保留原数字（十进制与十六进制），现场才能对固件日志。
		{name: "unknown code keeps number", code: 9999, want: []string{"未识别", "9999", "0x270F"}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			got := channelCmdV2FailureText(tc.code)
			for _, want := range tc.want {
				if !strings.Contains(got, want) {
					t.Fatalf("code=%d text=%q 缺少 %q", tc.code, got, want)
				}
			}
			for _, notWant := range tc.notWant {
				if strings.Contains(got, notWant) {
					t.Fatalf("code=%d text=%q 不应包含 %q", tc.code, got, notWant)
				}
			}
		})
	}
}

// v2FailureFixture 是一条待失败的 ChannelCmdV2 命令 + 一行「已提交」的自动化事件。
type v2FailureFixture struct {
	manager    *Manager
	node       models.Node
	commandID  string
	command    [16]byte
	digest     [16]byte
	automation models.AutomationEvent
}

func newV2FailureFixture(t *testing.T, commandStatus string) v2FailureFixture {
	t.Helper()
	db := testutil.OpenTestDB(t)
	node := models.Node{NodeID: "node-v2-failure", Name: "node", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	channel := models.Channel{NodeID: node.NodeID, HardwareType: "uart", BusType: "UART", Enabled: true}
	if err := db.Create(&channel).Error; err != nil {
		t.Fatal(err)
	}
	edge := models.EdgeDevice{NodeID: node.NodeID, ChannelID: channel.ID, DeviceConfigID: 1, Type: "prs3001", Name: "rain", Enabled: true, Status: "active"}
	if err := db.Create(&edge).Error; err != nil {
		t.Fatal(err)
	}
	commandID := "00112233-4455-6677-8899-aabbccddeeff"
	digestHex := "102132435465768798a9bacbdcedfe0f00112233445566778899aabbccddeeff"
	execution := models.CommandExecution{
		CommandID: commandID, EdgeDeviceID: edge.ID, NodeID: node.NodeID, DeviceType: edge.Type,
		DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID, ActionID: "read_rainfall", ActionVersion: 1,
		ActorUserID: 1, IdempotencyScope: "test", IdempotencyKey: "test-failure-0001", RequestHash: "request",
		ParamsJSON: "{}", Status: commandStatus, DeadlineAt: time.Now().Add(time.Minute), CreatedAt: time.Now(),
	}
	if err := db.Create(&execution).Error; err != nil {
		t.Fatal(err)
	}
	attempt := models.CommandAttempt{
		CommandID: commandID, AttemptNo: 1, Status: commandStatus, EnvelopeID: "test-envelope",
		WireDigest: digestHex, BootID: "boot-1", FencingToken: 1, CreatedAt: time.Now(),
	}
	if err := db.Create(&attempt).Error; err != nil {
		t.Fatal(err)
	}
	at := time.Now().UTC().Add(-time.Minute)
	automation := models.AutomationEvent{RuleID: 1, TriggeredAt: at, Result: models.AutomationResultExecuted, CommandID: commandID, CreatedAt: at}
	if err := db.Create(&automation).Error; err != nil {
		t.Fatal(err)
	}
	registry := drivers.NewRegistry()
	drivers.RegisterBuiltInDrivers(registry)
	manager := NewManager(db, nil, nil, nil, nil, nil, registry)
	manager.SetCommandExecutionService(commandexec.NewService(db, deviceaction.NewBuiltInRegistry(registry)))
	var commandBytes, digest [16]byte
	decodedID, _ := hex.DecodeString("00112233445566778899aabbccddeeff")
	decodedDigest, _ := hex.DecodeString(digestHex[:32])
	copy(commandBytes[:], decodedID)
	copy(digest[:], decodedDigest)
	return v2FailureFixture{manager: manager, node: node, commandID: commandID, command: commandBytes, digest: digest, automation: automation}
}

// finalEnvelope 构造一条节点 Final（success/error_code/raw 由 caller 指定）。
func (f v2FailureFixture) finalEnvelope(success bool, errorCode uint32, raw []byte) []byte {
	enc := frame.NewEncoder(frame.MsgChannelCmdV2Final)
	enc.EncodeBytes(1, f.command[:])
	enc.EncodeBytes(2, f.digest[:])
	enc.EncodeVarint(3, 1)
	enc.EncodeString(4, "boot-1")
	enc.EncodeVarint(5, 1)
	if success {
		enc.EncodeVarint(6, 1)
	} else {
		enc.EncodeVarint(6, 0)
	}
	enc.EncodeVarint(7, uint64(errorCode))
	enc.EncodeBytes(8, raw)
	return enc.Bytes()
}

// ackEnvelope 构造一条节点 Ack（accepted 或立即拒绝）。
func (f v2FailureFixture) ackEnvelope(success bool, errorCode uint32) []byte {
	enc := frame.NewEncoder(frame.MsgChannelCmdV2Ack)
	enc.EncodeBytes(1, f.command[:])
	enc.EncodeBytes(2, f.digest[:])
	enc.EncodeVarint(3, 1)
	enc.EncodeString(4, "boot-1")
	enc.EncodeVarint(5, 1)
	if success {
		enc.EncodeVarint(6, 1)
	} else {
		enc.EncodeVarint(6, 0)
	}
	enc.EncodeVarint(7, uint64(errorCode))
	return enc.Bytes()
}

func (f v2FailureFixture) reload(t *testing.T) (models.CommandExecution, models.AutomationEvent, models.CommandInbox) {
	t.Helper()
	db := f.manager.db
	var execution models.CommandExecution
	if err := db.First(&execution, "command_id = ?", f.commandID).Error; err != nil {
		t.Fatal(err)
	}
	var event models.AutomationEvent
	if err := db.First(&event, f.automation.ID).Error; err != nil {
		t.Fatal(err)
	}
	var inbox models.CommandInbox
	if err := db.Where("command_id = ?", f.commandID).Order("received_at DESC").First(&inbox).Error; err != nil {
		t.Fatal(err)
	}
	return execution, event, inbox
}

// TestChannelCmdV2NodeFinalFailureLandsReadableDetail：节点 Final success=false（1005）
// ⇒ final_reason 仍是 final_failed，detail 里出现 1005 的中文原因与原码，且**不得**
// 出现「服务端回读校验未通过」（verifier 根本没跑）。
func TestChannelCmdV2NodeFinalFailureLandsReadableDetail(t *testing.T) {
	f := newV2FailureFixture(t, commandexec.StatusDispatched)
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.finalEnvelope(false, 1005, nil))
	execution, event, inbox := f.reload(t)
	if execution.Status != commandexec.StatusFailed || execution.FinalReason != "final_failed" {
		t.Fatalf("execution status=%q final_reason=%q", execution.Status, execution.FinalReason)
	}
	if event.Result != models.AutomationResultFailedExecution {
		t.Fatalf("automation result=%q", event.Result)
	}
	for _, want := range []string{"1005", "V2_ERR_FINAL_OVERFLOW", "写入步骤可能已经执行", "final_reason=final_failed"} {
		if !strings.Contains(event.Detail, want) {
			t.Fatalf("automation detail=%q 缺少 %q", event.Detail, want)
		}
	}
	if strings.Contains(event.Detail, "服务端回读校验未通过") {
		t.Fatalf("automation detail=%q 不得把节点失败归因成服务端回读校验", event.Detail)
	}
	var payload map[string]interface{}
	if err := json.Unmarshal([]byte(inbox.PayloadJSON), &payload); err != nil {
		t.Fatal(err)
	}
	if payload["node_error_code"] != float64(1005) {
		t.Fatalf("inbox node_error_code=%v", payload["node_error_code"])
	}
	if nodeError, _ := payload["node_error"].(string); !strings.Contains(nodeError, "V2_ERR_FINAL_OVERFLOW") {
		t.Fatalf("inbox node_error=%q", payload["node_error"])
	}
	if _, exists := payload["verify_error"]; exists {
		t.Fatalf("inbox payload 不应有 verify_error（节点失败）: %v", payload)
	}
}

// TestChannelCmdV2NodeStepTimeoutAndUnknownCode：0x1400+step 与未识别码都进 detail。
func TestChannelCmdV2NodeStepTimeoutAndUnknownCode(t *testing.T) {
	for _, tc := range []struct {
		name string
		code uint32
		want []string
	}{
		{name: "step timeout", code: 0x1402, want: []string{"第 3 步", "step 2", "超时", "0x1402", "final_reason=final_failed"}},
		{name: "unknown code", code: 9999, want: []string{"未识别", "9999", "0x270F", "final_reason=final_failed"}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			f := newV2FailureFixture(t, commandexec.StatusDispatched)
			f.manager.handleChannelCmdV2Response(f.node.NodeID, f.finalEnvelope(false, tc.code, nil))
			_, event, _ := f.reload(t)
			for _, want := range tc.want {
				if !strings.Contains(event.Detail, want) {
					t.Fatalf("automation detail=%q 缺少 %q", event.Detail, want)
				}
			}
			if strings.Contains(event.Detail, "服务端回读校验未通过") {
				t.Fatalf("automation detail=%q 不得加服务端归因", event.Detail)
			}
		})
	}
}

// TestChannelCmdV2VerifierFailureKeepsServerAttribution：节点 Final success=true 但回读
// 校验不通过时，detail 仍必须出现「服务端回读校验未通过」，且 inbox 保留 verify_error。
// （本次改动前的既有语义，不得因节点原因上线而丢失。）
func TestChannelCmdV2VerifierFailureKeepsServerAttribution(t *testing.T) {
	f := newV2FailureFixture(t, commandexec.StatusDispatched)
	// 帧太短：PRS-3001 解析器报 frame too short，触发 verifier 失败。
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.finalEnvelope(true, 0, []byte{1, 3, 6, 0, 0}))
	execution, event, inbox := f.reload(t)
	if execution.Status != commandexec.StatusFailed || execution.FinalReason != "final_failed" {
		t.Fatalf("execution status=%q final_reason=%q", execution.Status, execution.FinalReason)
	}
	for _, want := range []string{"服务端回读校验未通过", "final_reason=final_failed", "设备未确认执行成功"} {
		if !strings.Contains(event.Detail, want) {
			t.Fatalf("automation detail=%q 缺少 %q", event.Detail, want)
		}
	}
	var payload map[string]interface{}
	if err := json.Unmarshal([]byte(inbox.PayloadJSON), &payload); err != nil {
		t.Fatal(err)
	}
	if verifyError, _ := payload["verify_error"].(string); verifyError == "" {
		t.Fatalf("inbox verify_error 为空: %v", payload)
	}
	if _, exists := payload["node_error"]; exists {
		t.Fatalf("inbox payload 不应有 node_error（verifier 失败）: %v", payload)
	}
}

// TestChannelCmdV2AcceptedEventUnaffected：accepted 事件不产生失败原因，自动化事件
// 仍停在「已执行」，inbox 不带 node_error/verify_error。
func TestChannelCmdV2AcceptedEventUnaffected(t *testing.T) {
	f := newV2FailureFixture(t, commandexec.StatusDispatched)
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.ackEnvelope(true, 0))
	execution, event, inbox := f.reload(t)
	if execution.Status != commandexec.StatusDeviceAccepted {
		t.Fatalf("execution status=%q want %q", execution.Status, commandexec.StatusDeviceAccepted)
	}
	if event.Result != models.AutomationResultExecuted {
		t.Fatalf("automation result=%q 不得被 accepted 事件改动", event.Result)
	}
	var payload map[string]interface{}
	if err := json.Unmarshal([]byte(inbox.PayloadJSON), &payload); err != nil {
		t.Fatal(err)
	}
	for _, key := range []string{"node_error", "node_error_code", "verify_error"} {
		if _, exists := payload[key]; exists {
			t.Fatalf("accepted inbox payload 不应含 %s: %v", key, payload)
		}
	}
}

// TestChannelCmdV2AckRejectionLandsReadableDetail：节点 Ack 即拒绝（success=false）也是
// final_failed，原因同样要可读（此前同样落到「未记录判定原因」）。
func TestChannelCmdV2AckRejectionLandsReadableDetail(t *testing.T) {
	f := newV2FailureFixture(t, commandexec.StatusDispatched)
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.ackEnvelope(false, 1004))
	execution, event, _ := f.reload(t)
	if execution.Status != commandexec.StatusFailed || execution.FinalReason != "final_failed" {
		t.Fatalf("execution status=%q final_reason=%q", execution.Status, execution.FinalReason)
	}
	for _, want := range []string{"节点忙", "1004", "final_reason=final_failed"} {
		if !strings.Contains(event.Detail, want) {
			t.Fatalf("automation detail=%q 缺少 %q", event.Detail, want)
		}
	}
	if strings.Contains(event.Detail, "服务端回读校验未通过") {
		t.Fatalf("automation detail=%q 不得加服务端归因", event.Detail)
	}
}

// TestChannelCmdV2SideEffectRollbackRecordsReadableCause：节点最终成功且 verifier
// 通过，但控制面配置副作用提交失败、事务回滚后补记 final_failed 的那条事件，
// 也必须带 FailureDetail/FailureSource，自动化 detail 不能落回「未记录判定原因」。
func TestChannelCmdV2SideEffectRollbackRecordsReadableCause(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := models.Node{NodeID: "node-v2-side-effect", Name: "node", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	// 空的 BusConfig 会让 set_baud_rate 的配置副作用在 finalizer 事务内报错。
	channel := models.Channel{NodeID: node.NodeID, HardwareType: "uart", BusType: "UART", Enabled: true}
	if err := db.Create(&channel).Error; err != nil {
		t.Fatal(err)
	}
	edge := models.EdgeDevice{NodeID: node.NodeID, ChannelID: channel.ID, DeviceConfigID: 1, Type: "sn3001_rain", HardwareID: "1", Name: "rain", Enabled: true, Status: "active"}
	if err := db.Create(&edge).Error; err != nil {
		t.Fatal(err)
	}
	commandID := "00112233-4455-6677-8899-aabbccddeeff"
	digestHex := "102132435465768798a9bacbdcedfe0f00112233445566778899aabbccddeeff"
	execution := models.CommandExecution{
		CommandID: commandID, EdgeDeviceID: edge.ID, NodeID: node.NodeID, DeviceType: edge.Type,
		DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID, ActionID: "set_baud_rate", ActionVersion: 1,
		ActorUserID: 1, IdempotencyScope: "test", IdempotencyKey: "test-side-effect-0001", RequestHash: "request",
		ParamsJSON: `{"value":"9600"}`, Status: commandexec.StatusDispatched, DeadlineAt: time.Now().Add(time.Minute), CreatedAt: time.Now(),
	}
	if err := db.Create(&execution).Error; err != nil {
		t.Fatal(err)
	}
	attempt := models.CommandAttempt{
		CommandID: commandID, AttemptNo: 1, Status: commandexec.StatusDispatched, EnvelopeID: "test-envelope",
		WireDigest: digestHex, BootID: "boot-1", FencingToken: 1, CreatedAt: time.Now(),
	}
	if err := db.Create(&attempt).Error; err != nil {
		t.Fatal(err)
	}
	at := time.Now().UTC().Add(-time.Minute)
	automation := models.AutomationEvent{RuleID: 1, TriggeredAt: at, Result: models.AutomationResultExecuted, CommandID: commandID, CreatedAt: at}
	if err := db.Create(&automation).Error; err != nil {
		t.Fatal(err)
	}
	registry := drivers.NewRegistry()
	drivers.RegisterBuiltInDrivers(registry)
	manager := NewManager(db, nil, nil, nil, nil, nil, registry)
	manager.SetCommandExecutionService(commandexec.NewService(db, deviceaction.NewBuiltInRegistry(registry)))
	var commandBytes, digest [16]byte
	decodedID, _ := hex.DecodeString("00112233445566778899aabbccddeeff")
	decodedDigest, _ := hex.DecodeString(digestHex[:32])
	copy(commandBytes[:], decodedID)
	copy(digest[:], decodedDigest)
	// 设备回显 9600 的 Modbus 写帧（unit 1，寄存器 0x07D1，值 2），使 verifier 通过。
	raw := []byte{0x01, 0x06, 0x07, 0xD1, 0x00, 0x02}
	crc := parser.ModbusCRC16(raw)
	raw = append(raw, byte(crc), byte(crc>>8))
	enc := frame.NewEncoder(frame.MsgChannelCmdV2Final)
	enc.EncodeBytes(1, commandBytes[:])
	enc.EncodeBytes(2, digest[:])
	enc.EncodeVarint(3, 1)
	enc.EncodeString(4, "boot-1")
	enc.EncodeVarint(5, 1)
	enc.EncodeVarint(6, 1)
	enc.EncodeVarint(7, 0)
	enc.EncodeBytes(8, raw)
	manager.handleChannelCmdV2Response(node.NodeID, enc.Bytes())

	var got models.CommandExecution
	if err := db.First(&got, "command_id = ?", commandID).Error; err != nil {
		t.Fatal(err)
	}
	if got.Status != commandexec.StatusFailed || got.FinalReason != "final_failed" {
		t.Fatalf("execution status=%q final_reason=%q", got.Status, got.FinalReason)
	}
	var event models.AutomationEvent
	if err := db.First(&event, automation.ID).Error; err != nil {
		t.Fatal(err)
	}
	if event.Result != models.AutomationResultFailedExecution {
		t.Fatalf("automation result=%q", event.Result)
	}
	for _, want := range []string{"服务端处理失败", "malformed UART bus_config", "final_reason=final_failed"} {
		if !strings.Contains(event.Detail, want) {
			t.Fatalf("automation detail=%q 缺少 %q", event.Detail, want)
		}
	}
	if strings.Contains(event.Detail, "服务端回读校验未通过") {
		t.Fatalf("automation detail=%q 不得把副作用回滚归因成服务端回读校验", event.Detail)
	}
	if strings.Contains(event.Detail, "未记录判定原因") {
		t.Fatalf("automation detail=%q 不得落回未记录判定原因", event.Detail)
	}
	var inbox models.CommandInbox
	if err := db.Where("command_id = ?", commandID).Order("received_at DESC").First(&inbox).Error; err != nil {
		t.Fatal(err)
	}
	if inbox.EventType != "final_failed" {
		t.Fatalf("inbox event_type=%q", inbox.EventType)
	}
	var payload map[string]interface{}
	if err := json.Unmarshal([]byte(inbox.PayloadJSON), &payload); err != nil {
		t.Fatal(err)
	}
	if sideEffect, _ := payload["side_effect_error"].(string); !strings.Contains(sideEffect, "malformed UART bus_config") {
		t.Fatalf("inbox side_effect_error=%q", payload["side_effect_error"])
	}
}
