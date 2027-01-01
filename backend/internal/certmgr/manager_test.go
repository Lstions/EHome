package certmgr

import (
	"bytes"
	"context"
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"errors"
	"fmt"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"ehome/backend/pkg/frame"

	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
	"gorm.io/gorm/logger"
)

// manager_test.go -- the certificate inventory, CERT_PUSH/ACK convergence and
// BLE shared-secret behaviour.
//
// These tests use an in-memory SQLite database and a real Manager (not a stub),
// so the code paths exercised are the same ones production uses. The CA and
// device keys are mostly ECDSA P-256 for speed; dedicated tests also cover
// real RSA-2048 CAs (the existing PKI's key type) issuing ECDSA P-256 leaves,
// which is the online-issuance shape after review P1-1.

// testPKI is a self-signed CA plus the PEM files on disk that Options expects.
type testPKI struct {
	cert    *x509.Certificate
	key     crypto.Signer
	pem     []byte
	file    string
	keyFile string
}

func newTestCA(t *testing.T, dir, cn string, notAfter time.Time) *testPKI {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate CA key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate CA serial: %v", err)
	}
	now := time.Now()
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: cn},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              notAfter,
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create CA certificate: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse CA certificate: %v", err)
	}
	caPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	base := strings.ReplaceAll(cn, " ", "_")
	certFile := filepath.Join(dir, base+".pem")
	keyFile := filepath.Join(dir, base+".key")
	if err := os.WriteFile(certFile, caPEM, 0o600); err != nil {
		t.Fatalf("write CA file: %v", err)
	}
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatalf("marshal CA key: %v", err)
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	if err := os.WriteFile(keyFile, keyPEM, 0o600); err != nil {
		t.Fatalf("write CA key file: %v", err)
	}
	return &testPKI{cert: cert, key: key, pem: caPEM, file: certFile, keyFile: keyFile}
}

func (p *testPKI) issueDevice(t *testing.T, nodeID string, notBefore, notAfter time.Time) (certPEM, keyPEM []byte) {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate device key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate device serial: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: nodeID},
		NotBefore:             notBefore,
		NotAfter:              notAfter,
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, p.cert, &key.PublicKey, p.key)
	if err != nil {
		t.Fatalf("sign device certificate: %v", err)
	}
	certPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatalf("marshal device key: %v", err)
	}
	keyPEM = pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	return certPEM, keyPEM
}

// newTestRSACA creates a real RSA-2048 CA on disk, like the existing PKI.
func newTestRSACA(t *testing.T, dir, cn string, notAfter time.Time) *testPKI {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate RSA CA key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate RSA CA serial: %v", err)
	}
	now := time.Now()
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: cn},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              notAfter,
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create RSA CA certificate: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse RSA CA certificate: %v", err)
	}
	caPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	base := strings.ReplaceAll(cn, " ", "_")
	certFile := filepath.Join(dir, base+".pem")
	keyFile := filepath.Join(dir, base+".key")
	if err := os.WriteFile(certFile, caPEM, 0o600); err != nil {
		t.Fatalf("write RSA CA file: %v", err)
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(key)})
	if err := os.WriteFile(keyFile, keyPEM, 0o600); err != nil {
		t.Fatalf("write RSA CA key file: %v", err)
	}
	return &testPKI{cert: cert, key: key, pem: caPEM, file: certFile, keyFile: keyFile}
}

// issueDeviceRSA signs an RSA-2048 client certificate (the pre-fix online
// issuance shape: large leaf + PKCS#1 private key).
func (p *testPKI) issueDeviceRSA(t *testing.T, nodeID string, notBefore, notAfter time.Time) (certPEM, keyPEM []byte) {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate RSA device key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate RSA device serial: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: nodeID},
		NotBefore:             notBefore,
		NotAfter:              notAfter,
		KeyUsage:              x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, p.cert, &key.PublicKey, p.key)
	if err != nil {
		t.Fatalf("sign RSA device certificate: %v", err)
	}
	certPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyPEM = pem.EncodeToMemory(&pem.Block{Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(key)})
	return certPEM, keyPEM
}

// issueServer signs a TLS server certificate (for the mTLS handshake test).
func (p *testPKI) issueServer(t *testing.T, cn string, notBefore, notAfter time.Time) (certPEM, keyPEM []byte) {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate server key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate server serial: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: cn},
		DNSNames:              []string{cn},
		NotBefore:             notBefore,
		NotAfter:              notAfter,
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, p.cert, &key.PublicKey, p.key)
	if err != nil {
		t.Fatalf("sign server certificate: %v", err)
	}
	certPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatalf("marshal server key: %v", err)
	}
	keyPEM = pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	return certPEM, keyPEM
}

func newTestDB(t *testing.T) *gorm.DB {
	t.Helper()
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{
		Logger: logger.Default.LogMode(logger.Silent),
	})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&DeviceCertificate{}, &DeviceBLEAuthKey{}, &DeviceCertPush{}); err != nil {
		t.Fatalf("migrate cert tables: %v", err)
	}
	return db
}

// capturePublisher records every CERT_PUSH payload and optionally answers it
// (the mock device session).
type capturePublisher struct {
	mu        sync.Mutex
	payloads  [][]byte
	onPublish func(nodeID string, payload []byte)
	err       error
}

func (p *capturePublisher) Publish(nodeID string, payload []byte) error {
	p.mu.Lock()
	p.payloads = append(p.payloads, append([]byte(nil), payload...))
	cb := p.onPublish
	err := p.err
	p.mu.Unlock()
	if err != nil {
		return err
	}
	if cb != nil {
		cb(nodeID, payload)
	}
	return nil
}

func (p *capturePublisher) last() []byte {
	p.mu.Lock()
	defer p.mu.Unlock()
	if len(p.payloads) == 0 {
		return nil
	}
	return p.payloads[len(p.payloads)-1]
}

// answerOK returns a callback that decodes the pushed bundle and sends a
// successful ACK back through the real HandleAck path.
func answerOK(mgr *Manager, slot uint8, errOut *error) func(string, []byte) {
	return func(nodeID string, payload []byte) {
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			*errOut = err
			return
		}
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
			Epoch:          req.Epoch,
			Status:         frame.CertPushStatusOK,
			ActiveSlot:     slot,
			HasActiveSlot:  true,
			ActiveEpoch:    req.Epoch,
			HasActiveEpoch: true,
		})
		if err != nil {
			*errOut = err
			return
		}
		*errOut = mgr.HandleAck(nodeID, ack)
	}
}

func TestEnsureBLEKeyGeneratesPersistsAndRotates(t *testing.T) {
	db := newTestDB(t)
	mgr, err := NewManager(db, nil, Options{})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	key1, err := mgr.EnsureBLEKey("node-1")
	if err != nil {
		t.Fatalf("EnsureBLEKey: %v", err)
	}
	if len(key1) != 32 {
		t.Fatalf("ble key hex length = %d, want 32", len(key1))
	}
	if _, err := ParseBLEAuthKeyHex(key1); err != nil {
		t.Fatalf("generated key is not valid hex: %v", err)
	}
	key2, err := mgr.EnsureBLEKey("node-1")
	if err != nil {
		t.Fatalf("EnsureBLEKey second call: %v", err)
	}
	if key1 != key2 {
		t.Fatalf("EnsureBLEKey regenerated an existing key: %q -> %q", key1, key2)
	}
	key3, err := mgr.RotateBLEKey("node-1")
	if err != nil {
		t.Fatalf("RotateBLEKey: %v", err)
	}
	if key3 == key1 {
		t.Fatal("RotateBLEKey returned the old key")
	}
	stored, ok, err := mgr.BLEKey("node-1")
	if err != nil || !ok || stored != key3 {
		t.Fatalf("BLEKey = (%q, %v, %v), want (%q, true, nil)", stored, ok, err, key3)
	}
	if _, err := ParseBLEAuthKeyHex("abcd"); err == nil {
		t.Fatal("ParseBLEAuthKeyHex accepted a short key")
	}
}

// 并发首次 EnsureBLEKey 必须原子：所有调用返回同一把 key，数据库仅一行。
func TestEnsureBLEKeyConcurrentCallsShareSingleKey(t *testing.T) {
	db := newTestDB(t)
	mgr, err := NewManager(db, nil, Options{})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	const workers = 16
	keys := make([]string, workers)
	errs := make([]error, workers)
	var wg sync.WaitGroup
	start := make(chan struct{})
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			<-start
			keys[idx], errs[idx] = mgr.EnsureBLEKey("node-concurrent")
		}(i)
	}
	close(start)
	wg.Wait()
	for i := 0; i < workers; i++ {
		if errs[i] != nil {
			t.Fatalf("EnsureBLEKey worker %d: %v", i, errs[i])
		}
		if keys[i] == "" || keys[i] != keys[0] {
			t.Fatalf("EnsureBLEKey worker %d key = %q, want %q", i, keys[i], keys[0])
		}
	}
	var count int64
	if err := db.Model(&DeviceBLEAuthKey{}).Where("node_id = ?", "node-concurrent").Count(&count).Error; err != nil {
		t.Fatalf("count BLE keys: %v", err)
	}
	if count != 1 {
		t.Fatalf("device_ble_auth_keys rows = %d, want 1", count)
	}
	stored, ok, err := mgr.BLEKey("node-concurrent")
	if err != nil || !ok || stored != keys[0] {
		t.Fatalf("stored key = (%q, %v, %v), want %q", stored, ok, err, keys[0])
	}
}

func TestImportValidatesBundleAndEpoch(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHomeTest-CA", now.Add(365*24*time.Hour))
	otherCA := newTestCA(t, dir, "Other-CA", now.Add(365*24*time.Hour))
	mgr, err := NewManager(newTestDB(t), nil, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	certPEM, keyPEM := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	row, err := mgr.Import("node-1", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM})
	if err != nil {
		t.Fatalf("Import: %v", err)
	}
	if row.Status != CertificateStatusProvisional {
		t.Fatalf("imported status = %q, want provisional", row.Status)
	}
	if row.SubjectCN != "node-1" || row.Epoch != 1 {
		t.Fatalf("unexpected row: cn=%q epoch=%d", row.SubjectCN, row.Epoch)
	}

	if _, err := mgr.Import("node-1", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); !errors.Is(err, ErrEpochNotMonotonic) {
		t.Fatalf("re-importing epoch 1 err = %v, want ErrEpochNotMonotonic", err)
	}

	if _, err := mgr.Import("node-2", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); !errors.Is(err, ErrCertificateUnusable) {
		t.Fatalf("wrong-node import err = %v, want ErrCertificateUnusable", err)
	}

	otherCert, otherKey := otherCA.issueDevice(t, "node-3", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-3", BundleInput{Epoch: 1, CAPEM: otherCA.pem, CertPEM: otherCert, KeyPEM: otherKey}); !errors.Is(err, ErrCertificateUnusable) {
		t.Fatalf("untrusted-CA import err = %v, want ErrCertificateUnusable", err)
	}

	expiredCert, expiredKey := ca.issueDevice(t, "node-4", now.Add(-48*time.Hour), now.Add(-time.Hour))
	if _, err := mgr.Import("node-4", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: expiredCert, KeyPEM: expiredKey}); !errors.Is(err, ErrCertificateUnusable) {
		t.Fatalf("expired import err = %v, want ErrCertificateUnusable", err)
	}

	cert5, _ := ca.issueDevice(t, "node-5", now.Add(-time.Hour), now.Add(24*time.Hour))
	_, wrongKey := ca.issueDevice(t, "node-5", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-5", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: cert5, KeyPEM: wrongKey}); !errors.Is(err, ErrCertificateUnusable) {
		t.Fatalf("mismatched keypair import err = %v, want ErrCertificateUnusable", err)
	}

	// No partial state: only node-1 epoch 1 exists.
	inv, err := mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if len(inv.Certificates) != 1 || inv.Active != nil {
		t.Fatalf("unexpected inventory: %+v", inv)
	}
}

func TestPushAckOKActivatesAndDemotes(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHomeTest-CA", now.Add(365*24*time.Hour))
	pub := &capturePublisher{}
	db := newTestDB(t)
	mgr, err := NewManager(db, pub, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	cert1, key1 := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	cert2, key2 := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-1", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: cert1, KeyPEM: key1}); err != nil {
		t.Fatalf("import epoch 1: %v", err)
	}
	if _, err := mgr.Import("node-1", BundleInput{Epoch: 2, CAPEM: ca.pem, CertPEM: cert2, KeyPEM: key2}); err != nil {
		t.Fatalf("import epoch 2: %v", err)
	}

	var ackErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		if len(req.BLEAuthKey) != 0 {
			ackErr = fmt.Errorf("unexpected ble_auth_key in ordinary push")
			return
		}
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
			Epoch:          req.Epoch,
			Status:         frame.CertPushStatusOK,
			ActiveSlot:     0,
			HasActiveSlot:  true,
			ActiveEpoch:    req.Epoch,
			HasActiveEpoch: true,
		})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = mgr.HandleAck(nodeID, ack)
	}
	out, err := mgr.Push(context.Background(), "node-1", 1, PushOptions{})
	if err != nil {
		t.Fatalf("Push: %v", err)
	}
	if ackErr != nil {
		t.Fatalf("ACK handling: %v", ackErr)
	}
	if out.Status != PushStatusOK || !out.Acked {
		t.Fatalf("outcome = %+v, want ok+acked", out)
	}
	if out.ActiveSlot == nil || *out.ActiveSlot != 0 {
		t.Fatalf("outcome active slot = %v, want 0", out.ActiveSlot)
	}
	inv, err := mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.Active == nil || inv.Active.Epoch != 1 || inv.Active.Status != CertificateStatusActive {
		t.Fatalf("active after OK ack = %+v", inv.Active)
	}
	if len(inv.PushHistory) != 1 {
		t.Fatalf("push history len = %d, want 1", len(inv.PushHistory))
	}
	ph := inv.PushHistory[0]
	if ph.Status != PushStatusOK || ph.StatusCode != 0 || !ph.HasStatusCode || ph.AckedAt == nil {
		t.Fatalf("push history = %+v", ph)
	}

	// Second push carries the BLE key and promotes epoch 2, demoting epoch 1.
	pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		if len(req.BLEAuthKey) != BLEAuthKeyBytes {
			ackErr = fmt.Errorf("ble_auth_key len = %d, want %d", len(req.BLEAuthKey), BLEAuthKeyBytes)
			return
		}
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
			Epoch:          req.Epoch,
			Status:         frame.CertPushStatusOK,
			ActiveSlot:     1,
			HasActiveSlot:  true,
			ActiveEpoch:    2,
			HasActiveEpoch: true,
		})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = mgr.HandleAck(nodeID, ack)
	}
	out, err = mgr.Push(context.Background(), "node-1", 2, PushOptions{IncludeBLEKey: true})
	if err != nil {
		t.Fatalf("Push epoch 2: %v", err)
	}
	if ackErr != nil {
		t.Fatalf("ACK handling epoch 2: %v", ackErr)
	}
	if out.Status != PushStatusOK || out.ActiveSlot == nil || *out.ActiveSlot != 1 {
		t.Fatalf("outcome epoch 2 = %+v", out)
	}
	inv, err = mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.Active == nil || inv.Active.Epoch != 2 {
		t.Fatalf("active after epoch 2 ack = %+v", inv.Active)
	}
	statuses := map[uint64]string{}
	for _, c := range inv.Certificates {
		statuses[c.Epoch] = c.Status
	}
	if statuses[1] != CertificateStatusStandby || statuses[2] != CertificateStatusActive {
		t.Fatalf("certificate statuses = %v, want 1=standby 2=active", statuses)
	}
	// The BLE key used in the push must be the one persisted and served by the API.
	keyHex, ok, err := mgr.BLEKey("node-1")
	if err != nil || !ok {
		t.Fatalf("BLEKey after include_ble_key push: ok=%v err=%v", ok, err)
	}
	req, err := frame.DecodeCertPush(pub.last())
	if err != nil {
		t.Fatalf("decode last push: %v", err)
	}
	if BLEAuthKeyHex(req.BLEAuthKey) != keyHex {
		t.Fatalf("pushed BLE key %x != stored %s", req.BLEAuthKey, keyHex)
	}
}

func TestPushAckRejectedKeepsProvisional(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHomeTest-CA", now.Add(365*24*time.Hour))
	pub := &capturePublisher{}
	mgr, err := NewManager(newTestDB(t), pub, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	certPEM, keyPEM := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-1", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); err != nil {
		t.Fatalf("import: %v", err)
	}
	var ackErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
			Epoch:    req.Epoch,
			Status:   frame.CertPushStatusReject,
			ErrorMsg: "sha256 mismatch",
		})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = mgr.HandleAck(nodeID, ack)
	}
	out, err := mgr.Push(context.Background(), "node-1", 1, PushOptions{})
	if err != nil {
		t.Fatalf("Push: %v", err)
	}
	if ackErr != nil {
		t.Fatalf("ACK: %v", ackErr)
	}
	if out.Status != PushStatusRejected || out.ErrorMsg != "sha256 mismatch" {
		t.Fatalf("outcome = %+v", out)
	}
	inv, err := mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.Active != nil {
		t.Fatalf("rejected certificate became active: %+v", inv.Active)
	}
	if len(inv.Certificates) != 1 || inv.Certificates[0].Status != CertificateStatusProvisional {
		t.Fatalf("certificates = %+v", inv.Certificates)
	}
	if len(inv.PushHistory) != 1 || inv.PushHistory[0].Status != PushStatusRejected ||
		inv.PushHistory[0].StatusCode != int(frame.CertPushStatusReject) || !inv.PushHistory[0].HasStatusCode ||
		inv.PushHistory[0].ErrorMsg != "sha256 mismatch" {
		t.Fatalf("push history = %+v", inv.PushHistory)
	}
}

func TestPushSendFailureIsRecorded(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHomeTest-CA", now.Add(365*24*time.Hour))
	pub := &capturePublisher{err: errors.New("no live mTLS session for node")}
	db := newTestDB(t)
	mgr, err := NewManager(db, pub, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	certPEM, keyPEM := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-1", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); err != nil {
		t.Fatalf("import: %v", err)
	}
	out, err := mgr.Push(context.Background(), "node-1", 1, PushOptions{})
	if err == nil {
		t.Fatal("Push succeeded with a publisher that refused the frame")
	}
	if out.Status != PushStatusSendFailed {
		t.Fatalf("outcome status = %q, want send_failed", out.Status)
	}
	var row DeviceCertPush
	if err := db.Where("node_id = ? AND epoch = ?", "node-1", 1).First(&row).Error; err != nil {
		t.Fatalf("load push row: %v", err)
	}
	if row.Status != PushStatusSendFailed || !strings.Contains(row.ErrorMsg, "no live mTLS session") {
		t.Fatalf("push row = %+v, want send_failed with the publisher error", row)
	}
	inv, err := mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.Active != nil || len(inv.Certificates) != 1 || inv.Certificates[0].Status != CertificateStatusProvisional {
		t.Fatalf("inventory after send failure = %+v", inv)
	}
}

func TestPushTimeoutThenLateStaleAck(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHomeTest-CA", now.Add(365*24*time.Hour))
	pub := &capturePublisher{}
	db := newTestDB(t)
	mgr, err := NewManager(db, pub, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	certPEM, keyPEM := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-1", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); err != nil {
		t.Fatalf("import: %v", err)
	}

	out, err := mgr.Push(context.Background(), "node-1", 1, PushOptions{Timeout: 50 * time.Millisecond})
	if err != nil {
		t.Fatalf("Push: %v", err)
	}
	if out.Status != PushStatusTimeout || out.Acked {
		t.Fatalf("outcome = %+v, want timeout+unacked", out)
	}
	var rows []DeviceCertPush
	if err := db.Where("node_id = ? AND epoch = ?", "node-1", 1).Order("id").Find(&rows).Error; err != nil {
		t.Fatalf("load pushes: %v", err)
	}
	if len(rows) != 1 || rows[0].Status != PushStatusTimeout {
		t.Fatalf("rows after timeout = %+v", rows)
	}

	// The ACK arrives after the server gave up. It must be recorded with all
	// verdict fields (the stale branch used to drop them) and the inventory
	// must converge to the device-reported active epoch.
	ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
		Epoch:          1,
		Status:         frame.CertPushStatusOK,
		ActiveSlot:     1,
		HasActiveSlot:  true,
		ActiveEpoch:    1,
		HasActiveEpoch: true,
	})
	if err != nil {
		t.Fatalf("encode ack: %v", err)
	}
	if err := mgr.HandleAck("node-1", ack); err != nil {
		t.Fatalf("HandleAck: %v", err)
	}
	rows = nil
	if err := db.Where("node_id = ? AND epoch = ?", "node-1", 1).Order("id").Find(&rows).Error; err != nil {
		t.Fatalf("load pushes: %v", err)
	}
	if len(rows) != 2 {
		t.Fatalf("push rows after late ack = %d, want 2", len(rows))
	}
	last := rows[1]
	if last.Status != PushStatusOK || last.StatusCode != 0 || !last.HasStatusCode {
		t.Fatalf("stale ack row status fields = %+v", last)
	}
	if last.AckedAt == nil {
		t.Fatal("stale ack row has no acked_at")
	}
	if last.ActiveSlot == nil || *last.ActiveSlot != 1 || last.ActiveEpoch != 1 || !last.HasActiveEpoch {
		t.Fatalf("stale ack row device fields = %+v", last)
	}
	if last.ErrorMsg == "" {
		t.Fatal("stale ack row lost its explanatory error_msg")
	}
	inv, err := mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.Active == nil || inv.Active.Epoch != 1 {
		t.Fatalf("inventory did not converge on late OK ack: %+v", inv.Active)
	}
}

func TestStaleAckWithoutPendingPushRecordsVerdict(t *testing.T) {
	db := newTestDB(t)
	mgr, err := NewManager(db, nil, Options{})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
		Epoch:          7,
		Status:         frame.CertPushStatusOK,
		ErrorMsg:       "installed after reconnect",
		ActiveSlot:     0,
		HasActiveSlot:  true,
		ActiveEpoch:    7,
		HasActiveEpoch: true,
	})
	if err != nil {
		t.Fatalf("encode ack: %v", err)
	}
	if err := mgr.HandleAck("node-1", ack); err != nil {
		t.Fatalf("HandleAck: %v", err)
	}
	var row DeviceCertPush
	if err := db.Where("node_id = ? AND epoch = ?", "node-1", 7).First(&row).Error; err != nil {
		t.Fatalf("stale ack row not recorded: %v", err)
	}
	if row.Status != PushStatusOK || row.StatusCode != 0 || !row.HasStatusCode {
		t.Fatalf("stale ack status fields = %+v", row)
	}
	if row.ErrorMsg != "installed after reconnect" {
		t.Fatalf("stale ack error_msg = %q", row.ErrorMsg)
	}
	if row.ActiveSlot == nil || *row.ActiveSlot != 0 || row.ActiveEpoch != 7 || !row.HasActiveEpoch {
		t.Fatalf("stale ack device fields = %+v", row)
	}
	if row.AckedAt == nil {
		t.Fatal("stale ack row has no acked_at")
	}
	if row.SHA256 != "" {
		t.Fatalf("stale ack SHA256 = %q, want empty (no push was made)", row.SHA256)
	}
}

func TestHandleAckMalformedIsRejectedNotPanicking(t *testing.T) {
	mgr, err := NewManager(newTestDB(t), nil, Options{})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	if err := mgr.HandleAck("node-1", []byte{0x25}); err == nil {
		t.Fatal("malformed CERT_PUSH_ACK was accepted")
	}
}

func TestDualCATrustAndExpiryWindow(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	oldCA := newTestCA(t, dir, "EHome-Old-CA", now.Add(30*24*time.Hour))
	newCA := newTestCA(t, dir, "EHome-New-CA", now.Add(365*24*time.Hour))
	mgr, err := NewManager(newTestDB(t), nil, Options{TrustedCAFiles: []string{oldCA.file, newCA.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	if got := len(mgr.TrustedCAs()); got != 2 {
		t.Fatalf("TrustedCAs len = %d, want 2", got)
	}
	expiring := mgr.ExpiringCAs()
	if len(expiring) != 1 || expiring[0].Subject != oldCA.cert.Subject.String() {
		t.Fatalf("ExpiringCAs = %+v, want only the old CA", expiring)
	}
	certOld, keyOld := oldCA.issueDevice(t, "node-old", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-old", BundleInput{Epoch: 1, CAPEM: oldCA.pem, CertPEM: certOld, KeyPEM: keyOld}); err != nil {
		t.Fatalf("import old-CA bundle: %v", err)
	}
	certNew, keyNew := newCA.issueDevice(t, "node-new", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-new", BundleInput{Epoch: 1, CAPEM: newCA.pem, CertPEM: certNew, KeyPEM: keyNew}); err != nil {
		t.Fatalf("import new-CA bundle: %v", err)
	}
}

func TestIssueEncryptsPrivateKeyAndRejectsUnreadable(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHome-Issue-CA", now.Add(365*24*time.Hour))
	encKey := bytes.Repeat([]byte{0x42}, 32)
	db := newTestDB(t)
	pub := &capturePublisher{}
	mgr, err := NewManager(db, pub, Options{
		TrustedCAFiles:   []string{ca.file},
		IssuingCAFile:    ca.file,
		IssuingCAKeyFile: ca.keyFile,
		EncryptionKey:    encKey,
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	if !mgr.HasIssuingCA() || !mgr.EncryptsPrivateKeys() {
		t.Fatalf("issuing=%v encrypted=%v, want both true", mgr.HasIssuingCA(), mgr.EncryptsPrivateKeys())
	}
	row, err := mgr.Issue("node-issue", 0, nil)
	if err != nil {
		t.Fatalf("Issue: %v", err)
	}
	if row.Epoch != 1 || row.Status != CertificateStatusProvisional || row.SubjectCN != "node-issue" {
		t.Fatalf("issued row = %+v", row)
	}
	if !strings.HasPrefix(row.KeyPEM, encryptedPrefix) {
		t.Fatalf("stored key is not encrypted: %q", row.KeyPEM[:min(len(row.KeyPEM), 16)])
	}

	var decoded frame.CertPushRequest
	var ackErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		decoded = req
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{Epoch: req.Epoch, Status: frame.CertPushStatusOK})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = mgr.HandleAck(nodeID, ack)
	}
	out, err := mgr.Push(context.Background(), "node-issue", 1, PushOptions{})
	if err != nil {
		t.Fatalf("Push: %v", err)
	}
	if ackErr != nil {
		t.Fatalf("ACK: %v", ackErr)
	}
	if out.Status != PushStatusOK {
		t.Fatalf("push outcome = %+v", out)
	}
	if _, err := tls.X509KeyPair(decoded.CertPEM, decoded.KeyPEM); err != nil {
		t.Fatalf("decrypted key does not match pushed certificate: %v", err)
	}

	// A manager without the encryption key must refuse to use the sealed row,
	// not push garbage.
	plain, err := NewManager(db, pub, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager (plain): %v", err)
	}
	if plain.EncryptsPrivateKeys() {
		t.Fatal("plain manager reports encryption enabled")
	}
	if _, err := plain.Push(context.Background(), "node-issue", 1, PushOptions{}); err == nil ||
		!strings.Contains(err.Error(), "encrypted") {
		t.Fatalf("push with sealed key and no encryption key err = %v, want encrypted-key error", err)
	}
}

func TestImportStoresBLEAuthKey(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHomeTest-CA", now.Add(365*24*time.Hour))
	mgr, err := NewManager(newTestDB(t), nil, Options{TrustedCAFiles: []string{ca.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	certPEM, keyPEM := ca.issueDevice(t, "node-1", now.Add(-time.Hour), now.Add(24*time.Hour))
	bleKey := bytes.Repeat([]byte{0xAB}, BLEAuthKeyBytes)
	if _, err := mgr.Import("node-1", BundleInput{
		Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM, BLEAuthKey: bleKey,
	}); err != nil {
		t.Fatalf("import with BLE key: %v", err)
	}
	stored, ok, err := mgr.BLEKey("node-1")
	if err != nil || !ok {
		t.Fatalf("BLEKey: ok=%v err=%v", ok, err)
	}
	if stored != BLEAuthKeyHex(bleKey) {
		t.Fatalf("stored BLE key = %q, want %q", stored, BLEAuthKeyHex(bleKey))
	}
	inv, err := mgr.Inventory("node-1")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if !inv.BLEAuthKeyPresent {
		t.Fatal("inventory does not report the BLE key as present")
	}
}

func TestImportRecordsActualIssuerCAFingerprintInBundle(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	oldCA := newTestCA(t, dir, "EHome-Old-CA", now.Add(365*24*time.Hour))
	newCA := newTestCA(t, dir, "EHome-New-CA", now.Add(365*24*time.Hour))
	mgr, err := NewManager(newTestDB(t), nil, Options{TrustedCAFiles: []string{oldCA.file, newCA.file}})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	oldFP := fingerprintSHA256(oldCA.cert.Raw)
	newFP := fingerprintSHA256(newCA.cert.Raw)
	oldThenNew := append(append([]byte{}, oldCA.pem...), newCA.pem...)
	newThenOld := append(append([]byte{}, newCA.pem...), oldCA.pem...)

	// New-CA device certificate, ca_pem ordered old-then-new: the recorded
	// fingerprint must be the actual signer (new CA), not the first block.
	certNew, keyNew := newCA.issueDevice(t, "node-new", now.Add(-time.Hour), now.Add(24*time.Hour))
	rowNew, err := mgr.Import("node-new", BundleInput{Epoch: 1, CAPEM: oldThenNew, CertPEM: certNew, KeyPEM: keyNew})
	if err != nil {
		t.Fatalf("import new-CA bundle: %v", err)
	}
	if rowNew.CAFingerprintSHA256 != newFP {
		t.Fatalf("ca_fingerprint_sha256 = %s, want new-CA signer %s (old CA is %s)",
			rowNew.CAFingerprintSHA256, newFP, oldFP)
	}
	invNew, err := mgr.Inventory("node-new")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if invNew.Active != nil || len(invNew.Certificates) != 1 {
		t.Fatalf("unexpected inventory: %+v", invNew)
	}
	if invNew.Certificates[0].CAFingerprintSHA256 != newFP {
		t.Fatalf("inventory ca_fingerprint_sha256 = %s, want %s",
			invNew.Certificates[0].CAFingerprintSHA256, newFP)
	}

	// Old-CA device certificate with the opposite bundle order: still the
	// signer, not the first block.
	certOld, keyOld := oldCA.issueDevice(t, "node-old", now.Add(-time.Hour), now.Add(24*time.Hour))
	rowOld, err := mgr.Import("node-old", BundleInput{Epoch: 1, CAPEM: newThenOld, CertPEM: certOld, KeyPEM: keyOld})
	if err != nil {
		t.Fatalf("import old-CA bundle: %v", err)
	}
	if rowOld.CAFingerprintSHA256 != oldFP {
		t.Fatalf("ca_fingerprint_sha256 = %s, want old-CA signer %s (new CA is %s)",
			rowOld.CAFingerprintSHA256, oldFP, newFP)
	}

	// An untrusted signer must not piggyback on a trusted CA in the same
	// ca_pem bundle: trust is checked against the verified chain, not against
	// every certificate that happens to be in the bundle.
	otherCA := newTestCA(t, dir, "Other-CA", now.Add(365*24*time.Hour))
	oldTrustOnly, err := NewManager(newTestDB(t), nil, Options{TrustedCAFiles: []string{oldCA.file}})
	if err != nil {
		t.Fatalf("NewManager old-trust-only: %v", err)
	}
	certOther, keyOther := otherCA.issueDevice(t, "node-other", now.Add(-time.Hour), now.Add(24*time.Hour))
	piggyback := append(append([]byte{}, oldCA.pem...), otherCA.pem...)
	if _, err := oldTrustOnly.Import("node-other", BundleInput{Epoch: 1, CAPEM: piggyback, CertPEM: certOther, KeyPEM: keyOther}); !errors.Is(err, ErrCertificateUnusable) {
		t.Fatalf("import signed by untrusted CA (bundled with trusted CA) err = %v, want ErrCertificateUnusable", err)
	}
}

// TestIssueUsesECDSAP256LeafWithDualRSAAndFitsDevicePayloadLimit -- review
// P1-1. Online issuance must produce an ECDSA P-256 leaf/key so the CERT_PUSH
// frame (dual RSA CA bundle + leaf + key) stays under the device's default
// 4096-byte single-frame payload limit. RSA issuing CAs stay supported (no PKI
// change needed), and the resulting certificate completes a real mTLS
// handshake where the server verifies clients against the RSA CAs.
func TestIssueUsesECDSAP256LeafWithDualRSAAndFitsDevicePayloadLimit(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	oldCA := newTestRSACA(t, dir, "EHome-Old-RSA-CA", now.Add(365*24*time.Hour))
	newCA := newTestRSACA(t, dir, "EHome-New-RSA-CA", now.Add(365*24*time.Hour))
	db := newTestDB(t)
	pub := &capturePublisher{}
	mgr, err := NewManager(db, pub, Options{
		TrustedCAFiles:   []string{oldCA.file, newCA.file},
		DeviceTrustFiles: []string{oldCA.file, newCA.file},
		IssuingCAFile:    oldCA.file,
		IssuingCAKeyFile: oldCA.keyFile,
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	row, err := mgr.Issue("node-ec", 0, nil)
	if err != nil {
		t.Fatalf("Issue: %v", err)
	}
	// The stored bundle carries both RSA CAs in ca_pem.
	if !bytes.Contains([]byte(row.CAPEM), oldCA.pem) || !bytes.Contains([]byte(row.CAPEM), newCA.pem) {
		t.Fatal("stored ca_pem does not contain both old and new RSA CAs")
	}
	// The issued key is an ECDSA P-256 key, in an EC PRIVATE KEY block.
	if !bytes.Contains([]byte(row.KeyPEM), []byte("BEGIN EC PRIVATE KEY")) {
		t.Fatalf("issued key is not an EC PRIVATE KEY block: %q", firstLine(row.KeyPEM))
	}
	pair, err := tls.X509KeyPair([]byte(row.CertPEM), []byte(row.KeyPEM))
	if err != nil {
		t.Fatalf("issued cert/key do not form a TLS pair: %v", err)
	}
	leaf, err := x509.ParseCertificate(pair.Certificate[0])
	if err != nil {
		t.Fatalf("parse issued leaf: %v", err)
	}
	ecPub, ok := leaf.PublicKey.(*ecdsa.PublicKey)
	if !ok || ecPub.Curve != elliptic.P256() {
		t.Fatalf("issued leaf public key = %T, want *ecdsa.PublicKey P-256", leaf.PublicKey)
	}
	if leaf.KeyUsage&x509.KeyUsageKeyEncipherment != 0 {
		t.Fatal("EC leaf claims keyEncipherment")
	}
	// It chains to the RSA issuing CA.
	rsaPool := x509.NewCertPool()
	rsaPool.AppendCertsFromPEM(oldCA.pem)
	rsaPool.AppendCertsFromPEM(newCA.pem)
	if _, err := leaf.Verify(x509.VerifyOptions{
		Roots:     rsaPool,
		KeyUsages: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}); err != nil {
		t.Fatalf("EC leaf does not verify against RSA CAs: %v", err)
	}

	// Push encodes within the device's default single-frame payload limit 4096.
	var payloadLen int
	var pushedReq frame.CertPushRequest
	var ackErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		payloadLen = len(payload)
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		pushedReq = req
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
			Epoch: req.Epoch, Status: frame.CertPushStatusOK,
			ActiveSlot: 1, HasActiveSlot: true,
			ActiveEpoch: req.Epoch, HasActiveEpoch: true,
		})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = mgr.HandleAck(nodeID, ack)
	}
	out, err := mgr.Push(context.Background(), "node-ec", 1, PushOptions{SlotHint: ptrUint8(1)})
	if err != nil {
		t.Fatalf("Push EC leaf: %v", err)
	}
	if ackErr != nil {
		t.Fatalf("mock device ACK: %v", ackErr)
	}
	if out.Status != PushStatusOK {
		t.Fatalf("push outcome = %+v", out)
	}
	if payloadLen == 0 || payloadLen > frame.DeviceLinkPayloadDefault {
		t.Fatalf("encoded CERT_PUSH = %d bytes, want 1..%d (device default payload limit)",
			payloadLen, frame.DeviceLinkPayloadDefault)
	}
	if _, err := tls.X509KeyPair(pushedReq.CertPEM, pushedReq.KeyPEM); err != nil {
		t.Fatalf("pushed cert/key pair: %v", err)
	}

	// Real mTLS handshake: server requires a client cert and trusts BOTH RSA
	// CAs; the client presents the issued EC P-256 leaf.
	srvCertPEM, srvKeyPEM := newCA.issueServer(t, "server", now.Add(-time.Hour), now.Add(24*time.Hour))
	serverCert, err := tls.X509KeyPair(srvCertPEM, srvKeyPEM)
	if err != nil {
		t.Fatalf("server keypair: %v", err)
	}
	clientCert, err := tls.X509KeyPair([]byte(row.CertPEM), []byte(row.KeyPEM))
	if err != nil {
		t.Fatalf("client keypair: %v", err)
	}
	serverCfg := &tls.Config{
		Certificates: []tls.Certificate{serverCert},
		ClientAuth:   tls.RequireAndVerifyClientCert,
		ClientCAs:    rsaPool,
		MinVersion:   tls.VersionTLS12,
	}
	clientCfg := &tls.Config{
		Certificates: []tls.Certificate{clientCert},
		RootCAs:      rsaPool,
		ServerName:   "server",
		MinVersion:   tls.VersionTLS12,
	}
	cPipe, sPipe := net.Pipe()
	defer cPipe.Close()
	defer sPipe.Close()
	serverTLS := tls.Server(sPipe, serverCfg)
	clientTLS := tls.Client(cPipe, clientCfg)
	serverErr := make(chan error, 1)
	go func() { serverErr <- serverTLS.Handshake() }()
	if err := clientTLS.Handshake(); err != nil {
		t.Fatalf("client mTLS handshake with EC leaf + RSA CA: %v", err)
	}
	if err := <-serverErr; err != nil {
		t.Fatalf("server mTLS handshake with EC leaf + RSA CA: %v", err)
	}
	if got := serverTLS.ConnectionState().PeerCertificates; len(got) != 1 || got[0].Subject.CommonName != "node-ec" {
		t.Fatalf("server saw peer certs = %+v", got)
	}
}

// TestPushRejectsOversizedRSALeafWithDualRSACAs -- review P1-1: the previous
// online issuance shape (RSA-2048 leaf + PKCS#1 key + dual RSA CA bundle) is
// ~5 KB, which exceeds the device default 4096. Push must refuse it before
// recording/publishing anything, with a clear error; when the deployment's
// device limit is raised (cert.device_link_max_payload), the same bundle is
// allowed and bounded by that value.
func TestPushRejectsOversizedRSALeafWithDualRSACAs(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	oldCA := newTestRSACA(t, dir, "EHome-Old-RSA-CA", now.Add(365*24*time.Hour))
	newCA := newTestRSACA(t, dir, "EHome-New-RSA-CA", now.Add(365*24*time.Hour))
	caBundle := append(append([]byte{}, oldCA.pem...), newCA.pem...)
	certPEM, keyPEM := oldCA.issueDeviceRSA(t, "node-rsa", now.Add(-time.Hour), now.Add(24*time.Hour))

	db := newTestDB(t)
	pub := &capturePublisher{}
	trusted := []string{oldCA.file, newCA.file}
	mgr, err := NewManager(db, pub, Options{
		TrustedCAFiles:   trusted,
		DeviceTrustFiles: trusted,
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	if _, err := mgr.Import("node-rsa", BundleInput{Epoch: 1, CAPEM: caBundle, CertPEM: certPEM, KeyPEM: keyPEM}); err != nil {
		t.Fatalf("import RSA bundle: %v", err)
	}
	// Prove the bundle really is oversized at the device default but fits the
	// 3.0 wire maximum: this is the exact coding gap the review found.
	probeReq := frame.CertPushRequest{Epoch: 1, CAPEM: caBundle, CertPEM: certPEM, KeyPEM: keyPEM}
	probeReq.SHA256 = frame.CertPushSHA256(probeReq.CAPEM, probeReq.CertPEM, probeReq.KeyPEM)
	probe, err := frame.EncodeCertPushWithMaxPayload(probeReq, frame.DeviceLinkPayloadMax)
	if err != nil {
		t.Fatalf("encode probe at wire max: %v", err)
	}
	if len(probe) <= frame.DeviceLinkPayloadDefault {
		t.Fatalf("RSA leaf + dual RSA CA payload = %d bytes, expected > %d for this regression test",
			len(probe), frame.DeviceLinkPayloadDefault)
	}

	out, err := mgr.Push(context.Background(), "node-rsa", 1, PushOptions{Timeout: time.Second})
	if !errors.Is(err, ErrPayloadTooLarge) {
		t.Fatalf("Push oversized RSA bundle err = %v, want ErrPayloadTooLarge", err)
	}
	if !strings.Contains(err.Error(), "4096") {
		t.Fatalf("error does not name the device limit: %v", err)
	}
	if out.PushID != 0 {
		t.Fatalf("rejected push recorded PushID=%d, want 0", out.PushID)
	}
	if len(pub.payloads) != 0 {
		t.Fatalf("rejected push published %d payloads, want 0", len(pub.payloads))
	}
	pushes, err := mgr.ListPushes("node-rsa", 20)
	if err != nil {
		t.Fatalf("ListPushes: %v", err)
	}
	if len(pushes) != 0 {
		t.Fatalf("rejected push created %d attempt rows, want 0", len(pushes))
	}

	// Raising the configured limit to match a device Kconfig override makes
	// the same bundle deliverable, still bounded by that value.
	var payloadLen int
	var ackErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		payloadLen = len(payload)
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{Epoch: req.Epoch, Status: frame.CertPushStatusOK})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = mgr.HandleAck(nodeID, ack)
	}
	raised, err := NewManager(db, pub, Options{
		TrustedCAFiles:       trusted,
		DeviceTrustFiles:     trusted,
		DeviceLinkMaxPayload: frame.DeviceLinkPayloadMax,
	})
	if err != nil {
		t.Fatalf("NewManager raised limit: %v", err)
	}
	if _, err := raised.Push(context.Background(), "node-rsa", 1, PushOptions{Timeout: time.Second}); err != nil {
		t.Fatalf("Push with raised payload limit: %v", err)
	}
	if ackErr != nil {
		t.Fatalf("mock device ACK: %v", ackErr)
	}
	if payloadLen == 0 || payloadLen > frame.DeviceLinkPayloadMax {
		t.Fatalf("raised-limit payload = %d bytes, want 1..%d", payloadLen, frame.DeviceLinkPayloadMax)
	}
	// Out-of-range limit is rejected at construction.
	for _, bad := range []int{255, 8177} {
		if _, err := NewManager(db, pub, Options{TrustedCAFiles: trusted, DeviceLinkMaxPayload: bad}); err == nil {
			t.Errorf("NewManager accepted device_link_max_payload=%d", bad)
		}
	}
}

// TestImportFailClosedWithoutTrustedCA -- review P2 #15: an empty trusted CA
// pool must not accept bundles (previously the trust check was skipped
// entirely), while API-only startup (BLE keys, inventory) still works.
func TestImportFailClosedWithoutTrustedCA(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHome-NoTrust-CA", now.Add(365*24*time.Hour))
	certPEM, keyPEM := ca.issueDevice(t, "node-failclosed", now.Add(-time.Hour), now.Add(24*time.Hour))
	db := newTestDB(t)
	mgr, err := NewManager(db, nil, Options{})
	if err != nil {
		t.Fatalf("NewManager API-only: %v", err)
	}
	// API-only surface still works.
	if _, err := mgr.EnsureBLEKey("node-failclosed"); err != nil {
		t.Fatalf("EnsureBLEKey without trusted CA: %v", err)
	}
	if _, err := mgr.Inventory("node-failclosed"); err != nil {
		t.Fatalf("Inventory without trusted CA: %v", err)
	}
	// Import fails closed with a distinct, actionable error.
	if _, err := mgr.Import("node-failclosed", BundleInput{Epoch: 1, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); !errors.Is(err, ErrNoTrustedCA) {
		t.Fatalf("Import without trusted CA err = %v, want ErrNoTrustedCA", err)
	}
	// Configuring an issuing CA without any trusted pool is a startup error.
	if _, err := NewManager(db, nil, Options{IssuingCAFile: ca.file, IssuingCAKeyFile: ca.keyFile}); err == nil {
		t.Fatal("NewManager accepted an issuing CA with no trusted CA pool")
	}
}

// TestIssueExplicitEpochReconcilesBLELocalRotation -- review P1-5: a
// certificate swapped locally over BLE advances the device's epoch without
// the server ever seeing it. The next auto-incremented issue would be below
// the device epoch and rejected. IssueWithOptions/Issue API accept an explicit
// epoch that must exceed the server inventory max, and the inventory exposes
// max_epoch/next_epoch so operators can see the gap.
func TestIssueExplicitEpochReconcilesBLELocalRotation(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	ca := newTestCA(t, dir, "EHome-BLE-Sync-CA", now.Add(365*24*time.Hour))
	mgr, err := NewManager(newTestDB(t), nil, Options{
		TrustedCAFiles:   []string{ca.file},
		IssuingCAFile:    ca.file,
		IssuingCAKeyFile: ca.keyFile,
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	row1, err := mgr.Issue("node-ble", 0, nil)
	if err != nil || row1.Epoch != 1 {
		t.Fatalf("first auto Issue = (%+v, %v), want epoch 1", row1, err)
	}
	// Device locally swaps to epoch 4 over BLE; the server still believes 1.
	// The next auto-increment (2) is what a naive retry would send and the
	// device would reject; the operator must reconcile with an explicit epoch.
	row2, err := mgr.Issue("node-ble", 0, nil)
	if err != nil || row2.Epoch != 2 {
		t.Fatalf("second auto Issue = (%+v, %v), want epoch 2", row2, err)
	}
	for _, stale := range []uint64{1, 2} {
		if _, err := mgr.IssueWithOptions("node-ble", IssueOptions{Epoch: stale}); !errors.Is(err, ErrEpochNotMonotonic) {
			t.Fatalf("IssueWithOptions(epoch=%d) err = %v, want ErrEpochNotMonotonic", stale, err)
		}
	}
	// Explicit epoch above the device's local epoch (and above inventory max).
	row5, err := mgr.IssueWithOptions("node-ble", IssueOptions{Epoch: 5})
	if err != nil {
		t.Fatalf("IssueWithOptions(epoch=5): %v", err)
	}
	if row5.Epoch != 5 {
		t.Fatalf("explicit issue epoch = %d, want 5", row5.Epoch)
	}
	// Auto-increment resumes above the reconciled epoch.
	row6, err := mgr.Issue("node-ble", 0, nil)
	if err != nil || row6.Epoch != 6 {
		t.Fatalf("auto Issue after reconcile = (%+v, %v), want epoch 6", row6, err)
	}
	inv, err := mgr.Inventory("node-ble")
	if err != nil {
		t.Fatalf("Inventory: %v", err)
	}
	if inv.MaxEpoch != 6 || inv.NextEpoch != 7 {
		t.Fatalf("inventory max_epoch=%d next_epoch=%d, want 6/7", inv.MaxEpoch, inv.NextEpoch)
	}
	// Import already accepts explicit epochs and follows the same rule; verify
	// it still advances the inventory max for the next auto issue.
	certPEM, keyPEM := ca.issueDevice(t, "node-ble", now.Add(-time.Hour), now.Add(24*time.Hour))
	if _, err := mgr.Import("node-ble", BundleInput{Epoch: 6, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM}); !errors.Is(err, ErrEpochNotMonotonic) {
		t.Fatalf("import epoch 6 (== max 6) err = %v, want ErrEpochNotMonotonic", err)
	}
	row8, err := mgr.Import("node-ble", BundleInput{Epoch: 8, CAPEM: ca.pem, CertPEM: certPEM, KeyPEM: keyPEM})
	if err != nil {
		t.Fatalf("import epoch 8: %v", err)
	}
	if row8.Epoch != 8 {
		t.Fatalf("import epoch = %d, want 8", row8.Epoch)
	}
	row9, err := mgr.Issue("node-ble", 0, nil)
	if err != nil || row9.Epoch != 9 {
		t.Fatalf("auto Issue after explicit import = (%+v, %v), want epoch 9", row9, err)
	}
}

// TestHandleAckEpochZeroIsUncorrelatedRejection -- review P2 #3: firmware
// answers a malformed CERT_PUSH with ACK epoch=0. The server must decode it,
// count/log it, and not write a bogus epoch-0 inventory row.
func TestHandleAckEpochZeroIsUncorrelatedRejection(t *testing.T) {
	db := newTestDB(t)
	mgr, err := NewManager(db, nil, Options{})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	payload := []byte{frame.MsgCertPushAck,
		0x08, 0x00,
		0x10, 0x01,
		0x1A, 0x13,
	}
	payload = append(payload, []byte("malformed cert push")...)
	err = mgr.HandleAck("node-1", payload)
	if err == nil || !strings.Contains(err.Error(), "epoch 0") {
		t.Fatalf("HandleAck epoch=0 err = %v, want epoch 0 uncorrelated error", err)
	}
	var rows int64
	if err := db.Model(&DeviceCertPush{}).Count(&rows).Error; err != nil {
		t.Fatalf("count pushes: %v", err)
	}
	if rows != 0 {
		t.Fatalf("epoch=0 ACK created %d push rows, want 0", rows)
	}
	if _, err := mgr.Inventory("node-1"); err != nil {
		t.Fatalf("Inventory after epoch=0 ACK: %v", err)
	}
}

func ptrUint8(v uint8) *uint8 { return &v }

func firstLine(s string) string {
	if i := strings.IndexByte(s, '\n'); i >= 0 {
		return s[:i]
	}
	return s
}
