package main

import (
	"os"
	"path/filepath"
	"testing"

	"ehome/backend/internal/config"
	"ehome/backend/internal/deviceauth/psktls"
	"ehome/backend/pkg/protoframe"
)

// 空/仅注释 link-psk.keys 必须能启动 PSK 监听（新部署动态生成 PSK），
// 且 KeyManager 的热切换实例与 transport 共用同一对象。
func TestStartDeviceTransportPSKEmptyKeyFileAllowed(t *testing.T) {
	path := filepath.Join(t.TempDir(), "link-psk.keys")
	if err := os.WriteFile(path, []byte("# 新部署尚无 PSK\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	cfg := &config.Config{Device: config.DeviceConfig{
		Enabled:    true,
		Addr:       "127.0.0.1:0",
		AuthMode:   "psk",
		PSKFile:    path,
		PublicHost: "ehome.example.test",
		PublicPort: 8443,
	}}
	if err := cfg.Device.Validate(); err != nil {
		t.Fatalf("Validate: %v", err)
	}
	dt, err := startDeviceTransport(cfg, func(string, protoframe.Header, []byte) error { return nil }, nil)
	if err != nil {
		t.Fatalf("startDeviceTransport with empty key file: %v", err)
	}
	if dt == nil || dt.server == nil || dt.keyMgr == nil {
		t.Fatal("empty key file startup did not return a transport with KeyManager")
	}
	defer dt.stop()
	if got := dt.keyMgr.Authenticator().KeyCount(); got != 0 {
		t.Fatalf("initial psk entries = %d, want 0", got)
	}
	if _, err := dt.keyMgr.EnsureKey("node-hot"); err != nil {
		t.Fatalf("EnsureKey after startup: %v", err)
	}
	if got := dt.keyMgr.Authenticator().KeyCount(); got != 1 {
		t.Fatalf("psk entries after EnsureKey = %d, want 1", got)
	}
}

// 外部传入的 KeyManager 归调用方所有：transport.stop 不得把共享实例关掉。
func TestStartDeviceTransportReusesProvidedKeyManager(t *testing.T) {
	path := filepath.Join(t.TempDir(), "link-psk.keys")
	if err := os.WriteFile(path, []byte(""), 0o600); err != nil {
		t.Fatal(err)
	}
	km, err := psktls.OpenKeyManager(path)
	if err != nil {
		t.Skipf("psktls unavailable in this build: %v", err)
	}
	defer km.Close()
	cfg := &config.Config{Device: config.DeviceConfig{
		Enabled:  true,
		Addr:     "127.0.0.1:0",
		AuthMode: "psk",
		PSKFile:  path,
	}}
	dt, err := startDeviceTransport(cfg, func(string, protoframe.Header, []byte) error { return nil }, nil, km)
	if err != nil {
		t.Fatalf("startDeviceTransport: %v", err)
	}
	if dt.keyMgr != km || dt.ownKeyMgr {
		t.Fatalf("provided KeyManager was not reused (same=%v own=%v)", dt.keyMgr == km, dt.ownKeyMgr)
	}
	dt.stop()
	if km.Authenticator() == nil {
		t.Fatal("transport.stop closed the externally owned KeyManager")
	}
	if _, err := km.EnsureKey("node-after-stop"); err != nil {
		t.Fatalf("externally owned KeyManager unusable after transport stop: %v", err)
	}
}
