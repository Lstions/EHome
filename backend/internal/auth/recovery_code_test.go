package auth

import (
	"strings"
	"testing"
)

func isValidRecoveryCodeFormat(code string) bool {
	if len(code) != 11 || code[5] != '-' {
		return false
	}
	for i, r := range code {
		if i == 5 {
			continue
		}
		if !strings.ContainsRune(recoveryAlphabet, r) {
			return false
		}
	}
	return true
}

func TestGenerateRecoveryCodesFormatAlphabetAndUniqueness(t *testing.T) {
	const count = 10
	codes, err := GenerateRecoveryCodes(count)
	if err != nil {
		t.Fatal(err)
	}
	if len(codes) != count {
		t.Fatalf("codes=%d want %d", len(codes), count)
	}
	seen := map[string]bool{}
	for _, code := range codes {
		if !isValidRecoveryCodeFormat(code) {
			t.Fatalf("invalid recovery code format (len=%d)", len(code))
		}
		for _, forbidden := range []rune{'0', 'O', '1', 'I'} {
			if strings.ContainsRune(code, forbidden) {
				t.Fatalf("confusable character %q present", forbidden)
			}
		}
		if seen[code] {
			t.Fatal("duplicate recovery code generated")
		}
		seen[code] = true
	}
	if len(recoveryAlphabet) != 32 {
		t.Fatalf("alphabet size=%d want 32", len(recoveryAlphabet))
	}

	empty, err := GenerateRecoveryCodes(0)
	if err != nil || len(empty) != 0 {
		t.Fatalf("generate zero codes: len=%d err=%v", len(empty), err)
	}

	second, err := GenerateRecoveryCodes(count)
	if err != nil {
		t.Fatal(err)
	}
	for code := range seen {
		if containsString(second, code) {
			t.Fatal("two batches must not share codes")
		}
	}
}

func containsString(list []string, target string) bool {
	for _, s := range list {
		if s == target {
			return true
		}
	}
	return false
}

func TestNormalizeRecoveryCode(t *testing.T) {
	cases := map[string]string{
		"ABCDE-FGHJK":       "ABCDEFGHJK",
		"abcde-fghjk":       "ABCDEFGHJK",
		"  AbCdE - fGhJk  ": "ABCDEFGHJK",
		"ab-cd ef 23":       "ABCDEF23",
		"AB_Cd":             "ABCD",
		"":                  "",
		"---   ---":         "",
		"a1b2c3d4e5":        "A1B2C3D4E5",
		"ABCDE-FGHJK-extra": "ABCDEFGHJKEXTRA",
	}
	for input, want := range cases {
		if got := NormalizeRecoveryCode(input); got != want {
			t.Fatalf("NormalizeRecoveryCode(%q)=%q want %q", input, got, want)
		}
	}
}

func TestHashRecoveryCodeAndConstantTimeCompare(t *testing.T) {
	key := []byte("recovery-key")
	hash := HashRecoveryCode(key, "ABCDEFGHJK")
	if len(hash) != 64 {
		t.Fatalf("hash length=%d want 64", len(hash))
	}
	for i := 0; i < len(hash); i++ {
		if !((hash[i] >= '0' && hash[i] <= '9') || (hash[i] >= 'a' && hash[i] <= 'f')) {
			t.Fatalf("hash is not lowercase hex: %q", hash)
		}
	}
	if hash != HashRecoveryCode(key, "ABCDEFGHJK") {
		t.Fatal("hash must be deterministic")
	}
	if hash == HashRecoveryCode(key, "ABCDEFGHJ2") {
		t.Fatal("different code produced same hash")
	}
	if hash == HashRecoveryCode([]byte("another-key"), "ABCDEFGHJK") {
		t.Fatal("different key produced same hash")
	}
	if !EqualRecoveryHash(hash, HashRecoveryCode(key, "ABCDEFGHJK")) {
		t.Fatal("EqualRecoveryHash rejected equal hashes")
	}
	if EqualRecoveryHash(hash, HashRecoveryCode(key, "ABCDEFGHJ2")) {
		t.Fatal("EqualRecoveryHash accepted different hashes")
	}
	if EqualRecoveryHash(hash, hash[:32]) {
		t.Fatal("EqualRecoveryHash accepted truncated hash")
	}
}
