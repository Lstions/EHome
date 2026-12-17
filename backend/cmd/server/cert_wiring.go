package main

import (
	"encoding/hex"
	"fmt"
	"os"
	"strings"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/config"
	"ehome/backend/pkg/logger"

	"gorm.io/gorm"
)

// cert_wiring.go -- constructs the certificate inventory / rotation service.
//
// Kept in cmd/server (not in certmgr) because it is the only place that reads
// deployment configuration and turns it into a live service. certmgr itself
// only sees validated options; every file it reads is named in Options.

// buildCertManager constructs the certificate service and loads its trust
// material. A configuration error is returned so main() can refuse to start:
// a certmgr that silently trusts nobody rejects every imported bundle, and one
// that trusts everything is not mTLS.
func buildCertManager(cfg *config.Config, db *gorm.DB, publisher certmgr.Publisher) (*certmgr.Manager, error) {
	cc := cfg.CertSettings()
	encKey, err := resolveCertStoreKey(cc.StoreEncryptionKey, cc.StoreEncryptionKeyFile)
	if err != nil {
		return nil, err
	}
	opts := certmgr.Options{
		TrustedCAFiles:       cc.TrustedCAFiles,
		DeviceTrustFiles:     cc.DeviceTrustCAFiles,
		IssuingCAFile:        cc.IssueCAFile,
		IssuingCAKeyFile:     cc.IssueCAKeyFile,
		CertificateTTLDays:   cc.CertificateTTLDays,
		DeviceLinkMaxPayload: cc.DeviceLinkMaxPayload,
		EncryptionKey:        encKey,
		Logger:               logger.Current(),
	}
	if cc.PushTimeoutSec > 0 {
		opts.PushTimeout = time.Duration(cc.PushTimeoutSec) * time.Second
	}
	return certmgr.NewManager(db, publisher, opts)
}

// resolveCertStoreKey returns the 32-byte AES-256 key for at-rest encryption of
// device private keys, or nil when neither source is configured (plaintext --
// certmgr logs a startup warning). Inline hex wins over a file.
//
// The value is 64 hex chars; a raw 32-byte binary file is also accepted so an
// operator can mount a Kubernetes secret as a binary file without re-encoding.
func resolveCertStoreKey(inlineHex, file string) ([]byte, error) {
	raw := strings.TrimSpace(inlineHex)
	if raw == "" && strings.TrimSpace(file) != "" {
		data, err := os.ReadFile(file)
		if err != nil {
			return nil, fmt.Errorf("cert.store_encryption_key_file: %w", err)
		}
		if len(data) == 32 {
			return data, nil
		}
		raw = strings.TrimSpace(string(data))
	}
	if raw == "" {
		return nil, nil
	}
	key, err := hex.DecodeString(raw)
	if err != nil {
		return nil, fmt.Errorf("cert store encryption key must be 64 hex chars (32 bytes): %w", err)
	}
	if len(key) != 32 {
		return nil, fmt.Errorf("cert store encryption key is %d bytes, want 32 (64 hex chars)", len(key))
	}
	return key, nil
}
