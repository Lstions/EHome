package nodemgr

import (
	"testing"

	"ehome/backend/internal/certmgr"
	"ehome/backend/pkg/frame"
	"ehome/backend/testutil"
)

// cert_ack_routing_test.go -- the 0x25 routing seam.
//
// nodemgr routes, certmgr decides. These tests prove the frame reaches the
// certificate manager through the real HandleFrame entry point (not a direct
// call to handleCertPushAck) and that a deployment without a manager drops the
// ACK without panicking or tearing down the session.

func TestCertPushAckWithoutManagerIsDropped(t *testing.T) {
	m := &Manager{}
	ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
		Epoch: 1, Status: frame.CertPushStatusOK,
	})
	if err != nil {
		t.Fatalf("encode ack: %v", err)
	}
	// Must not panic: a nil manager is a supported deployment state.
	m.HandleFrame("node-1", frame.MsgCertPushAck, ack)
}

func TestHandleFrameRoutesCertPushAckToCertManager(t *testing.T) {
	db := testutil.OpenTestDB(t)
	m := NewManager(db, nil, nil, nil, nil)
	cm, err := certmgr.NewManager(db, nil, certmgr.Options{})
	if err != nil {
		t.Fatalf("certmgr.NewManager: %v", err)
	}
	m.SetCertManager(cm)
	if m.CertManager() != cm {
		t.Fatal("CertManager() did not return the injected manager")
	}

	ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
		Epoch:          7,
		Status:         frame.CertPushStatusOK,
		ActiveSlot:     0,
		HasActiveSlot:  true,
		ActiveEpoch:    7,
		HasActiveEpoch: true,
	})
	if err != nil {
		t.Fatalf("encode ack: %v", err)
	}
	m.HandleFrame("node-route-1", frame.MsgCertPushAck, ack)

	var count int64
	if err := db.Model(&certmgr.DeviceCertPush{}).
		Where("node_id = ? AND epoch = ?", "node-route-1", 7).Count(&count).Error; err != nil {
		t.Fatalf("count push rows: %v", err)
	}
	if count != 1 {
		t.Fatalf("stale ACK row count = %d, want 1 (frame was not routed to certmgr)", count)
	}
}
