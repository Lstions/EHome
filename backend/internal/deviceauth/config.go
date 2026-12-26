package deviceauth

import (
	"errors"
	"fmt"
	"strings"
)

// Config is the material configured for one device listener strategy.
//
// It is intentionally independent of internal/config so the authentication
// policy can be unit-tested without loading YAML or environment variables.
type Config struct {
	Mode          Mode
	CertFile      string
	KeyFile       string
	ClientCAFiles []string
	PSKFile       string
}

// ResolveMode normalises the configured auth_mode value. An empty value
// defaults to psk (fail-closed: a legacy mTLS deployment without auth_mode
// must be upgraded explicitly instead of silently changing strategy).
func ResolveMode(raw string) (Mode, error) {
	switch strings.TrimSpace(raw) {
	case "":
		return ModePSK, nil
	case string(ModePSK):
		return ModePSK, nil
	case string(ModeTLS):
		return ModeTLS, nil
	case string(ModeMTLS):
		return ModeMTLS, nil
	default:
		return "", fmt.Errorf("unknown auth_mode %q (want psk, tls or mtls)", raw)
	}
}

// Validate enforces the per-mode required material and fails closed.
//
//   - psk:  psk_file required; certificate fields are ignored.
//   - tls:  cert_file + key_file required; client CA is ignored.
//   - mtls: cert_file + key_file + at least one client CA file required.
func (c Config) Validate() error {
	switch c.Mode {
	case ModePSK:
		if strings.TrimSpace(c.PSKFile) == "" {
			return errors.New("auth_mode=psk requires psk_file")
		}
		return nil
	case ModeTLS:
		if strings.TrimSpace(c.CertFile) == "" || strings.TrimSpace(c.KeyFile) == "" {
			return errors.New("auth_mode=tls requires cert_file and key_file")
		}
		return nil
	case ModeMTLS:
		if strings.TrimSpace(c.CertFile) == "" || strings.TrimSpace(c.KeyFile) == "" {
			return errors.New("auth_mode=mtls requires cert_file and key_file")
		}
		if len(nonEmpty(c.ClientCAFiles)) == 0 {
			return errors.New("auth_mode=mtls requires client_ca_file (or client_ca_files); " +
				"a listener without client verification is not mTLS")
		}
		return nil
	default:
		return fmt.Errorf("unknown auth_mode %q (want psk, tls or mtls)", c.Mode)
	}
}

func nonEmpty(files []string) []string {
	out := make([]string, 0, len(files))
	for _, f := range files {
		if strings.TrimSpace(f) != "" {
			out = append(out, f)
		}
	}
	return out
}
