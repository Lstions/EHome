package config

import (
	"reflect"
	"testing"
)

// cert_test.go -- dual-CA configuration surface.
//
// The rotation procedure (证书轮换方案 §2.4) needs the listener and certmgr to
// trust BOTH the old and the new CA while devices move one at a time. These
// tests pin the two ways to express that (one PEM bundle in client_ca_file, or
// extra files in client_ca_files) and the certmgr fallback that keeps both
// consumers on the same trust list.

func TestEffectiveClientCAFilesDeduplicatesAndPreservesOrder(t *testing.T) {
	d := DeviceConfig{
		ClientCAFile:  "a.pem",
		ClientCAFiles: []string{"b.pem", "a.pem", "c.pem", "", "c.pem"},
	}
	got := d.EffectiveClientCAFiles()
	want := []string{"a.pem", "b.pem", "c.pem"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("EffectiveClientCAFiles() = %v, want %v", got, want)
	}
}

func TestDeviceValidateAcceptsClientCAFilesOnly(t *testing.T) {
	d := DeviceConfig{
		Addr:          ":8443",
		AuthMode:      "mtls",
		CertFile:      "server.crt",
		KeyFile:       "server.key",
		ClientCAFiles: []string{"old-ca.pem", "new-ca.pem"},
	}
	if err := d.Validate(); err != nil {
		t.Fatalf("Validate() rejected a listener configured with client_ca_files: %v", err)
	}
}

func TestCertSettingsFallsBackToDeviceCAs(t *testing.T) {
	cfg := &Config{
		Device: DeviceConfig{
			ClientCAFile:  "old.pem",
			ClientCAFiles: []string{"new.pem"},
		},
	}
	cc := cfg.CertSettings()
	if !reflect.DeepEqual(cc.TrustedCAFiles, []string{"old.pem", "new.pem"}) {
		t.Fatalf("TrustedCAFiles = %v, want device CA list", cc.TrustedCAFiles)
	}
	if !reflect.DeepEqual(cc.DeviceTrustCAFiles, cc.TrustedCAFiles) {
		t.Fatalf("DeviceTrustCAFiles = %v, want same as TrustedCAFiles", cc.DeviceTrustCAFiles)
	}
}

func TestCertSettingsExplicitValuesWin(t *testing.T) {
	cfg := &Config{
		Device: DeviceConfig{ClientCAFile: "device.pem"},
		Cert: CertConfig{
			TrustedCAFiles:     []string{"cert-trust.pem"},
			DeviceTrustCAFiles: []string{"server-ca.pem"},
		},
	}
	cc := cfg.CertSettings()
	if !reflect.DeepEqual(cc.TrustedCAFiles, []string{"cert-trust.pem"}) {
		t.Fatalf("TrustedCAFiles = %v, want explicit override", cc.TrustedCAFiles)
	}
	if !reflect.DeepEqual(cc.DeviceTrustCAFiles, []string{"server-ca.pem"}) {
		t.Fatalf("DeviceTrustCAFiles = %v, want explicit override", cc.DeviceTrustCAFiles)
	}
}

// TestCertSettingsDeviceLinkMaxPayload -- review P1-1: cert pushes are bounded
// by the device's single-frame payload limit; the deployment knob defaults to
// the firmware default 4096 and explicit values pass through unchanged
// (range validation lives in certmgr.NewManager so a bad value refuses startup).
func TestCertSettingsDeviceLinkMaxPayload(t *testing.T) {
	if got := (&Config{}).CertSettings().DeviceLinkMaxPayload; got != 4096 {
		t.Fatalf("default DeviceLinkMaxPayload = %d, want 4096", got)
	}
	cc := (&Config{Cert: CertConfig{DeviceLinkMaxPayload: 8176}}).CertSettings()
	if cc.DeviceLinkMaxPayload != 8176 {
		t.Fatalf("explicit DeviceLinkMaxPayload = %d, want 8176", cc.DeviceLinkMaxPayload)
	}
}
