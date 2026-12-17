package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/x509"
	"encoding/pem"
	"os"
	"path/filepath"
	"testing"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/downlink"
	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/protoframe"

	"gorm.io/gorm"
)

// pinTestDBToOneConnection keeps an in-memory SQLite test database usable from
// multiple goroutines: each new SQLite connection to ":memory:" opens its own
// empty database, so a second connection would not see the migrated tables.
// The real transport/nodemgr/certmgr goroutines query the DB concurrently with
// the test, which is exactly when the pool would otherwise open one.
func pinTestDBToOneConnection(t *testing.T, db *gorm.DB) {
	t.Helper()
	sqlDB, err := db.DB()
	if err != nil {
		t.Fatalf("db.DB(): %v", err)
	}
	sqlDB.SetMaxOpenConns(1)
	sqlDB.SetMaxIdleConns(1)
}

// cert_push_trial_connect_e2e_test.go -- the regression test for the lost
// CERT_PUSH_ACK.
//
// Firmware (device_link_try_connect_with) validates a staged certificate by
// opening a SECOND mTLS connection with the same node certificate, completing
// the TLS handshake and closing it WITHOUT sending Hello, then sends
// CERT_PUSH_ACK on the ORIGINAL main session. Registering the trial connection
// as the node's session at handshake time closed the main session and lost the
// ACK, so the server reported a timeout while the device had actually activated
// the bundle. This test reproduces the exact sequence against the real
// transport + registry + nodemgr + certmgr and asserts the inventory converges.

func TestCertPushAckConvergesAfterTrialConnect(t *testing.T) {
	nodeID := "cert-push-node"
	pki := newE2EPKI(t, nodeID)
	srv, mgr, addr, db, _ := startE2EServerEx(t, pki)
	pinTestDBToOneConnection(t, db)

	caFile := writeE2EPKICAFile(t, pki)
	cm, err := certmgr.NewManager(db, downlink.New(srv.Registry()), certmgr.Options{
		TrustedCAFiles: []string{caFile},
	})
	if err != nil {
		t.Fatalf("certmgr.NewManager: %v", err)
	}
	mgr.SetCertManager(cm)

	// Import the device's certificate as provisional (as the API would).
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: pki.devCert.Certificate[0]})
	key, ok := pki.devCert.PrivateKey.(*ecdsa.PrivateKey)
	if !ok {
		t.Fatalf("unexpected device key type %T", pki.devCert.PrivateKey)
	}
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatalf("marshal device key: %v", err)
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	if _, err := cm.Import(nodeID, certmgr.BundleInput{
		Epoch: 1, CAPEM: pki.caPEM, CertPEM: certPEM, KeyPEM: keyPEM,
	}); err != nil {
		t.Fatalf("import provisional certificate: %v", err)
	}
	if inv, err := cm.Inventory(nodeID); err != nil || inv.Active != nil {
		t.Fatalf("inventory before push: active=%+v err=%v", inv.Active, err)
	}

	// Main device connection: mTLS + Hello, exactly like the firmware.
	mainConn := dialE2EDevice(t, pki, addr)
	if _, err := mainConn.Write(buildHelloFrame(t, nodeID, 4242)); err != nil {
		t.Fatalf("write Hello: %v", err)
	}
	if got := readUntilType(t, mainConn, frame.MsgHelloAck, serverInitiatedInterleaves, 5*time.Second); got == nil {
		t.Fatal("main session got no HelloAck -- device would not enter READY")
	}
	mainSession, ok := srv.Registry().Get(nodeID)
	if !ok {
		t.Fatal("main session missing from registry after Hello")
	}

	// Trial connect: a second mTLS connection that only handshakes, then closes
	// without sending a single frame.
	trial := dialE2EDevice(t, pki, addr)
	time.Sleep(150 * time.Millisecond)
	if got, ok := srv.Registry().Get(nodeID); !ok || got != mainSession {
		t.Fatal("trial TLS handshake replaced the main session before the ACK")
	}
	_ = trial.Close()
	time.Sleep(150 * time.Millisecond)
	if got, ok := srv.Registry().Get(nodeID); !ok || got != mainSession {
		t.Fatal("closing the trial connection removed/replaced the main session")
	}

	// The device now sends CERT_PUSH_ACK on the ORIGINAL main session.
	ackPayload, err := frame.EncodeCertPushAck(frame.CertPushAck{
		Epoch:          1,
		Status:         frame.CertPushStatusOK,
		ActiveSlot:     0,
		HasActiveSlot:  true,
		ActiveEpoch:    1,
		HasActiveEpoch: true,
	})
	if err != nil {
		t.Fatalf("encode CERT_PUSH_ACK: %v", err)
	}
	ackFrame := make([]byte, protoframe.HeaderSize+len(ackPayload))
	if err := protoframe.EncodeHeader(ackFrame, protoframe.Header{
		Ver: protoframe.Version, Type: frame.MsgCertPushAck, PayloadLen: uint16(len(ackPayload)),
	}); err != nil {
		t.Fatalf("encode ACK header: %v", err)
	}
	copy(ackFrame[protoframe.HeaderSize:], ackPayload)
	if _, err := mainConn.Write(ackFrame); err != nil {
		t.Fatalf("write CERT_PUSH_ACK on main session: %v", err)
	}

	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		inv, err := cm.Inventory(nodeID)
		if err == nil && inv.Active != nil && inv.Active.Epoch == 1 {
			if len(inv.PushHistory) == 0 || inv.PushHistory[0].Status != certmgr.PushStatusOK {
				t.Fatalf("inventory active but ACK not recorded in push history: %+v", inv.PushHistory)
			}
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	inv, _ := cm.Inventory(nodeID)
	t.Fatalf("inventory did not converge after CERT_PUSH_ACK on the main session: active=%+v pushes=%+v",
		inv.Active, inv.PushHistory)
}

// TestCertPushFlowSurvivesTrialConnect drives the complete CERT_PUSH flow:
// Push sends the bundle over the main session, the device trial-connects on a
// second mTLS connection and closes it without Hello, then ACKs on the main
// session. Push must return OK (not timeout) and the inventory must become
// active.
func TestCertPushFlowSurvivesTrialConnect(t *testing.T) {
	nodeID := "cert-push-flow-node"
	pki := newE2EPKI(t, nodeID)
	srv, mgr, addr, db, _ := startE2EServerEx(t, pki)
	pinTestDBToOneConnection(t, db)

	caFile := writeE2EPKICAFile(t, pki)
	cm, err := certmgr.NewManager(db, downlink.New(srv.Registry()), certmgr.Options{
		TrustedCAFiles: []string{caFile},
	})
	if err != nil {
		t.Fatalf("certmgr.NewManager: %v", err)
	}
	mgr.SetCertManager(cm)

	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: pki.devCert.Certificate[0]})
	key, ok := pki.devCert.PrivateKey.(*ecdsa.PrivateKey)
	if !ok {
		t.Fatalf("unexpected device key type %T", pki.devCert.PrivateKey)
	}
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatalf("marshal device key: %v", err)
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	if _, err := cm.Import(nodeID, certmgr.BundleInput{
		Epoch: 1, CAPEM: pki.caPEM, CertPEM: certPEM, KeyPEM: keyPEM,
	}); err != nil {
		t.Fatalf("import provisional certificate: %v", err)
	}

	mainConn := dialE2EDevice(t, pki, addr)
	if _, err := mainConn.Write(buildHelloFrame(t, nodeID, 5151)); err != nil {
		t.Fatalf("write Hello: %v", err)
	}
	if got := readUntilType(t, mainConn, frame.MsgHelloAck, serverInitiatedInterleaves, 5*time.Second); got == nil {
		t.Fatal("main session got no HelloAck")
	}
	mainSession, ok := srv.Registry().Get(nodeID)
	if !ok {
		t.Fatal("main session missing from registry after Hello")
	}

	type pushResult struct {
		out certmgr.PushOutcome
		err error
	}
	resCh := make(chan pushResult, 1)
	go func() {
		out, err := cm.Push(context.Background(), nodeID, 1, certmgr.PushOptions{
			Timeout: 5 * time.Second,
		})
		resCh <- pushResult{out: out, err: err}
	}()

	// Push cannot complete before the device ACKs; if it returns this early it
	// failed locally (e.g. no live session) and the read below would only time
	// out with a less useful message.
	select {
	case res := <-resCh:
		t.Fatalf("Push returned before delivering CERT_PUSH: out=%+v err=%v", res.out, res.err)
	case <-time.After(200 * time.Millisecond):
	}

	// The device receives CERT_PUSH on the main session.
	pushFrame := readUntilType(t, mainConn, frame.MsgCertPush, serverInitiatedInterleaves, 5*time.Second)
	if pushFrame == nil {
		t.Fatal("device never received CERT_PUSH on the main session")
	}
	req, err := frame.DecodeCertPush(pushFrame[protoframe.HeaderSize:])
	if err != nil {
		t.Fatalf("decode CERT_PUSH: %v", err)
	}
	if req.Epoch != 1 {
		t.Fatalf("pushed epoch = %d, want 1", req.Epoch)
	}

	// Trial connect: second mTLS connection, handshake only, close without Hello.
	trial := dialE2EDevice(t, pki, addr)
	time.Sleep(150 * time.Millisecond)
	if got, ok := srv.Registry().Get(nodeID); !ok || got != mainSession {
		t.Fatal("trial TLS handshake replaced the main session during CERT_PUSH")
	}
	_ = trial.Close()
	time.Sleep(150 * time.Millisecond)
	if got, ok := srv.Registry().Get(nodeID); !ok || got != mainSession {
		t.Fatal("closing the trial connection removed the main session during CERT_PUSH")
	}

	// ACK on the original main session.
	ackPayload, err := frame.EncodeCertPushAck(frame.CertPushAck{
		Epoch:          req.Epoch,
		Status:         frame.CertPushStatusOK,
		ActiveSlot:     0,
		HasActiveSlot:  true,
		ActiveEpoch:    req.Epoch,
		HasActiveEpoch: true,
	})
	if err != nil {
		t.Fatalf("encode ACK: %v", err)
	}
	ackFrame := make([]byte, protoframe.HeaderSize+len(ackPayload))
	if err := protoframe.EncodeHeader(ackFrame, protoframe.Header{
		Ver: protoframe.Version, Type: frame.MsgCertPushAck, PayloadLen: uint16(len(ackPayload)),
	}); err != nil {
		t.Fatalf("encode ACK header: %v", err)
	}
	copy(ackFrame[protoframe.HeaderSize:], ackPayload)
	if _, err := mainConn.Write(ackFrame); err != nil {
		t.Fatalf("write CERT_PUSH_ACK on main session: %v", err)
	}

	select {
	case res := <-resCh:
		if res.err != nil {
			t.Fatalf("Push returned error: %v", res.err)
		}
		if res.out.Status != certmgr.PushStatusOK || !res.out.Acked {
			t.Fatalf("Push outcome = %+v, want ok+acked (ACK was lost?)", res.out)
		}
		if res.out.ActiveSlot == nil || *res.out.ActiveSlot != 0 {
			t.Fatalf("Push outcome active slot = %v, want 0", res.out.ActiveSlot)
		}
	case <-time.After(6 * time.Second):
		t.Fatal("Push did not return after the device sent its ACK on the main session")
	}

	inv, err := cm.Inventory(nodeID)
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.Active == nil || inv.Active.Epoch != 1 {
		t.Fatalf("inventory active after push = %+v, want epoch 1", inv.Active)
	}
	if len(inv.PushHistory) == 0 || inv.PushHistory[0].Status != certmgr.PushStatusOK ||
		inv.PushHistory[0].AckedAt == nil {
		t.Fatalf("push history after ACK = %+v", inv.PushHistory)
	}
}

// writeE2EPKICAFile materialises the test PKI's CA PEM so certmgr.Options can
// load it. Import/issue are fail-closed without a trusted CA pool (P2 #15).
func writeE2EPKICAFile(t *testing.T, pki *e2ePKI) string {
	t.Helper()
	file := filepath.Join(t.TempDir(), "e2e-ca.pem")
	if err := os.WriteFile(file, pki.caPEM, 0o600); err != nil {
		t.Fatalf("write e2e CA file: %v", err)
	}
	return file
}
