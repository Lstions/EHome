package nodemgr

// handler_channel_cmd_v2_child_test.go —— 内部子命令（parent_command_id 非空）
// 仍保留 VerifyFinal / RecordInbox 证据，但不得产生 SN3001 配置副作用、
// config eventBus 事件、自动化回填或用户 WS 广播。

import (
	"encoding/hex"
	"testing"
	"time"

	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/events"
	"ehome/backend/internal/models"
	"ehome/backend/internal/websocket"
	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/parser"
	"ehome/backend/testutil"

	"gorm.io/gorm"
)

type v2ChildFixture struct {
	db         *gorm.DB
	manager    *Manager
	hub        *websocket.Hub
	node       models.Node
	channel    models.Channel
	commandID  string
	command    [16]byte
	digest     [16]byte
	automation models.AutomationEvent
}

func newV2ChildFixture(t *testing.T, parentID *string) v2ChildFixture {
	t.Helper()
	db := testutil.OpenTestDB(t)
	node := models.Node{NodeID: "node-v2-child", Name: "node", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	channel := models.Channel{NodeID: node.NodeID, HardwareType: "uart", BusType: "UART", BusConfig: "1415000012C0", Enabled: true}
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
		ActorUserID: 1, IdempotencyScope: "test", IdempotencyKey: "test-child-0001", RequestHash: "request",
		ParamsJSON: `{"value":"9600"}`, Status: commandexec.StatusDispatched, DeadlineAt: time.Now().Add(time.Minute), CreatedAt: time.Now(),
		ParentCommandID: parentID,
	}
	if parentID != nil {
		execution.ParentStepKey = "write:1"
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
	hub := websocket.NewHub()
	manager := NewManager(db, nil, hub, nil, nil, registry)
	manager.SetCommandExecutionService(commandexec.NewService(db, deviceaction.NewBuiltInRegistry(registry)))
	var commandBytes, digest [16]byte
	decodedID, _ := hex.DecodeString("00112233445566778899aabbccddeeff")
	decodedDigest, _ := hex.DecodeString(digestHex[:32])
	copy(commandBytes[:], decodedID)
	copy(digest[:], decodedDigest)
	return v2ChildFixture{db: db, manager: manager, hub: hub, node: node, channel: channel, commandID: commandID, command: commandBytes, digest: digest, automation: automation}
}

func (f v2ChildFixture) finalEnvelope(success bool, errorCode uint32, raw []byte) []byte {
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

// sn3001BaudWriteEcho 是 SN-3001 set_baud_rate（9600）的真实 Modbus 写响应回显，
// 让 VerifyFinal 通过，从而验证成功路径上的隐藏副作用守卫。
func sn3001BaudWriteEcho() []byte {
	raw := []byte{0x01, 0x06, 0x07, 0xD1, 0x00, 0x02}
	crc := parser.ModbusCRC16(raw)
	return append(raw, byte(crc), byte(crc>>8))
}

func expectNoDeviceOperationEvent(t *testing.T, ch <-chan websocket.Event, wait time.Duration) {
	t.Helper()
	deadline := time.After(wait)
	for {
		select {
		case evt := <-ch:
			if evt.Type == events.DeviceOperationUpdate {
				t.Fatalf("unexpected device_operation_update broadcast: %+v", evt)
			}
		case <-deadline:
			return
		}
	}
}

func waitDeviceOperationEvent(t *testing.T, ch <-chan websocket.Event) websocket.Event {
	t.Helper()
	timeout := time.After(time.Second)
	for {
		select {
		case evt := <-ch:
			if evt.Type == events.DeviceOperationUpdate {
				return evt
			}
		case <-timeout:
			t.Fatal("expected device_operation_update broadcast")
			return websocket.Event{}
		}
	}
}

func TestChannelCmdV2HiddenChildSkipsUserSideEffects(t *testing.T) {
	parentID := "99999999-8888-4777-8666-555555555555"
	f := newV2ChildFixture(t, &parentID)
	go f.hub.Run()
	hubEvents := f.hub.Subscribe()
	configEvents := f.manager.EventBus().Subscribe()
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.finalEnvelope(true, 0, sn3001BaudWriteEcho()))

	// 子命令证据必须保留：终态、driver 回读、attempt、inbox。
	var got models.CommandExecution
	if err := f.db.First(&got, "command_id = ?", f.commandID).Error; err != nil {
		t.Fatal(err)
	}
	if got.Status != commandexec.StatusSucceeded {
		t.Fatalf("child status=%s, want SUCCEEDED", got.Status)
	}
	if got.VerifiedResultJSON == "" || got.VerifiedResultJSON == "[]" {
		t.Fatalf("child verified_result=%q, want driver readback evidence", got.VerifiedResultJSON)
	}
	var attempt models.CommandAttempt
	if err := f.db.Where("command_id = ?", f.commandID).First(&attempt).Error; err != nil || attempt.Status != commandexec.StatusSucceeded || attempt.CompletedAt == nil {
		t.Fatalf("child attempt=%+v err=%v", attempt, err)
	}
	var inboxCount int64
	if err := f.db.Model(&models.CommandInbox{}).Where("command_id = ? AND event_type = ?", f.commandID, "final_succeeded").Count(&inboxCount).Error; err != nil || inboxCount != 1 {
		t.Fatalf("child final_succeeded inbox count=%d err=%v", inboxCount, err)
	}

	// 子命令不触发 SN3001 配置副作用、也不发布配置事件。
	var afterChannel models.Channel
	if err := f.db.First(&afterChannel, f.channel.ID).Error; err != nil {
		t.Fatal(err)
	}
	if afterChannel.BusConfig != f.channel.BusConfig {
		t.Fatalf("child mutated channel bus_config from %s to %s", f.channel.BusConfig, afterChannel.BusConfig)
	}
	var outboxCount int64
	if err := f.db.Model(&models.ConfigChangeOutbox{}).Where("node_id = ?", f.node.NodeID).Count(&outboxCount).Error; err != nil || outboxCount != 0 {
		t.Fatalf("child config_change_outbox count=%d err=%v", outboxCount, err)
	}
	select {
	case evt := <-configEvents:
		t.Fatalf("hidden child published config event: %+v", evt)
	case <-time.After(100 * time.Millisecond):
	}

	// 子命令不广播 WS，也不回填自动化事件。
	expectNoDeviceOperationEvent(t, hubEvents, 150*time.Millisecond)
	var automation models.AutomationEvent
	if err := f.db.First(&automation, f.automation.ID).Error; err != nil {
		t.Fatal(err)
	}
	if automation.Result != models.AutomationResultExecuted {
		t.Fatalf("hidden child backfilled automation result=%q", automation.Result)
	}
}

func TestChannelCmdV2HiddenChildFailureKeepsEvidenceWithoutBroadcast(t *testing.T) {
	parentID := "99999999-8888-4777-8666-555555555555"
	f := newV2ChildFixture(t, &parentID)
	go f.hub.Run()
	hubEvents := f.hub.Subscribe()
	configEvents := f.manager.EventBus().Subscribe()
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.finalEnvelope(false, 1005, nil))

	var got models.CommandExecution
	if err := f.db.First(&got, "command_id = ?", f.commandID).Error; err != nil {
		t.Fatal(err)
	}
	if got.Status != commandexec.StatusFailed || got.FinalReason != "final_failed" {
		t.Fatalf("child status=%q final_reason=%q", got.Status, got.FinalReason)
	}
	var attempt models.CommandAttempt
	if err := f.db.Where("command_id = ?", f.commandID).First(&attempt).Error; err != nil || attempt.Status != commandexec.StatusFailed || attempt.CompletedAt == nil {
		t.Fatalf("child attempt=%+v err=%v", attempt, err)
	}
	var inbox models.CommandInbox
	if err := f.db.Where("command_id = ? AND event_type = ?", f.commandID, "final_failed").First(&inbox).Error; err != nil {
		t.Fatalf("child final_failed inbox missing: %v", err)
	}
	if len(inbox.PayloadJSON) == 0 {
		t.Fatalf("child inbox payload empty")
	}

	var outboxCount int64
	if err := f.db.Model(&models.ConfigChangeOutbox{}).Where("node_id = ?", f.node.NodeID).Count(&outboxCount).Error; err != nil || outboxCount != 0 {
		t.Fatalf("child failure created config_change_outbox count=%d err=%v", outboxCount, err)
	}
	select {
	case evt := <-configEvents:
		t.Fatalf("hidden child failure published config event: %+v", evt)
	case <-time.After(100 * time.Millisecond):
	}
	expectNoDeviceOperationEvent(t, hubEvents, 150*time.Millisecond)
	var automation models.AutomationEvent
	if err := f.db.First(&automation, f.automation.ID).Error; err != nil {
		t.Fatal(err)
	}
	if automation.Result != models.AutomationResultExecuted {
		t.Fatalf("hidden child failure backfilled automation result=%q", automation.Result)
	}
}

// 正向对照：普通命令（parent_command_id 为空）仍会应用 SN3001 配置副作用、
// 发布 config eventBus 并广播 WS，证明上面的负向断言不是空测试。
func TestChannelCmdV2OrdinaryCommandStillBroadcastsAndAppliesSideEffect(t *testing.T) {
	f := newV2ChildFixture(t, nil)
	go f.hub.Run()
	hubEvents := f.hub.Subscribe()
	configEvents := f.manager.EventBus().Subscribe()
	f.manager.handleChannelCmdV2Response(f.node.NodeID, f.finalEnvelope(true, 0, sn3001BaudWriteEcho()))

	var got models.CommandExecution
	if err := f.db.First(&got, "command_id = ?", f.commandID).Error; err != nil || got.Status != commandexec.StatusSucceeded {
		t.Fatalf("ordinary execution=%+v err=%v", got, err)
	}
	var afterChannel models.Channel
	if err := f.db.First(&afterChannel, f.channel.ID).Error; err != nil {
		t.Fatal(err)
	}
	if afterChannel.BusConfig != "141500002580" {
		t.Fatalf("ordinary bus_config=%q, want 141500002580", afterChannel.BusConfig)
	}
	var outboxCount int64
	if err := f.db.Model(&models.ConfigChangeOutbox{}).Where("node_id = ?", f.node.NodeID).Count(&outboxCount).Error; err != nil || outboxCount != 1 {
		t.Fatalf("ordinary config_change_outbox count=%d err=%v", outboxCount, err)
	}
	select {
	case evt := <-configEvents:
		if evt.NodeID != f.node.NodeID {
			t.Fatalf("unexpected config event=%+v", evt)
		}
	case <-time.After(time.Second):
		t.Fatal("ordinary command did not publish config event")
	}
	evt := waitDeviceOperationEvent(t, hubEvents)
	payload, _ := evt.Payload.(map[string]interface{})
	if payload["command_id"] != f.commandID {
		t.Fatalf("broadcast payload=%v, want command_id %s", payload, f.commandID)
	}
}
