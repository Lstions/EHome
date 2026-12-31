package auth

import (
	"errors"
	"fmt"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"gorm.io/gorm"
)

const mfaTestSecret = "mfa-test-secret-at-least-32-bytes-long"

type mfaTestClock struct {
	now time.Time
}

func (c *mfaTestClock) Now() time.Time          { return c.now }
func (c *mfaTestClock) Advance(d time.Duration) { c.now = c.now.Add(d) }

type mfaTestFixture struct {
	db    *gorm.DB
	svc   *MFAService
	clock *mfaTestClock
	user  models.User
}

func newMFATestFixture(t *testing.T) *mfaTestFixture {
	t.Helper()
	db := testutil.OpenTestDB(t)
	now := time.Date(2026, 12, 31, 0, 0, 0, 0, time.UTC)
	if err := db.Create(&models.AuthState{Key: models.SystemAuthStateKey, State: models.AuthStateInitialized, SecurityVersion: 1, InitializedAt: &now}).Error; err != nil {
		t.Fatal(err)
	}
	subjectKey := models.SystemAdminSubjectKey
	user := models.User{Username: "admin", PasswordHash: "hash", Role: "admin", Enabled: true, SubjectKey: &subjectKey, SessionVersion: 1, InitializedAt: &now}
	if err := db.Create(&user).Error; err != nil {
		t.Fatal(err)
	}
	clock := &mfaTestClock{now: now}
	return &mfaTestFixture{db: db, svc: NewMFAServiceWithClock(db, []byte(mfaTestSecret), clock.Now), clock: clock, user: user}
}

func (f *mfaTestFixture) totpCodeAt(t *testing.T, secret string, at time.Time) string {
	t.Helper()
	raw, err := decodeTotpSecret(secret)
	if err != nil {
		t.Fatalf("decode totp secret: %v", err)
	}
	_, code := TotpCode(raw, at)
	return code
}

func (f *mfaTestFixture) totpCode(t *testing.T, secret string) string {
	t.Helper()
	return f.totpCodeAt(t, secret, f.clock.now)
}

// wrongCodeAt synthesizes a 6-digit code that matches none of the valid steps
// within the ±1 skew window, so tests never flake on a chance collision.
func (f *mfaTestFixture) wrongCodeAt(t *testing.T, secret string, at time.Time) string {
	t.Helper()
	raw, err := decodeTotpSecret(secret)
	if err != nil {
		t.Fatalf("decode totp secret: %v", err)
	}
	taken := map[string]bool{}
	for _, offset := range []int{-2, -1, 0, 1, 2} {
		_, c := TotpCode(raw, at.Add(time.Duration(offset)*TotpPeriod))
		taken[c] = true
	}
	for i := 0; i < 100000; i++ {
		candidate := fmt.Sprintf("%06d", i)
		if !taken[candidate] {
			return candidate
		}
	}
	t.Fatal("unable to synthesize wrong TOTP code")
	return ""
}

func (f *mfaTestFixture) wrongCode(t *testing.T, secret string) string {
	t.Helper()
	return f.wrongCodeAt(t, secret, f.clock.now)
}

// enable2FA runs BeginSetup + ConfirmSetup at the fixture clock and returns the
// base32 secret and the one-time recovery codes.
func (f *mfaTestFixture) enable2FA(t *testing.T) (string, []string) {
	t.Helper()
	secret, _, _, err := f.svc.BeginSetup(f.user.ID, f.user.Username)
	if err != nil {
		t.Fatalf("begin setup: %v", err)
	}
	codes, err := f.svc.ConfirmSetup(f.user.ID, f.totpCode(t, secret))
	if err != nil {
		t.Fatalf("confirm setup: %v", err)
	}
	return secret, codes
}

func mfaAuditCount(t *testing.T, db *gorm.DB, eventName string) int64 {
	t.Helper()
	var count int64
	if err := db.Model(&models.SecurityAuditEvent{}).Where("event_name = ?", eventName).Count(&count).Error; err != nil {
		t.Fatal(err)
	}
	return count
}

func TestMFASetupConfirmAndStatus(t *testing.T) {
	f := newMFATestFixture(t)

	secret, uri, expiresAt, err := f.svc.BeginSetup(f.user.ID, f.user.Username)
	if err != nil {
		t.Fatalf("begin setup: %v", err)
	}
	if len(secret) != 32 || strings.Contains(secret, "=") {
		t.Fatalf("unexpected base32 secret length=%d", len(secret))
	}
	if !strings.HasPrefix(uri, "otpauth://totp/EHomeSystem:admin?") || !strings.Contains(uri, "secret="+secret) {
		t.Fatal("otpauth uri missing issuer/label/secret")
	}
	if !expiresAt.Equal(f.clock.now.Add(MfaSetupTTL)) {
		t.Fatalf("setup expires_at=%v want %v", expiresAt, f.clock.now.Add(MfaSetupTTL))
	}

	status, err := f.svc.Status(f.user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if status.Enabled || status.ConfirmedAt != nil || status.RecoveryCodesRemaining != 0 {
		t.Fatalf("unexpected pending status: %+v", status)
	}

	// Wrong code keeps the setup pending.
	if _, err := f.svc.ConfirmSetup(f.user.ID, f.wrongCode(t, secret)); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("confirm with wrong code: err=%v", err)
	}
	if status, err = f.svc.Status(f.user.ID); err != nil || status.Enabled {
		t.Fatalf("status after failed confirm: enabled=%v err=%v", status.Enabled, err)
	}

	codes, err := f.svc.ConfirmSetup(f.user.ID, f.totpCode(t, secret))
	if err != nil {
		t.Fatalf("confirm setup: %v", err)
	}
	if len(codes) != MfaRecoveryCodeCount {
		t.Fatalf("recovery codes=%d want %d", len(codes), MfaRecoveryCodeCount)
	}
	for _, code := range codes {
		if !isValidRecoveryCodeFormat(code) {
			t.Fatalf("invalid recovery code format (len=%d)", len(code))
		}
	}

	status, err = f.svc.Status(f.user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if !status.Enabled || status.ConfirmedAt == nil || !status.ConfirmedAt.Equal(f.clock.now) || status.RecoveryCodesRemaining != 10 {
		t.Fatalf("unexpected enabled status: enabled=%v confirmed=%v remaining=%d", status.Enabled, status.ConfirmedAt, status.RecoveryCodesRemaining)
	}

	var cred models.MfaCredential
	if err := f.db.Where("user_id = ?", f.user.ID).First(&cred).Error; err != nil {
		t.Fatal(err)
	}
	if cred.ConfirmedAt == nil || cred.SetupExpiresAt != nil {
		t.Fatal("credential confirmation state mismatch")
	}
	if !strings.HasPrefix(cred.SecretCiphertext, "v1.") || strings.Contains(cred.SecretCiphertext, secret) {
		t.Fatal("totp secret is not encrypted at rest")
	}
	rawSecret, err := decodeTotpSecret(secret)
	if err != nil {
		t.Fatal(err)
	}
	decrypted, err := DecryptMFASecret(DeriveMFAKey([]byte(mfaTestSecret), "ehome/mfa/totp-secret/v1"), f.user.ID, cred.SecretCiphertext)
	if err != nil || string(decrypted) != string(rawSecret) {
		t.Fatalf("stored ciphertext does not decrypt to setup secret: %v", err)
	}

	var rows []models.MfaRecoveryCode
	if err := f.db.Where("user_id = ?", f.user.ID).Find(&rows).Error; err != nil {
		t.Fatal(err)
	}
	if len(rows) != MfaRecoveryCodeCount {
		t.Fatalf("stored recovery rows=%d", len(rows))
	}
	recoveryKey := DeriveMFAKey([]byte(mfaTestSecret), "ehome/mfa/recovery-code/v1")
	storedHashes := map[string]bool{}
	for _, row := range rows {
		if len(row.CodeHash) != 64 || row.UsedAt != nil {
			t.Fatalf("unexpected recovery row: hash_len=%d used=%v", len(row.CodeHash), row.UsedAt)
		}
		storedHashes[row.CodeHash] = true
	}
	for _, code := range codes {
		if strings.Contains(strings.Join(mfaRecoveryHashes(rows), " "), NormalizeRecoveryCode(code)) {
			t.Fatal("plaintext recovery code persisted")
		}
		wantHash := HashRecoveryCode(recoveryKey, NormalizeRecoveryCode(code))
		if !storedHashes[wantHash] {
			t.Fatal("generated recovery code hash missing from storage")
		}
	}

	// Already enabled: neither ConfirmSetup nor BeginSetup may proceed.
	if _, err := f.svc.ConfirmSetup(f.user.ID, f.totpCode(t, secret)); !errors.Is(err, ErrMFAAlreadyEnabled) {
		t.Fatalf("second confirm: err=%v", err)
	}
	if _, _, _, err := f.svc.BeginSetup(f.user.ID, f.user.Username); !errors.Is(err, ErrMFAAlreadyEnabled) {
		t.Fatalf("begin setup when enabled: err=%v", err)
	}
	// No pending setup at all.
	if _, err := f.svc.ConfirmSetup(f.user.ID+999, "123456"); !errors.Is(err, ErrMFANotEnabled) {
		t.Fatalf("confirm without setup: err=%v", err)
	}
}

func mfaRecoveryHashes(rows []models.MfaRecoveryCode) []string {
	out := make([]string, 0, len(rows))
	for _, row := range rows {
		out = append(out, row.CodeHash)
	}
	return out
}

func TestMFASetupExpiresAndOverwrite(t *testing.T) {
	f := newMFATestFixture(t)

	firstSecret, _, _, err := f.svc.BeginSetup(f.user.ID, f.user.Username)
	if err != nil {
		t.Fatal(err)
	}
	f.clock.Advance(MfaSetupTTL + time.Second)
	if _, err := f.svc.ConfirmSetup(f.user.ID, f.totpCode(t, firstSecret)); !errors.Is(err, ErrMFASetupExpired) {
		t.Fatalf("expired setup confirm: err=%v want ErrMFASetupExpired", err)
	}
	if status, err := f.svc.Status(f.user.ID); err != nil || status.Enabled {
		t.Fatalf("expired setup must stay disabled: enabled=%v err=%v", status.Enabled, err)
	}

	// A new BeginSetup replaces the pending secret; the old one no longer works.
	secondSecret, _, _, err := f.svc.BeginSetup(f.user.ID, f.user.Username)
	if err != nil {
		t.Fatal(err)
	}
	if secondSecret == firstSecret {
		t.Fatal("BeginSetup must generate a fresh secret")
	}
	if _, err := f.svc.ConfirmSetup(f.user.ID, f.totpCode(t, firstSecret)); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("old pending secret confirmed: err=%v", err)
	}
	if _, err := f.svc.ConfirmSetup(f.user.ID, f.totpCode(t, secondSecret)); err != nil {
		t.Fatalf("confirm replaced setup: %v", err)
	}
}

func TestMFAVerifyTotpReplayAndRecoveryCodeNormalization(t *testing.T) {
	f := newMFATestFixture(t)
	secret, codes := f.enable2FA(t)

	// The TOTP code consumed by ConfirmSetup cannot be replayed.
	_, confirmCode := TotpCode(mustDecodeSecret(t, secret), f.clock.now)
	if err := f.svc.VerifyTotp(f.user.ID, confirmCode); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("replay of confirmation code: err=%v", err)
	}

	f.clock.Advance(TotpPeriod)
	code := f.totpCode(t, secret)
	if err := f.svc.VerifyTotp(f.user.ID, code); err != nil {
		t.Fatalf("fresh totp: %v", err)
	}
	if err := f.svc.VerifyTotp(f.user.ID, code); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("totp replay: err=%v want ErrMFAInvalidCode", err)
	}

	f.clock.Advance(TotpPeriod)
	if err := f.svc.VerifyTotp(f.user.ID, f.totpCode(t, secret)); err != nil {
		t.Fatalf("next-step totp: %v", err)
	}

	// VerifyTotp never accepts recovery codes.
	if err := f.svc.VerifyTotp(f.user.ID, codes[0]); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("VerifyTotp accepted recovery code: err=%v", err)
	}

	// VerifyTotpOrRecovery normalizes case/hyphens/whitespace and is single-use.
	variant := "  " + strings.ToLower(strings.ReplaceAll(codes[1], "-", " ")) + "  "
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, variant); err != nil {
		t.Fatalf("normalized recovery code rejected: %v", err)
	}
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, codes[1]); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("recovery code reuse: err=%v want ErrMFAInvalidCode", err)
	}
	status, err := f.svc.Status(f.user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if status.RecoveryCodesRemaining != 9 {
		t.Fatalf("remaining recovery codes=%d want 9", status.RecoveryCodesRemaining)
	}
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, "AAAAA-BBBBB"); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("unknown recovery code: err=%v", err)
	}
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, "too-short"); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("malformed recovery code: err=%v", err)
	}
}

func mustDecodeSecret(t *testing.T, secret string) []byte {
	t.Helper()
	raw, err := decodeTotpSecret(secret)
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

func TestMFALoginChallengeTotpRecoveryAndSingleUse(t *testing.T) {
	f := newMFATestFixture(t)
	secret, codes := f.enable2FA(t)
	f.clock.Advance(TotpPeriod)

	rawToken, expiresAt, err := f.svc.CreateLoginChallenge(f.user.ID, true)
	if err != nil {
		t.Fatalf("create challenge: %v", err)
	}
	if rawToken == "" || strings.Contains(rawToken, " ") {
		t.Fatal("challenge token must be a non-empty opaque token")
	}
	if !expiresAt.Equal(f.clock.now.Add(MfaChallengeTTL)) {
		t.Fatalf("challenge expires_at=%v want %v", expiresAt, f.clock.now.Add(MfaChallengeTTL))
	}
	var ch models.MfaChallenge
	if err := f.db.Where("token_hash = ?", sha256Hex(rawToken)).First(&ch).Error; err != nil {
		t.Fatalf("challenge row not stored by token hash: %v", err)
	}
	if ch.UserID != f.user.ID || ch.Purpose != models.MfaPurposeLogin || !ch.KeepLoginPref || ch.ConsumedAt != nil || ch.FailedAttempts != 0 {
		t.Fatalf("unexpected challenge row: user=%d purpose=%q keep=%v failed=%d", ch.UserID, ch.Purpose, ch.KeepLoginPref, ch.FailedAttempts)
	}
	if ch.TokenHash == rawToken {
		t.Fatal("raw challenge token must not be stored")
	}

	if _, err := f.svc.VerifyLoginChallenge("", "123456"); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("empty challenge token: err=%v", err)
	}
	if _, err := f.svc.VerifyLoginChallenge("no-such-challenge", "123456"); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("unknown challenge token: err=%v", err)
	}

	// A wrong code increments failed_attempts and commits despite the error.
	if _, err := f.svc.VerifyLoginChallenge(rawToken, f.wrongCode(t, secret)); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("wrong challenge code: err=%v", err)
	}
	if err := f.db.Where("token_hash = ?", sha256Hex(rawToken)).First(&ch).Error; err != nil {
		t.Fatal(err)
	}
	if ch.FailedAttempts != 1 || ch.ConsumedAt != nil {
		t.Fatalf("failed attempt not persisted: failed=%d consumed=%v", ch.FailedAttempts, ch.ConsumedAt)
	}

	result, err := f.svc.VerifyLoginChallenge(rawToken, f.totpCode(t, secret))
	if err != nil {
		t.Fatalf("verify totp challenge: %v", err)
	}
	if result.UserID != f.user.ID || !result.KeepLoginPref || result.Method != MfaMethodTotp {
		t.Fatalf("unexpected challenge result: %+v", result)
	}
	if err := f.db.Where("token_hash = ?", sha256Hex(rawToken)).First(&ch).Error; err != nil {
		t.Fatal(err)
	}
	if ch.ConsumedAt == nil {
		t.Fatal("successful challenge was not consumed")
	}
	if _, err := f.svc.VerifyLoginChallenge(rawToken, f.totpCode(t, secret)); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("reusing consumed challenge: err=%v", err)
	}

	// Recovery code path (normalized input, keepLogin=false).
	f.clock.Advance(TotpPeriod)
	rawToken2, _, err := f.svc.CreateLoginChallenge(f.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	normalized := strings.ToLower(strings.ReplaceAll(codes[0], "-", ""))
	result, err = f.svc.VerifyLoginChallenge(rawToken2, normalized)
	if err != nil {
		t.Fatalf("verify recovery challenge: %v", err)
	}
	if result.UserID != f.user.ID || result.KeepLoginPref || result.Method != MfaMethodRecovery {
		t.Fatalf("unexpected recovery challenge result: %+v", result)
	}

	// The same recovery code cannot be used in another challenge.
	rawToken3, _, err := f.svc.CreateLoginChallenge(f.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.svc.VerifyLoginChallenge(rawToken3, normalized); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("reuse recovery code in new challenge: err=%v", err)
	}
}

func TestMFAChallengeExpiresAndLocksAfterFiveFailures(t *testing.T) {
	f := newMFATestFixture(t)
	secret, _ := f.enable2FA(t)
	f.clock.Advance(TotpPeriod)

	rawToken, _, err := f.svc.CreateLoginChallenge(f.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	f.clock.Advance(MfaChallengeTTL + time.Second)
	if _, err := f.svc.VerifyLoginChallenge(rawToken, f.totpCode(t, secret)); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("expired challenge: err=%v want ErrMFAChallengeExpired", err)
	}

	rawToken2, _, err := f.svc.CreateLoginChallenge(f.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	bad := f.wrongCode(t, secret)
	for i := 1; i <= MfaChallengeMaxAttempts; i++ {
		_, err := f.svc.VerifyLoginChallenge(rawToken2, bad)
		if i < MfaChallengeMaxAttempts {
			if !errors.Is(err, ErrMFAInvalidCode) {
				t.Fatalf("attempt %d: err=%v want ErrMFAInvalidCode", i, err)
			}
			continue
		}
		if !errors.Is(err, ErrMFAChallengeLocked) {
			t.Fatalf("attempt %d: err=%v want ErrMFAChallengeLocked", i, err)
		}
	}
	var ch models.MfaChallenge
	if err := f.db.Where("token_hash = ?", sha256Hex(rawToken2)).First(&ch).Error; err != nil {
		t.Fatal(err)
	}
	if ch.FailedAttempts != MfaChallengeMaxAttempts || ch.ConsumedAt != nil {
		t.Fatalf("lock state mismatch: failed=%d consumed=%v", ch.FailedAttempts, ch.ConsumedAt)
	}
	// A valid code cannot unlock a locked challenge.
	if _, err := f.svc.VerifyLoginChallenge(rawToken2, f.totpCode(t, secret)); !errors.Is(err, ErrMFAChallengeLocked) {
		t.Fatalf("valid code on locked challenge: err=%v want ErrMFAChallengeLocked", err)
	}
}

func TestMFADisableRegenerateAndChallengeInvalidation(t *testing.T) {
	f := newMFATestFixture(t)
	secret, codes := f.enable2FA(t)

	// Regenerate only accepts a current TOTP code.
	if _, err := f.svc.RegenerateRecoveryCodes(f.user.ID, codes[0]); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("regenerate with recovery code: err=%v", err)
	}
	if _, err := f.svc.RegenerateRecoveryCodes(f.user.ID, f.wrongCode(t, secret)); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("regenerate with wrong totp: err=%v", err)
	}
	f.clock.Advance(TotpPeriod)
	newCodes, err := f.svc.RegenerateRecoveryCodes(f.user.ID, f.totpCode(t, secret))
	if err != nil {
		t.Fatalf("regenerate: %v", err)
	}
	if len(newCodes) != MfaRecoveryCodeCount {
		t.Fatalf("new recovery codes=%d want %d", len(newCodes), MfaRecoveryCodeCount)
	}
	// Old codes are invalidated.
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, codes[2]); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("old recovery code after regenerate: err=%v", err)
	}
	// New codes work and are single use.
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, strings.ToLower(newCodes[0])); err != nil {
		t.Fatalf("new recovery code rejected: %v", err)
	}
	if err := f.svc.VerifyTotpOrRecovery(f.user.ID, newCodes[0]); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("new recovery code reuse: err=%v", err)
	}

	// Disable requires a valid code.
	if err := f.svc.Disable(f.user.ID, f.wrongCode(t, secret)); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("disable with wrong code: err=%v", err)
	}
	if status, err := f.svc.Status(f.user.ID); err != nil || !status.Enabled {
		t.Fatalf("disable failure changed status: enabled=%v err=%v", status.Enabled, err)
	}
	if err := f.svc.Disable(f.user.ID, strings.ToLower(newCodes[1])); err != nil {
		t.Fatalf("disable with recovery code: %v", err)
	}
	status, err := f.svc.Status(f.user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if status.Enabled || status.RecoveryCodesRemaining != 0 {
		t.Fatalf("status after disable: enabled=%v remaining=%d", status.Enabled, status.RecoveryCodesRemaining)
	}
	for name, model := range map[string]interface{}{
		"credentials":    &models.MfaCredential{},
		"recovery codes": &models.MfaRecoveryCode{},
		"challenges":     &models.MfaChallenge{},
	} {
		var count int64
		if err := f.db.Model(model).Where("user_id = ?", f.user.ID).Count(&count).Error; err != nil {
			t.Fatal(err)
		}
		if count != 0 {
			t.Fatalf("%s remaining after disable: %d", name, count)
		}
	}
	if err := f.svc.VerifyTotp(f.user.ID, f.totpCode(t, secret)); !errors.Is(err, ErrMFANotEnabled) {
		t.Fatalf("verify after disable: err=%v want ErrMFANotEnabled", err)
	}
	if err := f.svc.Disable(f.user.ID, "123456"); !errors.Is(err, ErrMFANotEnabled) {
		t.Fatalf("second disable: err=%v", err)
	}
	if _, err := f.svc.RegenerateRecoveryCodes(f.user.ID, "123456"); !errors.Is(err, ErrMFANotEnabled) {
		t.Fatalf("regenerate after disable: err=%v", err)
	}
	if mfaAuditCount(t, f.db, "auth.mfa.disabled") != 0 {
		t.Fatal("service-level disable must not write audit directly")
	}

	// TOTP-based disable also deletes pending login challenges.
	f2 := newMFATestFixture(t)
	secret2, _ := f2.enable2FA(t)
	f2.clock.Advance(TotpPeriod)
	rawToken, _, err := f2.svc.CreateLoginChallenge(f2.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	if err := f2.svc.Disable(f2.user.ID, f2.totpCode(t, secret2)); err != nil {
		t.Fatalf("disable with totp: %v", err)
	}
	var challenges int64
	if err := f2.db.Model(&models.MfaChallenge{}).Where("user_id = ?", f2.user.ID).Count(&challenges).Error; err != nil {
		t.Fatal(err)
	}
	if challenges != 0 {
		t.Fatalf("challenges remaining after disable: %d", challenges)
	}
	if _, err := f2.svc.VerifyLoginChallenge(rawToken, "123456"); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("challenge after disable: err=%v want ErrMFAChallengeExpired", err)
	}
}

func TestMFAChallengeInvalidatedWhen2FADisabledWhilePending(t *testing.T) {
	// Branch 1: credential disappears (2FA disabled) while the challenge row still exists.
	f := newMFATestFixture(t)
	secret, _ := f.enable2FA(t)
	f.clock.Advance(TotpPeriod)
	rawToken, _, err := f.svc.CreateLoginChallenge(f.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.db.Where("user_id = ?", f.user.ID).Delete(&models.MfaCredential{}).Error; err != nil {
		t.Fatal(err)
	}
	if _, err := f.svc.VerifyLoginChallenge(rawToken, f.totpCode(t, secret)); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("challenge without enabled 2fa: err=%v want ErrMFAChallengeExpired", err)
	}
	var ch models.MfaChallenge
	if err := f.db.Where("token_hash = ?", sha256Hex(rawToken)).First(&ch).Error; err != nil {
		t.Fatal(err)
	}
	if ch.ConsumedAt == nil {
		t.Fatal("invalidated challenge was not marked consumed")
	}

	// Branch 2: host reset removes credentials and all pending challenges.
	f2 := newMFATestFixture(t)
	f2.enable2FA(t)
	f2.clock.Advance(TotpPeriod)
	rawToken2, _, err := f2.svc.CreateLoginChallenge(f2.user.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Reset2FAHostLocal(f2.db); err != nil {
		t.Fatalf("host reset 2fa: %v", err)
	}
	if _, err := f2.svc.VerifyLoginChallenge(rawToken2, "123456"); !errors.Is(err, ErrMFAChallengeExpired) {
		t.Fatalf("challenge after 2fa reset: err=%v want ErrMFAChallengeExpired", err)
	}
	var remaining int64
	if err := f2.db.Model(&models.MfaChallenge{}).Where("token_hash = ?", sha256Hex(rawToken2)).Count(&remaining).Error; err != nil {
		t.Fatal(err)
	}
	if remaining != 0 {
		t.Fatalf("challenges after host reset=%d want 0", remaining)
	}
}

func TestMFAIsolationBetweenUsers(t *testing.T) {
	f := newMFATestFixture(t)
	secret1, codes1 := f.enable2FA(t)

	user2 := models.User{Username: "admin2", PasswordHash: "hash", Role: "admin", Enabled: true, SessionVersion: 1}
	if err := f.db.Create(&user2).Error; err != nil {
		t.Fatal(err)
	}
	secret2, _, _, err := f.svc.BeginSetup(user2.ID, user2.Username)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.svc.ConfirmSetup(user2.ID, f.totpCode(t, secret2)); err != nil {
		t.Fatalf("confirm user2 setup: %v", err)
	}

	// A code derived from user2's secret must not verify user1's TOTP.
	f.clock.Advance(TotpPeriod)
	if err := f.svc.VerifyTotp(f.user.ID, f.totpCode(t, secret2)); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("user2's code verified for user1: err=%v", err)
	}
	// And user1's recovery codes do not verify user2's credential.
	if err := f.svc.VerifyTotpOrRecovery(user2.ID, codes1[0]); !errors.Is(err, ErrMFAInvalidCode) {
		t.Fatalf("user1's recovery code verified for user2: err=%v", err)
	}
	if err := f.svc.Disable(f.user.ID, codes1[0]); err != nil {
		t.Fatalf("disable user1: %v", err)
	}
	status2, err := f.svc.Status(user2.ID)
	if err != nil || !status2.Enabled || status2.RecoveryCodesRemaining != 10 {
		t.Fatalf("user2 affected by user1 disable: enabled=%v remaining=%d err=%v", status2.Enabled, status2.RecoveryCodesRemaining, err)
	}
	_ = secret1
}

func TestReset2FAHostLocalClearsMaterialsRevokesSessionsAndAudits(t *testing.T) {
	f := newMFATestFixture(t)
	f.enable2FA(t)
	sessionSvc := NewSessionServiceWithClock(f.db, []byte(mfaTestSecret), f.clock.Now)
	token, sess, err := sessionSvc.Issue(f.user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}

	updated, err := Reset2FAHostLocal(f.db)
	if err != nil {
		t.Fatalf("reset host local 2fa: %v", err)
	}
	if updated.ID != f.user.ID || updated.SessionVersion != f.user.SessionVersion+1 {
		t.Fatalf("reset user mismatch: id=%d sv=%d", updated.ID, updated.SessionVersion)
	}
	if _, err := sessionSvc.Authenticate(token); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("session must be revoked after host reset: err=%v", err)
	}
	if sessionSvc.ValidateSessionID(sess.ID, f.user.ID, f.user.SessionVersion) {
		t.Fatal("session id validated after host reset")
	}
	var creds, codes, challenges, outbox int64
	if err := f.db.Model(&models.MfaCredential{}).Where("user_id = ?", f.user.ID).Count(&creds).Error; err != nil {
		t.Fatal(err)
	}
	if err := f.db.Model(&models.MfaRecoveryCode{}).Where("user_id = ?", f.user.ID).Count(&codes).Error; err != nil {
		t.Fatal(err)
	}
	if err := f.db.Model(&models.MfaChallenge{}).Where("user_id = ?", f.user.ID).Count(&challenges).Error; err != nil {
		t.Fatal(err)
	}
	if err := f.db.Model(&models.AuthOutbox{}).Where("subject_id = ? AND reason = ?", f.user.ID, "host_2fa_reset").Count(&outbox).Error; err != nil {
		t.Fatal(err)
	}
	if creds != 0 || codes != 0 || challenges != 0 {
		t.Fatalf("2fa materials remain: creds=%d codes=%d challenges=%d", creds, codes, challenges)
	}
	if outbox != 1 {
		t.Fatalf("outbox rows=%d want 1", outbox)
	}
	if mfaAuditCount(t, f.db, "auth.2fa.reset_host_local") != 1 {
		t.Fatal("missing auth.2fa.reset_host_local audit event")
	}
}
