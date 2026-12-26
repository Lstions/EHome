//go:build cgo

package psktls

import (
	"bytes"
	"context"
	"errors"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/deviceauth"
)

const testIdentity = "DD84-TEST"

func testKeyHex(b byte) string { return dummyHex(b) }

func writeKeyFile(t *testing.T, entries map[string]string) string {
	t.Helper()
	ids := make([]string, 0, len(entries))
	for id := range entries {
		ids = append(ids, id)
	}
	sort.Strings(ids)
	var b strings.Builder
	for _, id := range ids {
		b.WriteString(id)
		b.WriteString("=")
		b.WriteString(entries[id])
		b.WriteString("\n")
	}
	path := filepath.Join(t.TempDir(), "link-psk.keys")
	if err := os.WriteFile(path, []byte(b.String()), 0o600); err != nil {
		t.Fatal(err)
	}
	return path
}

type acceptResult struct {
	conn *deviceauth.Conn
	err  error
}

func startPSKServer(t *testing.T, entries map[string]string) (*Authenticator, string, <-chan acceptResult) {
	t.Helper()
	auth, err := NewAuthenticator(writeKeyFile(t, entries))
	if err != nil {
		t.Fatalf("NewAuthenticator: %v", err)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	t.Cleanup(func() { _ = ln.Close() })
	results := make(chan acceptResult, 32)
	go func() {
		for {
			raw, err := ln.Accept()
			if err != nil {
				return
			}
			go func(raw net.Conn) {
				ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
				defer cancel()
				c, err := auth.Handshake(ctx, raw)
				if err != nil {
					_ = raw.Close()
					results <- acceptResult{err: err}
					return
				}
				results <- acceptResult{conn: c}
			}(raw)
		}
	}()
	return auth, ln.Addr().String(), results
}

func waitResult(t *testing.T, ch <-chan acceptResult, timeout time.Duration) acceptResult {
	t.Helper()
	select {
	case r := <-ch:
		return r
	case <-time.After(timeout):
		t.Fatalf("timed out waiting for handshake result")
		return acceptResult{}
	}
}

func opensslBinary(t *testing.T) string {
	t.Helper()
	p, err := exec.LookPath("openssl")
	if err != nil {
		t.Skip("openssl binary not found; skipping PSK interop test")
	}
	return p
}

type clientResult struct {
	out string
	err error
}

func startOpenSSLClient(t *testing.T, addr string, flags []string, input string) <-chan clientResult {
	t.Helper()
	bin := opensslBinary(t)
	args := append([]string{"s_client", "-connect", addr, "-quiet"}, flags...)
	ch := make(chan clientResult, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
		defer cancel()
		cmd := exec.CommandContext(ctx, bin, args...)
		stdin, err := cmd.StdinPipe()
		if err != nil {
			ch <- clientResult{err: err}
			return
		}
		var buf bytes.Buffer
		cmd.Stdout = &buf
		cmd.Stderr = &buf
		if err := cmd.Start(); err != nil {
			ch <- clientResult{err: err}
			return
		}
		if input != "" {
			_, _ = io.WriteString(stdin, input)
		}
		err = cmd.Wait()
		_ = stdin.Close()
		ch <- clientResult{out: buf.String(), err: err}
	}()
	return ch
}

func sclientPSKFlags(keyHex, identity string) []string {
	return []string{"-tls1_3", "-psk", keyHex, "-psk_identity", identity,
		"-ciphersuites", "TLS_AES_128_GCM_SHA256"}
}

func TestPSKInteropOpenSSLClient(t *testing.T) {
	keyHex := testKeyHex(0x5A)
	_, addr, results := startPSKServer(t, map[string]string{testIdentity: keyHex})
	client := startOpenSSLClient(t, addr, sclientPSKFlags(keyHex, testIdentity), "ping")

	r := waitResult(t, results, 5*time.Second)
	if r.err != nil {
		t.Fatalf("handshake failed: %v", r.err)
	}
	auth := r.conn.Auth()
	if auth.Peer != testIdentity || !auth.Authenticated || auth.Method != deviceauth.ModePSK {
		t.Fatalf("AuthResult = %+v, want identity=%s authenticated psk", auth, testIdentity)
	}
	buf := make([]byte, 4)
	if _, err := io.ReadFull(r.conn, buf); err != nil {
		t.Fatalf("server read: %v", err)
	}
	if string(buf) != "ping" {
		t.Fatalf("server read %q, want ping", buf)
	}
	if _, err := r.conn.Write([]byte("pong")); err != nil {
		t.Fatalf("server write: %v", err)
	}
	_ = r.conn.Close()
	select {
	case cr := <-client:
		if !strings.Contains(cr.out, "pong") {
			t.Fatalf("openssl s_client did not receive pong: out=%q err=%v", cr.out, cr.err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("openssl s_client did not exit")
	}
}

func TestPSKRejectsWrongKeyUnknownIdentityTLS12WrongSuite(t *testing.T) {
	keyHex := testKeyHex(0x6B)
	cases := []struct {
		name  string
		flags []string
	}{
		{"wrong key", sclientPSKFlags(testKeyHex(0x7C), testIdentity)},
		{"unknown identity", sclientPSKFlags(keyHex, "UNKNOWN-ID")},
		{"tls1.2", []string{"-tls1_2", "-psk", keyHex, "-psk_identity", testIdentity,
			"-cipher", "PSK-AES128-GCM-SHA256"}},
		{"wrong suite", []string{"-tls1_3", "-psk", keyHex, "-psk_identity", testIdentity,
			"-ciphersuites", "TLS_AES_256_GCM_SHA384"}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, addr, results := startPSKServer(t, map[string]string{testIdentity: keyHex})
			client := startOpenSSLClient(t, addr, tc.flags, "")
			r := waitResult(t, results, 5*time.Second)
			if r.err == nil {
				_ = r.conn.Close()
				t.Fatalf("%s: handshake unexpectedly succeeded", tc.name)
			}
			if errors.Is(r.err, context.DeadlineExceeded) || strings.Contains(r.err.Error(), "deadline exceeded") {
				t.Fatalf("%s: handshake timed out instead of being rejected: %v", tc.name, r.err)
			}
			<-client
		})
	}
}

func TestPSKHandshakeTimeout(t *testing.T) {
	auth, err := NewAuthenticator(writeKeyFile(t, map[string]string{testIdentity: testKeyHex(0x11)}))
	if err != nil {
		t.Fatalf("NewAuthenticator: %v", err)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	clientDone := make(chan struct{})
	go func() {
		raw, err := net.Dial("tcp", ln.Addr().String())
		if err == nil {
			defer raw.Close()
			<-clientDone
		}
	}()
	raw, err := ln.Accept()
	if err != nil {
		t.Fatal(err)
	}
	defer raw.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 150*time.Millisecond)
	defer cancel()
	start := time.Now()
	_, err = auth.Handshake(ctx, raw)
	close(clientDone)
	if err == nil {
		t.Fatal("stalled client handshake unexpectedly succeeded")
	}
	if elapsed := time.Since(start); elapsed > 2*time.Second {
		t.Fatalf("handshake timeout not honoured: elapsed=%v", elapsed)
	}
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("handshake error = %v, want context deadline exceeded", err)
	}
}

func TestPSKConcurrentConnections(t *testing.T) {
	entries := map[string]string{}
	for i := 0; i < 4; i++ {
		entries["node-"+string(rune('A'+i))] = testKeyHex(byte(0x20 + i))
	}
	_, addr, results := startPSKServer(t, entries)
	clients := make([]<-chan clientResult, 0, len(entries))
	for id, keyHex := range entries {
		clients = append(clients, startOpenSSLClient(t, addr, sclientPSKFlags(keyHex, id), "ping"))
	}
	seen := map[string]bool{}
	for i := 0; i < len(entries); i++ {
		r := waitResult(t, results, 8*time.Second)
		if r.err != nil {
			t.Fatalf("concurrent handshake %d failed: %v", i, r.err)
		}
		id := r.conn.Auth().Peer
		seen[id] = true
		buf := make([]byte, 4)
		if _, err := io.ReadFull(r.conn, buf); err != nil {
			t.Fatalf("%s read: %v", id, err)
		}
		if _, err := r.conn.Write([]byte("pong")); err != nil {
			t.Fatalf("%s write: %v", id, err)
		}
		_ = r.conn.Close()
	}
	for id := range entries {
		if !seen[id] {
			t.Errorf("identity %s never completed a concurrent handshake", id)
		}
	}
	for _, ch := range clients {
		select {
		case cr := <-ch:
			if !strings.Contains(cr.out, "pong") {
				t.Errorf("client did not receive pong: %q (err=%v)", cr.out, cr.err)
			}
		case <-time.After(8 * time.Second):
			t.Fatal("concurrent openssl client did not exit")
		}
	}
}

func TestPSKDeadlinesAndClose(t *testing.T) {
	keyHex := testKeyHex(0x44)
	_, addr, results := startPSKServer(t, map[string]string{testIdentity: keyHex})
	client := startOpenSSLClient(t, addr, sclientPSKFlags(keyHex, testIdentity), "")
	r := waitResult(t, results, 5*time.Second)
	if r.err != nil {
		t.Fatalf("handshake failed: %v", r.err)
	}
	conn := r.conn
	defer func() {
		_ = conn.Close()
		<-client
	}()

	// Read deadline in the future expires with a timeout error.
	if err := conn.SetReadDeadline(time.Now().Add(100 * time.Millisecond)); err != nil {
		t.Fatal(err)
	}
	buf := make([]byte, 16)
	start := time.Now()
	_, err := conn.Read(buf)
	var ne net.Error
	if !errors.As(err, &ne) || !ne.Timeout() {
		t.Fatalf("Read with deadline = %v, want timeout", err)
	}
	if errors.Is(err, io.EOF) {
		t.Fatal("Read returned EOF instead of deadline timeout")
	}
	if time.Since(start) > 2*time.Second {
		t.Fatalf("read deadline took too long: %v", time.Since(start))
	}

	// Past write deadline fails without blocking.
	if err := conn.SetWriteDeadline(time.Now().Add(-time.Second)); err != nil {
		t.Fatal(err)
	}
	if _, err := conn.Write([]byte("x")); !errors.Is(err, os.ErrDeadlineExceeded) {
		t.Fatalf("Write with expired deadline = %v, want deadline exceeded", err)
	}
	if err := conn.SetReadDeadline(time.Time{}); err != nil {
		t.Fatal(err)
	}
	if err := conn.SetWriteDeadline(time.Time{}); err != nil {
		t.Fatal(err)
	}

	// Close is idempotent and unblocks a reader waiting without a deadline.
	readErr := make(chan error, 1)
	go func() {
		_, err := conn.Read(make([]byte, 8))
		readErr <- err
	}()
	time.Sleep(50 * time.Millisecond)
	if err := conn.Close(); err != nil {
		t.Fatalf("first Close: %v", err)
	}
	if err := conn.Close(); err != nil {
		t.Fatalf("second Close: %v", err)
	}
	select {
	case err := <-readErr:
		if err == nil {
			t.Fatal("blocked Read returned nil after Close")
		}
	case <-time.After(2 * time.Second):
		t.Fatal("Close did not unblock Read")
	}
	if _, err := conn.Read(make([]byte, 4)); !errors.Is(err, net.ErrClosed) {
		t.Fatalf("Read after Close = %v, want net.ErrClosed", err)
	}
	if _, err := conn.Write([]byte("x")); !errors.Is(err, net.ErrClosed) {
		t.Fatalf("Write after Close = %v, want net.ErrClosed", err)
	}
}

func TestNewAuthenticatorRejectsBadFile(t *testing.T) {
	dir := t.TempDir()
	if _, err := NewAuthenticator(filepath.Join(dir, "missing.keys")); err == nil {
		t.Fatal("missing key file accepted")
	}
	bad := filepath.Join(dir, "bad.keys")
	secret := "not-a-valid-key-value"
	if err := os.WriteFile(bad, []byte("DD84="+secret+"00\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := NewAuthenticator(bad); err == nil {
		t.Fatal("malformed key file accepted")
	} else if strings.Contains(err.Error(), secret) {
		t.Fatalf("error leaks key material: %v", err)
	}
}
