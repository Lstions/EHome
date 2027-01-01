// Package frame implements the binary frame protocol encoder/decoder.
// Compatible with the ESP32 C implementation.
package frame

import (
	"encoding/binary"
	"errors"
	"fmt"
)

var ErrEndOfFrame = errors.New("end of frame")

// Wire types (protobuf compatible)

// Note: 设计文档 v2.0 最初提议 0xEB，实际实现选用 0x0B 保持兼容性
const (
	FrameMagic = 0x0B

	WireVarint          = 0
	WireFixed64         = 1
	WireLengthDelimited = 2
	WireStartGroup      = 3
	WireEndGroup        = 4
	WireFixed32         = 5
)

// OtaCmd field numbers (MsgOtaCmd = 0x0A)
//
//	Field 1: ota_id     (string)
//	Field 2: url        (string)
//	Field 3: checksum   (string)
//	Field 4: size       (varint)
//	Field 5: version    (string)
//	Field 6: sequence   (varint, uint32) — monotonic counter for dedup & log tracing
const OtaCmdFieldSequence uint8 = 6

// Hello v2.6 correlation fields. A zero/absent nonce is the legacy mode;
// non-zero values are echoed by HelloAck but are not authentication data.
const (
	HelloFieldProtocolVersion uint8 = 8
	HelloFieldHandshakeNonce  uint8 = 9
	// Hello 可选身份字段组 10–13（整组出现/整组缺省；见 docs/协议/二进制帧协议.md）。
	HelloFieldHwProfile         uint8 = 10
	HelloFieldFlashMB           uint8 = 11
	HelloFieldPsram             uint8 = 12
	HelloFieldElfSHA256         uint8 = 13
	HelloAckFieldHandshakeNonce uint8 = 3
)

// Message types
const (
	MsgHello         = 0x01
	MsgStatusRpt     = 0x02
	MsgDataRpt       = 0x03
	MsgConfigMfst    = 0x04
	MsgConfigRslt    = 0x05
	MsgWriteCmd      = 0x06
	MsgWriteRsp      = 0x07
	MsgPing          = 0x08
	MsgPong          = 0x09
	MsgOtaCmd        = 0x0A
	MsgOtaProg       = 0x0B
	MsgScanRpt       = 0x0C
	MsgScanReq       = 0x0D
	MsgQueryReq      = 0x0E
	MsgQueryRsp      = 0x0F
	MsgConfigQuery   = 0x10
	MsgConfigReport  = 0x11
	MsgHelloAck      = 0x12
	MsgConfigSyncReq = 0x13 // v2.1: ConfigSyncRequest (ESP→SVR)
	MsgConfigSyncRsp = 0x14 // v2.1: ConfigSyncResponse (SVR→ESP)
	// Phase 2: versioned single-step Channel control. 0x15..0x17 were
	// intentionally reserved between config sync and legacy PongAck.
	MsgChannelCmdV2      = 0x15 // SVR→ESP
	MsgChannelCmdV2Ack   = 0x16 // ESP→SVR, accepted/rejected
	MsgChannelCmdV2Final = 0x17 // ESP→SVR, exactly one terminal result
	MsgPongAck           = 0x18 // v3: PongAck (SVR→ESP, response to MsgPing from device)
	MsgResourceReport    = 0x19 // v3: ResourceReport (ESP→SVR, hardware resource report)
	MsgQueryResources    = 0x1A // v3: QueryResources (SVR→ESP, request device to send ResourceReport)
	MsgPeriphCmd         = 0x1B // v3.0: PeriphCmd (SVR→ESP, GPIO/PWM peripheral control)
	MsgPeriphRsp         = 0x1C // v3.0: PeriphRsp (ESP→SVR, peripheral operation result)
	MsgLogStream         = 0x1D // v2.5: LogStream (ESP→SVR, batched system log report)
	MsgDiagReport        = 0x1E // v2.6: DiagReport (ESP→SVR, boot/crash diagnostics)
	MsgDiagAck           = 0x1F // v2.6: DiagAck (SVR→ESP, crash-report persistence confirmation)
	// V3-2a: DataBatch (ESP→SVR) carries 1..4 non-critical periodic telemetry
	// samples in one frame. Wire layout is frozen in
	// docs/设计/V3-2a-DataBatch-落地契约-2026-10-05.md §2. The device only sends
	// it when HelloAck advertised CAP_DATA_BATCH_V1 (bit0 of features).
	MsgDataBatch = 0x20
	// MsgMemRpt is the firmware memory telemetry report (ESP→SVR). The 0x20 slot
	// was doubly claimed, so MSG_MEM_RPT moved to 0x21 (contract §0.1). Only the
	// constant is reserved here: parsing is task-9's deliverable.
	MsgMemRpt = 0x21

	// --- 3.0 device operations (added 2026-10-06) ---
	//
	// The firmware has had these since the "远程重启 / 恢复出厂" work
	// (components/device_op/include/device_op.h:62-63), but the Go side
	// never defined them. A message type the server cannot name is a
	// message it cannot route -- the frontend feature is unreachable
	// end-to-end even though the device half is finished.
	//
	// They belong HERE (not in pkg/protoframe): design §2.5.2 requires
	// MsgType to have exactly one definition site, and the assertion is
	// "grepping internal/ for these must be empty".
	//
	// Slots 0x22/0x23 were free in the existing table (0x20 DATA_BATCH,
	// 0x21 MEM_REPORT were already taken).
	MsgDeviceOp    = 0x22 // SVR→ESP: ask the device to perform an operation
	MsgDeviceOpAck = 0x23 // ESP→SVR: result (sent BEFORE a reboot)

	// --- 3.0 certificate rotation (added 2026-12-17) ---
	//
	// MSG_CERT_PUSH / MSG_CERT_PUSH_ACK as frozen in
	// docs/设计/证书轮换方案-2026-10-18.md §2.2: the ONLY way a device can
	// receive a new CA/certificate/private key without a USB cable. The body
	// format lives in cert_push_wire.go.
	//
	// Why the server may only SEND 0x24: it travels exclusively on an
	// already-authenticated mTLS session, so "who may receive a new identity"
	// is answered by the PKI in force, not by an in-band claim.
	MsgCertPush    = 0x24 // SVR→ESP: stage + verify + trial-connect a new cert bundle
	MsgCertPushAck = 0x25 // ESP→SVR: staged/activated/rejected, with reason
)

// DeviceOp codes (wire values -- append only, never renumber).
//
// Mirrors device_op_t in components/device_op/include/device_op.h.
// Reordering these silently changes what an operator's click does.
type DeviceOp uint8

const (
	DeviceOpReboot               DeviceOp = 1 // reboot only
	DeviceOpFactoryResetKeepConn DeviceOp = 2 // factory reset, keep connectivity/identity
	// DeviceOpFactoryResetFull 完整恢复出厂：清除 WiFi/服务器/密钥，回到未配置待配网状态。
	// 删除节点时由 DELETE /nodes/:id?factory_reset=true 下发。
	DeviceOpFactoryResetFull DeviceOp = 3
)

// DeviceOp results (wire values -- append only).
//
// Mirrors device_op_result_t. The frontend shows these, so a renumbering
// would display the wrong reason rather than fail loudly.
type DeviceOpResult uint8

const (
	DeviceOpOK                DeviceOpResult = 0
	DeviceOpErrUnknownOp      DeviceOpResult = 1 // unknown op (version mismatch)
	DeviceOpErrBusy           DeviceOpResult = 2 // another op in flight
	DeviceOpErrEraseFailed    DeviceOpResult = 3 // erase failed; device did NOT reboot, retryable
	DeviceOpErrBadArg         DeviceOpResult = 4
	DeviceOpErrAckFlushFailed DeviceOpResult = 5 // ACK not delivered; did NOT reboot
)

// DeviceOpResultName is the single place a result becomes human-readable.
//
// Unknown values are rendered with their number rather than "unknown":
// an unrecognised code means the device is newer than this server, and
// collapsing it to "unknown" would hide that (P3: no silent information loss).
func DeviceOpResultName(r DeviceOpResult) string {
	switch r {
	case DeviceOpOK:
		return "ok"
	case DeviceOpErrUnknownOp:
		return "unknown_op"
	case DeviceOpErrBusy:
		return "busy"
	case DeviceOpErrEraseFailed:
		return "erase_failed"
	case DeviceOpErrBadArg:
		return "bad_arg"
	case DeviceOpErrAckFlushFailed:
		return "ack_flush_failed"
	default:
		return fmt.Sprintf("unrecognized(%d)", uint8(r))
	}
}

// Field represents a decoded field
type Field struct {
	FieldNum uint8
	WireType uint8
	Value    interface{} // uint64 for varint, []byte for length-delimited
}

// Encoder builds binary frames
type Encoder struct {
	buf []byte
}

// NewEncoder creates a new encoder for the given message type
func NewEncoder(msgType uint8) *Encoder {
	return &Encoder{buf: []byte{msgType}}
}

// Bytes returns the encoded frame
func (e *Encoder) Bytes() []byte {
	return e.buf
}

// Size returns the current size of the encoded frame
func (e *Encoder) Size() int {
	return len(e.buf)
}

// EncodeVarint adds a varint field
func (e *Encoder) EncodeVarint(fieldNum uint8, value uint64) {
	e.buf = appendTag(e.buf, fieldNum, WireVarint)
	e.buf = appendVarint(e.buf, value)
}

// EncodeString adds a string field
func (e *Encoder) EncodeString(fieldNum uint8, value string) {
	e.buf = appendTag(e.buf, fieldNum, WireLengthDelimited)
	data := []byte(value)
	e.buf = appendVarint(e.buf, uint64(len(data)))
	e.buf = append(e.buf, data...)
}

// EncodeBytes adds a bytes field
func (e *Encoder) EncodeBytes(fieldNum uint8, value []byte) {
	e.buf = appendTag(e.buf, fieldNum, WireLengthDelimited)
	e.buf = appendVarint(e.buf, uint64(len(value)))
	e.buf = append(e.buf, value...)
}

// EncodeBool adds a bool field (encoded as varint 0/1)
func (e *Encoder) EncodeBool(fieldNum uint8, value bool) {
	var v uint64
	if value {
		v = 1
	}
	e.EncodeVarint(fieldNum, v)
}

// EncodeSubFrame encodes a nested sub-structure as a length-delimited bytes field.
// The caller encodes sub-fields into a sub-encoder, then wraps with this method.
// Equivalent to protobuf's length-delimited sub-message encoding.
func (e *Encoder) EncodeSubFrame(fieldNum uint8, subBuf []byte) {
	e.EncodeBytes(fieldNum, subBuf)
}

// SubEncoder creates a new encoder for encoding a sub-structure.
// The returned encoder does NOT include a message type byte (field 0),
// as sub-structures are pure field sequences wrapped in a length-delimited field.
func SubEncoder() *Encoder {
	return &Encoder{buf: nil}
}

// === Decoder ===

// Decoder parses binary frames
type Decoder struct {
	buf []byte
	pos int
}

// NewDecoder creates a decoder from raw frame bytes
func NewDecoder(buf []byte) (*Decoder, error) {
	if len(buf) < 1 {
		return nil, fmt.Errorf("empty frame")
	}
	return &Decoder{buf: buf, pos: 1}, nil
}

// NewSubDecoder creates a decoder for sub-messages (no message type byte).
// Unlike NewDecoder, it starts reading fields from position 0.
func NewSubDecoder(buf []byte) (*Decoder, error) {
	if len(buf) < 1 {
		return nil, fmt.Errorf("empty sub-frame")
	}
	return &Decoder{buf: buf, pos: 0}, nil
}

// MsgType returns the message type byte
func (d *Decoder) MsgType() uint8 {
	return d.buf[0]
}

// NextField reads the next field from the decoder
func (d *Decoder) NextField() (*Field, error) {
	if d.pos >= len(d.buf) {
		return nil, ErrEndOfFrame
	}

	tag, newPos, err := d.readVarint(d.pos)
	if err != nil {
		return nil, err
	}
	d.pos = newPos

	rawFieldNum := tag >> 3
	if rawFieldNum == 0 || rawFieldNum > 255 {
		return nil, fmt.Errorf("invalid field number: %d", rawFieldNum)
	}
	fieldNum := uint8(rawFieldNum)
	wireType := uint8(tag & 0x07)

	field := &Field{FieldNum: fieldNum, WireType: wireType}

	switch wireType {
	case WireVarint:
		val, newPos, err := d.readVarint(d.pos)
		if err != nil {
			return nil, err
		}
		d.pos = newPos
		field.Value = val

	case WireLengthDelimited:
		length, newPos, err := d.readVarint(d.pos)
		if err != nil {
			return nil, err
		}
		d.pos = newPos
		// Fuzz fix: guard against negative or overflow length
		if length < 0 || length > uint64(len(d.buf)) {
			return nil, fmt.Errorf("length-delimited field exceeds frame")
		}
		if d.pos+int(length) > len(d.buf) {
			return nil, fmt.Errorf("length-delimited field exceeds frame")
		}
		field.Value = d.buf[d.pos : d.pos+int(length)]
		d.pos += int(length)

	default:
		return nil, fmt.Errorf("unsupported wire type: %d", wireType)
	}

	return field, nil
}

// === Helpers ===

func appendTag(buf []byte, fieldNum uint8, wireType uint8) []byte {
	// Tags are varints too.  A one-byte tag is sufficient through field 15;
	// fields 16..31 require the canonical two-byte representation (for
	// example field 18 is 0x90, 0x01).  Keeping this here avoids truncating
	// the continuation bit when status telemetry grows beyond the legacy
	// field range.
	tag := (uint64(fieldNum) << 3) | uint64(wireType&0x07)
	return appendVarint(buf, tag)
}

func appendVarint(buf []byte, value uint64) []byte {
	for value > 0x7F {
		buf = append(buf, byte((value&0x7F)|0x80))
		value >>= 7
	}
	buf = append(buf, byte(value&0x7F))
	return buf
}

func (d *Decoder) readVarint(pos int) (uint64, int, error) {
	start := pos
	var result uint64
	var shift uint
	for {
		if pos >= len(d.buf) {
			return 0, pos, fmt.Errorf("incomplete varint")
		}
		b := d.buf[pos]
		// A uint64 varint has at most ten bytes, and at bit offset 63 the
		// terminal byte may carry only its low bit. Without this check values
		// such as 0x80*9,0x02 wrap to zero and can bypass uint32 validation.
		if shift == 63 && b > 1 {
			return 0, pos, fmt.Errorf("varint overflows uint64")
		}
		result |= uint64(b&0x7F) << shift
		pos++
		if b&0x80 == 0 {
			if pos-start > 1 && b == 0 {
				return 0, pos, fmt.Errorf("non-canonical varint")
			}
			break
		}
		shift += 7
		if shift >= 64 {
			return 0, pos, fmt.Errorf("varint too long")
		}
	}
	return result, pos, nil
}

// GetString extracts a string value from a field
func GetString(field *Field) string {
	if b, ok := field.Value.([]byte); ok {
		return string(b)
	}
	return ""
}

// GetUint64 extracts a uint64 value from a field
func GetUint64(field *Field) uint64 {
	if v, ok := field.Value.(uint64); ok {
		return v
	}
	return 0
}

// GetBytes extracts a byte slice from a field
func GetBytes(field *Field) []byte {
	if b, ok := field.Value.([]byte); ok {
		return b
	}
	return nil
}

// GetBool extracts a bool value from a field
func GetBool(field *Field) bool {
	if v, ok := field.Value.(uint64); ok {
		return v != 0
	}
	return false
}

// Uint64ToBytes converts uint64 to big-endian bytes
func Uint64ToBytes(v uint64) []byte {
	b := make([]byte, 8)
	binary.BigEndian.PutUint64(b, v)
	return b
}

// Uint32ToBytes converts uint32 to big-endian bytes
func Uint32ToBytes(v uint32) []byte {
	b := make([]byte, 4)
	binary.BigEndian.PutUint32(b, v)
	return b
}

// MsgTypeName returns a human-readable name for a message type byte
func MsgTypeName(msgType uint8) string {
	names := map[uint8]string{
		MsgHello:             "hello",
		MsgStatusRpt:         "status_report",
		MsgDataRpt:           "data_report",
		MsgConfigMfst:        "config_manifest",
		MsgConfigRslt:        "config_result",
		MsgWriteCmd:          "write_cmd",
		MsgWriteRsp:          "write_response",
		MsgPing:              "ping",
		MsgPong:              "pong",
		MsgOtaCmd:            "ota_cmd",
		MsgOtaProg:           "ota_progress",
		MsgScanRpt:           "scan_report",
		MsgScanReq:           "scan_request",
		MsgQueryReq:          "query_request",
		MsgQueryRsp:          "query_response",
		MsgConfigQuery:       "config_query",
		MsgConfigReport:      "config_report",
		MsgHelloAck:          "hello_ack",
		MsgConfigSyncReq:     "config_sync_request",
		MsgConfigSyncRsp:     "config_sync_response",
		MsgChannelCmdV2:      "channel_cmd_v2",
		MsgChannelCmdV2Ack:   "channel_cmd_v2_ack",
		MsgChannelCmdV2Final: "channel_cmd_v2_final",
		MsgPongAck:           "pong_ack",
		MsgResourceReport:    "resource_report",
		MsgQueryResources:    "query_resources",
		MsgPeriphCmd:         "periph_cmd",
		MsgPeriphRsp:         "periph_rsp",
		MsgLogStream:         "log_stream",
		MsgDiagReport:        "diag_report",
		MsgDiagAck:           "diag_ack",
		MsgDataBatch:         "data_batch",
		MsgMemRpt:            "mem_report",
		MsgDeviceOp:          "device_op",
		MsgDeviceOpAck:       "device_op_ack",
		MsgCertPush:          "cert_push",
		MsgCertPushAck:       "cert_push_ack",
	}
	if name, ok := names[msgType]; ok {
		return name
	}
	return "unknown"
}
