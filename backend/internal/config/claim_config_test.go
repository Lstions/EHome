package config

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestDeviceClaimTTLDefaultsAndValidation(t *testing.T) {
	if got := defaultConfig().DeviceClaimTTLSeconds; got != DefaultDeviceClaimTTLSeconds {
		t.Fatalf("default device_claim_ttl_seconds = %d, want %d", got, DefaultDeviceClaimTTLSeconds)
	}
	if got := defaultConfig().DeviceClaimTTL(); got != 30*time.Minute {
		t.Fatalf("default DeviceClaimTTL = %v, want 30m", got)
	}
	if got := (&Config{}).DeviceClaimTTL(); got != 30*time.Minute {
		t.Fatalf("zero-value DeviceClaimTTL = %v, want 30m", got)
	}
	for _, sec := range []int{0, 60, 1800, 86400} {
		if err := validateDeviceClaimTTLSeconds(sec); err != nil {
			t.Errorf("validateDeviceClaimTTLSeconds(%d) = %v, want nil", sec, err)
		}
	}
	for _, sec := range []int{-1, 1, 59, 86401} {
		if err := validateDeviceClaimTTLSeconds(sec); err == nil {
			t.Errorf("validateDeviceClaimTTLSeconds(%d) accepted out-of-range value", sec)
		}
	}
	cfg := &Config{DeviceClaimTTLSeconds: 61}
	if err := cfg.Validate(); err != nil {
		t.Fatalf("Config.Validate(valid ttl) = %v", err)
	}
	cfg.DeviceClaimTTLSeconds = 5
	if err := cfg.Validate(); err == nil || !strings.Contains(err.Error(), "device_claim_ttl_seconds") {
		t.Fatalf("Config.Validate(invalid ttl) = %v, want device_claim_ttl_seconds error", err)
	}
}

func TestDevicePublicAddressValidation(t *testing.T) {
	valid := []DeviceConfig{
		{Addr: ":8443", AuthMode: "psk", PSKFile: "/certs/psk/link-psk.keys"}, // 未配置公开地址仍合法（配网材料 503）
		{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome.example.com", PublicPort: 8443},
		{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "10.0.0.1", PublicPort: 9443},
		{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome_1.example.com", PublicPort: 8443},
		{Addr: ":8443", AuthMode: "tls", CertFile: "c", KeyFile: "k", PublicHost: "ehome", PublicPort: 1},
	}
	for _, cfg := range valid {
		if err := cfg.Validate(); err != nil {
			t.Errorf("Validate(%+v) = %v, want nil", cfg, err)
		}
	}
	invalid := []struct {
		name    string
		cfg     DeviceConfig
		wantSub string
	}{
		{"host without port", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome.example.com"}, "public_port"},
		{"port without host", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicPort: 8443}, "public_host"},
		{"port too large", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome", PublicPort: 65536}, "public_port"},
		{"negative port", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome", PublicPort: -1}, "public_port"},
		{"scheme in host", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "https://ehome", PublicPort: 8443}, "public_host"},
		{"host with path", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome/path", PublicPort: 8443}, "public_host"},
		{"host with whitespace", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome host", PublicPort: 8443}, "public_host"},
		{"host with port", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome:8443", PublicPort: 8443}, "public_host"},
		{"ipv6 host", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "::1", PublicPort: 8443}, "public_host"},
		{"numeric host not ipv4", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "1.2.3", PublicPort: 8443}, "public_host"},
		{"all numeric host", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "123", PublicPort: 8443}, "public_host"},
		{"host over 63 bytes", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: strings.Repeat("a", 64), PublicPort: 8443}, "public_host"},
		{"label starts with hyphen", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "-ehome.example.com", PublicPort: 8443}, "public_host"},
		{"label ends with hyphen", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome-.example.com", PublicPort: 8443}, "public_host"},
		{"empty label", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "ehome..example.com", PublicPort: 8443}, "public_host"},
		{"empty host with padded spaces", DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "k", PublicHost: "  ", PublicPort: 8443}, "public_host"},
		{"public config without addr", DeviceConfig{AuthMode: "psk", PSKFile: "k", PublicHost: "ehome", PublicPort: 8443}, "device.addr"},
		{"public config without psk file", DeviceConfig{Addr: ":8443", AuthMode: "psk", PublicHost: "ehome", PublicPort: 8443}, "psk_file"},
	}
	for _, tc := range invalid {
		t.Run(tc.name, func(t *testing.T) {
			err := tc.cfg.Validate()
			if err == nil {
				t.Fatalf("Validate accepted invalid config %+v", tc.cfg)
			}
			if !strings.Contains(err.Error(), tc.wantSub) {
				t.Fatalf("Validate error = %q, want substring %q", err, tc.wantSub)
			}
		})
	}
}

func TestDevicePublicAddressCountsAsConfigurationAndLoadsFromYAML(t *testing.T) {
	if !(DeviceConfig{PublicHost: "ehome", PublicPort: 8443}).IsConfigured() {
		t.Fatal("public_host/public_port must count as device configuration")
	}
	if (DeviceConfig{PublicHost: "ehome", PublicPort: 8443}).Enabled {
		t.Fatal("Enabled is derived in Load; a raw DeviceConfig literal must not report Enabled")
	}
	dir := t.TempDir()
	path := filepath.Join(dir, "config.yaml")
	content := strings.Join([]string{
		"device:",
		"  addr: \":8443\"",
		"  auth_mode: psk",
		"  psk_file: /certs/psk/link-psk.keys",
		"  public_host: ehome.example.com",
		"  public_port: 8443",
		"device_claim_ttl_seconds: 1200",
	}, "\n") + "\n"
	if err := os.WriteFile(path, []byte(content), 0o600); err != nil {
		t.Fatal(err)
	}
	t.Setenv("CONFIG_PATH", path)
	cfg := Load()
	if !cfg.Device.Enabled || !cfg.Device.IsConfigured() {
		t.Fatalf("device listener not derived Enabled from config: %+v", cfg.Device)
	}
	if cfg.Device.PublicHost != "ehome.example.com" || cfg.Device.PublicPort != 8443 {
		t.Fatalf("public address not loaded: %+v", cfg.Device)
	}
	if got := cfg.DeviceClaimTTL(); got != 20*time.Minute {
		t.Fatalf("DeviceClaimTTL = %v, want 20m", got)
	}
	if err := cfg.Validate(); err != nil {
		t.Fatalf("Config.Validate: %v", err)
	}
}
