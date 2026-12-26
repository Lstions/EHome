package deviceauth

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"net"
	"os"
	"strings"
)

// TLSAuthConfig configures the Go crypto/tls strategies (tls and mtls).
type TLSAuthConfig struct {
	Mode          Mode
	CertFile      string
	KeyFile       string
	ClientCAFiles []string
}

// TLSAuthenticator implements the tls (server certificate only) and mtls
// (verified client certificate) strategies with crypto/tls.
//
// The mTLS policy is the historical one: server cert/key plus a client CA pool
// and RequireAndVerifyClientCert, minimum TLS 1.2. The tls mode uses the same
// server key but ClientAuth=NoClientCert; its identity is NOT authenticated
// and the transport must take node_id from the first frame instead.
type TLSAuthenticator struct {
	mode      Mode
	tlsConfig *tls.Config
}

// NewTLSAuthenticator loads the configured material and builds the strategy.
// Material loading failures are returned so startup fails closed.
func NewTLSAuthenticator(cfg TLSAuthConfig) (*TLSAuthenticator, error) {
	switch cfg.Mode {
	case ModeTLS, ModeMTLS:
	default:
		return nil, fmt.Errorf("deviceauth: TLS authenticator requires auth_mode tls or mtls, got %q", cfg.Mode)
	}
	if strings.TrimSpace(cfg.CertFile) == "" || strings.TrimSpace(cfg.KeyFile) == "" {
		return nil, errors.New("deviceauth: cert_file and key_file are required")
	}
	cert, err := tls.LoadX509KeyPair(cfg.CertFile, cfg.KeyFile)
	if err != nil {
		return nil, fmt.Errorf("deviceauth: load server certificate/key: %w", err)
	}
	tc := &tls.Config{
		Certificates: []tls.Certificate{cert},
		MinVersion:   tls.VersionTLS12,
	}
	if cfg.Mode == ModeMTLS {
		pool, err := LoadClientCAPool(cfg.ClientCAFiles)
		if err != nil {
			return nil, err
		}
		tc.ClientCAs = pool
		tc.ClientAuth = tls.RequireAndVerifyClientCert
	} else {
		tc.ClientAuth = tls.NoClientCert
	}
	return &TLSAuthenticator{mode: cfg.Mode, tlsConfig: tc}, nil
}

// Mode returns ModeTLS or ModeMTLS.
func (a *TLSAuthenticator) Mode() Mode { return a.mode }

// Handshake runs the crypto/tls server handshake.
//
// In mtls mode the verified client certificate's CN/SAN becomes the
// authenticated Peer. In tls mode there is no authenticated peer: the result
// is always Authenticated=false and Peer="".
func (a *TLSAuthenticator) Handshake(ctx context.Context, raw net.Conn) (*Conn, error) {
	tc := tls.Server(raw, a.tlsConfig)
	if err := tc.HandshakeContext(ctx); err != nil {
		return nil, fmt.Errorf("deviceauth: TLS handshake: %w", err)
	}
	res := AuthResult{Method: a.mode}
	if a.mode == ModeMTLS {
		state := tc.ConnectionState()
		if len(state.PeerCertificates) == 0 {
			return nil, errors.New("deviceauth: mTLS handshake completed without a client certificate")
		}
		peer, err := NodeIDFromCert(state.PeerCertificates[0])
		if err != nil {
			return nil, err
		}
		res.Peer = peer
		res.Authenticated = true
	}
	return NewConn(tc, res), nil
}

// LoadClientCAPool builds the mTLS client-verification pool from every
// configured CA file (device.client_ca_file + device.client_ca_files).
//
// Dual-CA rotation depends on this: the listener must trust both the old and
// the new CA while devices move one by one. A file with no usable
// certificates is an error, not an empty (accept-nobody) pool.
func LoadClientCAPool(files []string) (*x509.CertPool, error) {
	files = nonEmpty(files)
	if len(files) == 0 {
		return nil, errors.New("deviceauth: no client CA files configured")
	}
	pool := x509.NewCertPool()
	for _, file := range files {
		caPEM, err := os.ReadFile(file)
		if err != nil {
			return nil, fmt.Errorf("deviceauth: read client CA %q: %w", file, err)
		}
		if !pool.AppendCertsFromPEM(caPEM) {
			return nil, fmt.Errorf("deviceauth: client CA file %q contains no usable certificates", file)
		}
	}
	return pool, nil
}
