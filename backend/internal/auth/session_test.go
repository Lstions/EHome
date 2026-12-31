package auth

import (
	"errors"
	"fmt"
	"strconv"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"github.com/golang-jwt/jwt/v5"
	"gorm.io/gorm"
)

const sessionTestSecret = "session-test-secret-at-least-32-bytes-long"

var sessionTestEpoch = time.Date(2026, 12, 31, 0, 0, 0, 0, time.UTC)

type sessionTestClock struct {
	now time.Time
}

func (c *sessionTestClock) Now() time.Time          { return c.now }
func (c *sessionTestClock) Advance(d time.Duration) { c.now = c.now.Add(d) }
func (c *sessionTestClock) Set(t time.Time)         { c.now = t }

func newSessionTestFixture(t *testing.T) (*gorm.DB, models.User, *sessionTestClock, *SessionService) {
	t.Helper()
	db := testutil.OpenTestDB(t)
	now := sessionTestEpoch
	if err := db.Create(&models.AuthState{Key: models.SystemAuthStateKey, State: models.AuthStateInitialized, SecurityVersion: 1, InitializedAt: &now}).Error; err != nil {
		t.Fatal(err)
	}
	subjectKey := models.SystemAdminSubjectKey
	user := models.User{Username: "admin", PasswordHash: "hash", Role: "admin", Enabled: true, SubjectKey: &subjectKey, SessionVersion: 1, InitializedAt: &now}
	if err := db.Create(&user).Error; err != nil {
		t.Fatal(err)
	}
	clock := &sessionTestClock{now: now}
	return db, user, clock, NewSessionServiceWithClock(db, []byte(sessionTestSecret), clock.Now)
}

func sessionTestTokenWithoutSID(t *testing.T, user models.User, now time.Time) string {
	t.Helper()
	claims := SessionClaims{
		SessionVersion: user.SessionVersion,
		RegisteredClaims: jwt.RegisteredClaims{
			Issuer:    TokenIssuer,
			Subject:   strconv.FormatUint(uint64(user.ID), 10),
			Audience:  jwt.ClaimStrings{TokenAudience},
			ExpiresAt: jwt.NewNumericDate(now.Add(time.Hour)),
			IssuedAt:  jwt.NewNumericDate(now),
			ID:        "legacy-jti",
		},
	}
	raw, err := jwt.NewWithClaims(jwt.SigningMethodHS256, claims).SignedString([]byte(sessionTestSecret))
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

func TestIssueSessionTTLAndKinds(t *testing.T) {
	_, user, clock, svc := newSessionTestFixture(t)

	standardToken, standard, err := svc.Issue(user, SessionCreateOptions{LoginMethod: "password", IP: "192.0.2.1", UserAgent: strings.Repeat("a", 300)})
	if err != nil {
		t.Fatalf("issue standard: %v", err)
	}
	if standard.Kind != models.SessionKindStandard || standard.KeepLoginPref || standard.LoginMethod != "password" {
		t.Fatalf("unexpected standard session: kind=%q keep=%v method=%q", standard.Kind, standard.KeepLoginPref, standard.LoginMethod)
	}
	if standard.ExpiresAt == nil || !standard.ExpiresAt.Equal(sessionTestEpoch.Add(StandardTTL)) {
		t.Fatalf("standard expires_at=%v want %v", standard.ExpiresAt, sessionTestEpoch.Add(StandardTTL))
	}
	if !standard.CreatedAt.Equal(sessionTestEpoch) || !standard.LastSeenAt.Equal(sessionTestEpoch) || !standard.TokenRefreshedAt.Equal(sessionTestEpoch) {
		t.Fatal("standard timestamps not anchored to issue clock")
	}
	if len(standard.UserAgent) != 255 {
		t.Fatalf("user agent length=%d, want 255", len(standard.UserAgent))
	}
	if standard.IP != "192.0.2.1" || standard.ID == "" {
		t.Fatal("standard session missing id or ip")
	}

	claims, err := ParseSessionToken(standardToken, []byte(sessionTestSecret), sessionTestEpoch)
	if err != nil {
		t.Fatalf("parse standard token: %v", err)
	}
	if claims.SessionID != standard.ID || claims.SessionVersion != user.SessionVersion || claims.ID == "" {
		t.Fatal("standard claims missing sid/sv/jti")
	}
	if !claims.ExpiresAt.Time.Equal(sessionTestEpoch.Add(StandardTTL)) {
		t.Fatalf("standard token exp=%v", claims.ExpiresAt.Time)
	}
	if claims.Issuer != TokenIssuer || len(claims.Audience) != 1 || claims.Audience[0] != TokenAudience || claims.Subject != fmt.Sprint(user.ID) {
		t.Fatal("standard token issuer/audience/subject mismatch")
	}

	ctx, err := svc.Authenticate(standardToken)
	if err != nil {
		t.Fatalf("authenticate standard: %v", err)
	}
	if ctx.UserID != user.ID || ctx.SessionID != standard.ID || ctx.SessionVersion != user.SessionVersion || ctx.JTI != claims.ID {
		t.Fatal("authenticate context mismatch")
	}
	if !ctx.TokenExpiresAt.Equal(sessionTestEpoch.Add(StandardTTL)) {
		t.Fatalf("ctx token_expires_at=%v", ctx.TokenExpiresAt)
	}

	clock.Advance(StandardTTL - time.Second)
	if _, err := svc.Authenticate(standardToken); err != nil {
		t.Fatalf("standard should be valid one second before expiry: %v", err)
	}
	clock.Advance(time.Second)
	if _, err := svc.Authenticate(standardToken); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("standard at exact expiry: err=%v want ErrInvalidSession", err)
	}

	// keep_login: 30d absolute expiry.
	clock.Set(sessionTestEpoch)
	keepToken, keep, err := svc.Issue(user, SessionCreateOptions{KeepLogin: true, LoginMethod: "password"})
	if err != nil {
		t.Fatalf("issue keep_login: %v", err)
	}
	if keep.Kind != models.SessionKindKeepLogin || !keep.KeepLoginPref {
		t.Fatalf("unexpected keep_login session: kind=%q keep=%v", keep.Kind, keep.KeepLoginPref)
	}
	if keep.ExpiresAt == nil || !keep.ExpiresAt.Equal(sessionTestEpoch.Add(KeepLoginTTL)) {
		t.Fatalf("keep_login expires_at=%v want %v", keep.ExpiresAt, sessionTestEpoch.Add(KeepLoginTTL))
	}
	keepClaims, err := ParseSessionToken(keepToken, []byte(sessionTestSecret), sessionTestEpoch)
	if err != nil {
		t.Fatal(err)
	}
	if !keepClaims.ExpiresAt.Time.Equal(sessionTestEpoch.Add(KeepLoginTTL)) {
		t.Fatalf("keep_login token exp=%v", keepClaims.ExpiresAt.Time)
	}
	clock.Advance(KeepLoginTTL - time.Second)
	if _, err := svc.Authenticate(keepToken); err != nil {
		t.Fatalf("keep_login should be valid before expiry: %v", err)
	}
	clock.Advance(time.Second)
	if _, err := svc.Authenticate(keepToken); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("keep_login at expiry: err=%v", err)
	}

	// Explicit kind wins over KeepLogin flag for kind selection.
	clock.Set(sessionTestEpoch)
	_, explicitKeep, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindKeepLogin, KeepLogin: false})
	if err != nil {
		t.Fatal(err)
	}
	if explicitKeep.Kind != models.SessionKindKeepLogin {
		t.Fatalf("explicit keep_login kind=%q", explicitKeep.Kind)
	}

	// trusted: expires_at NULL (no server-side expiry), JWT 400d.
	clock.Set(sessionTestEpoch)
	trustedToken, trusted, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa", KeepLogin: true})
	if err != nil {
		t.Fatal(err)
	}
	if trusted.Kind != models.SessionKindTrusted || trusted.ExpiresAt != nil {
		t.Fatalf("unexpected trusted session: kind=%q expires=%v", trusted.Kind, trusted.ExpiresAt)
	}
	trustedClaims, err := ParseSessionToken(trustedToken, []byte(sessionTestSecret), sessionTestEpoch)
	if err != nil {
		t.Fatal(err)
	}
	if !trustedClaims.ExpiresAt.Time.Equal(sessionTestEpoch.Add(TrustedTokenTTL)) {
		t.Fatalf("trusted token exp=%v", trustedClaims.ExpiresAt.Time)
	}
	clock.Set(sessionTestEpoch.Add(399 * 24 * time.Hour))
	if _, err := svc.Authenticate(trustedToken); err != nil {
		t.Fatalf("trusted session should outlive keep_login: %v", err)
	}
	clock.Set(sessionTestEpoch.Add(TrustedTokenTTL + 2*time.Minute))
	if _, err := svc.Authenticate(trustedToken); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("trusted past JWT exp: err=%v", err)
	}
}

func TestAuthenticateRejectsRevokedExpiredMismatchedAndLegacyTokens(t *testing.T) {
	db, user, clock, svc := newSessionTestFixture(t)

	token, sess, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := svc.Authenticate(token); err != nil {
		t.Fatalf("authenticate valid: %v", err)
	}

	// session_version mismatch (global revocation generation).
	if err := db.Model(&models.User{}).Where("id = ?", user.ID).UpdateColumn("session_version", 2).Error; err != nil {
		t.Fatal(err)
	}
	if _, err := svc.Authenticate(token); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("sv mismatch: err=%v", err)
	}
	if err := db.Model(&models.User{}).Where("id = ?", user.ID).UpdateColumn("session_version", 1).Error; err != nil {
		t.Fatal(err)
	}

	// Session row bound to a different user must be rejected.
	foreign := models.AuthSession{
		ID: "foreign-session", UserID: user.ID + 100, Kind: models.SessionKindStandard, LoginMethod: "password",
		ExpiresAt: func() *time.Time { e := sessionTestEpoch.Add(StandardTTL); return &e }(),
		CreatedAt: sessionTestEpoch, LastSeenAt: sessionTestEpoch, TokenRefreshedAt: sessionTestEpoch,
	}
	if err := db.Create(&foreign).Error; err != nil {
		t.Fatal(err)
	}
	foreignToken, err := SignSessionToken(user, foreign.ID, []byte(sessionTestSecret), StandardTTL, sessionTestEpoch)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := svc.Authenticate(foreignToken); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("foreign session: err=%v", err)
	}

	// Legacy token without sid must be rejected.
	legacy := sessionTestTokenWithoutSID(t, user, sessionTestEpoch)
	if _, err := ParseSessionToken(legacy, []byte(sessionTestSecret), sessionTestEpoch); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("legacy token without sid parse: err=%v", err)
	}
	if _, err := svc.Authenticate(legacy); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("legacy token without sid authenticate: err=%v", err)
	}
	if _, err := svc.Authenticate(""); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("empty token: err=%v", err)
	}

	// Revocation.
	if err := svc.Revoke(user.ID, sess.ID, "logout"); err != nil {
		t.Fatalf("revoke: %v", err)
	}
	if _, err := svc.Authenticate(token); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("revoked session: err=%v", err)
	}
	if err := svc.Revoke(user.ID, sess.ID, "logout"); !errors.Is(err, ErrSessionNotFound) {
		t.Fatalf("double revoke: err=%v", err)
	}
	if err := svc.Revoke(user.ID+100, sess.ID, "logout"); !errors.Is(err, ErrSessionNotFound) {
		t.Fatalf("revoke foreign user's session: err=%v", err)
	}

	// Touch throttling: only update last_seen_at after >= 5 minutes.
	clock.Set(sessionTestEpoch)
	token2, sess2, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	clock.Advance(LastSeenTouchInterval - time.Minute)
	if _, err := svc.Authenticate(token2); err != nil {
		t.Fatalf("authenticate before touch: %v", err)
	}
	var stored models.AuthSession
	if err := db.Where("id = ?", sess2.ID).First(&stored).Error; err != nil {
		t.Fatal(err)
	}
	if !stored.LastSeenAt.Equal(sessionTestEpoch) {
		t.Fatalf("last_seen_at updated too early: %v", stored.LastSeenAt)
	}
	clock.Advance(time.Minute)
	ctx, err := svc.Authenticate(token2)
	if err != nil {
		t.Fatalf("authenticate at touch: %v", err)
	}
	if err := db.Where("id = ?", sess2.ID).First(&stored).Error; err != nil {
		t.Fatal(err)
	}
	if !stored.LastSeenAt.Equal(sessionTestEpoch.Add(LastSeenTouchInterval)) || !ctx.Session.LastSeenAt.Equal(stored.LastSeenAt) {
		t.Fatalf("last_seen_at not touched: stored=%v ctx=%v", stored.LastSeenAt, ctx.Session.LastSeenAt)
	}
}

func TestListActiveFiltersExpiredAndRevokedSessions(t *testing.T) {
	db, user, clock, svc := newSessionTestFixture(t)

	_, standard, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	_, keep, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindKeepLogin, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	_, trusted, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa"})
	if err != nil {
		t.Fatal(err)
	}

	active, err := svc.ListActive(user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if len(active) != 3 {
		t.Fatalf("active sessions=%d want 3", len(active))
	}

	if err := svc.Revoke(user.ID, standard.ID, "user_revoked"); err != nil {
		t.Fatal(err)
	}
	active, err = svc.ListActive(user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if len(active) != 2 {
		t.Fatalf("active after revoke=%d want 2", len(active))
	}
	for _, s := range active {
		if s.ID == standard.ID {
			t.Fatal("revoked session still listed")
		}
	}
	_ = db

	// Keep_login expires at +30d; trusted stays listed (expires_at NULL).
	clock.Advance(KeepLoginTTL + time.Hour)
	active, err = svc.ListActive(user.ID)
	if err != nil {
		t.Fatal(err)
	}
	if len(active) != 1 || active[0].ID != trusted.ID {
		t.Fatalf("active after expiry=%d want only trusted session (keep=%s)", len(active), keep.ID)
	}

	var other models.User
	if err := db.Create(&models.User{Username: "other", PasswordHash: "hash", Role: "user", Enabled: true, SessionVersion: 1}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Where("username = ?", "other").First(&other).Error; err != nil {
		t.Fatal(err)
	}
	otherActive, err := svc.ListActive(other.ID)
	if err != nil {
		t.Fatal(err)
	}
	if len(otherActive) != 0 {
		t.Fatalf("other user active sessions=%d", len(otherActive))
	}
}

func TestRevokeOtherSessionsAndRevokeTrustedExcept(t *testing.T) {
	db, user, clock, svc := newSessionTestFixture(t)

	_, s1, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	_, s2, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindKeepLogin, LoginMethod: "password"})
	_, s3, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa"})
	_, s4, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})

	count, err := svc.RevokeOtherSessions(user.ID, s2.ID, "logout_all")
	if err != nil {
		t.Fatal(err)
	}
	if count != 3 {
		t.Fatalf("revoked others=%d want 3", count)
	}
	count, err = svc.RevokeOtherSessions(user.ID, s2.ID, "logout_all")
	if err != nil || count != 0 {
		t.Fatalf("second revoke others count=%d err=%v", count, err)
	}
	for _, id := range []string{s1.ID, s3.ID, s4.ID} {
		var row models.AuthSession
		if err := db.Where("id = ?", id).First(&row).Error; err != nil {
			t.Fatal(err)
		}
		if row.RevokedAt == nil || row.RevokeReason != "logout_all" {
			t.Fatalf("session %s not revoked with logout_all", id)
		}
	}
	var kept models.AuthSession
	if err := db.Where("id = ?", s2.ID).First(&kept).Error; err != nil {
		t.Fatal(err)
	}
	if kept.RevokedAt != nil {
		t.Fatal("kept session was revoked")
	}
	_ = clock

	// RevokeTrustedExcept only touches trusted sessions.
	_, t1, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa"})
	_, t2, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa"})
	_, normal, _ := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	count, err = svc.RevokeTrustedExcept(user.ID, t2.ID, "2fa_disabled")
	if err != nil {
		t.Fatal(err)
	}
	if count != 1 {
		t.Fatalf("revoked trusted=%d want 1", count)
	}
	for id, wantRevoked := range map[string]bool{t1.ID: true, t2.ID: false, normal.ID: false} {
		var row models.AuthSession
		if err := db.Where("id = ?", id).First(&row).Error; err != nil {
			t.Fatal(err)
		}
		if (row.RevokedAt != nil) != wantRevoked {
			t.Fatalf("session %s revoked=%v want %v", id, row.RevokedAt != nil, wantRevoked)
		}
	}
	var normalRow models.AuthSession
	if err := db.Where("id = ?", normal.ID).First(&normalRow).Error; err != nil {
		t.Fatal(err)
	}
	if normalRow.RevokeReason != "" {
		t.Fatalf("normal session reason=%q", normalRow.RevokeReason)
	}
}

func TestPromoteTrustedUpgradesCurrentAndRevokesOthers(t *testing.T) {
	db, user, clock, svc := newSessionTestFixture(t)

	originalToken, current, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, KeepLogin: false, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	otherToken, other, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindKeepLogin, KeepLogin: true, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}

	newToken, promoted, err := svc.PromoteTrusted(user, current.ID)
	if err != nil {
		t.Fatalf("promote trusted: %v", err)
	}
	if promoted.Kind != models.SessionKindTrusted || promoted.ExpiresAt != nil || !promoted.TokenRefreshedAt.Equal(sessionTestEpoch) {
		t.Fatalf("promoted session mismatch: kind=%q expires=%v", promoted.Kind, promoted.ExpiresAt)
	}
	if newToken == originalToken {
		t.Fatal("promote must re-sign token")
	}

	var row models.AuthSession
	if err := db.Where("id = ?", current.ID).First(&row).Error; err != nil {
		t.Fatal(err)
	}
	if row.Kind != models.SessionKindTrusted || row.ExpiresAt != nil || row.RevokedAt != nil {
		t.Fatalf("promoted db row mismatch: kind=%q expires=%v revoked=%v", row.Kind, row.ExpiresAt, row.RevokedAt)
	}
	var otherRow models.AuthSession
	if err := db.Where("id = ?", other.ID).First(&otherRow).Error; err != nil {
		t.Fatal(err)
	}
	if otherRow.RevokedAt == nil || otherRow.RevokeReason != "2fa_enabled" {
		t.Fatalf("other session not revoked with 2fa_enabled: revoked=%v reason=%q", otherRow.RevokedAt, otherRow.RevokeReason)
	}

	claims, err := ParseSessionToken(newToken, []byte(sessionTestSecret), sessionTestEpoch)
	if err != nil {
		t.Fatal(err)
	}
	if claims.SessionID != current.ID || !claims.ExpiresAt.Time.Equal(sessionTestEpoch.Add(TrustedTokenTTL)) {
		t.Fatalf("promoted token claims mismatch: exp=%v", claims.ExpiresAt.Time)
	}
	ctx, err := svc.Authenticate(newToken)
	if err != nil {
		t.Fatalf("authenticate promoted token: %v", err)
	}
	if ctx.Session.Kind != models.SessionKindTrusted || ctx.SessionID != current.ID {
		t.Fatal("promoted context mismatch")
	}
	if _, err := svc.Authenticate(otherToken); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("other session after promote: err=%v", err)
	}

	clock.Advance(60 * 24 * time.Hour)
	if _, err := svc.Authenticate(newToken); err != nil {
		t.Fatalf("trusted session must not expire: %v", err)
	}

	if _, _, err := svc.PromoteTrusted(user, "unknown-session"); !errors.Is(err, ErrSessionNotFound) {
		t.Fatalf("promote unknown session: err=%v", err)
	}
	otherUser := user
	otherUser.ID = user.ID + 100
	if _, _, err := svc.PromoteTrusted(otherUser, current.ID); !errors.Is(err, ErrSessionNotFound) {
		t.Fatalf("promote foreign user session: err=%v", err)
	}
}

func TestDowngradeIfTrusted(t *testing.T) {
	db, user, clock, svc := newSessionTestFixture(t)

	// trusted (keep_login_pref=false) -> standard with expires_at = now+24h.
	trustedToken, trusted, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, KeepLogin: false, LoginMethod: "password_2fa"})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := svc.Authenticate(trustedToken); err != nil {
		t.Fatal(err)
	}
	clock.Advance(10 * 24 * time.Hour)
	newToken, downgraded, changed, err := svc.DowngradeIfTrusted(user, trusted.ID)
	if err != nil || !changed {
		t.Fatalf("downgrade trusted->standard changed=%v err=%v", changed, err)
	}
	wantExpiry := clock.Now().Add(StandardTTL)
	if downgraded.Kind != models.SessionKindStandard || downgraded.ExpiresAt == nil || !downgraded.ExpiresAt.Equal(wantExpiry) {
		t.Fatalf("downgraded standard: kind=%q expires=%v want %v", downgraded.Kind, downgraded.ExpiresAt, wantExpiry)
	}
	downgradedClaims, err := ParseSessionToken(newToken, []byte(sessionTestSecret), clock.Now())
	if err != nil {
		t.Fatal(err)
	}
	if !downgradedClaims.ExpiresAt.Time.Equal(wantExpiry) {
		t.Fatalf("downgraded token exp=%v want %v", downgradedClaims.ExpiresAt.Time, wantExpiry)
	}
	var row models.AuthSession
	if err := db.Where("id = ?", trusted.ID).First(&row).Error; err != nil {
		t.Fatal(err)
	}
	if row.Kind != models.SessionKindStandard || row.ExpiresAt == nil || !row.ExpiresAt.Equal(wantExpiry) {
		t.Fatalf("downgraded db row: kind=%q expires=%v", row.Kind, row.ExpiresAt)
	}
	if _, err := svc.Authenticate(newToken); err != nil {
		t.Fatalf("authenticate downgraded token: %v", err)
	}
	clock.Advance(StandardTTL)
	if _, err := svc.Authenticate(newToken); !errors.Is(err, ErrInvalidSession) {
		t.Fatalf("downgraded session should expire after 24h: err=%v", err)
	}

	// trusted with keep_login_pref=true -> keep_login with expires_at = now+30d.
	_, trustedKeep, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, KeepLogin: true, LoginMethod: "password_2fa"})
	if err != nil {
		t.Fatal(err)
	}
	clock.Set(sessionTestEpoch)
	keepToken, keepSession, changed, err := svc.DowngradeIfTrusted(user, trustedKeep.ID)
	if err != nil || !changed {
		t.Fatalf("downgrade trusted->keep changed=%v err=%v", changed, err)
	}
	wantKeepExpiry := clock.Now().Add(KeepLoginTTL)
	if keepSession.Kind != models.SessionKindKeepLogin || keepSession.ExpiresAt == nil || !keepSession.ExpiresAt.Equal(wantKeepExpiry) {
		t.Fatalf("downgraded keep_login: kind=%q expires=%v", keepSession.Kind, keepSession.ExpiresAt)
	}
	keepClaims, err := ParseSessionToken(keepToken, []byte(sessionTestSecret), clock.Now())
	if err != nil {
		t.Fatal(err)
	}
	if !keepClaims.ExpiresAt.Time.Equal(wantKeepExpiry) {
		t.Fatalf("downgraded keep token exp=%v", keepClaims.ExpiresAt.Time)
	}

	// Non-trusted session stays unchanged.
	standardToken, standard, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	_, returned, changed, err := svc.DowngradeIfTrusted(user, standard.ID)
	if err != nil || changed || returned.Kind != models.SessionKindStandard {
		t.Fatalf("non-trusted downgrade changed=%v err=%v kind=%q", changed, err, returned.Kind)
	}
	if _, err := svc.Authenticate(standardToken); err != nil {
		t.Fatalf("non-trusted session should remain valid: %v", err)
	}
	if _, _, _, err := svc.DowngradeIfTrusted(user, "unknown-session"); !errors.Is(err, ErrSessionNotFound) {
		t.Fatalf("downgrade unknown session: err=%v", err)
	}
}

func TestRefreshIfNeededForTrustedSessions(t *testing.T) {
	_, user, clock, svc := newSessionTestFixture(t)

	trustedToken, _, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa"})
	if err != nil {
		t.Fatal(err)
	}
	ctx, err := svc.Authenticate(trustedToken)
	if err != nil {
		t.Fatal(err)
	}

	// Well before the 30-day refresh window: no refresh.
	clock.Set(sessionTestEpoch.Add(100 * 24 * time.Hour))
	if _, refresh, err := svc.RefreshIfNeeded(ctx); err != nil || refresh {
		t.Fatalf("refresh outside window: refresh=%v err=%v", refresh, err)
	}

	// Inside the 30-day window but less than 24h since the last refresh: throttled.
	clock.Set(sessionTestEpoch.Add(TrustedTokenTTL - TrustedRefreshWindow + time.Hour))
	throttledCtx := ctx
	throttledCtx.Session.TokenRefreshedAt = clock.Now().Add(-time.Hour)
	if _, refresh, err := svc.RefreshIfNeeded(throttledCtx); err != nil || refresh {
		t.Fatalf("refresh within 24h throttle: refresh=%v err=%v", refresh, err)
	}

	// Inside 30-day window and >24h since last refresh: re-sign same sid.
	refreshed, refresh, err := svc.RefreshIfNeeded(ctx)
	if err != nil || !refresh || refreshed == "" {
		t.Fatalf("refresh inside window: refresh=%v err=%v", refresh, err)
	}
	claims, err := ParseSessionToken(refreshed, []byte(sessionTestSecret), clock.Now())
	if err != nil {
		t.Fatal(err)
	}
	wantExpiry := clock.Now().Add(TrustedTokenTTL)
	if claims.SessionID != ctx.SessionID || !claims.ExpiresAt.Time.Equal(wantExpiry) {
		t.Fatalf("refreshed token mismatch: exp=%v want %v", claims.ExpiresAt.Time, wantExpiry)
	}
	ctx2, err := svc.Authenticate(refreshed)
	if err != nil {
		t.Fatalf("authenticate refreshed token: %v", err)
	}
	if !ctx2.Session.TokenRefreshedAt.Equal(clock.Now()) {
		t.Fatalf("token_refreshed_at=%v want %v", ctx2.Session.TokenRefreshedAt, clock.Now())
	}

	// A freshly re-signed token has a full 400d lifetime: no immediate refresh.
	if _, refresh, err := svc.RefreshIfNeeded(ctx2); err != nil || refresh {
		t.Fatalf("refresh immediate after re-sign: refresh=%v err=%v", refresh, err)
	}
	// Advance into the new token's 30-day window (and >24h since refresh).
	clock.Advance(TrustedTokenTTL - TrustedRefreshWindow + time.Hour)
	again, refresh, err := svc.RefreshIfNeeded(ctx2)
	if err != nil || !refresh || again == "" {
		t.Fatalf("second refresh after window passed: refresh=%v err=%v", refresh, err)
	}
	againClaims, err := ParseSessionToken(again, []byte(sessionTestSecret), clock.Now())
	if err != nil {
		t.Fatal(err)
	}
	if !againClaims.ExpiresAt.Time.Equal(clock.Now().Add(TrustedTokenTTL)) {
		t.Fatalf("second refresh exp=%v", againClaims.ExpiresAt.Time)
	}

	// Non-trusted sessions are never refreshed.
	standardToken, _, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	standardCtx, err := svc.Authenticate(standardToken)
	if err != nil {
		t.Fatal(err)
	}
	if token, refresh, err := svc.RefreshIfNeeded(standardCtx); err != nil || refresh || token != "" {
		t.Fatalf("standard refresh: token=%q refresh=%v err=%v", token, refresh, err)
	}
}

func TestValidateSessionIDChecksRevocationExpiryAndVersion(t *testing.T) {
	db, user, clock, svc := newSessionTestFixture(t)

	_, sess, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	if !svc.ValidateSessionID(sess.ID, user.ID, user.SessionVersion) {
		t.Fatal("valid session rejected")
	}
	if svc.ValidateSessionID("", user.ID, user.SessionVersion) {
		t.Fatal("empty session id accepted")
	}
	if svc.ValidateSessionID(sess.ID, user.ID+100, user.SessionVersion) {
		t.Fatal("wrong subject accepted")
	}
	if svc.ValidateSessionID(sess.ID, user.ID, user.SessionVersion+1) {
		t.Fatal("wrong session version accepted")
	}

	if err := svc.Revoke(user.ID, sess.ID, "user_revoked"); err != nil {
		t.Fatal(err)
	}
	if svc.ValidateSessionID(sess.ID, user.ID, user.SessionVersion) {
		t.Fatal("revoked session accepted")
	}

	// Expired standard session.
	_, expired, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	clock.Advance(StandardTTL)
	if svc.ValidateSessionID(expired.ID, user.ID, user.SessionVersion) {
		t.Fatal("expired session accepted")
	}

	// Trusted session remains valid.
	_, trusted, err := svc.Issue(user, SessionCreateOptions{Kind: models.SessionKindTrusted, LoginMethod: "password_2fa"})
	if err != nil {
		t.Fatal(err)
	}
	clock.Advance(100 * 24 * time.Hour)
	if !svc.ValidateSessionID(trusted.ID, user.ID, user.SessionVersion) {
		t.Fatal("trusted session rejected")
	}

	// Disabled subject.
	if err := db.Model(&models.User{}).Where("id = ?", user.ID).UpdateColumn("enabled", false).Error; err != nil {
		t.Fatal(err)
	}
	if svc.ValidateSessionID(trusted.ID, user.ID, user.SessionVersion) {
		t.Fatal("disabled subject accepted")
	}
	if err := db.Model(&models.User{}).Where("id = ?", user.ID).UpdateColumn("enabled", true).Error; err != nil {
		t.Fatal(err)
	}

	// AuthState must be initialized.
	if err := db.Model(&models.AuthState{}).Where("key = ?", models.SystemAuthStateKey).UpdateColumn("state", models.AuthStateUninitialized).Error; err != nil {
		t.Fatal(err)
	}
	if svc.ValidateSessionID(trusted.ID, user.ID, user.SessionVersion) {
		t.Fatal("uninitialized auth state accepted")
	}
	if err := db.Model(&models.AuthState{}).Where("key = ?", models.SystemAuthStateKey).UpdateColumn("state", models.AuthStateInitialized).Error; err != nil {
		t.Fatal(err)
	}
	if !svc.ValidateSessionID(trusted.ID, user.ID, user.SessionVersion) {
		t.Fatal("session rejected after restoring auth state")
	}

	// Retired subject.
	retiredAt := clock.Now()
	if err := db.Model(&models.User{}).Where("id = ?", user.ID).UpdateColumn("retired_at", retiredAt).Error; err != nil {
		t.Fatal(err)
	}
	if svc.ValidateSessionID(trusted.ID, user.ID, user.SessionVersion) {
		t.Fatal("retired subject accepted")
	}
}

func TestPruneDeletesOnlyOldExpiredAndRevokedSessions(t *testing.T) {
	db, user, _, svc := newSessionTestFixture(t)

	base := sessionTestEpoch
	row := func(id string, expiresAt, revokedAt *time.Time) models.AuthSession {
		return models.AuthSession{
			ID: id, UserID: user.ID, Kind: models.SessionKindStandard, LoginMethod: "password",
			ExpiresAt: expiresAt, RevokedAt: revokedAt, CreatedAt: base, LastSeenAt: base, TokenRefreshedAt: base,
		}
	}
	oldExpired := base.Add(-8 * 24 * time.Hour)
	freshExpired := base.Add(-7*24*time.Hour + time.Hour)
	oldRevoked := base.Add(-31 * 24 * time.Hour)
	freshRevoked := base.Add(-29 * 24 * time.Hour)
	rows := []models.AuthSession{
		row("prune-old-expired", &oldExpired, nil),
		row("prune-fresh-expired", &freshExpired, nil),
		row("prune-old-revoked", nil, &oldRevoked),
		row("prune-fresh-revoked", nil, &freshRevoked),
		row("prune-trusted", nil, nil),
	}
	for i := range rows {
		if err := db.Create(&rows[i]).Error; err != nil {
			t.Fatal(err)
		}
	}

	if err := svc.Prune(base); err != nil {
		t.Fatalf("prune: %v", err)
	}
	var remaining []string
	if err := db.Model(&models.AuthSession{}).Where("user_id = ?", user.ID).Pluck("id", &remaining).Error; err != nil {
		t.Fatal(err)
	}
	present := map[string]bool{}
	for _, id := range remaining {
		present[id] = true
	}
	if present["prune-old-expired"] || present["prune-old-revoked"] {
		t.Fatalf("old rows not pruned: %v", remaining)
	}
	for _, keep := range []string{"prune-fresh-expired", "prune-fresh-revoked", "prune-trusted"} {
		if !present[keep] {
			t.Fatalf("row %s should be kept, remaining=%v", keep, remaining)
		}
	}
}
