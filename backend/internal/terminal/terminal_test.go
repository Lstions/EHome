package terminal

import (
	"fmt"
	"testing"
	"time"
)

func TestNewChannelTerminal(t *testing.T) {
	ct := NewChannelTerminal()
	if ct == nil {
		t.Fatal("expected non-nil terminal")
	}
	if ct.Count() != 0 {
		t.Fatalf("expected 0 entries, got %d", ct.Count())
	}
}

func TestAppendAndHistory(t *testing.T) {
	ct := NewChannelTerminal()

	// Append 3 entries
	ct.Append(DirectionTX, []byte{0x01, 0x02})
	ct.Append(DirectionRX, []byte{0x03, 0x04, 0x05})
	ct.Append(DirectionTX, []byte{0x06})

	if ct.Count() != 3 {
		t.Fatalf("expected 3 entries, got %d", ct.Count())
	}

	// Get all history
	entries := ct.History(10)
	if len(entries) != 3 {
		t.Fatalf("expected 3 history entries, got %d", len(entries))
	}

	// Verify order (oldest first)
	if entries[0].Direction != "tx" {
		t.Errorf("entry[0] direction: expected tx, got %s", entries[0].Direction)
	}
	if entries[1].Direction != "rx" {
		t.Errorf("entry[1] direction: expected rx, got %s", entries[1].Direction)
	}
	if entries[2].Direction != "tx" {
		t.Errorf("entry[2] direction: expected tx, got %s", entries[2].Direction)
	}

	// Verify hex encoding
	if entries[0].DataHex != "0102" {
		t.Errorf("entry[0] hex: expected 0102, got %s", entries[0].DataHex)
	}
	if entries[0].Length != 2 {
		t.Errorf("entry[0] length: expected 2, got %d", entries[0].Length)
	}
}

func TestRingBufferOverflow(t *testing.T) {
	ct := NewChannelTerminal()
	// ringBufferSize = 256, write 300 entries
	for i := 0; i < 300; i++ {
		ct.Append(DirectionTX, []byte{byte(i % 256)})
	}

	// Should cap at 256
	if ct.Count() != 256 {
		t.Fatalf("expected 256 entries after overflow, got %d", ct.Count())
	}

	// Last 10 entries should be most recent
	entries := ct.History(10)
	if len(entries) != 10 {
		t.Fatalf("expected 10 entries, got %d", len(entries))
	}

	// Most recent entry should be byte(299 % 256) = 43
	last := entries[9]
	if last.DataHex != "2b" { // 0x2b = 43
		t.Errorf("last entry hex: expected 2b, got %s", last.DataHex)
	}
}

func TestHistoryLimit(t *testing.T) {
	ct := NewChannelTerminal()
	for i := 0; i < 10; i++ {
		ct.Append(DirectionTX, []byte{byte(i)})
	}

	// Request more than available
	entries := ct.History(100)
	if len(entries) != 10 {
		t.Fatalf("expected 10 entries (capped), got %d", len(entries))
	}

	// Request less than available
	entries = ct.History(3)
	if len(entries) != 3 {
		t.Fatalf("expected 3 entries, got %d", len(entries))
	}
}

func TestSafeASCII(t *testing.T) {
	tests := []struct {
		input    []byte
		expected string
	}{
		{[]byte{0x41, 0x42, 0x43}, "ABC"}, // printable
		{[]byte{0x01, 0x02, 0x03}, "..."}, // non-printable
		{[]byte{0x48, 0x00, 0x65}, "H.e"}, // mixed
		{[]byte{}, ""},                    // empty
		{[]byte{0x7F}, "."},               // DEL
		{[]byte{0x20, 0x7E}, " ~"},        // boundary
	}

	for _, tt := range tests {
		result := safeASCII(tt.input)
		if result != tt.expected {
			t.Errorf("safeASCII(%x): expected %q, got %q", tt.input, tt.expected, result)
		}
	}
}

func TestManagerRecordAndGetHistory(t *testing.T) {
	mgr := NewManager()

	// Record TX/RX for channel 1
	mgr.RecordTX("device1", 1, []byte{0x01, 0x03, 0x00, 0x00, 0x00, 0x01, 0x84, 0x0A})
	mgr.RecordRX("device1", 1, []byte{0x01, 0x03, 0x02, 0x00, 0x5A})

	entries := mgr.GetHistory(1, 10)
	if len(entries) != 2 {
		t.Fatalf("expected 2 entries, got %d", len(entries))
	}

	// First should be TX
	if entries[0].Direction != "tx" {
		t.Errorf("entry[0]: expected tx, got %s", entries[0].Direction)
	}
	// Second should be RX
	if entries[1].Direction != "rx" {
		t.Errorf("entry[1]: expected rx, got %s", entries[1].Direction)
	}
}

func TestManagerGetHistoryNonExistent(t *testing.T) {
	mgr := NewManager()
	entries := mgr.GetHistory(999, 10)
	if len(entries) != 0 {
		t.Fatalf("expected 0 entries for non-existent channel, got %d", len(entries))
	}
}

func TestDirectionString(t *testing.T) {
	if directionString(DirectionTX) != "tx" {
		t.Error("DirectionTX should be 'tx'")
	}
	if directionString(DirectionRX) != "rx" {
		t.Error("DirectionRX should be 'rx'")
	}
}

func TestRecordRXWithMetaKeepsEventContext(t *testing.T) {
	mgr := NewManager()
	ts := time.Date(2026, 12, 27, 9, 0, 1, 123000000, time.UTC)
	mgr.RecordRXWithMeta("node-1", 7, []byte{0x49, 0xA2, 0xEA, 0x13}, EntryMeta{
		EventID:      "boot-1",
		ErrorCode:    0,
		RequestID:    12,
		EdgeDeviceID: 34,
		DecodeStatus: DecodeStatusDecodeFailed,
		Timestamp:    ts,
	})

	entries := mgr.GetHistory(7, 10)
	if len(entries) != 1 {
		t.Fatalf("history entries = %d, want 1", len(entries))
	}
	e := entries[0]
	if e.DataHex != "49a2ea13" || e.Length != 4 {
		t.Fatalf("raw payload = %q len=%d, want 49a2ea13/4", e.DataHex, e.Length)
	}
	if e.EventID != "boot-1" || e.ErrorCode != 0 || e.RequestID != 12 || e.EdgeDeviceID != 34 {
		t.Fatalf("event context = %+v, want event_id/request_id/edge_device_id preserved", e)
	}
	if e.DecodeStatus != DecodeStatusDecodeFailed {
		t.Fatalf("decode_status = %q, want %q", e.DecodeStatus, DecodeStatusDecodeFailed)
	}
	if !e.Timestamp.Equal(ts) {
		t.Fatalf("timestamp = %v, want %v", e.Timestamp, ts)
	}
}

func TestSetDecodeStatusUpdatesEntryAndPendingOutcome(t *testing.T) {
	mgr := NewManager()

	// Parser outcome may arrive before TerminalConsumer records the raw entry.
	mgr.SetDecodeStatus(1, "evt-pending", DecodeStatusDecodeFailed)
	mgr.RecordRXWithMeta("node-1", 1, []byte{0xDE, 0xAD}, EntryMeta{
		EventID:      "evt-pending",
		DecodeStatus: DecodeStatusPending,
	})
	entries := mgr.GetHistory(1, 10)
	if len(entries) != 1 || entries[0].DecodeStatus != DecodeStatusDecodeFailed {
		t.Fatalf("pending decode status was not applied to raw entry: %+v", entries)
	}

	// Outcomes for already-recorded entries update in place without touching raw data.
	mgr.SetDecodeStatus(1, "evt-pending", DecodeStatusParsed)
	entries = mgr.GetHistory(1, 10)
	if len(entries) != 1 || entries[0].DecodeStatus != DecodeStatusParsed || entries[0].DataHex != "dead" {
		t.Fatalf("in-place decode status update failed: %+v", entries)
	}

	// Unknown event ids must not touch unrelated entries.
	mgr.RecordRXWithMeta("node-1", 1, []byte{0x01}, EntryMeta{EventID: "other", DecodeStatus: DecodeStatusParsed})
	mgr.SetDecodeStatus(1, "missing-id", DecodeStatusDecodeFailed)
	entries = mgr.GetHistory(1, 10)
	if entries[1].DecodeStatus != DecodeStatusParsed {
		t.Fatalf("unrelated entry status changed: %+v", entries[1])
	}
}

func TestPendingStatusTableIsBoundedAndDoesNotCrossRingEntries(t *testing.T) {
	mgr := NewManager()
	for i := 0; i < maxPendingStatuses+10; i++ {
		mgr.SetDecodeStatus(2, fmt.Sprintf("pending-%d", i), DecodeStatusDecodeFailed)
	}
	// The oldest pending outcome was evicted; its raw entry must keep its initial status.
	mgr.RecordRXWithMeta("node-1", 2, []byte{0x01}, EntryMeta{EventID: "pending-0", DecodeStatus: DecodeStatusPending})
	// The newest pending outcome is still remembered and applies on arrival.
	mgr.RecordRXWithMeta("node-1", 2, []byte{0x02}, EntryMeta{EventID: fmt.Sprintf("pending-%d", maxPendingStatuses+9), DecodeStatus: DecodeStatusPending})
	entries := mgr.GetHistory(2, 10)
	if entries[0].DecodeStatus != DecodeStatusPending {
		t.Fatalf("evicted pending status leaked onto pending-0: %+v", entries[0])
	}
	if entries[1].DecodeStatus != DecodeStatusDecodeFailed {
		t.Fatalf("recent pending status was lost: %+v", entries[1])
	}

	// Fill another channel's ring exactly once, then update an evicted event.
	// The overwritten ring slot must not inherit the late status of the evicted id.
	for i := 0; i < ringBufferSize; i++ {
		mgr.RecordRXWithMeta("node-1", 3, []byte{byte(i)}, EntryMeta{
			EventID:      fmt.Sprintf("ring-%d", i),
			DecodeStatus: DecodeStatusParsed,
		})
	}
	mgr.SetDecodeStatus(3, "ring-0", DecodeStatusDecodeFailed)
	mgr.RecordRXWithMeta("node-1", 3, []byte{0xFF}, EntryMeta{
		EventID:      fmt.Sprintf("ring-%d", ringBufferSize),
		DecodeStatus: DecodeStatusPending,
	})
	ring := mgr.GetHistory(3, ringBufferSize)
	if len(ring) != ringBufferSize {
		t.Fatalf("ring length = %d, want %d", len(ring), ringBufferSize)
	}
	if ring[0].EventID != "ring-1" || ring[0].DecodeStatus != DecodeStatusParsed {
		t.Fatalf("ring head after overwrite = %+v, want ring-1/parsed", ring[0])
	}
	last := ring[len(ring)-1]
	if last.EventID != fmt.Sprintf("ring-%d", ringBufferSize) || last.DecodeStatus != DecodeStatusPending {
		t.Fatalf("new ring entry inherited stale status: %+v", last)
	}
	for _, e := range ring {
		if e.EventID == "ring-0" {
			t.Fatalf("evicted ring-0 reappeared: %+v", e)
		}
		if e.DecodeStatus == DecodeStatusDecodeFailed {
			t.Fatalf("late status leaked onto another ring entry: %+v", e)
		}
	}
}
