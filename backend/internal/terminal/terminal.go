package terminal

import (
	"encoding/hex"
	"sync"
	"time"
)

const (
	// RingBuffer capacity per channel
	ringBufferSize = 256
	// Bound the out-of-order outcome table: TerminalConsumer and parser run on
	// independent workers, so an outcome can arrive before its raw entry.
	maxPendingStatuses = ringBufferSize
)

// Decode status values shared by terminal history and channel_data pushes.
// They describe whether a raw RX frame was parsed, rejected before parsing, or
// is passive terminal traffic that never enters the parser by design.
const (
	DecodeStatusRaw          = "raw"
	DecodeStatusRejected     = "rejected"
	DecodeStatusPending      = "pending"
	DecodeStatusParsed       = "parsed"
	DecodeStatusDecodeFailed = "decode_failed"
)

// Direction indicates TX or RX
type Direction int

const (
	DirectionTX Direction = iota
	DirectionRX
)

// Entry is a single terminal log entry
type Entry struct {
	Timestamp    time.Time `json:"timestamp"`
	Direction    string    `json:"direction"` // "tx" or "rx"
	DataHex      string    `json:"data_hex"`
	DataASCII    string    `json:"data_ascii"`
	Length       int       `json:"length"`
	EventID      string    `json:"event_id"`
	ErrorCode    uint64    `json:"error_code"`
	RequestID    uint64    `json:"request_id"`
	EdgeDeviceID uint64    `json:"edge_device_id"`
	DecodeStatus string    `json:"decode_status"`
}

// EntryMeta carries the data-event context that terminal history exposes to
// clients alongside the raw bytes.
type EntryMeta struct {
	EventID      string
	ErrorCode    uint64
	RequestID    uint64
	EdgeDeviceID uint64
	DecodeStatus string
	Timestamp    time.Time
}

// ChannelTerminal manages a ring buffer of TX/RX entries for a channel
type ChannelTerminal struct {
	mu            sync.RWMutex
	entries       []Entry
	head          int
	count         int
	cap           int
	pendingStatus map[string]string
	pendingOrder  []string
}

// NewChannelTerminal creates a new terminal with ring buffer
func NewChannelTerminal() *ChannelTerminal {
	return &ChannelTerminal{
		entries:       make([]Entry, ringBufferSize),
		cap:           ringBufferSize,
		pendingStatus: make(map[string]string),
	}
}

// Append adds a new entry to the ring buffer
func (t *ChannelTerminal) Append(dir Direction, data []byte) {
	t.appendWithMeta(dir, data, EntryMeta{})
}

func (t *ChannelTerminal) appendWithMeta(dir Direction, data []byte, meta EntryMeta) {
	t.mu.Lock()
	defer t.mu.Unlock()

	timestamp := meta.Timestamp
	if timestamp.IsZero() {
		timestamp = time.Now()
	}

	status := meta.DecodeStatus
	if meta.EventID != "" {
		if pending, ok := t.takePendingLocked(meta.EventID); ok {
			status = pending
		}
	}

	entry := Entry{
		Timestamp:    timestamp,
		Direction:    directionString(dir),
		DataHex:      hex.EncodeToString(data),
		DataASCII:    safeASCII(data),
		Length:       len(data),
		EventID:      meta.EventID,
		ErrorCode:    meta.ErrorCode,
		RequestID:    meta.RequestID,
		EdgeDeviceID: meta.EdgeDeviceID,
		DecodeStatus: status,
	}

	t.entries[t.head] = entry
	t.head = (t.head + 1) % t.cap
	if t.count < t.cap {
		t.count++
	}
}

// setDecodeStatus updates an existing entry in place or remembers the outcome
// until the matching raw entry arrives. Entries are matched by event_id, never
// by ring position, so overwriting a ring slot cannot apply a stale status to a
// new frame.
func (t *ChannelTerminal) setDecodeStatus(eventID string, status string) {
	if eventID == "" || status == "" {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()

	start := (t.head - t.count + t.cap) % t.cap
	for i := 0; i < t.count; i++ {
		idx := (start + i) % t.cap
		if t.entries[idx].EventID == eventID {
			t.entries[idx].DecodeStatus = status
			return
		}
	}

	if t.pendingStatus == nil {
		t.pendingStatus = make(map[string]string)
	}
	if _, exists := t.pendingStatus[eventID]; !exists && len(t.pendingOrder) >= maxPendingStatuses {
		oldest := t.pendingOrder[0]
		t.pendingOrder = t.pendingOrder[1:]
		delete(t.pendingStatus, oldest)
	}
	t.pendingStatus[eventID] = status
	for _, id := range t.pendingOrder {
		if id == eventID {
			return
		}
	}
	t.pendingOrder = append(t.pendingOrder, eventID)
}

func (t *ChannelTerminal) takePendingLocked(eventID string) (string, bool) {
	if t.pendingStatus == nil {
		return "", false
	}
	status, ok := t.pendingStatus[eventID]
	if !ok {
		return "", false
	}
	delete(t.pendingStatus, eventID)
	for i, id := range t.pendingOrder {
		if id == eventID {
			t.pendingOrder = append(t.pendingOrder[:i], t.pendingOrder[i+1:]...)
			break
		}
	}
	return status, true
}

// History returns the last n entries (most recent last)
func (t *ChannelTerminal) History(n int) []Entry {
	t.mu.RLock()
	defer t.mu.RUnlock()

	if n > t.count {
		n = t.count
	}

	result := make([]Entry, 0, n)
	// Calculate start position
	start := (t.head - n + t.cap) % t.cap
	for i := 0; i < n; i++ {
		idx := (start + i) % t.cap
		result = append(result, t.entries[idx])
	}

	return result
}

// Count returns current number of entries
func (t *ChannelTerminal) Count() int {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return t.count
}

// Manager manages terminals for all channels
type Manager struct {
	mu        sync.RWMutex
	terminals map[uint]*ChannelTerminal // key: channel_id
}

// NewManager creates a new terminal manager
func NewManager() *Manager {
	return &Manager{
		terminals: make(map[uint]*ChannelTerminal),
	}
}

// RecordTX records a transmitted command
func (m *Manager) RecordTX(deviceID string, channelID uint, data []byte) {
	m.record(deviceID, channelID, DirectionTX, data, EntryMeta{})
}

// RecordRX records received data
func (m *Manager) RecordRX(deviceID string, channelID uint, data []byte) {
	m.record(deviceID, channelID, DirectionRX, data, EntryMeta{})
}

// RecordRXWithMeta records received data together with event context used by
// terminal history (event_id, error_code, request_id, edge_device_id, status).
func (m *Manager) RecordRXWithMeta(deviceID string, channelID uint, data []byte, meta EntryMeta) {
	m.record(deviceID, channelID, DirectionRX, data, meta)
}

// SetDecodeStatus updates the decode outcome for a recorded RX event. The
// terminal is created lazily if needed so an outcome racing ahead of its raw
// entry is retained in the bounded pending table.
func (m *Manager) SetDecodeStatus(channelID uint, eventID string, status string) {
	if eventID == "" || status == "" {
		return
	}
	m.getOrCreateTerminal(channelID).setDecodeStatus(eventID, status)
}

func (m *Manager) getOrCreateTerminal(channelID uint) *ChannelTerminal {
	m.mu.RLock()
	t, ok := m.terminals[channelID]
	m.mu.RUnlock()

	if !ok {
		m.mu.Lock()
		t, ok = m.terminals[channelID]
		if !ok {
			t = NewChannelTerminal()
			m.terminals[channelID] = t
		}
		m.mu.Unlock()
	}
	return t
}

func (m *Manager) record(deviceID string, channelID uint, dir Direction, data []byte, meta EntryMeta) {
	m.getOrCreateTerminal(channelID).appendWithMeta(dir, data, meta)
}

// GetHistory returns terminal history for a channel
func (m *Manager) GetHistory(channelID uint, count int) []Entry {
	m.mu.RLock()
	t, ok := m.terminals[channelID]
	m.mu.RUnlock()

	if !ok {
		return []Entry{}
	}
	return t.History(count)
}

// Helper functions

func directionString(dir Direction) string {
	if dir == DirectionTX {
		return "tx"
	}
	return "rx"
}

func safeASCII(data []byte) string {
	result := make([]byte, len(data))
	for i, b := range data {
		if b >= 32 && b <= 126 {
			result[i] = b
		} else {
			result[i] = '.'
		}
	}
	return string(result)
}
