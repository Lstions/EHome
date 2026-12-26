package config

import (
	"strings"
	"testing"
)

// device_test.go -- the 3.0 device-listener configuration.
//
// The behaviour that matters: an operator who has NOT opted in must never be
// blocked by 3.0 settings, and an operator who HAS opted in must not end up
// with a listener that silently fails to start. "I enabled it" and "the device
// cannot connect" must not look identical.

// TestDeviceDisabledByDefault -- deploying this build must not change
// behaviour. That is the property that makes the rollout safe.
func TestDeviceDisabledByDefault(t *testing.T) {
	if defaultConfig().Device.Enabled {
		t.Fatal("the 3.0 device listener is enabled by default; deploying this " +
			"build would start listening on a new port without anyone asking")
	}
}

// TestDisabledDeviceConfigIsNotValidated -- someone who has not opted in has
// no cert paths yet, and must not be blocked by them.
func TestDisabledDeviceConfigIsNotValidated(t *testing.T) {
	empty := DeviceConfig{} // nothing set at all
	if err := empty.Validate(); err != nil {
		t.Fatalf("a DISABLED device config was rejected: %v -- an operator who "+
			"has not opted in must not need 3.0 settings", err)
	}
}

// TestEnabledDeviceConfigRequiresEverything -- each required field, one at a
// time, so the error names the actual missing piece (mTLS mode).
func TestEnabledDeviceConfigRequiresEverything(t *testing.T) {
	full := DeviceConfig{
		Enabled:      true,
		Addr:         ":8443",
		AuthMode:     "mtls",
		CertFile:     "/etc/ehome/server.crt",
		KeyFile:      "/etc/ehome/server.key",
		ClientCAFile: "/etc/ehome/device-ca.crt",
	}
	if err := full.Validate(); err != nil {
		t.Fatalf("a complete device config was rejected: %v", err)
	}

	cases := []struct {
		name    string
		mutate  func(*DeviceConfig)
		wantSub string
	}{
		{"no addr", func(d *DeviceConfig) { d.Addr = "" }, "device.addr"},
		{"no cert", func(d *DeviceConfig) { d.CertFile = "" }, "cert_file"},
		{"no key", func(d *DeviceConfig) { d.KeyFile = "" }, "key_file"},
		{"no client CA", func(d *DeviceConfig) { d.ClientCAFile = "" }, "client_ca_file"},
	}
	for _, c := range cases {
		d := full
		c.mutate(&d)
		err := d.Validate()
		if err == nil {
			t.Errorf("%s: enabled config accepted -- the listener would either "+
				"fail at startup with no explanation or, worse, run without mTLS", c.name)
			continue
		}
		if !strings.Contains(err.Error(), c.wantSub) {
			t.Errorf("%s: error %q does not name %q", c.name, err, c.wantSub)
		}
	}
}

// TestMissingClientCANamesTheReason -- the client CA is the field most likely
// to be forgotten, and its absence is the one that silently DISABLES mTLS.
// The message must say what is at stake, not just "required".
func TestMissingClientCANamesTheReason(t *testing.T) {
	d := DeviceConfig{Enabled: true, Addr: ":8443", AuthMode: "mtls",
		CertFile: "c", KeyFile: "k"}
	err := d.Validate()
	if err == nil {
		t.Fatal("accepted a device listener with no client CA")
	}
	if !strings.Contains(err.Error(), "mTLS") {
		t.Errorf("error %q does not mention mTLS; an operator reading it would "+
			"not realise the listener would accept unauthenticated clients", err)
	}
}

// TestDeviceValidateModeMatrix covers the per-mode fail-closed rules:
// psk needs only addr+psk_file; tls needs cert/key and ignores client CA;
// mtls needs cert/key + client CA; an unknown mode or a partial config fails.
func TestDeviceValidateModeMatrix(t *testing.T) {
	cases := []struct {
		name    string
		cfg     DeviceConfig
		wantErr string
	}{
		{
			name: "psk minimal",
			cfg:  DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "/certs/link-psk.keys"},
		},
		{
			name:    "psk missing psk_file",
			cfg:     DeviceConfig{Addr: ":8443", AuthMode: "psk"},
			wantErr: "psk_file",
		},
		{
			name:    "psk legacy cert config without auth_mode defaults to psk",
			cfg:     DeviceConfig{Addr: ":8443", CertFile: "c", KeyFile: "k", ClientCAFile: "ca"},
			wantErr: "psk_file",
		},
		{
			name: "tls no client CA required",
			cfg:  DeviceConfig{Addr: ":8443", AuthMode: "tls", CertFile: "c", KeyFile: "k"},
		},
		{
			name:    "tls missing key",
			cfg:     DeviceConfig{Addr: ":8443", AuthMode: "tls", CertFile: "c"},
			wantErr: "key_file",
		},
		{
			name:    "tls missing cert",
			cfg:     DeviceConfig{Addr: ":8443", AuthMode: "tls", KeyFile: "k"},
			wantErr: "cert_file",
		},
		{
			name: "mtls with client_ca_files",
			cfg:  DeviceConfig{Addr: ":8443", AuthMode: "mtls", CertFile: "c", KeyFile: "k", ClientCAFiles: []string{"ca1", "ca2"}},
		},
		{
			name:    "mtls missing client CA",
			cfg:     DeviceConfig{Addr: ":8443", AuthMode: "mtls", CertFile: "c", KeyFile: "k"},
			wantErr: "client_ca_file",
		},
		{
			name:    "unknown mode",
			cfg:     DeviceConfig{Addr: ":8443", AuthMode: "bogus"},
			wantErr: "auth_mode",
		},
		{
			name:    "partial: addr missing but psk configured",
			cfg:     DeviceConfig{AuthMode: "psk", PSKFile: "k"},
			wantErr: "device.addr",
		},
		{
			name:    "partial: only timeout set",
			cfg:     DeviceConfig{ReadTimeoutSec: 5},
			wantErr: "device.addr",
		},
		{
			name: "empty config is off (valid)",
			cfg:  DeviceConfig{},
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			err := tc.cfg.Validate()
			if tc.wantErr == "" {
				if err != nil {
					t.Fatalf("Validate() = %v, want nil", err)
				}
				return
			}
			if err == nil {
				t.Fatalf("Validate() = nil, want error containing %q", tc.wantErr)
			}
			if !strings.Contains(err.Error(), tc.wantErr) {
				t.Fatalf("Validate() = %q, want substring %q", err, tc.wantErr)
			}
		})
	}
}

// TestDeviceEnabledDerivation -- Enabled is "device configured AND addr set";
// material completeness is enforced by Validate, not by silently disabling the
// listener (a PSK config must not look disabled just because it has no certs).
func TestDeviceEnabledDerivation(t *testing.T) {
	if (DeviceConfig{}).IsConfigured() {
		t.Fatal("empty DeviceConfig reported IsConfigured")
	}
	if !(DeviceConfig{AuthMode: "psk"}).IsConfigured() {
		t.Fatal("auth_mode alone must count as device configuration")
	}
	cfg := &Config{Device: DeviceConfig{Addr: ":8443", AuthMode: "psk", PSKFile: "/certs/link-psk.keys"}}
	if !cfg.Device.IsConfigured() || strings.TrimSpace(cfg.Device.Addr) == "" {
		t.Fatal("psk configuration should derive Enabled=true")
	}
	bad := &Config{Device: DeviceConfig{AuthMode: "psk", PSKFile: "/certs/link-psk.keys"}}
	if bad.Device.IsConfigured() && strings.TrimSpace(bad.Device.Addr) == "" {
		// Load() derives Enabled=false here; Validate() must still reject it.
		if err := bad.Device.Validate(); err == nil {
			t.Fatal("partial config without addr was accepted")
		}
	}
}
