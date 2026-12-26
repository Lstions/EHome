package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/config"
	"ehome/backend/internal/deviceauth"
	"ehome/backend/pkg/protoframe"
)

type capturedFrame struct {
	node    string
	h       protoframe.Header
	payload []byte
}

func TestStartDeviceTransportPSKIntegration(t *testing.T) {
	opensslBin, err := exec.LookPath("openssl")
	if err != nil {
		t.Skip("openssl binary not found; skipping PSK transport integration test")
	}
	dir := t.TempDir()
	keyHex := strings.Repeat("5a", 32) // test-only dummy key, not a real PSK
	pskFile := filepath.Join(dir, "link-psk.keys")
	if err := os.WriteFile(pskFile, []byte("psk-node-1="+keyHex+"\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	cfg := &config.Config{Device: config.DeviceConfig{
		Enabled:  true,
		Addr:     "127.0.0.1:0",
		AuthMode: "psk",
		PSKFile:  pskFile,
	}}
	if err := cfg.Device.Validate(); err != nil {
		t.Fatalf("Validate: %v", err)
	}
	frames := make(chan capturedFrame, 4)
	dt, err := startDeviceTransport(cfg, func(nodeID string, h protoframe.Header, payload []byte) error {
		cp := append([]byte(nil), payload...)
		frames <- capturedFrame{node: nodeID, h: h, payload: cp}
		return nil
	}, nil)
	if err != nil {
		t.Fatalf("startDeviceTransport: %v", err)
	}
	defer dt.stop()
	addr := dt.server.Addr().String()

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	cmd := exec.CommandContext(ctx, opensslBin, "s_client",
		"-connect", addr, "-quiet", "-tls1_3",
		"-psk", keyHex, "-psk_identity", "psk-node-1",
		"-ciphersuites", "TLS_AES_128_GCM_SHA256")
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	var out bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &out
	if err := cmd.Start(); err != nil {
		t.Fatalf("start openssl s_client: %v", err)
	}
	defer func() {
		cancel()
		_ = cmd.Wait()
	}()

	frame := buildHelloFrame(t, "psk-node-1", 9)
	if _, err := stdin.Write(frame); err != nil {
		t.Fatalf("write frame to s_client: %v", err)
	}
	select {
	case got := <-frames:
		if got.node != "psk-node-1" {
			t.Fatalf("OnFrame node = %q, want psk-node-1", got.node)
		}
		if got.h.Type != 0x01 || len(got.payload) == 0 {
			t.Fatalf("OnFrame header/payload unexpected: type=0x%02X len=%d", got.h.Type, len(got.payload))
		}
	case <-time.After(6 * time.Second):
		t.Fatalf("timed out waiting for PSK frame; openssl output: %s", out.String())
	}
	sess, ok := dt.server.Registry().Get("psk-node-1")
	if !ok {
		t.Fatal("PSK session not registered")
	}
	wantAuth := deviceauth.AuthResult{Peer: "psk-node-1", Authenticated: true, Method: deviceauth.ModePSK}
	if got := sess.Auth(); got != wantAuth {
		t.Fatalf("Session.Auth() = %+v, want %+v", got, wantAuth)
	}
}

func TestStartDeviceTransportPSKMissingFileFailsClosed(t *testing.T) {
	cfg := &config.Config{Device: config.DeviceConfig{
		Enabled:  true,
		Addr:     "127.0.0.1:0",
		AuthMode: "psk",
		PSKFile:  filepath.Join(t.TempDir(), "missing.keys"),
	}}
	dt, err := startDeviceTransport(cfg, func(string, protoframe.Header, []byte) error { return nil }, nil)
	if err == nil {
		if dt != nil {
			dt.stop()
		}
		t.Fatal("PSK transport started with a missing psk_file")
	}
	if dt != nil {
		t.Fatal("failed start returned a transport")
	}
	if !strings.Contains(err.Error(), "PSK") {
		t.Fatalf("error should mention PSK, got %v", err)
	}
}

func TestStartDeviceTransportTLSModeIsUnauthenticated(t *testing.T) {
	dir := t.TempDir()
	certFile, keyFile := writeWiringServerKeyPair(t, dir)
	cfg := &config.Config{Device: config.DeviceConfig{
		Enabled:  true,
		Addr:     "127.0.0.1:0",
		AuthMode: "tls",
		CertFile: certFile,
		KeyFile:  keyFile,
	}}
	if err := cfg.Device.Validate(); err != nil {
		t.Fatalf("Validate: %v", err)
	}
	frames := make(chan capturedFrame, 4)
	dt, err := startDeviceTransport(cfg, func(nodeID string, h protoframe.Header, payload []byte) error {
		cp := append([]byte(nil), payload...)
		frames <- capturedFrame{node: nodeID, h: h, payload: cp}
		return nil
	}, nil)
	if err != nil {
		t.Fatalf("startDeviceTransport: %v", err)
	}
	defer dt.stop()

	conn, err := tls.Dial("tcp", dt.server.Addr().String(), &tls.Config{InsecureSkipVerify: true})
	if err != nil {
		t.Fatalf("tls dial: %v", err)
	}
	defer conn.Close()
	// The first frame is a valid Hello; the transport's Identify derives the
	// self-reported node_id from it.
	if _, err := conn.Write(buildHelloFrame(t, "node-tls-1", 7)); err != nil {
		t.Fatalf("write Hello: %v", err)
	}
	select {
	case got := <-frames:
		if got.node != "node-tls-1" {
			t.Fatalf("OnFrame node = %q, want node-tls-1", got.node)
		}
	case <-time.After(4 * time.Second):
		t.Fatal("timed out waiting for tls-mode first frame")
	}
	sess, ok := dt.server.Registry().Get("node-tls-1")
	if !ok {
		t.Fatal("tls-mode session not registered")
	}
	if got := sess.Auth(); got != (deviceauth.AuthResult{Method: deviceauth.ModeTLS}) {
		t.Fatalf("Session.Auth() = %+v, want unauthenticated tls result", got)
	}
	if got := dt.server.UnauthenticatedCount(); got != 1 {
		t.Fatalf("UnauthenticatedCount = %d, want 1", got)
	}
}
