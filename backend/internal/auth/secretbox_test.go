package auth

import (
	"bytes"
	"errors"
	"strings"
	"testing"
)

func TestEncryptDecryptMFASecretRoundTrip(t *testing.T) {
	jwtSecret := []byte("session-test-secret-at-least-32-bytes-long")
	key := DeriveMFAKey(jwtSecret, "ehome/mfa/totp-secret/v1")
	if len(key) != 32 {
		t.Fatalf("derived totp key length=%d want 32", len(key))
	}
	recoveryKey := DeriveMFAKey(jwtSecret, "ehome/mfa/recovery-code/v1")
	if len(recoveryKey) != 32 {
		t.Fatalf("derived recovery key length=%d want 32", len(recoveryKey))
	}
	if bytes.Equal(key, recoveryKey) {
		t.Fatal("purpose-separated keys must differ")
	}
	if !bytes.Equal(key, DeriveMFAKey(jwtSecret, "ehome/mfa/totp-secret/v1")) {
		t.Fatal("key derivation must be deterministic")
	}

	plaintext := []byte("12345678901234567890")
	ciphertext, err := EncryptMFASecret(key, 42, plaintext)
	if err != nil {
		t.Fatalf("encrypt: %v", err)
	}
	if !strings.HasPrefix(ciphertext, "v1.") {
		t.Fatalf("ciphertext missing version prefix: %q", ciphertext[:min(3, len(ciphertext))])
	}
	if strings.Contains(ciphertext, string(plaintext)) {
		t.Fatal("ciphertext contains plaintext")
	}
	decrypted, err := DecryptMFASecret(key, 42, ciphertext)
	if err != nil {
		t.Fatalf("decrypt: %v", err)
	}
	if !bytes.Equal(decrypted, plaintext) {
		t.Fatal("plaintext round trip mismatch")
	}

	second, err := EncryptMFASecret(key, 42, plaintext)
	if err != nil {
		t.Fatal(err)
	}
	if second == ciphertext {
		t.Fatal("encryptions must use fresh nonces")
	}

	emptyCipher, err := EncryptMFASecret(key, 7, []byte{})
	if err != nil {
		t.Fatalf("encrypt empty plaintext: %v", err)
	}
	emptyPlain, err := DecryptMFASecret(key, 7, emptyCipher)
	if err != nil || len(emptyPlain) != 0 {
		t.Fatalf("decrypt empty plaintext: len=%d err=%v", len(emptyPlain), err)
	}
}

func TestDecryptMFASecretRejectsTamperingAndBadInputs(t *testing.T) {
	key := DeriveMFAKey([]byte("session-test-secret-at-least-32-bytes-long"), "ehome/mfa/totp-secret/v1")
	otherKey := DeriveMFAKey([]byte("another-jwt-secret-at-least-32-bytes-lo"), "ehome/mfa/totp-secret/v1")
	ciphertext, err := EncryptMFASecret(key, 1, []byte("12345678901234567890"))
	if err != nil {
		t.Fatal(err)
	}
	prefix, payload, ok := strings.Cut(ciphertext, ".")
	if !ok {
		t.Fatal("missing separator")
	}

	// Flip a payload character: GCM authentication must fail.
	tamperedPayload := []byte(payload)
	replacement := byte('A')
	if tamperedPayload[5] == replacement {
		replacement = 'B'
	}
	tamperedPayload[5] = replacement
	tampered := prefix + "." + string(tamperedPayload)
	if _, err := DecryptMFASecret(key, 1, tampered); !errors.Is(err, ErrMFASecretInvalid) {
		t.Fatalf("tampered ciphertext: err=%v want ErrMFASecretInvalid", err)
	}

	// Wrong key.
	if _, err := DecryptMFASecret(otherKey, 1, ciphertext); !errors.Is(err, ErrMFASecretInvalid) {
		t.Fatalf("wrong key: err=%v", err)
	}
	// Wrong version prefix.
	if _, err := DecryptMFASecret(key, 1, "v2."+payload); !errors.Is(err, ErrMFASecretInvalid) {
		t.Fatalf("wrong version: err=%v", err)
	}
	// Malformed / truncated payloads.
	cases := []string{"", "v1", "v1.", "v1.!!!", "v1." + payload[:6], "v1." + payload[:16], "v0." + payload}
	for _, input := range cases {
		if _, err := DecryptMFASecret(key, 1, input); !errors.Is(err, ErrMFASecretInvalid) {
			t.Fatalf("malformed input %q: err=%v", input, err)
		}
	}
	// Wrong key lengths.
	if _, err := EncryptMFASecret(make([]byte, 16), 1, []byte("x")); !errors.Is(err, ErrMFASecretInvalid) {
		t.Fatalf("short encrypt key: err=%v", err)
	}
	if _, err := DecryptMFASecret(make([]byte, 33), 1, ciphertext); !errors.Is(err, ErrMFASecretInvalid) {
		t.Fatalf("long decrypt key: err=%v", err)
	}
}

func TestEncryptMFASecretBindsUserIDForCrossUserReplacement(t *testing.T) {
	key := DeriveMFAKey([]byte("session-test-secret-at-least-32-bytes-long"), "ehome/mfa/totp-secret/v1")
	ciphertext, err := EncryptMFASecret(key, 1, []byte("12345678901234567890"))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := DecryptMFASecret(key, 2, ciphertext); !errors.Is(err, ErrMFASecretInvalid) {
		t.Fatalf("cross-user decrypt: err=%v want ErrMFASecretInvalid", err)
	}
	// Ciphertext for user 2 must differ from user 1 even with identical plaintext.
	other, err := EncryptMFASecret(key, 2, []byte("12345678901234567890"))
	if err != nil {
		t.Fatal(err)
	}
	if other == ciphertext {
		t.Fatal("ciphertext identical across users")
	}
	if _, err := DecryptMFASecret(key, 2, other); err != nil {
		t.Fatalf("own user decrypt: %v", err)
	}
}
