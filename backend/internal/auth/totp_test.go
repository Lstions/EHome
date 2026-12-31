package auth

import (
	"encoding/base32"
	"net/url"
	"strings"
	"testing"
	"time"
)

// RFC 6238 Appendix B test vectors for HMAC-SHA1 with the 20-byte ASCII secret
// "12345678901234567890". RFC prints 8-digit values; this implementation uses
// the 6-digit truncated form (last six decimal digits of the same 31-bit value).
func TestTotpMatchesRFC6238SHA1Vectors(t *testing.T) {
	secret := []byte("12345678901234567890")
	vectors := []struct {
		unix  int64
		eight string
	}{
		{59, "94287082"},
		{1111111109, "07081804"},
		{1111111111, "14050471"},
		{1234567890, "89005924"},
		{2000000000, "69279037"},
		{20000000000, "65353130"},
	}
	for _, v := range vectors {
		at := time.Unix(v.unix, 0).UTC()
		step, code := TotpCode(secret, at)
		if step != v.unix/int64(TotpPeriod/time.Second) {
			t.Fatalf("T=%d step=%d want %d", v.unix, step, v.unix/int64(TotpPeriod/time.Second))
		}
		want6 := v.eight[len(v.eight)-TotpDigits:]
		if code != want6 {
			t.Fatalf("T=%d code=%s want %s (RFC 8-digit %s)", v.unix, code, want6, v.eight)
		}
		matched, ok := VerifyTotpCode(secret, want6, at, 0)
		if !ok || matched != step {
			t.Fatalf("T=%d verify failed: matched=%d ok=%v want step=%d", v.unix, matched, ok, step)
		}
	}
}

func TestVerifyTotpCodeAllowsOneStepSkewAndRejectsReplay(t *testing.T) {
	secret := []byte("01234567890123456789")
	now := time.Date(2026, 12, 31, 12, 0, 0, 0, time.UTC)
	currentStep := now.Unix() / int64(TotpPeriod/time.Second)

	outsidePrev := now.Add(-2 * TotpPeriod)
	prev := now.Add(-TotpPeriod)
	next := now.Add(TotpPeriod)
	outsideNext := now.Add(2 * TotpPeriod)

	_, outsidePrevCode := TotpCode(secret, outsidePrev)
	prevStep, prevCode := TotpCode(secret, prev)
	_, currentCode := TotpCode(secret, now)
	nextStep, nextCode := TotpCode(secret, next)
	_, outsideNextCode := TotpCode(secret, outsideNext)

	if _, ok := VerifyTotpCode(secret, outsidePrevCode, now, 0); ok {
		t.Fatal("code two steps in the past accepted")
	}
	if _, ok := VerifyTotpCode(secret, outsideNextCode, now, 0); ok {
		t.Fatal("code two steps in the future accepted")
	}
	matched, ok := VerifyTotpCode(secret, prevCode, now, 0)
	if !ok || matched != prevStep {
		t.Fatalf("previous-step code rejected: matched=%d ok=%v", matched, ok)
	}
	matched, ok = VerifyTotpCode(secret, currentCode, now, 0)
	if !ok || matched != currentStep {
		t.Fatalf("current code rejected: matched=%d ok=%v", matched, ok)
	}
	matched, ok = VerifyTotpCode(secret, nextCode, now, 0)
	if !ok || matched != nextStep {
		t.Fatalf("next-step code rejected: matched=%d ok=%v", matched, ok)
	}

	// Replay protection: only steps strictly greater than lastUsedStep are accepted.
	if _, ok := VerifyTotpCode(secret, currentCode, now, currentStep); ok {
		t.Fatal("current step replayed at lastUsedStep=current accepted")
	}
	if _, ok := VerifyTotpCode(secret, prevCode, now, prevStep); ok {
		t.Fatal("previous step replayed at lastUsedStep=prev accepted")
	}
	if _, ok := VerifyTotpCode(secret, nextCode, now, currentStep); !ok {
		t.Fatal("future step should still be accepted when lastUsedStep=current")
	}
	if _, ok := VerifyTotpCode(secret, currentCode, now, currentStep+1); ok {
		t.Fatal("code at or below lastUsedStep accepted")
	}
	if _, ok := VerifyTotpCode(secret, " "+currentCode+" ", now, 0); !ok {
		t.Fatal("surrounding whitespace should be trimmed")
	}

	for _, bad := range []string{"", "12345", "1234567", "abcdef", "12345a", "12 456", "-12345"} {
		if _, ok := VerifyTotpCode(secret, bad, now, 0); ok {
			t.Fatalf("malformed code %q accepted", bad)
		}
	}
}

func TestGenerateTotpSecretAndDecode(t *testing.T) {
	raw, secret, err := GenerateTotpSecret()
	if err != nil {
		t.Fatal(err)
	}
	if len(raw) != 20 {
		t.Fatalf("raw secret length=%d want 20", len(raw))
	}
	if len(secret) != 32 || strings.Contains(secret, "=") {
		t.Fatalf("base32 secret length=%d unexpected padding=%v", len(secret), strings.Contains(secret, "="))
	}
	decoded, err := decodeTotpSecret(secret)
	if err != nil {
		t.Fatal(err)
	}
	if string(decoded) != string(raw) {
		t.Fatal("decode(encode(raw)) mismatch")
	}

	padded := base32.StdEncoding.EncodeToString(raw)
	decodedPadded, err := decodeTotpSecret("  " + strings.ToLower(padded) + "  ")
	if err != nil {
		t.Fatalf("decode padded/lowercase: %v", err)
	}
	if string(decodedPadded) != string(raw) {
		t.Fatal("padded round trip mismatch")
	}

	raw2, secret2, err := GenerateTotpSecret()
	if err != nil {
		t.Fatal(err)
	}
	if string(raw2) == string(raw) || secret2 == secret {
		t.Fatal("two generated secrets must differ")
	}

	if _, err := decodeTotpSecret("not base32!!"); err == nil {
		t.Fatal("invalid base32 accepted")
	}
}

func TestOtpauthURIContainsStandardParameters(t *testing.T) {
	uri := OtpauthURI("EHomeSystem", "admin", "JBSWY3DPEHPK3PXP")
	if !strings.HasPrefix(uri, "otpauth://totp/EHomeSystem:admin?") {
		t.Fatalf("unexpected uri prefix: %s", uri)
	}
	parsed, err := url.Parse(uri)
	if err != nil {
		t.Fatal(err)
	}
	if parsed.Scheme != "otpauth" || parsed.Host != "totp" {
		t.Fatal("unexpected otpauth scheme/host")
	}
	q := parsed.Query()
	if q.Get("secret") != "JBSWY3DPEHPK3PXP" || q.Get("issuer") != "EHomeSystem" || q.Get("algorithm") != "SHA1" || q.Get("digits") != "6" || q.Get("period") != "30" {
		t.Fatalf("unexpected otpauth query: %v", q)
	}
	if parsed.Path != "/EHomeSystem:admin" {
		t.Fatalf("unexpected label path: %q", parsed.Path)
	}
}
