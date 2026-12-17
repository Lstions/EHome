package certmgr

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"encoding/base64"
	"encoding/hex"
	"fmt"
	"strings"
)

// keys.go -- the two secrets this package handles: the per-device BLE shared
// key, and the optional at-rest encryption of the device private key.

// BLEAuthKeyBytes is the shared-secret length defined by the handshake
// (方案 v0.2 §6.2: 16-byte key, HMAC-SHA256 over the nonces, truncated to 16).
const BLEAuthKeyBytes = 16

// GenerateBLEAuthKey returns a fresh cryptographically random key.
//
// crypto/rand, not math/rand, and not a derivation from node_id: the secret is
// the only thing standing between a nearby attacker and local device
// management, so it must be unpredictable even if the node id is known
// (which it always is -- it is broadcast in the device name).
func GenerateBLEAuthKey() ([]byte, error) {
	key := make([]byte, BLEAuthKeyBytes)
	if _, err := rand.Read(key); err != nil {
		return nil, fmt.Errorf("certmgr: generate ble_auth_key: %w", err)
	}
	return key, nil
}

// BLEAuthKeyHex renders a key in the API contract form (32 lowercase hex
// chars).
func BLEAuthKeyHex(key []byte) string { return hex.EncodeToString(key) }

// ParseBLEAuthKeyHex accepts the API form and rejects anything that is not
// exactly 16 bytes: a short key would silently weaken the handshake, and the
// device would reject it anyway (so failing here names the real problem).
func ParseBLEAuthKeyHex(s string) ([]byte, error) {
	key, err := hex.DecodeString(strings.TrimSpace(s))
	if err != nil {
		return nil, fmt.Errorf("certmgr: ble_auth_key must be hex: %w", err)
	}
	if len(key) != BLEAuthKeyBytes {
		return nil, fmt.Errorf("certmgr: ble_auth_key is %d bytes, want %d",
			len(key), BLEAuthKeyBytes)
	}
	return key, nil
}

// encryptedPrefix marks a private-key value that was sealed with the configured
// store key. The version is part of the value so a future algorithm change can
// be told apart from a corrupt value.
const encryptedPrefix = "enc:v1:"

// newSealer builds the AES-256-GCM AEAD used for at-rest key encryption.
func newSealer(key []byte) (cipher.AEAD, error) {
	if len(key) != 32 {
		return nil, fmt.Errorf("certmgr: store encryption key is %d bytes, want 32 (AES-256)",
			len(key))
	}
	block, err := aes.NewCipher(key)
	if err != nil {
		return nil, fmt.Errorf("certmgr: store encryption cipher: %w", err)
	}
	aead, err := cipher.NewGCM(block)
	if err != nil {
		return nil, fmt.Errorf("certmgr: store encryption AEAD: %w", err)
	}
	return aead, nil
}

// sealPEM encrypts a PEM blob for storage. A nil AEAD means "encryption not
// configured" and the blob is returned unchanged (and logged at startup by the
// manager) -- this is a deliberately visible degradation, not a silent one.
func sealPEM(aead cipher.AEAD, plaintext []byte) (string, error) {
	if aead == nil {
		return string(plaintext), nil
	}
	nonce := make([]byte, aead.NonceSize())
	if _, err := rand.Read(nonce); err != nil {
		return "", fmt.Errorf("certmgr: seal nonce: %w", err)
	}
	sealed := aead.Seal(nil, nonce, plaintext, nil)
	payload := append(nonce, sealed...)
	return encryptedPrefix + base64.StdEncoding.EncodeToString(payload), nil
}

// openPEM reverses sealPEM.
//
// A value without the prefix is returned as-is: rows written before encryption
// was configured must keep working, otherwise enabling the feature would
// invalidate every existing certificate row.
func openPEM(aead cipher.AEAD, stored string) ([]byte, error) {
	if !strings.HasPrefix(stored, encryptedPrefix) {
		return []byte(stored), nil
	}
	if aead == nil {
		return nil, fmt.Errorf("certmgr: private key is encrypted but no store encryption key is configured")
	}
	raw, err := base64.StdEncoding.DecodeString(strings.TrimPrefix(stored, encryptedPrefix))
	if err != nil {
		return nil, fmt.Errorf("certmgr: decode encrypted private key: %w", err)
	}
	if len(raw) < aead.NonceSize() {
		return nil, fmt.Errorf("certmgr: encrypted private key is truncated")
	}
	nonce, ciphertext := raw[:aead.NonceSize()], raw[aead.NonceSize():]
	plain, err := aead.Open(nil, nonce, ciphertext, nil)
	if err != nil {
		return nil, fmt.Errorf("certmgr: decrypt private key (wrong store encryption key?): %w", err)
	}
	return plain, nil
}
