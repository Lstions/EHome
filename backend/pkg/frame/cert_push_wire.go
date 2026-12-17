package frame

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"

	"ehome/backend/pkg/protoframe"
)

// cert_push_wire.go -- the payload format for MsgCertPush (0x24) and
// MsgCertPushAck (0x25).
//
// # Why the format lives here
//
// Design §2.5.2 designates pkg/frame as the single definition site for wire
// contracts: the C side (esp32-collector components/frame_codec) and this file
// are the two ends of one format, and a field number written down twice is a
// field number that will drift. Nothing in this file knows about the database,
// the certificate store or the API -- it is bytes in, bytes out.
//
// # Format (tag = field<<3 | wire_type, same TLV encoding as the rest of the
// protocol; see frame.go)
//
//	MsgCertPush (0x24), server -> device
//	  field 1  varint  slot_epoch      monotonic; must be > the device's current
//	                                   epoch or the device rejects (replay/downgrade guard)
//	  field 2  string  sha256          lowercase hex, 64 chars, over ca||cert||key
//	  field 3  bytes   ca_pem          CA certificate(s) the device should trust
//	  field 4  bytes   cert_pem        device certificate
//	  field 5  bytes   key_pem         device private key (only delivery channel)
//	  field 6  bytes   ble_auth_key    optional, exactly 16 bytes; ABSENT means
//	                                   "keep the key the device already has"
//	  field 7  varint  slot_hint       optional, 0=A 1=B (advisory staging target)
//
//	MsgCertPushAck (0x25), device -> server
//	  field 1  varint  slot_epoch      echoed back (correlation)
//	  field 2  varint  status          0=OK 1=reject 2=verify_failed 3=trial_failed
//	  field 3  string  error_msg       optional, human readable
//	  field 4  varint  active_slot     optional, 0=A 1=B
//	  field 5  varint  active_epoch    optional, the epoch the device is running
//
// # Two decisions worth stating explicitly
//
//  1. The ACK is correlated by epoch, not by a request id. The epoch is
//     already the device-side half of the idempotency rule ("must be greater
//     than the current epoch"), so a server that retries with the same epoch
//     is answered by the same ACK. A separate request id would be a second
//     monotonic counter with no independent meaning.
//  2. status is NOT range-checked on decode. An unrecognised code means the
//     device is newer than this server; collapsing it to "rejected" would
//     hide that (P3: no silent information loss). Callers render unknown
//     values as "unrecognized(N)".
const (
	CertPushFieldEpoch      uint8 = 1
	CertPushFieldSHA256     uint8 = 2
	CertPushFieldCAPEM      uint8 = 3
	CertPushFieldCertPEM    uint8 = 4
	CertPushFieldKeyPEM     uint8 = 5
	CertPushFieldBLEAuthKey uint8 = 6
	CertPushFieldSlotHint   uint8 = 7

	CertPushAckFieldEpoch       uint8 = 1
	CertPushAckFieldStatus      uint8 = 2
	CertPushAckFieldErrorMsg    uint8 = 3
	CertPushAckFieldActiveSlot  uint8 = 4
	CertPushAckFieldActiveEpoch uint8 = 5
)

// Sizes fixed by the design (docs/设计/证书轮换方案-2026-10-18.md §2.2).
const (
	// CertPushSHA256Bytes is the raw digest size; the wire carries it as hex.
	CertPushSHA256Bytes = 32
	// CertPushSHA256HexLen is len(hex.EncodeToString(make([]byte, 32))).
	CertPushSHA256HexLen = 2 * CertPushSHA256Bytes
	// CertPushBLEAuthKeyBytes is the BLE shared secret length (16 bytes = 32 hex
	// chars in the API contract). Not a tuning knob: the handshake is defined
	// over exactly 16 bytes.
	CertPushBLEAuthKeyBytes = 16
	// MaxCertPushErrorBytes bounds the human-readable ACK reason so a buggy or
	// hostile peer cannot make the server allocate an unbounded string.
	MaxCertPushErrorBytes = 256

	// DeviceLinkPayloadDefault/Min/Max mirror the firmware Kconfig
	// CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD (esp32-collector/main/Kconfig.projbuild):
	// default 4096, range 256..8176. The device's frame delimiter allocates
	// (max_payload + 12 header + 4 CRC) as ONE contiguous block and refuses to
	// start the link when that block does not fit, so a CERT_PUSH payload
	// larger than the device's limit is not merely delayed -- the device
	// rejects the frame (and, before it can even parse it, corrupts the TLS
	// stream / drops the session). 8176 is the protoframe ceiling, NOT a safe
	// device default.
	DeviceLinkPayloadDefault = 4096
	DeviceLinkPayloadMin     = 256
	DeviceLinkPayloadMax     = 8176
)

// ErrCertPushPayloadTooLarge marks an encoded CERT_PUSH that would not fit in
// one device-link frame. Callers map it to a clear operator-facing error
// (use ECDSA P-256 leaf + smaller CA bundle, or raise the device limit).
var ErrCertPushPayloadTooLarge = errors.New("cert push payload exceeds device link payload limit")

// CertPushStatus is the device's verdict, mirrored from cert_store.
type CertPushStatus uint8

const (
	// CertPushStatusOK means the device staged, verified, trial-connected and
	// activated the new slot.
	CertPushStatusOK CertPushStatus = 0
	// CertPushStatusReject means the device refused before touching NVS (bad
	// sha256, stale epoch, malformed material).
	CertPushStatusReject CertPushStatus = 1
	// CertPushStatusVerifyFailed means the material was written to the standby
	// slot but read-back/format verification failed; the active slot is intact.
	CertPushStatusVerifyFailed CertPushStatus = 2
	// CertPushStatusTrialFailed means the material verified but the trial mTLS
	// connection with the candidate certificate failed; the device is still
	// online on its old certificate.
	CertPushStatusTrialFailed CertPushStatus = 3
)

// Name renders a status for logs, metrics labels and API responses.
//
// Unknown values keep their number: "unrecognized(7)" tells an operator the
// device is newer than the server, which "unknown" would hide.
func (s CertPushStatus) Name() string {
	switch s {
	case CertPushStatusOK:
		return "ok"
	case CertPushStatusReject:
		return "reject"
	case CertPushStatusVerifyFailed:
		return "verify_failed"
	case CertPushStatusTrialFailed:
		return "trial_failed"
	default:
		return fmt.Sprintf("unrecognized(%d)", uint8(s))
	}
}

// CertPushRequest is a decoded 0x24 (or the input to EncodeCertPush).
type CertPushRequest struct {
	Epoch      uint64
	SHA256     string // lowercase hex over CAPEM||CertPEM||KeyPEM
	CAPEM      []byte
	CertPEM    []byte
	KeyPEM     []byte
	BLEAuthKey []byte // optional; nil/empty = keep the device's existing key
	SlotHint   *uint8 // optional; nil = device chooses
}

// CertPushSHA256 computes the digest the device verifies over the three PEM
// blobs concatenated in field order (ca || cert || key).
//
// The concatenation order is part of the contract: hashing a struct would
// change when the struct changes, and the firmware has no struct.
func CertPushSHA256(caPEM, certPEM, keyPEM []byte) string {
	h := sha256.New()
	h.Write(caPEM)
	h.Write(certPEM)
	h.Write(keyPEM)
	return hex.EncodeToString(h.Sum(nil))
}

// EncodeCertPush builds the payload for a downlink MsgCertPush.
//
// The payload's FIRST BYTE is the message type (2.x convention, and what the
// shared vectors encode), so this returns a complete payload including it.
//
// The encoded size is checked against DeviceLinkPayloadDefault (4096). That is
// the firmware default for CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD and the only
// limit the server can assume when the device does not advertise its own:
// an RSA-2048 leaf + RSA private key + dual RSA CA bundle is ~5 KB and would
// be rejected on the device. Online issuance therefore uses ECDSA P-256
// leaves (see certmgr/issuingCA.issue), and callers that know the deployment
// raised the device limit can use EncodeCertPushWithMaxPayload.
func EncodeCertPush(req CertPushRequest) ([]byte, error) {
	return EncodeCertPushWithMaxPayload(req, DeviceLinkPayloadDefault)
}

// EncodeCertPushWithMaxPayload is EncodeCertPush with an explicit device-link
// single-frame payload limit (the value of the device's
// CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD, or cert.device_link_max_payload).
func EncodeCertPushWithMaxPayload(req CertPushRequest, maxPayload int) ([]byte, error) {
	if maxPayload < DeviceLinkPayloadMin || maxPayload > DeviceLinkPayloadMax {
		return nil, fmt.Errorf("cert push: device link max payload %d is outside the firmware-supported range %d..%d",
			maxPayload, DeviceLinkPayloadMin, DeviceLinkPayloadMax)
	}
	if req.Epoch == 0 {
		return nil, fmt.Errorf("cert push: epoch must be >= 1 (0 is the unset value)")
	}
	if len(req.CAPEM) == 0 || len(req.CertPEM) == 0 || len(req.KeyPEM) == 0 {
		return nil, fmt.Errorf("cert push: ca_pem, cert_pem and key_pem are all required")
	}
	if err := validateCertPushSHA256(req.SHA256); err != nil {
		return nil, err
	}
	if len(req.BLEAuthKey) > 0 && len(req.BLEAuthKey) != CertPushBLEAuthKeyBytes {
		return nil, fmt.Errorf("cert push: ble_auth_key is %d bytes, want %d",
			len(req.BLEAuthKey), CertPushBLEAuthKeyBytes)
	}
	if req.SlotHint != nil && *req.SlotHint > 1 {
		return nil, fmt.Errorf("cert push: slot_hint %d is not 0 (A) or 1 (B)", *req.SlotHint)
	}

	enc := NewEncoder(MsgCertPush)
	enc.EncodeVarint(CertPushFieldEpoch, req.Epoch)
	enc.EncodeString(CertPushFieldSHA256, req.SHA256)
	enc.EncodeBytes(CertPushFieldCAPEM, req.CAPEM)
	enc.EncodeBytes(CertPushFieldCertPEM, req.CertPEM)
	enc.EncodeBytes(CertPushFieldKeyPEM, req.KeyPEM)
	if len(req.BLEAuthKey) > 0 {
		enc.EncodeBytes(CertPushFieldBLEAuthKey, req.BLEAuthKey)
	}
	if req.SlotHint != nil {
		enc.EncodeVarint(CertPushFieldSlotHint, uint64(*req.SlotHint))
	}
	if enc.Size() > maxPayload {
		return nil, fmt.Errorf("%w: encoded CERT_PUSH is %d bytes, device link single-frame limit is %d bytes "+
			"(CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD / cert.device_link_max_payload); "+
			"use an ECDSA P-256 leaf key and/or a smaller ca_pem, or raise the device limit to at most %d",
			ErrCertPushPayloadTooLarge, enc.Size(), maxPayload, protoframe.PayloadMax)
	}
	return enc.Bytes(), nil
}

// DecodeCertPush parses a 0x24 payload.
//
// The server only ever ENCODES 0x24, but the decoder exists (and is tested) so
// the firmware side has a byte-for-byte reference and host tests can prove the
// two directions agree.
func DecodeCertPush(payload []byte) (CertPushRequest, error) {
	var out CertPushRequest
	dec, err := NewDecoder(payload)
	if err != nil {
		return out, fmt.Errorf("cert push: %w", err)
	}
	if dec.MsgType() != MsgCertPush {
		return out, fmt.Errorf("cert push: message type 0x%02X, want 0x%02X",
			dec.MsgType(), MsgCertPush)
	}
	seen := map[uint8]bool{}
	for {
		field, err := dec.NextField()
		if err != nil {
			if errors.Is(err, ErrEndOfFrame) {
				break
			}
			return out, fmt.Errorf("cert push: malformed fields: %w", err)
		}
		switch field.FieldNum {
		case CertPushFieldEpoch, CertPushFieldSlotHint:
			if field.WireType != WireVarint {
				return out, fmt.Errorf("cert push: field %d wire type %d", field.FieldNum, field.WireType)
			}
			v := GetUint64(field)
			if field.FieldNum == CertPushFieldEpoch {
				out.Epoch = v
			} else {
				hint := uint8(v)
				out.SlotHint = &hint
			}
			seen[field.FieldNum] = true
		case CertPushFieldSHA256, CertPushFieldCAPEM, CertPushFieldCertPEM, CertPushFieldKeyPEM, CertPushFieldBLEAuthKey:
			if field.WireType != WireLengthDelimited {
				return out, fmt.Errorf("cert push: field %d wire type %d", field.FieldNum, field.WireType)
			}
			raw := GetBytes(field)
			switch field.FieldNum {
			case CertPushFieldSHA256:
				out.SHA256 = string(raw)
			case CertPushFieldCAPEM:
				out.CAPEM = raw
			case CertPushFieldCertPEM:
				out.CertPEM = raw
			case CertPushFieldKeyPEM:
				out.KeyPEM = raw
			case CertPushFieldBLEAuthKey:
				out.BLEAuthKey = raw
			}
			seen[field.FieldNum] = true
		}
	}
	for _, required := range []uint8{CertPushFieldEpoch, CertPushFieldSHA256, CertPushFieldCAPEM, CertPushFieldCertPEM, CertPushFieldKeyPEM} {
		if !seen[required] {
			return out, fmt.Errorf("cert push: missing required field %d", required)
		}
	}
	if out.Epoch == 0 {
		return out, fmt.Errorf("cert push: epoch must be >= 1")
	}
	if err := validateCertPushSHA256(out.SHA256); err != nil {
		return out, err
	}
	if len(out.BLEAuthKey) > 0 && len(out.BLEAuthKey) != CertPushBLEAuthKeyBytes {
		return out, fmt.Errorf("cert push: ble_auth_key is %d bytes, want %d",
			len(out.BLEAuthKey), CertPushBLEAuthKeyBytes)
	}
	if out.SlotHint != nil && *out.SlotHint > 1 {
		return out, fmt.Errorf("cert push: slot_hint %d is not 0 (A) or 1 (B)", *out.SlotHint)
	}
	return out, nil
}

func validateCertPushSHA256(v string) error {
	if len(v) != CertPushSHA256HexLen {
		return fmt.Errorf("cert push: sha256 is %d chars, want %d hex chars",
			len(v), CertPushSHA256HexLen)
	}
	if _, err := hex.DecodeString(v); err != nil {
		return fmt.Errorf("cert push: sha256 is not valid hex: %w", err)
	}
	return nil
}

// CertPushAck is a decoded 0x25.
//
// HasActiveSlot/HasActiveEpoch distinguish "the device reported slot 0" from
// "the device did not report a slot" -- with plain integers those two are the
// same value, and collapsing them would silently claim knowledge the device
// never sent.
type CertPushAck struct {
	Epoch          uint64
	Status         CertPushStatus
	ErrorMsg       string
	ActiveSlot     uint8
	HasActiveSlot  bool
	ActiveEpoch    uint64
	HasActiveEpoch bool
}

// EncodeCertPushAck builds a 0x25 payload (used by tests and by any
// non-firmware peer; the firmware builds this on-device).
func EncodeCertPushAck(ack CertPushAck) ([]byte, error) {
	if ack.Epoch == 0 {
		return nil, fmt.Errorf("cert push ack: epoch must be >= 1")
	}
	if len(ack.ErrorMsg) > MaxCertPushErrorBytes {
		return nil, fmt.Errorf("cert push ack: error_msg is %d bytes, limit %d",
			len(ack.ErrorMsg), MaxCertPushErrorBytes)
	}
	if ack.HasActiveSlot && ack.ActiveSlot > 1 {
		return nil, fmt.Errorf("cert push ack: active_slot %d is not 0 (A) or 1 (B)", ack.ActiveSlot)
	}
	enc := NewEncoder(MsgCertPushAck)
	enc.EncodeVarint(CertPushAckFieldEpoch, ack.Epoch)
	enc.EncodeVarint(CertPushAckFieldStatus, uint64(ack.Status))
	if ack.ErrorMsg != "" {
		enc.EncodeString(CertPushAckFieldErrorMsg, ack.ErrorMsg)
	}
	if ack.HasActiveSlot {
		enc.EncodeVarint(CertPushAckFieldActiveSlot, uint64(ack.ActiveSlot))
	}
	if ack.HasActiveEpoch {
		enc.EncodeVarint(CertPushAckFieldActiveEpoch, ack.ActiveEpoch)
	}
	return enc.Bytes(), nil
}

// DecodeCertPushAck parses a 0x25 payload.
func DecodeCertPushAck(payload []byte) (CertPushAck, error) {
	var out CertPushAck
	dec, err := NewDecoder(payload)
	if err != nil {
		return out, fmt.Errorf("cert push ack: %w", err)
	}
	if dec.MsgType() != MsgCertPushAck {
		return out, fmt.Errorf("cert push ack: message type 0x%02X, want 0x%02X",
			dec.MsgType(), MsgCertPushAck)
	}
	seenEpoch, seenStatus := false, false
	for {
		field, err := dec.NextField()
		if err != nil {
			if errors.Is(err, ErrEndOfFrame) {
				break
			}
			return out, fmt.Errorf("cert push ack: malformed fields: %w", err)
		}
		switch field.FieldNum {
		case CertPushAckFieldEpoch, CertPushAckFieldStatus, CertPushAckFieldActiveSlot, CertPushAckFieldActiveEpoch:
			if field.WireType != WireVarint {
				return out, fmt.Errorf("cert push ack: field %d wire type %d", field.FieldNum, field.WireType)
			}
			v := GetUint64(field)
			switch field.FieldNum {
			case CertPushAckFieldEpoch:
				out.Epoch = v
				seenEpoch = true
			case CertPushAckFieldStatus:
				if v > 0xFF {
					return out, fmt.Errorf("cert push ack: status %d overflows a byte", v)
				}
				out.Status = CertPushStatus(v)
				seenStatus = true
			case CertPushAckFieldActiveSlot:
				if v > 0xFF {
					return out, fmt.Errorf("cert push ack: active_slot %d overflows a byte", v)
				}
				out.ActiveSlot = uint8(v)
				out.HasActiveSlot = true
			case CertPushAckFieldActiveEpoch:
				out.ActiveEpoch = v
				out.HasActiveEpoch = true
			}
		case CertPushAckFieldErrorMsg:
			if field.WireType != WireLengthDelimited {
				return out, fmt.Errorf("cert push ack: error_msg wire type %d", field.WireType)
			}
			out.ErrorMsg = GetString(field)
		}
	}
	if !seenEpoch {
		return out, fmt.Errorf("cert push ack: missing epoch")
	}
	// Epoch 0 is accepted by the decoder on purpose: the firmware answers a
	// malformed CERT_PUSH (one whose epoch field could not be parsed) with
	// epoch=0 (components/msg_handler/handler_cert.c, malformed path). That
	// ACK cannot correlate with any push attempt (epochs start at 1), so
	// Manager.HandleAck treats it as an uncorrelated "device rejected the
	// frame" report instead of a malformed frame. Rejecting it here would
	// hide a real device-side rejection behind a decode error.
	if !seenStatus {
		return out, fmt.Errorf("cert push ack: missing status")
	}
	return out, nil
}
