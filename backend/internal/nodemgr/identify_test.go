package nodemgr

import (
	"testing"

	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/protoframe"
)

func identifyTestHello(nodeID string) []byte {
	enc := frame.NewEncoder(frame.MsgHello)
	enc.EncodeString(1, nodeID)
	enc.EncodeString(2, "3.1.0")
	enc.EncodeString(3, "esp32c6")
	enc.EncodeVarint(4, 2)
	enc.EncodeVarint(5, 7)
	enc.EncodeBool(6, true)
	enc.EncodeString(7, "manifest")
	enc.EncodeString(8, "2.6")
	enc.EncodeVarint(frame.HelloFieldHandshakeNonce, 42)
	return enc.Bytes()
}

func TestIdentifyFirstFrame(t *testing.T) {
	payload := identifyTestHello("node-identify")
	h := protoframe.Header{Ver: protoframe.Version, Type: frame.MsgHello, PayloadLen: uint16(len(payload))}
	id, err := IdentifyFirstFrame(h, payload)
	if err != nil {
		t.Fatalf("IdentifyFirstFrame: %v", err)
	}
	if id != "node-identify" {
		t.Fatalf("node_id = %q, want node-identify", id)
	}

	// A non-Hello frame must be rejected even if the payload starts with a
	// Hello-like byte sequence.
	if _, err := IdentifyFirstFrame(protoframe.Header{Ver: protoframe.Version, Type: 0x03}, payload); err == nil {
		t.Error("IdentifyFirstFrame accepted a non-Hello header type")
	}
	if _, err := IdentifyFirstFrame(h, []byte{0x03, 0x08, 0x01}); err == nil {
		t.Error("IdentifyFirstFrame accepted non-Hello payload")
	}
	if _, err := IdentifyFirstFrame(h, payload[:len(payload)-3]); err == nil {
		t.Error("IdentifyFirstFrame accepted a truncated Hello")
	}
	if _, err := IdentifyFirstFrame(h, identifyTestHello("")); err == nil {
		t.Error("IdentifyFirstFrame accepted an empty node_id")
	}
}
