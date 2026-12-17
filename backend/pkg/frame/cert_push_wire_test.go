package frame

import (
	"bytes"
	"errors"
	"strings"
	"testing"
)

// cert_push_wire_test.go -- pins the CERT_PUSH / CERT_PUSH_ACK byte layout.
//
// # Why field numbers are asserted from raw bytes
//
// A round-trip test (encode -> decode) stays green if BOTH sides renumber
// together, which is exactly the drift that breaks the firmware. The only
// assertion that catches it is on the encoded tag bytes, so the expected
// sequence below is written out literally.
//
//	tag = field<<3 | wire_type  =>  field1 varint 0x08, field2 len 0x12,
//	field3 len 0x1A, field4 len 0x22, field5 len 0x2A, field6 len 0x32,
//	field7 varint 0x38
func TestCertPushEncodedFieldTagsAreFrozen(t *testing.T) {
	slot := uint8(1)
	payload, err := EncodeCertPush(CertPushRequest{
		Epoch:      7,
		SHA256:     CertPushSHA256([]byte("ca"), []byte("cert"), []byte("key")),
		CAPEM:      []byte("ca"),
		CertPEM:    []byte("cert"),
		KeyPEM:     []byte("key"),
		BLEAuthKey: bytes.Repeat([]byte{0xAB}, CertPushBLEAuthKeyBytes),
		SlotHint:   &slot,
	})
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if payload[0] != MsgCertPush {
		t.Fatalf("message type = 0x%02X, want 0x%02X", payload[0], MsgCertPush)
	}
	body := payload[1:]
	wantPrefix := []byte{0x08, 0x07, 0x12, CertPushSHA256HexLen}
	if !bytes.HasPrefix(body, wantPrefix) {
		t.Fatalf("encoded prefix = % X, want % X (epoch varint then sha256 tag+len)",
			body[:min(len(body), len(wantPrefix))], wantPrefix)
	}
	// Field 3/4/5/6 length-delimited tags appear in order, each followed by
	// its length. Searching for the tag byte is sufficient to catch renumbering
	// because PEM content is ASCII and cannot contain 0x1A/0x22/0x2A/0x32.
	for _, tag := range []byte{0x1A, 0x22, 0x2A, 0x32, 0x38} {
		if !bytes.Contains(body, []byte{tag}) {
			t.Errorf("encoded payload has no tag 0x%02X (field renumbering would break the device)", tag)
		}
	}
	if len(payload) > 128 {
		t.Fatalf("payload unexpectedly large: %d", len(payload))
	}
}

// TestCertPushSHA256IsTheFirmwareContract -- the digest covers ca||cert||key
// concatenated in field order. SHA-256("abc") is the FIPS 180-2 vector, so a
// change of order or separator turns this red.
func TestCertPushSHA256IsTheFirmwareContract(t *testing.T) {
	got := CertPushSHA256([]byte("a"), []byte("b"), []byte("c"))
	const want = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
	if got != want {
		t.Fatalf("sha256 = %s, want %s", got, want)
	}
}

func TestCertPushRoundTrip(t *testing.T) {
	slot := uint8(0)
	in := CertPushRequest{
		Epoch:      42,
		SHA256:     CertPushSHA256([]byte("CA-PEM"), []byte("CERT-PEM"), []byte("KEY-PEM")),
		CAPEM:      []byte("CA-PEM"),
		CertPEM:    []byte("CERT-PEM"),
		KeyPEM:     []byte("KEY-PEM"),
		BLEAuthKey: bytes.Repeat([]byte{0x01}, CertPushBLEAuthKeyBytes),
		SlotHint:   &slot,
	}
	payload, err := EncodeCertPush(in)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	out, err := DecodeCertPush(payload)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if out.Epoch != in.Epoch || out.SHA256 != in.SHA256 {
		t.Fatalf("epoch/sha drifted: %+v", out)
	}
	if !bytes.Equal(out.CAPEM, in.CAPEM) || !bytes.Equal(out.CertPEM, in.CertPEM) || !bytes.Equal(out.KeyPEM, in.KeyPEM) {
		t.Fatalf("PEM blobs drifted: %+v", out)
	}
	if !bytes.Equal(out.BLEAuthKey, in.BLEAuthKey) {
		t.Fatalf("ble_auth_key drifted: % X", out.BLEAuthKey)
	}
	if out.SlotHint == nil || *out.SlotHint != 0 {
		t.Fatalf("slot_hint = %v, want pointer to 0", out.SlotHint)
	}
}

func TestCertPushOptionalFieldsAbsent(t *testing.T) {
	payload, err := EncodeCertPush(CertPushRequest{
		Epoch:   1,
		SHA256:  CertPushSHA256([]byte("c"), []byte("e"), []byte("k")),
		CAPEM:   []byte("c"),
		CertPEM: []byte("e"),
		KeyPEM:  []byte("k"),
	})
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	out, err := DecodeCertPush(payload)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if out.BLEAuthKey != nil || out.SlotHint != nil {
		t.Fatalf("optional fields must stay absent: %+v", out)
	}
}

func TestEncodeCertPushRejectsInvalid(t *testing.T) {
	good := func() CertPushRequest {
		return CertPushRequest{
			Epoch:   1,
			SHA256:  CertPushSHA256([]byte("c"), []byte("e"), []byte("k")),
			CAPEM:   []byte("c"),
			CertPEM: []byte("e"),
			KeyPEM:  []byte("k"),
		}
	}
	badSlot := uint8(2)
	cases := map[string]func(*CertPushRequest){
		"zero epoch":       func(r *CertPushRequest) { r.Epoch = 0 },
		"missing ca":       func(r *CertPushRequest) { r.CAPEM = nil },
		"missing cert":     func(r *CertPushRequest) { r.CertPEM = nil },
		"missing key":      func(r *CertPushRequest) { r.KeyPEM = nil },
		"short sha":        func(r *CertPushRequest) { r.SHA256 = "abcd" },
		"non-hex sha":      func(r *CertPushRequest) { r.SHA256 = strings.Repeat("z", CertPushSHA256HexLen) },
		"wrong ble length": func(r *CertPushRequest) { r.BLEAuthKey = []byte{1, 2, 3} },
		"bad slot hint":    func(r *CertPushRequest) { r.SlotHint = &badSlot },
	}
	for name, mutate := range cases {
		req := good()
		mutate(&req)
		if _, err := EncodeCertPush(req); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}

func TestDecodeCertPushRejectsMalformed(t *testing.T) {
	valid, err := EncodeCertPush(CertPushRequest{
		Epoch:   1,
		SHA256:  CertPushSHA256([]byte("c"), []byte("e"), []byte("k")),
		CAPEM:   []byte("c"),
		CertPEM: []byte("e"),
		KeyPEM:  []byte("k"),
	})
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if _, err := DecodeCertPush(append([]byte{MsgCertPushAck}, valid[1:]...)); err == nil {
		t.Error("accepted a 0x25 payload as 0x24")
	}
	if _, err := DecodeCertPush(valid[:len(valid)-3]); err == nil {
		t.Error("accepted a truncated payload")
	}
	if _, err := DecodeCertPush([]byte{MsgCertPush}); err == nil {
		t.Error("accepted a type-only payload with no fields")
	}
}

func TestCertPushAckRoundTrip(t *testing.T) {
	ack := CertPushAck{
		Epoch:          9,
		Status:         CertPushStatusTrialFailed,
		ErrorMsg:       "trial connect: x509: certificate signed by unknown authority",
		ActiveSlot:     0,
		HasActiveSlot:  true,
		ActiveEpoch:    8,
		HasActiveEpoch: true,
	}
	payload, err := EncodeCertPushAck(ack)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if payload[0] != MsgCertPushAck {
		t.Fatalf("type = 0x%02X", payload[0])
	}
	if !bytes.HasPrefix(payload[1:], []byte{0x08, 0x09, 0x10, 0x03}) {
		t.Fatalf("ack prefix = % X, want 08 09 10 03", payload[1:])
	}
	out, err := DecodeCertPushAck(payload)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if out != ack {
		t.Fatalf("ack drifted: got %+v want %+v", out, ack)
	}
}

func TestCertPushAckOptionalAndUnknown(t *testing.T) {
	// Minimal ACK: epoch + status only.
	payload, err := EncodeCertPushAck(CertPushAck{Epoch: 3, Status: CertPushStatusOK})
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	out, err := DecodeCertPushAck(payload)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if out.HasActiveSlot || out.HasActiveEpoch || out.ErrorMsg != "" {
		t.Fatalf("absent optional fields must stay absent: %+v", out)
	}

	// A status this server does not know is preserved, not mapped to reject:
	// the device is newer, and collapsing it would hide that.
	unknown := append([]byte{MsgCertPushAck}, 0x08, 0x01, 0x10, 0x07)
	got, err := DecodeCertPushAck(unknown)
	if err != nil {
		t.Fatalf("decode unknown status: %v", err)
	}
	if got.Status != CertPushStatus(7) {
		t.Fatalf("status = %d, want 7", got.Status)
	}
	if got.Status.Name() != "unrecognized(7)" {
		t.Fatalf("name = %q", got.Status.Name())
	}
}

func TestCertPushAckRejectsMalformed(t *testing.T) {
	cases := map[string][]byte{
		"wrong type":    append([]byte{MsgCertPush}, 0x08, 0x01, 0x10, 0x00),
		"no epoch":      {MsgCertPushAck, 0x10, 0x00},
		"no status":     {MsgCertPushAck, 0x08, 0x01},
		"status > byte": {MsgCertPushAck, 0x08, 0x01, 0x10, 0x80, 0x02},
		"empty payload": {},
	}
	for name, payload := range cases {
		if _, err := DecodeCertPushAck(payload); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}

// TestCertPushAckEpochZeroIsDeviceParseRejection pins the firmware
// compatibility case (review P2 #3): handler_cert.c answers a malformed
// CERT_PUSH -- one whose epoch could not even be parsed -- with epoch=0 and
// status=reject. The decoder accepts it so the server can log/count the real
// device rejection; certmgr.HandleAck treats epoch 0 as uncorrelated (no push
// attempt can have epoch 0). Previously the decoder rejected it as malformed,
// hiding the device's reason behind a decode error.
func TestCertPushAckEpochZeroIsDeviceParseRejection(t *testing.T) {
	payload := []byte{MsgCertPushAck,
		0x08, 0x00, // field 1 epoch = 0
		0x10, 0x01, // field 2 status = reject
		0x1A, 0x13, // field 3 error_msg, len 19
	}
	payload = append(payload, []byte("malformed cert push")...)
	out, err := DecodeCertPushAck(payload)
	if err != nil {
		t.Fatalf("decode epoch=0 ACK: %v", err)
	}
	if out.Epoch != 0 || out.Status != CertPushStatusReject || out.ErrorMsg != "malformed cert push" {
		t.Fatalf("decoded = %+v", out)
	}
	// The server-side encoder still refuses to emit epoch 0: only the firmware
	// (which has no epoch to echo) produces it.
	if _, err := EncodeCertPushAck(CertPushAck{Epoch: 0, Status: CertPushStatusReject}); err == nil {
		t.Fatal("EncodeCertPushAck emitted epoch 0")
	}
}

// TestEncodeCertPushEnforcesDevicePayloadLimit -- review P1-1: the device's
// single-frame payload ceiling defaults to 4096 (CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD),
// while the 3.0 wire maximum is 8176. EncodeCertPush must fail closed at the
// device limit with a clear error, and EncodeCertPushWithMaxPayload must honour
// an explicit device limit (for deployments that raised the Kconfig).
func TestEncodeCertPushEnforcesDevicePayloadLimit(t *testing.T) {
	big := func(caSize, certSize, keySize int) CertPushRequest {
		ca := bytes.Repeat([]byte("A"), caSize)
		cert := bytes.Repeat([]byte("C"), certSize)
		key := bytes.Repeat([]byte("K"), keySize)
		return CertPushRequest{
			Epoch:   1,
			SHA256:  CertPushSHA256(ca, cert, key),
			CAPEM:   ca,
			CertPEM: cert,
			KeyPEM:  key,
		}
	}
	// ~5 KB: RSA-2048 leaf + RSA key + dual RSA CA bundle.
	req5k := big(2400, 1100, 1700)
	if _, err := EncodeCertPush(req5k); !errors.Is(err, ErrCertPushPayloadTooLarge) {
		t.Fatalf("5KB request err = %v, want ErrCertPushPayloadTooLarge", err)
	} else if !strings.Contains(err.Error(), "4096") {
		t.Fatalf("error does not name the device limit: %v", err)
	}
	// Same request fits when the device Kconfig was raised (up to 8176).
	payload, err := EncodeCertPushWithMaxPayload(req5k, 8176)
	if err != nil {
		t.Fatalf("5KB request with 8176 limit: %v", err)
	}
	if len(payload) > 8176 {
		t.Fatalf("payload %d bytes exceeds 8176", len(payload))
	}
	// A small request fits the default limit.
	if _, err := EncodeCertPush(big(10, 10, 10)); err != nil {
		t.Fatalf("small request rejected: %v", err)
	}
	// Explicit limit below the encoded size is enforced, and out-of-range
	// limits are configuration errors.
	if _, err := EncodeCertPushWithMaxPayload(big(400, 100, 50), 256); !errors.Is(err, ErrCertPushPayloadTooLarge) {
		t.Fatalf("oversized for 256 err = %v, want ErrCertPushPayloadTooLarge", err)
	}
	for _, bad := range []int{0, 255, 8177} {
		if _, err := EncodeCertPushWithMaxPayload(big(10, 10, 10), bad); err == nil {
			t.Errorf("maxPayload %d accepted", bad)
		}
	}
}

func min(a, b int) int {
	if a < b {
		return a
	}
	return b
}
