package main

import (
	"bytes"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/config"
	"ehome/backend/internal/deviceauth"
	"ehome/backend/pkg/protoframe"

	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
	"gorm.io/gorm/logger"
)

// cert_wiring_test.go -- startup wiring for the certificate service and the
// multi-CA client pool.
//
// The dual-CA property is the one that cannot be checked by reading code: if
// device_transport kept reading only ClientCAFile, a device signed by the new
// CA would fail the mTLS handshake while certmgr happily trusts it. The
// listener test below completes a real TLS handshake with a client cert from
// each configured CA and rejects one from an unconfigured CA.

type wiringTestCA struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
	file string
}

func newWiringTestCA(t *testing.T, dir, name string, notAfter time.Time) *wiringTestCA {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate CA key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate CA serial: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: name},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              notAfter,
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create CA: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse CA: %v", err)
	}
	file := filepath.Join(dir, name+".pem")
	if err := os.WriteFile(file, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0o600); err != nil {
		t.Fatalf("write CA file: %v", err)
	}
	return &wiringTestCA{cert: cert, key: key, file: file}
}

func (ca *wiringTestCA) issueClient(t *testing.T, cn string) *x509.Certificate {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate client key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate client serial: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: cn},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, ca.cert, &key.PublicKey, ca.key)
	if err != nil {
		t.Fatalf("sign client cert: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse client cert: %v", err)
	}
	return cert
}

func (ca *wiringTestCA) issueClientTLS(t *testing.T, cn string) tls.Certificate {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate client key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 64))
	if err != nil {
		t.Fatalf("generate client serial: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: cn},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, ca.cert, &key.PublicKey, ca.key)
	if err != nil {
		t.Fatalf("sign client cert: %v", err)
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}
}

func newWiringTestDB(t *testing.T) *gorm.DB {
	t.Helper()
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{
		Logger: logger.Default.LogMode(logger.Silent),
	})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&certmgr.DeviceCertificate{}, &certmgr.DeviceBLEAuthKey{}, &certmgr.DeviceCertPush{}); err != nil {
		t.Fatalf("migrate cert tables: %v", err)
	}
	return db
}

func TestResolveCertStoreKey(t *testing.T) {
	dir := t.TempDir()
	hexKey := strings.Repeat("ab", 32)
	key, err := resolveCertStoreKey(hexKey, "")
	if err != nil || len(key) != 32 {
		t.Fatalf("inline hex key = (%d bytes, %v), want 32 bytes", len(key), err)
	}
	if key, err := resolveCertStoreKey("", ""); err != nil || key != nil {
		t.Fatalf("empty key = (%v, %v), want (nil, nil)", key, err)
	}
	if _, err := resolveCertStoreKey("zz", ""); err == nil {
		t.Fatal("non-hex inline key was accepted")
	}
	if _, err := resolveCertStoreKey(strings.Repeat("a", 62), ""); err == nil {
		t.Fatal("31-byte inline key was accepted")
	}

	hexFile := filepath.Join(dir, "hex.key")
	if err := os.WriteFile(hexFile, []byte(hexKey+"\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	key, err = resolveCertStoreKey("", hexFile)
	if err != nil || len(key) != 32 {
		t.Fatalf("hex file key = (%d bytes, %v), want 32 bytes", len(key), err)
	}

	rawFile := filepath.Join(dir, "raw.key")
	raw := bytes.Repeat([]byte{0x11}, 32)
	if err := os.WriteFile(rawFile, raw, 0o600); err != nil {
		t.Fatal(err)
	}
	key, err = resolveCertStoreKey("", rawFile)
	if err != nil || !bytes.Equal(key, raw) {
		t.Fatalf("raw file key = (%x, %v), want %x", key, err, raw)
	}
	if _, err := resolveCertStoreKey("", filepath.Join(dir, "missing.key")); err == nil {
		t.Fatal("missing key file was accepted")
	}
}

func TestBuildCertManagerLoadsDualCAAndEncryption(t *testing.T) {
	dir := t.TempDir()
	oldCA := newWiringTestCA(t, dir, "old-ca", time.Now().Add(30*24*time.Hour))
	newCA := newWiringTestCA(t, dir, "new-ca", time.Now().Add(365*24*time.Hour))
	cfg := &config.Config{
		Device: config.DeviceConfig{ClientCAFile: oldCA.file, ClientCAFiles: []string{newCA.file}},
		Cert:   config.CertConfig{StoreEncryptionKey: strings.Repeat("ab", 32)},
	}
	mgr, err := buildCertManager(cfg, newWiringTestDB(t), nil)
	if err != nil {
		t.Fatalf("buildCertManager: %v", err)
	}
	if got := len(mgr.TrustedCAs()); got != 2 {
		t.Fatalf("TrustedCAs len = %d, want 2 (both client_ca_file and client_ca_files)", got)
	}
	if len(mgr.DeviceTrustPEM()) == 0 {
		t.Fatal("DeviceTrustPEM is empty; pushes would carry no CA")
	}
	if !mgr.EncryptsPrivateKeys() {
		t.Fatal("store_encryption_key was configured but private keys are not encrypted")
	}
	if mgr.HasIssuingCA() {
		t.Fatal("issuing CA unexpectedly enabled without issue_ca_file")
	}
	expiring := mgr.ExpiringCAs()
	if len(expiring) != 1 {
		t.Fatalf("ExpiringCAs = %+v, want only the 30-day CA", expiring)
	}
}

func TestBuildCertManagerRejectsBadEncryptionKey(t *testing.T) {
	cfg := &config.Config{Cert: config.CertConfig{StoreEncryptionKey: "not-hex"}}
	if _, err := buildCertManager(cfg, newWiringTestDB(t), nil); err == nil {
		t.Fatal("buildCertManager accepted a non-hex encryption key")
	}
}

// TestBuildCertManagerWithNoCAConfigSucceeds -- an API-only deployment (no
// device listener, no CA files) must still start: the BLE auth-key endpoint
// and inventory work without any trust material, and only import/push need it.
func TestBuildCertManagerWithNoCAConfigSucceeds(t *testing.T) {
	mgr, err := buildCertManager(&config.Config{}, newWiringTestDB(t), nil)
	if err != nil {
		t.Fatalf("buildCertManager with empty config: %v", err)
	}
	if got := len(mgr.TrustedCAs()); got != 0 {
		t.Fatalf("TrustedCAs len = %d, want 0", got)
	}
	if len(mgr.DeviceTrustPEM()) != 0 {
		t.Fatal("DeviceTrustPEM is non-empty without configured CAs")
	}
	if mgr.HasIssuingCA() {
		t.Fatal("issuing CA unexpectedly enabled")
	}
}

func TestLoadClientCAPoolDualCA(t *testing.T) {
	dir := t.TempDir()
	oldCA := newWiringTestCA(t, dir, "old-ca", time.Now().Add(30*24*time.Hour))
	newCA := newWiringTestCA(t, dir, "new-ca", time.Now().Add(365*24*time.Hour))
	pool, err := deviceauth.LoadClientCAPool([]string{oldCA.file, newCA.file})
	if err != nil {
		t.Fatalf("LoadClientCAPool: %v", err)
	}
	for _, ca := range []*wiringTestCA{oldCA, newCA} {
		leaf := ca.issueClient(t, "node-1")
		if _, err := leaf.Verify(x509.VerifyOptions{
			Roots:     pool,
			KeyUsages: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		}); err != nil {
			t.Fatalf("client cert signed by %s is not trusted by the pool: %v", ca.cert.Subject, err)
		}
	}
	if _, err := deviceauth.LoadClientCAPool(nil); err == nil {
		t.Fatal("empty CA file list was accepted")
	}
	if _, err := deviceauth.LoadClientCAPool([]string{filepath.Join(dir, "missing.pem")}); err == nil {
		t.Fatal("missing CA file was accepted")
	}
	garbage := filepath.Join(dir, "garbage.pem")
	if err := os.WriteFile(garbage, []byte("not a certificate"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := deviceauth.LoadClientCAPool([]string{garbage}); err == nil {
		t.Fatal("CA file with no certificates was accepted")
	}
}

func writeWiringServerKeyPair(t *testing.T, dir string) (certFile, keyFile string) {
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
		Subject:               pkix.Name{CommonName: "ehome-server"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:              []string{"localhost"},
		IPAddresses:           []net.IP{net.ParseIP("127.0.0.1")},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create server cert: %v", err)
	}
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatalf("marshal server key: %v", err)
	}
	certFile = filepath.Join(dir, "server.crt")
	keyFile = filepath.Join(dir, "server.key")
	if err := os.WriteFile(certFile, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(keyFile, pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER}), 0o600); err != nil {
		t.Fatal(err)
	}
	return certFile, keyFile
}

func TestStartDeviceTransportTrustsAllClientCAFiles(t *testing.T) {
	dir := t.TempDir()
	oldCA := newWiringTestCA(t, dir, "old-ca", time.Now().Add(30*24*time.Hour))
	newCA := newWiringTestCA(t, dir, "new-ca", time.Now().Add(365*24*time.Hour))
	otherCA := newWiringTestCA(t, dir, "other-ca", time.Now().Add(365*24*time.Hour))
	certFile, keyFile := writeWiringServerKeyPair(t, dir)
	cfg := &config.Config{Device: config.DeviceConfig{
		Enabled:      true,
		Addr:         "127.0.0.1:0",
		AuthMode:     "mtls",
		CertFile:     certFile,
		KeyFile:      keyFile,
		ClientCAFile: oldCA.file,
		ClientCAFiles: []string{
			newCA.file,
		},
	}}
	dt, err := startDeviceTransport(cfg, func(string, protoframe.Header, []byte) error {
		return nil
	}, nil)
	if err != nil {
		t.Fatalf("startDeviceTransport: %v", err)
	}
	if dt == nil {
		t.Fatal("enabled transport returned nil")
	}
	defer dt.stop()
	addr := dt.server.Addr().String()

	cases := []struct {
		name   string
		ca     *wiringTestCA
		wantOK bool
	}{
		{"old CA (client_ca_file)", oldCA, true},
		{"new CA (client_ca_files)", newCA, true},
		{"unconfigured CA", otherCA, false},
	}
	for _, tc := range cases {
		clientCert := tc.ca.issueClientTLS(t, "node-1")
		conn, err := tls.Dial("tcp", addr, &tls.Config{
			InsecureSkipVerify: true, // the server cert is not what this test is about
			Certificates:       []tls.Certificate{clientCert},
			MinVersion:         tls.VersionTLS12,
			MaxVersion:         tls.VersionTLS12,
		})
		if tc.wantOK {
			if err != nil {
				t.Fatalf("%s client handshake failed: %v", tc.name, err)
			}
			conn.Close()
			continue
		}
		if err == nil {
			conn.Close()
			t.Fatalf("%s client handshake unexpectedly succeeded", tc.name)
		}
	}
}
