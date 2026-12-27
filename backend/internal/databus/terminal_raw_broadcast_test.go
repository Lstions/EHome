package databus

import (
	"encoding/hex"
	"errors"
	"testing"
	"time"

	"ehome/backend/internal/drivers"
	"ehome/backend/internal/events"
	"ehome/backend/internal/models"
	"ehome/backend/internal/terminal"
	"ehome/backend/internal/websocket"

	"gorm.io/gorm"
)

// failingTestDriver exercises the decode-failure branch (malformed sensor frame).
type failingTestDriver struct{ plainTestDriver }

func (d *failingTestDriver) DeviceType() string { return "failing_test" }

func (d *failingTestDriver) ParseData(raw []byte) ([]drivers.SensorData, error) {
	return nil, errors.New("garbled frame")
}

type rawTerminalFixture struct {
	db      *gorm.DB
	node    models.Node
	channel models.Channel
	device  models.EdgeDevice
	hub     *websocket.Hub
	sub     chan websocket.Event
	termMgr *terminal.Manager
}

func newRawTerminalFixture(t *testing.T, deviceType string) *rawTerminalFixture {
	t.Helper()
	db := newConsumerTestDB(t)
	node := models.Node{NodeID: "raw-terminal-node", Name: "Raw Terminal Node", Status: "active"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatalf("create node: %v", err)
	}
	channel := models.Channel{NodeID: node.NodeID, HardwareID: "UART0", HardwareType: "UART"}
	if err := db.Create(&channel).Error; err != nil {
		t.Fatalf("create channel: %v", err)
	}
	device := models.EdgeDevice{Name: "raw-dev", NodeID: node.NodeID, ChannelID: channel.ID, Type: deviceType, Status: "active", Enabled: true}
	if err := db.Create(&device).Error; err != nil {
		t.Fatalf("create edge device: %v", err)
	}
	hub := websocket.NewHub()
	go hub.Run()
	sub := hub.Subscribe()
	t.Cleanup(func() { hub.Unsubscribe(sub) })
	return &rawTerminalFixture{
		db:      db,
		node:    node,
		channel: channel,
		device:  device,
		hub:     hub,
		sub:     sub,
		termMgr: terminal.NewManager(),
	}
}

type wsCapture struct {
	channelData []map[string]interface{}
	dataUpdates int
}

// waitForTerminalEvents waits for want channel_data frames, then drains a short
// quiet window so duplicate broadcasts fail the assertion.
func waitForTerminalEvents(t *testing.T, sub chan websocket.Event, want int, timeout, quiet time.Duration) wsCapture {
	t.Helper()
	var got wsCapture
	deadline := time.NewTimer(timeout)
	defer deadline.Stop()
	var quietC <-chan time.Time
	var quietTimer *time.Timer
	defer func() {
		if quietTimer != nil {
			quietTimer.Stop()
		}
	}()
	for {
		select {
		case evt := <-sub:
			switch evt.Type {
			case events.ChannelData:
				payload, _ := evt.Payload.(map[string]interface{})
				got.channelData = append(got.channelData, payload)
			case events.DataUpdate:
				got.dataUpdates++
			}
			if len(got.channelData) >= want && quietC == nil {
				quietTimer = time.NewTimer(quiet)
				quietC = quietTimer.C
			}
		case <-quietC:
			return got
		case <-deadline.C:
			t.Fatalf("timed out waiting for %d channel_data, got %d", want, len(got.channelData))
		}
	}
}

func TestSensorParserConsumerDecodeFailureBroadcastsRawAndMarksHistory(t *testing.T) {
	fx := newRawTerminalFixture(t, "failing_test")
	registry := drivers.NewRegistry()
	registry.Register(&failingTestDriver{})
	consumer := NewSensorParserConsumerWithRegistry(fx.db, fx.hub, passthroughReassembler{}, registry)
	consumer.SetTerminalManager(fx.termMgr)
	termConsumer := NewTerminalConsumer(fx.termMgr)

	raw := []byte{0x49, 0xa2, 0xea, 0x13}
	evt := DataEvent{
		EventID:      "evt-decode-failed",
		DeviceID:     fx.node.NodeID,
		ChannelID:    uint64(fx.channel.ID),
		EdgeDeviceID: uint64(fx.device.ID),
		CommandIndex: 2,
		RawData:      raw,
	}
	termConsumer.Handle(evt)
	consumer.Handle(evt)

	got := waitForTerminalEvents(t, fx.sub, 1, 2*time.Second, 150*time.Millisecond)
	if len(got.channelData) != 1 {
		t.Fatalf("channel_data count = %d, want 1: %v", len(got.channelData), got.channelData)
	}
	if got.dataUpdates != 0 {
		t.Fatalf("decode failure produced %d data_update events, want 0", got.dataUpdates)
	}
	payload := got.channelData[0]
	if payload["raw_hex"] != hex.EncodeToString(raw) {
		t.Errorf("raw_hex = %v, want %s", payload["raw_hex"], hex.EncodeToString(raw))
	}
	if payload["decode_status"] != terminal.DecodeStatusDecodeFailed {
		t.Errorf("decode_status = %v, want %q", payload["decode_status"], terminal.DecodeStatusDecodeFailed)
	}
	if payload["event_id"] != "evt-decode-failed" {
		t.Errorf("event_id = %v, want evt-decode-failed", payload["event_id"])
	}
	if payload["channel_id"] != float64(fx.channel.ID) {
		t.Errorf("channel_id = %v, want %d", payload["channel_id"], fx.channel.ID)
	}
	if payload["edge_device_id"] != float64(fx.device.ID) {
		t.Errorf("edge_device_id = %v, want %d", payload["edge_device_id"], fx.device.ID)
	}
	if _, hasData := payload["data"]; hasData {
		t.Errorf("decode failure payload must not carry parsed data: %v", payload)
	}

	entries := fx.termMgr.GetHistory(uint(fx.channel.ID), 10)
	if len(entries) != 1 {
		t.Fatalf("history len = %d, want 1: %+v", len(entries), entries)
	}
	e := entries[0]
	if e.DataHex != hex.EncodeToString(raw) || e.EventID != "evt-decode-failed" || e.EdgeDeviceID != uint64(fx.device.ID) {
		t.Errorf("history entry mismatch: %+v", e)
	}
	if e.DecodeStatus != terminal.DecodeStatusDecodeFailed {
		t.Errorf("history decode_status = %q, want %q", e.DecodeStatus, terminal.DecodeStatusDecodeFailed)
	}
}

func TestDataEventBusScheduledSuccessBroadcastsOnceAndMarksHistoryParsed(t *testing.T) {
	fx := newRawTerminalFixture(t, "plain_test")
	registry := drivers.NewRegistry()
	registry.Register(&plainTestDriver{})
	consumer := NewSensorParserConsumerWithRegistry(fx.db, fx.hub, passthroughReassembler{}, registry)
	consumer.SetTerminalManager(fx.termMgr)
	bus := NewDataEventBus()
	defer bus.Stop()
	bus.Register(NewWSPushConsumer(fx.hub))
	bus.Register(NewTerminalConsumer(fx.termMgr))
	bus.Register(consumer)

	raw := []byte{0x01, 0x02}
	bus.Publish(DataEvent{
		DeviceID:     fx.node.NodeID,
		ChannelID:    uint64(fx.channel.ID),
		EdgeDeviceID: uint64(fx.device.ID),
		RawData:      raw,
	})

	got := waitForTerminalEvents(t, fx.sub, 1, 2*time.Second, 200*time.Millisecond)
	if len(got.channelData) != 1 {
		t.Fatalf("scheduled success produced %d channel_data, want exactly 1: %v", len(got.channelData), got.channelData)
	}
	payload := got.channelData[0]
	eventID, _ := payload["event_id"].(string)
	if eventID == "" {
		t.Fatalf("channel_data missing generated event_id: %v", payload)
	}
	if payload["decode_status"] != terminal.DecodeStatusParsed {
		t.Errorf("decode_status = %v, want %q", payload["decode_status"], terminal.DecodeStatusParsed)
	}
	if payload["raw_hex"] != "0102" {
		t.Errorf("raw_hex = %v, want 0102", payload["raw_hex"])
	}
	dataMap, ok := payload["data"].(map[string]interface{})
	if !ok || len(dataMap) == 0 {
		t.Fatalf("parsed channel_data must keep data map for realtime consumers: %v", payload)
	}

	var entries []terminal.Entry
	eventually(t, func() bool {
		entries = fx.termMgr.GetHistory(uint(fx.channel.ID), 10)
		return len(entries) == 1 && entries[0].DecodeStatus == terminal.DecodeStatusParsed
	}, "history entry was not marked parsed")
	if entries[0].EventID != eventID {
		t.Errorf("history event_id = %q, want live event_id %q", entries[0].EventID, eventID)
	}
	if entries[0].DataHex != "0102" || entries[0].EdgeDeviceID != uint64(fx.device.ID) {
		t.Errorf("history raw/context mismatch: %+v", entries[0])
	}
}

func TestDataEventBusRejectedEventBroadcastsRawOnce(t *testing.T) {
	fx := newRawTerminalFixture(t, "plain_test")
	registry := drivers.NewRegistry()
	registry.Register(&plainTestDriver{})
	consumer := NewSensorParserConsumerWithRegistry(fx.db, fx.hub, passthroughReassembler{}, registry)
	consumer.SetTerminalManager(fx.termMgr)
	bus := NewDataEventBus()
	defer bus.Stop()
	bus.Register(NewWSPushConsumer(fx.hub))
	bus.Register(NewTerminalConsumer(fx.termMgr))
	bus.Register(consumer)

	raw := []byte{0xFF, 0x00}
	bus.Publish(DataEvent{
		DeviceID:     fx.node.NodeID,
		ChannelID:    uint64(fx.channel.ID),
		EdgeDeviceID: uint64(fx.device.ID),
		ErrorCode:    7,
		RawData:      raw,
	})

	got := waitForTerminalEvents(t, fx.sub, 1, 2*time.Second, 150*time.Millisecond)
	if len(got.channelData) != 1 {
		t.Fatalf("rejected scheduled event produced %d channel_data, want 1: %v", len(got.channelData), got.channelData)
	}
	payload := got.channelData[0]
	if payload["decode_status"] != terminal.DecodeStatusRejected {
		t.Errorf("decode_status = %v, want %q", payload["decode_status"], terminal.DecodeStatusRejected)
	}
	if payload["raw_hex"] != "ff00" || payload["error_code"] != float64(7) {
		t.Errorf("raw/error mismatch: %v", payload)
	}
	if _, hasData := payload["data"]; hasData {
		t.Errorf("rejected event must not carry parsed data: %v", payload)
	}
	if got.dataUpdates != 0 {
		t.Errorf("rejected scheduled event produced %d data_update, want 0", got.dataUpdates)
	}
	if payload["event_id"] == "" {
		t.Errorf("rejected channel_data missing event_id: %v", payload)
	}

	var entries []terminal.Entry
	eventually(t, func() bool {
		entries = fx.termMgr.GetHistory(uint(fx.channel.ID), 10)
		return len(entries) == 1 && entries[0].DecodeStatus == terminal.DecodeStatusRejected
	}, "rejected history entry was not marked rejected")
	if entries[0].EventID != payload["event_id"] {
		t.Errorf("history event_id = %q, live event_id = %v", entries[0].EventID, payload["event_id"])
	}
}

func TestWSPushConsumerBroadcastsRejectedAndPassiveRawWithStatus(t *testing.T) {
	fx := newRawTerminalFixture(t, "plain_test")
	wsPush := NewWSPushConsumer(fx.hub)
	cases := []struct {
		name       string
		evt        DataEvent
		wantStatus string
		wantRaw    string
	}{
		{
			name:       "passive raw",
			evt:        DataEvent{EventID: "evt-passive", DeviceID: "node-passive", ChannelID: 3, RawData: []byte{0xAA, 0x01}},
			wantStatus: terminal.DecodeStatusRaw,
			wantRaw:    "aa01",
		},
		{
			name:       "scheduled error with raw",
			evt:        DataEvent{EventID: "evt-sched-err-raw", DeviceID: "node-scheduled", ChannelID: 3, EdgeDeviceID: 42, ErrorCode: 7, RawData: []byte{0xFF}},
			wantStatus: terminal.DecodeStatusRejected,
			wantRaw:    "ff",
		},
		{
			name:       "scheduled error empty raw",
			evt:        DataEvent{EventID: "evt-sched-err-empty", DeviceID: "node-scheduled", ChannelID: 3, EdgeDeviceID: 42, ErrorCode: 7},
			wantStatus: terminal.DecodeStatusRejected,
			wantRaw:    "",
		},
		{
			name:       "scheduled empty raw",
			evt:        DataEvent{EventID: "evt-sched-empty", DeviceID: "node-scheduled", ChannelID: 3, EdgeDeviceID: 42},
			wantStatus: terminal.DecodeStatusRejected,
			wantRaw:    "",
		},
		{
			name:       "command error with raw",
			evt:        DataEvent{EventID: "evt-cmd-err-raw", DeviceID: "node-command", ChannelID: 3, RequestID: 9, ErrorCode: 3, RawData: []byte{0x11}},
			wantStatus: terminal.DecodeStatusRejected,
			wantRaw:    "11",
		},
		{
			name:       "command empty raw",
			evt:        DataEvent{EventID: "evt-cmd-empty", DeviceID: "node-command", ChannelID: 3, RequestID: 9},
			wantStatus: terminal.DecodeStatusRejected,
			wantRaw:    "",
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if !wsPush.ShouldHandle(tc.evt) {
				t.Fatalf("WSPush should handle %+v", tc.evt)
			}
			wsPush.Handle(tc.evt)
			got := waitForTerminalEvents(t, fx.sub, 1, 2*time.Second, 30*time.Millisecond)
			if len(got.channelData) != 1 {
				t.Fatalf("channel_data count = %d, want 1", len(got.channelData))
			}
			payload := got.channelData[0]
			if payload["event_id"] != tc.evt.EventID {
				t.Errorf("event_id = %v, want %q", payload["event_id"], tc.evt.EventID)
			}
			if payload["decode_status"] != tc.wantStatus {
				t.Errorf("decode_status = %v, want %q", payload["decode_status"], tc.wantStatus)
			}
			if payload["raw_hex"] != tc.wantRaw {
				t.Errorf("raw_hex = %v, want %q", payload["raw_hex"], tc.wantRaw)
			}
			if _, hasData := payload["data"]; hasData {
				t.Errorf("raw push must not carry data: %v", payload)
			}
			if payload["error_code"] != float64(tc.evt.ErrorCode) {
				t.Errorf("error_code = %v, want %d", payload["error_code"], tc.evt.ErrorCode)
			}
			if payload["request_id"] != float64(tc.evt.RequestID) {
				t.Errorf("request_id = %v, want %d", payload["request_id"], tc.evt.RequestID)
			}
			if payload["edge_device_id"] != float64(tc.evt.EdgeDeviceID) {
				t.Errorf("edge_device_id = %v, want %d", payload["edge_device_id"], tc.evt.EdgeDeviceID)
			}
		})
	}
}

func TestDataEventBusPublishesSameGeneratedEventIDToEveryConsumer(t *testing.T) {
	bus := NewDataEventBus()
	defer bus.Stop()
	c1 := &mockDataConsumer{name: "event-id-1", shouldH: true}
	c2 := &mockDataConsumer{name: "event-id-2", shouldH: true}
	bus.Register(c1)
	bus.Register(c2)

	bus.Publish(DataEvent{DeviceID: "node"})
	eventually(t, func() bool { return len(c1.getEvents()) == 1 && len(c2.getEvents()) == 1 }, "consumers did not receive generated-id event")
	id1 := c1.getEvents()[0].EventID
	id2 := c2.getEvents()[0].EventID
	if id1 == "" || id1 != id2 {
		t.Fatalf("generated event ids = %q / %q, want non-empty and equal", id1, id2)
	}

	bus.Publish(DataEvent{DeviceID: "node"})
	eventually(t, func() bool { return len(c1.getEvents()) == 2 }, "second event not delivered")
	if second := c1.getEvents()[1].EventID; second == id1 || second == "" {
		t.Fatalf("second generated event id = %q, want distinct from %q", second, id1)
	}

	bus.Publish(DataEvent{DeviceID: "node", EventID: "caller-supplied"})
	eventually(t, func() bool { return len(c1.getEvents()) == 3 }, "explicit-id event not delivered")
	if got := c1.getEvents()[2].EventID; got != "caller-supplied" {
		t.Fatalf("existing event id overwritten: got %q", got)
	}
}
