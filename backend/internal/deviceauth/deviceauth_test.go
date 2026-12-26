package deviceauth_test

import (
	"context"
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

	"ehome/backend/internal/deviceauth"
)

func TestResolveMode(t *testing.T) {
	cases := []struct {
		raw     string
		want    deviceauth.Mode
		wantErr bool
	}{
		{"", deviceauth.ModePSK, false},
		{"psk", deviceauth.ModePSK, false},
		{"tls", deviceauth.ModeTLS, false},
		{"mtls", deviceauth.ModeMTLS, false},
		{"  tls ", deviceauth.ModeTLS, false},
		{"bogus", "", true},
	}
	for _, tc := range cases {
		got, err := deviceauth.ResolveMode(tc.raw)
		if tc.wantErr {
			if err == nil {
				t.Errorf("ResolveMode(%q) = %q, want error", tc.raw, got)
			}
			continue
		}
		if err != nil || got != tc.want {
			t.Errorf("ResolveMode(%q) = %q, %v; want %q", tc.raw, got, err, tc.want)
		}
	}
}

func TestConfigValidateModeMatrix(t *testing.T) {
	cases := []struct {
		name    string
		cfg     deviceauth.Config
		wantErr string
	}{
		{"psk", deviceauth.Config{Mode: deviceauth.ModePSK, PSKFile: "k"}, ""},
		{"psk missing file", deviceauth.Config{Mode: deviceauth.ModePSK}, "psk_file"},
		{"tls", deviceauth.Config{Mode: deviceauth.ModeTLS, CertFile: "c", KeyFile: "k"}, ""},
		{"tls missing key", deviceauth.Config{Mode: deviceauth.ModeTLS, CertFile: "c"}, "key_file"},
		{"mtls", deviceauth.Config{Mode: deviceauth.ModeMTLS, CertFile: "c", KeyFile: "k", ClientCAFiles: []string{"ca"}}, ""},
		{"mtls missing CA", deviceauth.Config{Mode: deviceauth.ModeMTLS, CertFile: "c", KeyFile: "k"}, "client_ca_file"},
		{"unknown", deviceauth.Config{Mode: "x"}, "auth_mode"},
	}
	for _, tc := range cases {
		err := tc.cfg.Validate()
		if tc.wantErr == "" {
			if err != nil {
				t.Errorf("%s: Validate() = %v", tc.name, err)
			}
			continue
		}
		if err == nil || !strings.Contains(err.Error(), tc.wantErr) {
			t.Errorf("%s: Validate() = %v, want substring %q", tc.name, err, tc.wantErr)
		}
	}
}

func TestNodeIDFromCert(t *testing.T) {
	cases := []struct {
		name string
		cert *x509.Certificate
		want string
	}{
		{"cn", &x509.Certificate{Subject: pkix.Name{CommonName: "node-cn"}}, "node-cn"},
		{"san dns", &x509.Certificate{DNSNames: []string{"node-dns"}}, "node-dns"},
		{"san email", &x509.Certificate{EmailAddresses: []string{"node@example.com"}}, "node@example.com"},
	}
	for _, tc := range cases {
		got, err := deviceauth.NodeIDFromCert(tc.cert)
		if err != nil || got != tc.want {
			t.Errorf("%s: NodeIDFromCert = %q, %v; want %q", tc.name, got, err, tc.want)
		}
	}
	if _, err := deviceauth.NodeIDFromCert(nil); err == nil {
		t.Error("nil certificate accepted")
	}
	if _, err := deviceauth.NodeIDFromCert(&x509.Certificate{}); err == nil {
		t.Error("certificate with no CN/SAN accepted")
	}
}

// --- test PKI -----------------------------------------------------------------

type testCA struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
}

func newTestCA(t *testing.T) *testCA {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("ca key: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "deviceauth-test-ca"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(24 * time.Hour),
		IsCA:                  true,
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("ca cert: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse ca: %v", err)
	}
	return &testCA{cert: cert, key: key}
}

func (ca *testCA) issue(t *testing.T, cn string, server bool) tls.Certificate {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("key: %v", err)
	}
	eku := x509.ExtKeyUsageClientAuth
	if server {
		eku = x509.ExtKeyUsageServerAuth
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(time.Now().UnixNano()),
		Subject:      pkix.Name{CommonName: cn},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{eku},
		DNSNames:     []string{"localhost"},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, ca.cert, &key.PublicKey, ca.key)
	if err != nil {
		t.Fatalf("issue %s: %v", cn, err)
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}
}

func (ca *testCA) pool() *x509.CertPool {
	p := x509.NewCertPool()
	p.AddCert(ca.cert)
	return p
}

func writeServerFiles(t *testing.T, ca *testCA, srv tls.Certificate) (certFile, keyFile, caFile string) {
	t.Helper()
	dir := t.TempDir()
	certFile = filepath.Join(dir, "server.crt")
	keyFile = filepath.Join(dir, "server.key")
	caFile = filepath.Join(dir, "ca.pem")
	if err := os.WriteFile(certFile, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: srv.Certificate[0]}), 0o600); err != nil {
		t.Fatal(err)
	}
	keyDER, err := x509.MarshalPKCS8PrivateKey(srv.PrivateKey)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(keyFile, pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: keyDER}), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(caFile, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: ca.cert.Raw}), 0o600); err != nil {
		t.Fatal(err)
	}
	return certFile, keyFile, caFile
}

type handshakeOutcome struct {
	res deviceauth.AuthResult
	err error
}

func handshakeOnce(t *testing.T, auth deviceauth.Authenticator, clientCfg *tls.Config) (error, handshakeOutcome) {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer ln.Close()

	outCh := make(chan handshakeOutcome, 1)
	go func() {
		raw, err := ln.Accept()
		if err != nil {
			outCh <- handshakeOutcome{err: err}
			return
		}
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		c, err := auth.Handshake(ctx, raw)
		if err != nil {
			_ = raw.Close()
			outCh <- handshakeOutcome{err: err}
			return
		}
		res := c.Auth()
		outCh <- handshakeOutcome{res: res}
		// Give the client handshake a moment to finish before closing.
		time.Sleep(50 * time.Millisecond)
		_ = c.Close()
	}()

	dialer := &net.Dialer{Timeout: 2 * time.Second}
	conn, dialErr := tls.DialWithDialer(dialer, "tcp", ln.Addr().String(), clientCfg)
	if conn != nil {
		_ = conn.Close()
	}
	outcome := <-outCh
	return dialErr, outcome
}

func TestTLSAuthenticatorMTLS(t *testing.T) {
	ca := newTestCA(t)
	srv := ca.issue(t, "ehome-server", true)
	certFile, keyFile, caFile := writeServerFiles(t, ca, srv)
	auth, err := deviceauth.NewTLSAuthenticator(deviceauth.TLSAuthConfig{
		Mode:          deviceauth.ModeMTLS,
		CertFile:      certFile,
		KeyFile:       keyFile,
		ClientCAFiles: []string{caFile},
	})
	if err != nil {
		t.Fatalf("NewTLSAuthenticator: %v", err)
	}
	if auth.Mode() != deviceauth.ModeMTLS {
		t.Fatalf("Mode() = %q", auth.Mode())
	}

	t.Run("client cert CN becomes Peer", func(t *testing.T) {
		client := ca.issue(t, "node-42", false)
		dialErr, outcome := handshakeOnce(t, auth, &tls.Config{
			Certificates: []tls.Certificate{client},
			RootCAs:      ca.pool(),
			ServerName:   "localhost",
		})
		if dialErr != nil || outcome.err != nil {
			t.Fatalf("handshake failed: dial=%v auth=%v", dialErr, outcome.err)
		}
		want := deviceauth.AuthResult{Peer: "node-42", Authenticated: true, Method: deviceauth.ModeMTLS}
		if outcome.res != want {
			t.Fatalf("AuthResult = %+v, want %+v", outcome.res, want)
		}
	})

	t.Run("untrusted client cert fails", func(t *testing.T) {
		otherCA := newTestCA(t)
		client := otherCA.issue(t, "impostor", false)
		dialErr, outcome := handshakeOnce(t, auth, &tls.Config{
			Certificates: []tls.Certificate{client},
			RootCAs:      ca.pool(),
			ServerName:   "localhost",
		})
		if outcome.err == nil {
			t.Fatalf("untrusted client certificate accepted (dialErr=%v)", dialErr)
		}
	})

	t.Run("missing client cert fails", func(t *testing.T) {
		dialErr, outcome := handshakeOnce(t, auth, &tls.Config{
			RootCAs:    ca.pool(),
			ServerName: "localhost",
		})
		if outcome.err == nil {
			t.Fatalf("client without certificate accepted (dialErr=%v)", dialErr)
		}
	})
}

func TestTLSAuthenticatorTLSNoClientCert(t *testing.T) {
	ca := newTestCA(t)
	srv := ca.issue(t, "ehome-server", true)
	certFile, keyFile, _ := writeServerFiles(t, ca, srv)
	auth, err := deviceauth.NewTLSAuthenticator(deviceauth.TLSAuthConfig{
		Mode:     deviceauth.ModeTLS,
		CertFile: certFile,
		KeyFile:  keyFile,
	})
	if err != nil {
		t.Fatalf("NewTLSAuthenticator: %v", err)
	}

	dialErr, outcome := handshakeOnce(t, auth, &tls.Config{
		RootCAs:    ca.pool(),
		ServerName: "localhost",
	})
	if dialErr != nil || outcome.err != nil {
		t.Fatalf("handshake failed: dial=%v auth=%v", dialErr, outcome.err)
	}
	want := deviceauth.AuthResult{Peer: "", Authenticated: false, Method: deviceauth.ModeTLS}
	if outcome.res != want {
		t.Fatalf("AuthResult = %+v, want %+v", outcome.res, want)
	}
}

func TestNewTLSAuthenticatorRejectsBadConfig(t *testing.T) {
	ca := newTestCA(t)
	srv := ca.issue(t, "ehome-server", true)
	certFile, keyFile, caFile := writeServerFiles(t, ca, srv)
	cases := []struct {
		name string
		cfg  deviceauth.TLSAuthConfig
	}{
		{"psk mode", deviceauth.TLSAuthConfig{Mode: deviceauth.ModePSK}},
		{"missing cert file", deviceauth.TLSAuthConfig{Mode: deviceauth.ModeTLS, KeyFile: keyFile}},
		{"missing key file", deviceauth.TLSAuthConfig{Mode: deviceauth.ModeTLS, CertFile: certFile}},
		{"unreadable files", deviceauth.TLSAuthConfig{Mode: deviceauth.ModeTLS, CertFile: filepath.Join(t.TempDir(), "no.crt"), KeyFile: keyFile}},
		{"mtls without CA", deviceauth.TLSAuthConfig{Mode: deviceauth.ModeMTLS, CertFile: certFile, KeyFile: keyFile}},
		{"mtls missing CA file", deviceauth.TLSAuthConfig{Mode: deviceauth.ModeMTLS, CertFile: certFile, KeyFile: keyFile, ClientCAFiles: []string{filepath.Join(t.TempDir(), "no.pem")}}},
		{"mtls valid", deviceauth.TLSAuthConfig{Mode: deviceauth.ModeMTLS, CertFile: certFile, KeyFile: keyFile, ClientCAFiles: []string{caFile}}},
	}
	for _, tc := range cases {
		_, err := deviceauth.NewTLSAuthenticator(tc.cfg)
		if tc.name == "mtls valid" {
			if err != nil {
				t.Errorf("%s: %v", tc.name, err)
			}
			continue
		}
		if err == nil {
			t.Errorf("%s: accepted invalid config", tc.name)
		}
	}
}
