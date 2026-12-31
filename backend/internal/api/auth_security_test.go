package api

import (
	"bytes"
	"crypto/sha256"
	"crypto/tls"
	"encoding/base32"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"sync"
	"testing"
	"time"

	"ehome/backend/internal/audit"
	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"github.com/gin-gonic/gin"
	"golang.org/x/crypto/bcrypt"
	"gorm.io/gorm"
)

const (
	authSecPassword      = "old-password-123"
	authSecWrongPassword = "wrong-password-123"
)

type authSecEnv struct {
	t    *testing.T
	db   *gorm.DB
	user models.User
	r    *gin.Engine
}

func newAuthSecEnv(t *testing.T) *authSecEnv {
	t.Helper()
	db := testutil.OpenTestDB(t)
	now := time.Now().UTC()
	if err := db.Create(&models.AuthState{Key: models.SystemAuthStateKey, State: models.AuthStateInitialized, SecurityVersion: 1, InitializedAt: &now}).Error; err != nil {
		t.Fatalf("create auth state: %v", err)
	}
	hash, err := bcrypt.GenerateFromPassword([]byte(authSecPassword), bcrypt.MinCost)
	if err != nil {
		t.Fatalf("hash password: %v", err)
	}
	subjectKey := models.SystemAdminSubjectKey
	user := models.User{Username: "admin", Email: "admin@example.test", PasswordHash: string(hash), Role: "admin", Enabled: true, SubjectKey: &subjectKey, SessionVersion: 1, InitializedAt: &now}
	if err := db.Create(&user).Error; err != nil {
		t.Fatalf("create user: %v", err)
	}
	gin.SetMode(gin.TestMode)
	r := gin.New()
	if err := ConfigureTrustedProxies(r, ""); err != nil {
		t.Fatalf("reset trusted proxies: %v", err)
	}
	t.Cleanup(func() {
		_ = ConfigureTrustedProxies(gin.New(), "")
	})
	r.Use(SecurityHeadersMiddleware())
	r.Use(BodyLimitMiddleware(DefaultBodyLimit, defaultBodyLimitSkip))
	r.Use(CSRFMiddleware())
	r.GET("/health", func(c *gin.Context) { c.JSON(http.StatusOK, gin.H{"status": "ok"}) })
	r.GET("/metrics", metricsAuthMiddleware(), func(c *gin.Context) { c.String(http.StatusOK, "metrics-ok") })
	registerAuthRoutesWithLimiter(r, db, authservice.NewLoginLimiter(5, 15*time.Minute))
	v1 := r.Group("/api/v1")
	v1.Use(JWTAuthWithDB(db))
	registerAccountRoutesWithLimiter(v1, db, authservice.NewLoginLimiter(5, 15*time.Minute))
	return &authSecEnv{t: t, db: db, user: user, r: r}
}

func (e *authSecEnv) do(method, path string, body interface{}, mutate func(*http.Request)) *httptest.ResponseRecorder {
	e.t.Helper()
	var reader io.Reader
	if body != nil {
		payload, err := json.Marshal(body)
		if err != nil {
			e.t.Fatalf("marshal request body: %v", err)
		}
		reader = bytes.NewReader(payload)
	}
	req := httptest.NewRequest(method, path, reader)
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if mutate != nil {
		mutate(req)
	}
	w := httptest.NewRecorder()
	e.r.ServeHTTP(w, req)
	return w
}

func authSecBearer(token string) func(*http.Request) {
	return func(req *http.Request) { req.Header.Set("Authorization", "Bearer "+token) }
}

func authSecCookie(token string) func(*http.Request) {
	return func(req *http.Request) { req.AddCookie(&http.Cookie{Name: SessionCookieName, Value: token}) }
}

func authSecHeaders(headers map[string]string) func(*http.Request) {
	return func(req *http.Request) {
		for k, v := range headers {
			req.Header.Set(k, v)
		}
	}
}

func authSecChain(muts ...func(*http.Request)) func(*http.Request) {
	return func(req *http.Request) {
		for _, m := range muts {
			if m != nil {
				m(req)
			}
		}
	}
}

func authSecBoolPtr(v bool) *bool { return &v }

type authSecEnvelope struct {
	Code      int             `json:"code"`
	Data      json.RawMessage `json:"data"`
	Message   string          `json:"message"`
	ErrorCode string          `json:"error_code"`
}

func authSecDecode(t *testing.T, w *httptest.ResponseRecorder) authSecEnvelope {
	t.Helper()
	var env authSecEnvelope
	if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
		t.Fatalf("decode response envelope (status=%d): %v", w.Code, err)
	}
	return env
}

func authSecSummary(w *httptest.ResponseRecorder) string {
	var env struct {
		ErrorCode string `json:"error_code"`
		Message   string `json:"message"`
	}
	_ = json.Unmarshal(w.Body.Bytes(), &env)
	return fmt.Sprintf("status=%d error_code=%q message=%q", w.Code, env.ErrorCode, env.Message)
}

func authSecExpectStatus(t *testing.T, w *httptest.ResponseRecorder, want int, label string) authSecEnvelope {
	t.Helper()
	if w.Code != want {
		t.Fatalf("%s: %s want status %d", label, authSecSummary(w), want)
	}
	return authSecDecode(t, w)
}

func authSecExpectErrorCode(t *testing.T, w *httptest.ResponseRecorder, wantStatus int, wantCode, label string) {
	t.Helper()
	env := authSecExpectStatus(t, w, wantStatus, label)
	if env.ErrorCode != wantCode {
		t.Fatalf("%s: error_code=%q want %q (%s)", label, env.ErrorCode, wantCode, authSecSummary(w))
	}
}

func authSecUnmarshalData(t *testing.T, data json.RawMessage, target interface{}) {
	t.Helper()
	if len(data) == 0 || string(data) == "null" {
		t.Fatal("response data is empty")
	}
	if err := json.Unmarshal(data, target); err != nil {
		t.Fatalf("decode response data: %v", err)
	}
}

type authSecLoginData struct {
	Token string `json:"token"`
	User  *struct {
		ID       uint   `json:"id"`
		Username string `json:"username"`
	} `json:"user"`
	MfaRequired bool   `json:"mfa_required"`
	MfaToken    string `json:"mfa_token"`
	ExpiresIn   int    `json:"expires_in"`
	Session     *struct {
		Kind      string     `json:"kind"`
		Trusted   bool       `json:"trusted"`
		ExpiresAt *time.Time `json:"expires_at"`
	} `json:"session"`
}

type authSecSessionItem struct {
	ID          string     `json:"id"`
	Current     bool       `json:"current"`
	Kind        string     `json:"kind"`
	Trusted     bool       `json:"trusted"`
	LoginMethod string     `json:"login_method"`
	IP          string     `json:"ip"`
	UserAgent   string     `json:"user_agent"`
	CreatedAt   time.Time  `json:"created_at"`
	LastSeenAt  time.Time  `json:"last_seen_at"`
	ExpiresAt   *time.Time `json:"expires_at"`
}

type authSecMFAStatus struct {
	Enabled                bool       `json:"enabled"`
	ConfirmedAt            *time.Time `json:"confirmed_at"`
	RecoveryCodesRemaining int        `json:"recovery_codes_remaining"`
}

type authSecMFASetupData struct {
	Secret     string    `json:"secret"`
	OtpauthURI string    `json:"otpauth_uri"`
	ExpiresAt  time.Time `json:"expires_at"`
}

func authSecFindCookie(w *httptest.ResponseRecorder, name string) *http.Cookie {
	for _, c := range w.Result().Cookies() {
		if c.Name == name {
			return c
		}
	}
	return nil
}

func authSecSessionID(t *testing.T, token string) string {
	t.Helper()
	claims, err := authservice.ParseSessionToken(token, jwtSecret, time.Now())
	if err != nil {
		t.Fatalf("parse issued token: %v", err)
	}
	return claims.SessionID
}

func authSecSHA256Hex(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}

func authSecDecodeSecret(t *testing.T, secret string) []byte {
	t.Helper()
	raw, err := base32.StdEncoding.WithPadding(base32.NoPadding).DecodeString(strings.TrimRight(strings.ToUpper(strings.TrimSpace(secret)), "="))
	if err != nil {
		t.Fatalf("decode totp secret: %v", err)
	}
	return raw
}

func authSecTotpCodeAt(t *testing.T, secret string, at time.Time) string {
	t.Helper()
	_, code := authservice.TotpCode(authSecDecodeSecret(t, secret), at)
	return code
}

func authSecWrongCodeAt(t *testing.T, secret string, at time.Time) string {
	t.Helper()
	raw := authSecDecodeSecret(t, secret)
	taken := map[string]bool{}
	for _, offset := range []int{-2, -1, 0, 1, 2} {
		_, c := authservice.TotpCode(raw, at.Add(time.Duration(offset)*authservice.TotpPeriod))
		taken[c] = true
	}
	for i := 0; i < 100000; i++ {
		candidate := fmt.Sprintf("%06d", i)
		if !taken[candidate] {
			return candidate
		}
	}
	t.Fatal("unable to synthesize wrong code")
	return ""
}

func (e *authSecEnv) resetTOTPStep() {
	e.t.Helper()
	if err := e.db.Model(&models.MfaCredential{}).Where("user_id = ?", e.user.ID).UpdateColumn("last_used_step", 0).Error; err != nil {
		e.t.Fatalf("reset totp step: %v", err)
	}
}

func (e *authSecEnv) login(username, password string, keepLogin *bool) *httptest.ResponseRecorder {
	body := map[string]interface{}{"username": username, "password": password}
	if keepLogin != nil {
		body["keepLogin"] = *keepLogin
	}
	return e.do(http.MethodPost, "/api/v1/auth/login", body, nil)
}

func (e *authSecEnv) mustLoginToken(username, password string, keepLogin bool) string {
	e.t.Helper()
	w := e.login(username, password, &keepLogin)
	env := authSecExpectStatus(e.t, w, http.StatusOK, "login")
	var data authSecLoginData
	authSecUnmarshalData(e.t, env.Data, &data)
	if data.Token == "" {
		e.t.Fatal("login response missing token")
	}
	return data.Token
}

func (e *authSecEnv) requestMFAToken(keepLogin bool) string {
	e.t.Helper()
	w := e.login("admin", authSecPassword, &keepLogin)
	env := authSecExpectStatus(e.t, w, http.StatusOK, "password login with 2fa enabled")
	var data authSecLoginData
	authSecUnmarshalData(e.t, env.Data, &data)
	if !data.MfaRequired || data.MfaToken == "" {
		e.t.Fatal("expected mfa_required challenge")
	}
	if data.Token != "" || data.User != nil || data.Session != nil {
		e.t.Fatal("2fa challenge response must not leak session/user/token")
	}
	return data.MfaToken
}

func (e *authSecEnv) auditEvents(eventName string) []models.SecurityAuditEvent {
	e.t.Helper()
	var events []models.SecurityAuditEvent
	if err := e.db.Where("event_name = ?", eventName).Order("id ASC").Find(&events).Error; err != nil {
		e.t.Fatalf("query audit events %s: %v", eventName, err)
	}
	return events
}

func (e *authSecEnv) auditCount(eventName, result string) int64 {
	e.t.Helper()
	var count int64
	if err := e.db.Model(&models.SecurityAuditEvent{}).Where("event_name = ? AND result = ?", eventName, result).Count(&count).Error; err != nil {
		e.t.Fatalf("count audit events %s: %v", eventName, err)
	}
	return count
}

func authSecMetadata(t *testing.T, ev models.SecurityAuditEvent) map[string]interface{} {
	t.Helper()
	if ev.Metadata == "" {
		return map[string]interface{}{}
	}
	var meta map[string]interface{}
	if err := json.Unmarshal([]byte(ev.Metadata), &meta); err != nil {
		t.Fatalf("decode audit metadata for %s: %v", ev.EventName, err)
	}
	return meta
}

func authSecAssertMetadataSafe(t *testing.T, ev models.SecurityAuditEvent, forbiddenValues ...string) {
	t.Helper()
	for key := range authSecMetadata(t, ev) {
		lower := strings.ToLower(key)
		for _, sensitive := range []string{"password", "token", "authorization", "secret"} {
			if strings.Contains(lower, sensitive) {
				t.Fatalf("audit %s metadata has sensitive key %q", ev.EventName, key)
			}
		}
	}
	for _, value := range forbiddenValues {
		if value != "" && strings.Contains(ev.Metadata, value) {
			t.Fatalf("audit %s metadata leaked a sensitive value", ev.EventName)
		}
	}
}

const authSecRecoveryAlphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"

func authSecValidRecoveryCode(code string) bool {
	if len(code) != 11 || code[5] != '-' {
		return false
	}
	for i := 0; i < len(code); i++ {
		if i == 5 {
			continue
		}
		if !strings.ContainsRune(authSecRecoveryAlphabet, rune(code[i])) {
			return false
		}
	}
	return true
}

type authSecEnabledMFA struct {
	token         string
	secret        string
	recoveryCodes []string
}

func (e *authSecEnv) enable2FAForTest(keepLogin bool) authSecEnabledMFA {
	e.t.Helper()
	token := e.mustLoginToken("admin", authSecPassword, keepLogin)
	w := e.do(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecPassword}, authSecBearer(token))
	env := authSecExpectStatus(e.t, w, http.StatusOK, "2fa setup")
	var setup authSecMFASetupData
	authSecUnmarshalData(e.t, env.Data, &setup)
	w = e.do(http.MethodPost, "/api/v1/account/2fa/enable", map[string]string{"code": authSecTotpCodeAt(e.t, setup.Secret, time.Now())}, authSecBearer(token))
	env = authSecExpectStatus(e.t, w, http.StatusOK, "2fa enable")
	var enabled struct {
		RecoveryCodes []string `json:"recovery_codes"`
	}
	authSecUnmarshalData(e.t, env.Data, &enabled)
	return authSecEnabledMFA{token: token, secret: setup.Secret, recoveryCodes: enabled.RecoveryCodes}
}

func authSecGetMFAStatus(t *testing.T, e *authSecEnv, token string) authSecMFAStatus {
	t.Helper()
	w := e.do(http.MethodGet, "/api/v1/account/2fa", nil, authSecBearer(token))
	env := authSecExpectStatus(t, w, http.StatusOK, "2fa status")
	var status authSecMFAStatus
	authSecUnmarshalData(t, env.Data, &status)
	return status
}

func TestAuthSecLoginCookiesAndAudit(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")
	e := newAuthSecEnv(t)

	w := e.login("admin", authSecPassword, authSecBoolPtr(false))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("login Cache-Control=%q want no-store", got)
	}
	env := authSecExpectStatus(t, w, http.StatusOK, "standard login")
	var data authSecLoginData
	authSecUnmarshalData(t, env.Data, &data)
	if data.Token == "" || data.MfaRequired || data.MfaToken != "" {
		t.Fatal("standard login payload mismatch")
	}
	if data.User == nil || data.User.ID != e.user.ID || data.User.Username != "admin" {
		t.Fatal("standard login user mismatch")
	}
	if data.Session == nil || data.Session.Kind != models.SessionKindStandard || data.Session.Trusted || data.Session.ExpiresAt == nil {
		t.Fatal("standard login session mismatch")
	}
	if delta := time.Until(*data.Session.ExpiresAt); delta < 23*time.Hour || delta > 25*time.Hour {
		t.Fatalf("standard session expires_at delta=%v want ~24h", delta)
	}
	cookie := authSecFindCookie(w, SessionCookieName)
	if cookie == nil {
		t.Fatal("missing session cookie")
	}
	if !cookie.HttpOnly || cookie.SameSite != http.SameSiteLaxMode || cookie.Path != "/" {
		t.Fatal("session cookie flags mismatch")
	}
	if cookie.MaxAge != 0 || !cookie.Expires.IsZero() {
		t.Fatalf("standard cookie must not set Max-Age/Expires (maxage=%d expires_zero=%v)", cookie.MaxAge, cookie.Expires.IsZero())
	}
	if cookie.Secure {
		t.Fatal("plain HTTP login must not set Secure cookie")
	}
	if cookie.Value != data.Token {
		t.Fatal("cookie value does not match token")
	}

	sid := authSecSessionID(t, data.Token)
	events := e.auditEvents("auth.login.succeeded")
	if len(events) != 1 {
		t.Fatalf("auth.login.succeeded events=%d want 1", len(events))
	}
	ev := events[0]
	if ev.Result != "success" || ev.ActorType != "admin" || ev.ActorUserID == nil || *ev.ActorUserID != e.user.ID || ev.ActorSnapshot != "admin" || ev.SourceIP != "192.0.2.1" || ev.TargetType != "account" || ev.TargetID != fmt.Sprint(e.user.ID) {
		t.Fatalf("unexpected login audit row: result=%q actor=%q snapshot=%q source=%q", ev.Result, ev.ActorType, ev.ActorSnapshot, ev.SourceIP)
	}
	meta := authSecMetadata(t, ev)
	if meta["method"] != "password" || meta["trusted"] != false || meta["keep_login"] != false || meta["session_id"] != sid {
		t.Fatalf("unexpected login audit metadata: %v", meta)
	}
	authSecAssertMetadataSafe(t, ev, data.Token, authSecPassword)

	// keepLogin=true -> keep_login cookie with 30d Max-Age.
	wKeep := e.login("admin", authSecPassword, authSecBoolPtr(true))
	envKeep := authSecExpectStatus(t, wKeep, http.StatusOK, "keep_login login")
	var keepData authSecLoginData
	authSecUnmarshalData(t, envKeep.Data, &keepData)
	if keepData.Session == nil || keepData.Session.Kind != models.SessionKindKeepLogin || keepData.Session.Trusted || keepData.Session.ExpiresAt == nil {
		t.Fatal("keep_login session mismatch")
	}
	keepCookie := authSecFindCookie(wKeep, SessionCookieName)
	if keepCookie == nil {
		t.Fatal("missing keep_login cookie")
	}
	wantKeepMaxAge := int(authservice.KeepLoginTTL / time.Second)
	if keepCookie.MaxAge != wantKeepMaxAge || keepCookie.Expires.IsZero() {
		t.Fatalf("keep_login cookie maxage=%d want %d", keepCookie.MaxAge, wantKeepMaxAge)
	}
	if delta := time.Until(keepCookie.Expires); delta < 29*24*time.Hour || delta > 31*24*time.Hour {
		t.Fatalf("keep_login cookie expires delta=%v want ~30d", delta)
	}
	sessions := e.auditEvents("auth.login.succeeded")
	lastMeta := authSecMetadata(t, sessions[len(sessions)-1])
	if lastMeta["keep_login"] != true || lastMeta["method"] != "password" {
		t.Fatalf("keep_login audit metadata=%v", lastMeta)
	}

	// Deprecated rememberMe alias still drives keep_login.
	wRemember := e.do(http.MethodPost, "/api/v1/auth/login", map[string]interface{}{"username": "admin", "password": authSecPassword, "rememberMe": true}, nil)
	envRemember := authSecExpectStatus(t, wRemember, http.StatusOK, "rememberMe login")
	var rememberData authSecLoginData
	authSecUnmarshalData(t, envRemember.Data, &rememberData)
	if rememberData.Session == nil || rememberData.Session.Kind != models.SessionKindKeepLogin {
		t.Fatal("rememberMe alias should create keep_login session")
	}

	// keepLogin takes precedence over rememberMe when both are given.
	wPrecedence := e.do(http.MethodPost, "/api/v1/auth/login", map[string]interface{}{"username": "admin", "password": authSecPassword, "keepLogin": false, "rememberMe": true}, nil)
	envPrecedence := authSecExpectStatus(t, wPrecedence, http.StatusOK, "keepLogin precedence")
	var precedenceData authSecLoginData
	authSecUnmarshalData(t, envPrecedence.Data, &precedenceData)
	if precedenceData.Session == nil || precedenceData.Session.Kind != models.SessionKindStandard {
		t.Fatal("keepLogin=false must override rememberMe=true")
	}

	// Failed login returns 401, still no-store, and writes an audit failure without the password.
	wBad := e.login("admin", authSecWrongPassword, nil)
	if got := wBad.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("failed login Cache-Control=%q want no-store", got)
	}
	authSecExpectStatus(t, wBad, http.StatusUnauthorized, "bad password")
	failed := e.auditEvents("auth.login.failed")
	if len(failed) != 1 {
		t.Fatalf("auth.login.failed events=%d want 1", len(failed))
	}
	fEv := failed[0]
	if fEv.Result != "failure" || fEv.ActorType != "anonymous" || fEv.ActorSnapshot != "admin" || fEv.SourceIP != "192.0.2.1" {
		t.Fatalf("unexpected failed-login audit row: result=%q actor=%q snapshot=%q source=%q", fEv.Result, fEv.ActorType, fEv.ActorSnapshot, fEv.SourceIP)
	}
	fMeta := authSecMetadata(t, fEv)
	if fMeta["reason"] != "bad_credentials" || fMeta["username"] != "admin" {
		t.Fatalf("unexpected failed-login metadata: %v", fMeta)
	}
	authSecAssertMetadataSafe(t, fEv, authSecWrongPassword)
}

func TestAuthSecLogoutOnlyCurrentAndLogoutAll(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")
	e := newAuthSecEnv(t)
	tokenA := e.mustLoginToken("admin", authSecPassword, false)
	tokenB := e.mustLoginToken("admin", authSecPassword, false)
	tokenC := e.mustLoginToken("admin", authSecPassword, true)
	sidA := authSecSessionID(t, tokenA)

	// logout revokes only the presented session.
	w := e.do(http.MethodPost, "/api/v1/auth/logout", nil, authSecBearer(tokenA))
	env := authSecExpectStatus(t, w, http.StatusOK, "logout")
	var logoutData struct {
		OK bool `json:"ok"`
	}
	authSecUnmarshalData(t, env.Data, &logoutData)
	if !logoutData.OK {
		t.Fatal("logout did not return ok")
	}
	clear := authSecFindCookie(w, SessionCookieName)
	if clear == nil || clear.Value != "" || clear.MaxAge >= 0 {
		t.Fatal("logout must clear session cookie")
	}
	logoutEvents := e.auditEvents("auth.logout")
	if len(logoutEvents) != 1 {
		t.Fatalf("auth.logout events=%d want 1", len(logoutEvents))
	}
	if logoutEvents[0].Result != "success" || authSecMetadata(t, logoutEvents[0])["session_id"] != sidA {
		t.Fatal("auth.logout audit mismatch")
	}
	authSecAssertMetadataSafe(t, logoutEvents[0], tokenA)

	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenA)), http.StatusUnauthorized, "logged-out token")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenB)), http.StatusOK, "other session after single logout")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenC)), http.StatusOK, "third session after single logout")
	var rowA models.AuthSession
	if err := e.db.Where("id = ?", sidA).First(&rowA).Error; err != nil {
		t.Fatal(err)
	}
	if rowA.RevokedAt == nil || rowA.RevokeReason != "logout" {
		t.Fatalf("current session not revoked with logout: revoked=%v reason=%q", rowA.RevokedAt, rowA.RevokeReason)
	}

	// logout-all revokes all sessions and bumps session_version.
	wAll := e.do(http.MethodPost, "/api/v1/account/logout-all", nil, authSecBearer(tokenB))
	envAll := authSecExpectStatus(t, wAll, http.StatusOK, "logout-all")
	var logoutAll struct {
		Reauthenticate bool `json:"reauthenticate"`
	}
	authSecUnmarshalData(t, envAll.Data, &logoutAll)
	if !logoutAll.Reauthenticate {
		t.Fatal("logout-all did not request reauthentication")
	}
	clearAll := authSecFindCookie(wAll, SessionCookieName)
	if clearAll == nil || clearAll.Value != "" || clearAll.MaxAge >= 0 {
		t.Fatal("logout-all must clear session cookie")
	}
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenB)), http.StatusUnauthorized, "logout-all token B")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenC)), http.StatusUnauthorized, "logout-all token C")
	var user models.User
	if err := e.db.Where("id = ?", e.user.ID).First(&user).Error; err != nil {
		t.Fatal(err)
	}
	if user.SessionVersion != e.user.SessionVersion+1 {
		t.Fatalf("session_version=%d want %d", user.SessionVersion, e.user.SessionVersion+1)
	}
	revokedEvents := e.auditEvents("auth.sessions.revoked")
	if len(revokedEvents) != 1 {
		t.Fatalf("auth.sessions.revoked events=%d want 1", len(revokedEvents))
	}
	if revokedEvents[0].Result != "success" || authSecMetadata(t, revokedEvents[0])["reason"] != "logout_all" {
		t.Fatal("auth.sessions.revoked audit mismatch")
	}
}

func TestAuthSecSessionsListDeleteAndHook(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")
	e := newAuthSecEnv(t)
	tokenA := e.mustLoginToken("admin", authSecPassword, false)
	tokenB := e.mustLoginToken("admin", authSecPassword, true)
	sidA := authSecSessionID(t, tokenA)
	sidB := authSecSessionID(t, tokenB)
	svc := NewSessionService(e.db)
	tokenC, sessC, err := svc.Issue(e.user, authservice.SessionCreateOptions{Kind: models.SessionKindTrusted, KeepLogin: true, LoginMethod: "password_2fa", IP: "10.0.0.9", UserAgent: "device-c"})
	if err != nil {
		t.Fatal(err)
	}
	var hookMu sync.Mutex
	var hookIDs []string
	SetSessionRevokedHook(func(sessionID string) {
		hookMu.Lock()
		hookIDs = append(hookIDs, sessionID)
		hookMu.Unlock()
	})
	t.Cleanup(func() { SetSessionRevokedHook(nil) })

	w := e.do(http.MethodGet, "/api/v1/account/sessions", nil, authSecBearer(tokenA))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("sessions list Cache-Control=%q want no-store", got)
	}
	env := authSecExpectStatus(t, w, http.StatusOK, "list sessions")
	body := w.Body.String()
	for _, secret := range []string{tokenA, tokenB, tokenC, `"token"`, `"secret"`} {
		if strings.Contains(body, secret) {
			t.Fatal("sessions list leaked token material")
		}
	}
	var list struct {
		Items []authSecSessionItem `json:"items"`
	}
	authSecUnmarshalData(t, env.Data, &list)
	if len(list.Items) != 3 {
		t.Fatalf("sessions listed=%d want 3", len(list.Items))
	}
	byID := map[string]authSecSessionItem{}
	currentCount := 0
	for _, item := range list.Items {
		byID[item.ID] = item
		if item.Current {
			currentCount++
		}
		if item.CreatedAt.IsZero() || item.LastSeenAt.IsZero() {
			t.Fatal("session item missing timestamps")
		}
	}
	if currentCount != 1 {
		t.Fatalf("current sessions=%d want 1", currentCount)
	}
	itemA, ok := byID[sidA]
	if !ok || !itemA.Current || itemA.Kind != models.SessionKindStandard || itemA.Trusted || itemA.LoginMethod != "password" || itemA.IP != "192.0.2.1" {
		t.Fatalf("unexpected current session item: %+v", itemA)
	}
	itemB, ok := byID[sidB]
	if !ok || itemB.Current || itemB.Kind != models.SessionKindKeepLogin || itemB.Trusted || itemB.ExpiresAt == nil {
		t.Fatalf("unexpected keep_login session item: %+v", itemB)
	}
	itemC, ok := byID[sessC.ID]
	if !ok || itemC.Current || itemC.Kind != models.SessionKindTrusted || !itemC.Trusted || itemC.ExpiresAt != nil || itemC.LoginMethod != "password_2fa" || itemC.IP != "10.0.0.9" || itemC.UserAgent != "device-c" {
		t.Fatalf("unexpected trusted session item: %+v", itemC)
	}

	// Revoke another device session; current session stays valid.
	w = e.do(http.MethodDelete, "/api/v1/account/sessions/"+sidB, nil, authSecBearer(tokenA))
	env = authSecExpectStatus(t, w, http.StatusOK, "delete other session")
	var okData struct {
		OK bool `json:"ok"`
	}
	authSecUnmarshalData(t, env.Data, &okData)
	if !okData.OK {
		t.Fatal("delete session did not return ok")
	}
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenB)), http.StatusUnauthorized, "revoked other session")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenA)), http.StatusOK, "current session after deleting other")
	revoked := e.auditEvents("auth.session.revoked")
	if len(revoked) != 1 || authSecMetadata(t, revoked[0])["session_id"] != sidB || authSecMetadata(t, revoked[0])["reason"] != "user_revoked" {
		t.Fatal("auth.session.revoked audit mismatch")
	}
	authSecAssertMetadataSafe(t, revoked[0])

	// Unknown session -> 404 SESSION_NOT_FOUND.
	w = e.do(http.MethodDelete, "/api/v1/account/sessions/unknown-session-id", nil, authSecBearer(tokenA))
	authSecExpectErrorCode(t, w, http.StatusNotFound, "SESSION_NOT_FOUND", "delete unknown session")

	// Cannot revoke a session belonging to another user.
	other := models.User{Username: "other", PasswordHash: "hash", Role: "user", Enabled: true, SessionVersion: 1}
	if err := e.db.Create(&other).Error; err != nil {
		t.Fatal(err)
	}
	_, otherSess, err := svc.Issue(other, authservice.SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	w = e.do(http.MethodDelete, "/api/v1/account/sessions/"+otherSess.ID, nil, authSecBearer(tokenA))
	authSecExpectErrorCode(t, w, http.StatusNotFound, "SESSION_NOT_FOUND", "delete foreign session")
	var otherRow models.AuthSession
	if err := e.db.Where("id = ?", otherSess.ID).First(&otherRow).Error; err != nil {
		t.Fatal(err)
	}
	if otherRow.RevokedAt != nil {
		t.Fatal("foreign session revoked")
	}

	// Deleting the current session clears the cookie and invalidates it; hook notified.
	w = e.do(http.MethodDelete, "/api/v1/account/sessions/"+sidA, nil, authSecBearer(tokenA))
	authSecExpectStatus(t, w, http.StatusOK, "delete current session")
	clear := authSecFindCookie(w, SessionCookieName)
	if clear == nil || clear.Value != "" || clear.MaxAge >= 0 {
		t.Fatal("deleting current session must clear cookie")
	}
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenA)), http.StatusUnauthorized, "current session after self delete")

	hookMu.Lock()
	captured := append([]string(nil), hookIDs...)
	hookMu.Unlock()
	hasA, hasB := false, false
	for _, id := range captured {
		if id == sidA {
			hasA = true
		}
		if id == sidB {
			hasB = true
		}
	}
	if !hasA || !hasB {
		t.Fatalf("session revoked hook missing ids: sidA=%v sidB=%v", hasA, hasB)
	}
}

func TestAuthSecTwoFactorSetupAndEnable(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)

	// All management endpoints require authentication.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account/2fa", nil, nil), http.StatusUnauthorized, "2fa status without auth")
	authSecExpectStatus(t, e.do(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecPassword}, nil), http.StatusUnauthorized, "2fa setup without auth")

	tokenA := e.mustLoginToken("admin", authSecPassword, false)
	tokenB := e.mustLoginToken("admin", authSecPassword, false)
	sidA := authSecSessionID(t, tokenA)
	sidB := authSecSessionID(t, tokenB)

	// Initial status disabled.
	w := e.do(http.MethodGet, "/api/v1/account/2fa", nil, authSecBearer(tokenA))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2fa status Cache-Control=%q want no-store", got)
	}
	env := authSecExpectStatus(t, w, http.StatusOK, "2fa status disabled")
	var status authSecMFAStatus
	authSecUnmarshalData(t, env.Data, &status)
	if status.Enabled || status.ConfirmedAt != nil || status.RecoveryCodesRemaining != 0 {
		t.Fatalf("unexpected initial 2fa status: %+v", status)
	}
	if strings.Contains(w.Body.String(), `"secret"`) {
		t.Fatal("2fa status leaked secret field")
	}

	// Setup requires the current password.
	w = e.do(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecWrongPassword}, authSecBearer(tokenA))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "INVALID_PASSWORD", "2fa setup wrong password")

	w = e.do(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecPassword}, authSecBearer(tokenA))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2fa setup Cache-Control=%q want no-store", got)
	}
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa setup")
	var setup authSecMFASetupData
	authSecUnmarshalData(t, env.Data, &setup)
	if len(setup.Secret) != 32 || strings.Contains(setup.Secret, "=") {
		t.Fatalf("setup secret length=%d", len(setup.Secret))
	}
	if !strings.HasPrefix(setup.OtpauthURI, "otpauth://totp/EHomeSystem:admin?") || !strings.Contains(setup.OtpauthURI, "secret="+setup.Secret) {
		t.Fatal("setup otpauth_uri mismatch")
	}
	if delta := time.Until(setup.ExpiresAt); delta < 9*time.Minute || delta > 11*time.Minute {
		t.Fatalf("setup expires_at delta=%v want ~10m", delta)
	}
	if strings.Contains(w.Body.String(), authSecPassword) {
		t.Fatal("setup response leaked password")
	}
	started := e.auditEvents("auth.mfa.setup_started")
	if len(started) != 1 || started[0].Result != "success" {
		t.Fatalf("auth.mfa.setup_started events=%d", len(started))
	}
	authSecAssertMetadataSafe(t, started[0], authSecPassword, setup.Secret)

	var cred models.MfaCredential
	if err := e.db.Where("user_id = ?", e.user.ID).First(&cred).Error; err != nil {
		t.Fatal(err)
	}
	if cred.ConfirmedAt != nil || cred.SetupExpiresAt == nil || !strings.HasPrefix(cred.SecretCiphertext, "v1.") || strings.Contains(cred.SecretCiphertext, setup.Secret) {
		t.Fatal("pending credential state/encryption mismatch")
	}

	// Enable rejects wrong code.
	w = e.do(http.MethodPost, "/api/v1/account/2fa/enable", map[string]string{"code": authSecWrongCodeAt(t, setup.Secret, time.Now())}, authSecBearer(tokenA))
	authSecExpectErrorCode(t, w, http.StatusUnprocessableEntity, "MFA_INVALID_CODE", "2fa enable wrong code")
	authSecExpectStatus(t, e.do(http.MethodPost, "/api/v1/account/2fa/enable", map[string]string{}, authSecBearer(tokenA)), http.StatusBadRequest, "2fa enable missing code")

	// Enable with valid TOTP.
	w = e.do(http.MethodPost, "/api/v1/account/2fa/enable", map[string]string{"code": authSecTotpCodeAt(t, setup.Secret, time.Now())}, authSecBearer(tokenA))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2fa enable Cache-Control=%q want no-store", got)
	}
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa enable")
	var enabled struct {
		RecoveryCodes []string `json:"recovery_codes"`
	}
	authSecUnmarshalData(t, env.Data, &enabled)
	if len(enabled.RecoveryCodes) != 10 {
		t.Fatalf("recovery codes=%d want 10", len(enabled.RecoveryCodes))
	}
	seenCodes := map[string]bool{}
	for _, code := range enabled.RecoveryCodes {
		if !authSecValidRecoveryCode(code) {
			t.Fatalf("invalid recovery code format (len=%d)", len(code))
		}
		if seenCodes[code] {
			t.Fatal("duplicate recovery code")
		}
		seenCodes[code] = true
	}
	trustedCookie := authSecFindCookie(w, SessionCookieName)
	if trustedCookie == nil || trustedCookie.Value == "" || trustedCookie.MaxAge != int(authservice.TrustedTokenTTL/time.Second) {
		t.Fatalf("enable must set trusted cookie with 400d Max-Age (found=%v)", trustedCookie != nil)
	}
	if !trustedCookie.HttpOnly || trustedCookie.SameSite != http.SameSiteLaxMode {
		t.Fatal("trusted cookie flags mismatch")
	}
	if trustedCookie.Value == tokenA {
		t.Fatal("enable must re-sign the session token")
	}
	enabledEvents := e.auditEvents("auth.mfa.enabled")
	if len(enabledEvents) != 1 || enabledEvents[0].Result != "success" {
		t.Fatalf("auth.mfa.enabled events=%d", len(enabledEvents))
	}

	// Status now enabled and does not leak secret/recovery codes.
	w = e.do(http.MethodGet, "/api/v1/account/2fa", nil, authSecBearer(tokenA))
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa status enabled")
	authSecUnmarshalData(t, env.Data, &status)
	if !status.Enabled || status.ConfirmedAt == nil || status.RecoveryCodesRemaining != 10 {
		t.Fatalf("unexpected enabled status: %+v", status)
	}
	statusBody := w.Body.String()
	if strings.Contains(statusBody, setup.Secret) || strings.Contains(statusBody, enabled.RecoveryCodes[0]) || strings.Contains(statusBody, `"secret"`) {
		t.Fatal("enabled status leaked 2fa material")
	}

	// Other sessions are revoked; current session promoted to trusted with expires_at NULL.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(tokenB)), http.StatusUnauthorized, "other session after enabling 2fa")
	var otherRow models.AuthSession
	if err := e.db.Where("id = ?", sidB).First(&otherRow).Error; err != nil {
		t.Fatal(err)
	}
	if otherRow.RevokedAt == nil || otherRow.RevokeReason != "2fa_enabled" {
		t.Fatalf("other session revoke mismatch: revoked=%v reason=%q", otherRow.RevokedAt, otherRow.RevokeReason)
	}
	var currentRow models.AuthSession
	if err := e.db.Where("id = ?", sidA).First(&currentRow).Error; err != nil {
		t.Fatal(err)
	}
	if currentRow.Kind != models.SessionKindTrusted || currentRow.ExpiresAt != nil || currentRow.RevokedAt != nil {
		t.Fatalf("current session promotion mismatch: kind=%q expires=%v", currentRow.Kind, currentRow.ExpiresAt)
	}
	wSessions := e.do(http.MethodGet, "/api/v1/account/sessions", nil, authSecBearer(tokenA))
	envSessions := authSecExpectStatus(t, wSessions, http.StatusOK, "sessions after enabling 2fa")
	var sessions struct {
		Items []authSecSessionItem `json:"items"`
	}
	authSecUnmarshalData(t, envSessions.Data, &sessions)
	if len(sessions.Items) != 1 || sessions.Items[0].ID != sidA || !sessions.Items[0].Current || sessions.Items[0].Kind != models.SessionKindTrusted || !sessions.Items[0].Trusted || sessions.Items[0].ExpiresAt != nil {
		t.Fatalf("unexpected sessions after enabling 2fa: %+v", sessions.Items)
	}

	// Already-enabled setup/enable are rejected with 409.
	w = e.do(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecPassword}, authSecBearer(tokenA))
	authSecExpectErrorCode(t, w, http.StatusConflict, "MFA_ALREADY_ENABLED", "2fa setup already enabled")
	w = e.do(http.MethodPost, "/api/v1/account/2fa/enable", map[string]string{"code": "123456"}, authSecBearer(tokenA))
	authSecExpectErrorCode(t, w, http.StatusConflict, "MFA_ALREADY_ENABLED", "2fa enable already enabled")
}

func TestAuthSecTwoFactorLoginTotpReplayAndRecovery(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)
	enabled := e.enable2FAForTest(true)

	// Password login now returns only an opaque challenge.
	w := e.login("admin", authSecPassword, authSecBoolPtr(true))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2fa challenge Cache-Control=%q want no-store", got)
	}
	env := authSecExpectStatus(t, w, http.StatusOK, "password login with 2fa")
	var challenge authSecLoginData
	authSecUnmarshalData(t, env.Data, &challenge)
	if !challenge.MfaRequired || challenge.MfaToken == "" || challenge.ExpiresIn <= 0 || challenge.ExpiresIn > 300 {
		t.Fatalf("unexpected 2fa challenge payload: mfa_required=%v expires_in=%d", challenge.MfaRequired, challenge.ExpiresIn)
	}
	if challenge.Token != "" || challenge.User != nil || challenge.Session != nil {
		t.Fatal("2fa challenge leaked session/user/token")
	}
	if len(w.Result().Cookies()) != 0 {
		t.Fatal("2fa challenge must not set session cookie")
	}
	body := w.Body.String()
	if strings.Contains(body, `"session"`) || strings.Contains(body, `"user"`) || strings.Contains(body, `"token":`) {
		t.Fatal("2fa challenge response contains session/user/token keys")
	}
	var ch models.MfaChallenge
	if err := e.db.Where("token_hash = ?", authSecSHA256Hex(challenge.MfaToken)).First(&ch).Error; err != nil {
		t.Fatalf("challenge row missing: %v", err)
	}
	if ch.TokenHash != authSecSHA256Hex(challenge.MfaToken) || ch.TokenHash == challenge.MfaToken || ch.Purpose != models.MfaPurposeLogin || !ch.KeepLoginPref || ch.ConsumedAt != nil {
		t.Fatal("unexpected stored challenge row")
	}

	// Wrong code -> 401 MFA_INVALID_CODE + verify_failed audit; failed_attempts persisted.
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": challenge.MfaToken, "code": authSecWrongCodeAt(t, enabled.secret, time.Now())}, nil)
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "MFA_INVALID_CODE", "2fa wrong code")
	verifyFailed := e.auditEvents("auth.mfa.verify_failed")
	if len(verifyFailed) != 1 || verifyFailed[0].Result != "failure" || authSecMetadata(t, verifyFailed[0])["reason"] != "invalid_code" {
		t.Fatalf("verify_failed audit mismatch: count=%d", len(verifyFailed))
	}
	authSecAssertMetadataSafe(t, verifyFailed[0], challenge.MfaToken, enabled.secret)
	if err := e.db.Where("token_hash = ?", authSecSHA256Hex(challenge.MfaToken)).First(&ch).Error; err != nil {
		t.Fatal(err)
	}
	if ch.FailedAttempts != 1 || ch.ConsumedAt != nil {
		t.Fatalf("failed attempt not persisted: failed=%d consumed=%v", ch.FailedAttempts, ch.ConsumedAt)
	}

	// Valid TOTP (fresh step) -> trusted session + 400d cookie.
	e.resetTOTPStep()
	code := authSecTotpCodeAt(t, enabled.secret, time.Now())
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": challenge.MfaToken, "code": code}, nil)
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa totp login")
	var login authSecLoginData
	authSecUnmarshalData(t, env.Data, &login)
	if login.Token == "" || login.User == nil || login.User.ID != e.user.ID || login.Session == nil {
		t.Fatal("2fa login payload mismatch")
	}
	if login.Session.Kind != models.SessionKindTrusted || !login.Session.Trusted || login.Session.ExpiresAt != nil {
		t.Fatal("2fa login must issue trusted session without expiry")
	}
	if !strings.Contains(w.Body.String(), `"expires_at":null`) {
		t.Fatal("trusted session response must serialize expires_at as null")
	}
	cookie := authSecFindCookie(w, SessionCookieName)
	if cookie == nil || cookie.Value != login.Token || cookie.MaxAge != int(authservice.TrustedTokenTTL/time.Second) || !cookie.HttpOnly {
		t.Fatalf("trusted login cookie mismatch (found=%v)", cookie != nil)
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2fa login Cache-Control=%q want no-store", got)
	}
	if err := e.db.Where("token_hash = ?", authSecSHA256Hex(challenge.MfaToken)).First(&ch).Error; err != nil {
		t.Fatal(err)
	}
	if ch.ConsumedAt == nil {
		t.Fatal("successful challenge not consumed")
	}
	var trustedRow models.AuthSession
	trustedSID := authSecSessionID(t, login.Token)
	if err := e.db.Where("id = ?", trustedSID).First(&trustedRow).Error; err != nil {
		t.Fatal(err)
	}
	if trustedRow.Kind != models.SessionKindTrusted || trustedRow.ExpiresAt != nil || trustedRow.LoginMethod != authservice.MfaMethodPassword2FA || !trustedRow.KeepLoginPref {
		t.Fatalf("trusted session row mismatch: kind=%q method=%q keep=%v", trustedRow.Kind, trustedRow.LoginMethod, trustedRow.KeepLoginPref)
	}
	if e.auditCount("auth.mfa.recovery_code_used", "success") != 0 {
		t.Fatal("recovery_code_used recorded for TOTP login")
	}
	successes := e.auditEvents("auth.login.succeeded")
	lastMeta := authSecMetadata(t, successes[len(successes)-1])
	if lastMeta["method"] != "password_2fa" || lastMeta["trusted"] != true || lastMeta["keep_login"] != true || lastMeta["session_id"] != trustedSID {
		t.Fatalf("2fa login audit metadata mismatch: %v", lastMeta)
	}
	authSecAssertMetadataSafe(t, successes[len(successes)-1], login.Token, code, enabled.secret)

	// Replaying the same TOTP in a new challenge is rejected.
	replayToken := e.requestMFAToken(true)
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": replayToken, "code": code}, nil)
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "MFA_INVALID_CODE", "2fa totp replay")
	if e.auditCount("auth.mfa.verify_failed", "failure") != 2 {
		t.Fatalf("verify_failed count after replay=%d want 2", e.auditCount("auth.mfa.verify_failed", "failure"))
	}

	// Recovery code (normalized case/separators) works once and records recovery_code_used.
	recoveryToken := e.requestMFAToken(false)
	rawRecovery := enabled.recoveryCodes[0]
	normalized := " " + strings.ToLower(strings.ReplaceAll(rawRecovery, "-", " ")) + " "
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": recoveryToken, "code": normalized}, nil)
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa recovery login")
	authSecUnmarshalData(t, env.Data, &login)
	if login.Session == nil || login.Session.Kind != models.SessionKindTrusted || !login.Session.Trusted || login.Session.ExpiresAt != nil {
		t.Fatal("recovery login must issue trusted session")
	}
	recoverySID := authSecSessionID(t, login.Token)
	if e.auditCount("auth.mfa.recovery_code_used", "success") != 1 {
		t.Fatalf("recovery_code_used count=%d want 1", e.auditCount("auth.mfa.recovery_code_used", "success"))
	}
	successes = e.auditEvents("auth.login.succeeded")
	lastMeta = authSecMetadata(t, successes[len(successes)-1])
	if lastMeta["method"] != "recovery_code" || lastMeta["trusted"] != true || lastMeta["keep_login"] != false || lastMeta["session_id"] != recoverySID {
		t.Fatalf("recovery login audit metadata mismatch: %v", lastMeta)
	}
	authSecAssertMetadataSafe(t, successes[len(successes)-1], login.Token, rawRecovery, enabled.secret)
	var recoveryRow models.AuthSession
	if err := e.db.Where("id = ?", recoverySID).First(&recoveryRow).Error; err != nil {
		t.Fatal(err)
	}
	if recoveryRow.LoginMethod != authservice.MfaMethodRecovery {
		t.Fatalf("recovery login_method=%q want recovery_code", recoveryRow.LoginMethod)
	}
	wSessions := e.do(http.MethodGet, "/api/v1/account/sessions", nil, authSecBearer(login.Token))
	envSessions := authSecExpectStatus(t, wSessions, http.StatusOK, "sessions after recovery login")
	var sessions struct {
		Items []authSecSessionItem `json:"items"`
	}
	authSecUnmarshalData(t, envSessions.Data, &sessions)
	foundRecovery := false
	for _, item := range sessions.Items {
		if item.ID == recoverySID {
			foundRecovery = item.Current && item.LoginMethod == "recovery_code" && item.Kind == models.SessionKindTrusted && item.ExpiresAt == nil
		}
	}
	if !foundRecovery {
		t.Fatal("sessions list did not show recovery_code current session")
	}
	// Remaining recovery codes decremented to 9.
	w = e.do(http.MethodGet, "/api/v1/account/2fa", nil, authSecBearer(login.Token))
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa status after recovery use")
	var status authSecMFAStatus
	authSecUnmarshalData(t, env.Data, &status)
	if !status.Enabled || status.RecoveryCodesRemaining != 9 {
		t.Fatalf("status after recovery use: enabled=%v remaining=%d", status.Enabled, status.RecoveryCodesRemaining)
	}

	// Reusing the same recovery code in a new challenge fails.
	reuseToken := e.requestMFAToken(false)
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": reuseToken, "code": normalized}, nil)
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "MFA_INVALID_CODE", "recovery code reuse")
	w = e.do(http.MethodGet, "/api/v1/account/2fa", nil, authSecBearer(login.Token))
	env = authSecExpectStatus(t, w, http.StatusOK, "2fa status after reuse attempt")
	authSecUnmarshalData(t, env.Data, &status)
	if status.RecoveryCodesRemaining != 9 {
		t.Fatalf("remaining after reuse attempt=%d want 9", status.RecoveryCodesRemaining)
	}
}

func TestAuthSecTwoFactorDisableAndRegenerate(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)
	enabled := e.enable2FAForTest(false)
	sidCurrent := authSecSessionID(t, enabled.token)

	svc := NewSessionService(e.db)
	trustedToken2, trustedSession2, err := svc.Issue(e.user, authservice.SessionCreateOptions{Kind: models.SessionKindTrusted, KeepLogin: true, LoginMethod: "password_2fa"})
	if err != nil {
		t.Fatal(err)
	}
	standardToken2, standardSession2, err := svc.Issue(e.user, authservice.SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}

	// Regenerate: wrong password, recovery code, wrong TOTP.
	w := e.do(http.MethodPost, "/api/v1/account/2fa/recovery-codes/regenerate", map[string]string{"password": authSecWrongPassword, "code": authSecTotpCodeAt(t, enabled.secret, time.Now())}, authSecBearer(enabled.token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "INVALID_PASSWORD", "regenerate wrong password")
	w = e.do(http.MethodPost, "/api/v1/account/2fa/recovery-codes/regenerate", map[string]string{"password": authSecPassword, "code": enabled.recoveryCodes[0]}, authSecBearer(enabled.token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "MFA_VERIFICATION_FAILED", "regenerate with recovery code")
	w = e.do(http.MethodPost, "/api/v1/account/2fa/recovery-codes/regenerate", map[string]string{"password": authSecPassword, "code": authSecWrongCodeAt(t, enabled.secret, time.Now())}, authSecBearer(enabled.token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "MFA_VERIFICATION_FAILED", "regenerate with wrong totp")

	e.resetTOTPStep()
	w = e.do(http.MethodPost, "/api/v1/account/2fa/recovery-codes/regenerate", map[string]string{"password": authSecPassword, "code": authSecTotpCodeAt(t, enabled.secret, time.Now())}, authSecBearer(enabled.token))
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("regenerate Cache-Control=%q want no-store", got)
	}
	env := authSecExpectStatus(t, w, http.StatusOK, "regenerate recovery codes")
	var regenerated struct {
		RecoveryCodes []string `json:"recovery_codes"`
	}
	authSecUnmarshalData(t, env.Data, &regenerated)
	if len(regenerated.RecoveryCodes) != 10 {
		t.Fatalf("regenerated recovery codes=%d want 10", len(regenerated.RecoveryCodes))
	}
	for _, code := range regenerated.RecoveryCodes {
		if !authSecValidRecoveryCode(code) {
			t.Fatalf("invalid regenerated code format (len=%d)", len(code))
		}
	}
	regeneratedEvents := e.auditEvents("auth.mfa.recovery_code_regenerated")
	if len(regeneratedEvents) != 1 || regeneratedEvents[0].Result != "success" || authSecMetadata(t, regeneratedEvents[0])["remaining"] != float64(10) {
		t.Fatalf("recovery_code_regenerated audit mismatch: count=%d", len(regeneratedEvents))
	}
	authSecAssertMetadataSafe(t, regeneratedEvents[0], regenerated.RecoveryCodes[0])

	// Old recovery codes no longer work.
	oldToken := e.requestMFAToken(false)
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": oldToken, "code": enabled.recoveryCodes[0]}, nil)
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "MFA_INVALID_CODE", "old recovery code after regenerate")
	// New recovery code works.
	newToken := e.requestMFAToken(false)
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": newToken, "code": regenerated.RecoveryCodes[0]}, nil)
	authSecExpectStatus(t, w, http.StatusOK, "new recovery code login")
	if e.auditCount("auth.mfa.recovery_code_used", "success") != 1 {
		t.Fatal("recovery_code_used not recorded after new code login")
	}

	// Disable: wrong password, wrong code, then valid recovery code.
	w = e.do(http.MethodPost, "/api/v1/account/2fa/disable", map[string]string{"password": authSecWrongPassword, "code": regenerated.RecoveryCodes[1]}, authSecBearer(enabled.token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "INVALID_PASSWORD", "disable wrong password")
	w = e.do(http.MethodPost, "/api/v1/account/2fa/disable", map[string]string{"password": authSecPassword, "code": authSecWrongCodeAt(t, enabled.secret, time.Now())}, authSecBearer(enabled.token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "MFA_VERIFICATION_FAILED", "disable wrong code")
	if status := authSecGetMFAStatus(t, e, enabled.token); !status.Enabled {
		t.Fatal("failed disable attempt changed 2fa status")
	}

	w = e.do(http.MethodPost, "/api/v1/account/2fa/disable", map[string]string{"password": authSecPassword, "code": strings.ToLower(strings.ReplaceAll(regenerated.RecoveryCodes[1], "-", ""))}, authSecBearer(enabled.token))
	env = authSecExpectStatus(t, w, http.StatusOK, "disable 2fa")
	var okData struct {
		OK bool `json:"ok"`
	}
	authSecUnmarshalData(t, env.Data, &okData)
	if !okData.OK {
		t.Fatal("disable 2fa did not return ok")
	}
	downgradedCookie := authSecFindCookie(w, SessionCookieName)
	if downgradedCookie == nil || downgradedCookie.Value == "" || downgradedCookie.MaxAge != 0 || !downgradedCookie.HttpOnly {
		t.Fatalf("disable must issue downgraded standard cookie (found=%v)", downgradedCookie != nil)
	}
	var currentRow models.AuthSession
	if err := e.db.Where("id = ?", sidCurrent).First(&currentRow).Error; err != nil {
		t.Fatal(err)
	}
	if currentRow.Kind != models.SessionKindStandard || currentRow.ExpiresAt == nil {
		t.Fatalf("current session not downgraded: kind=%q expires=%v", currentRow.Kind, currentRow.ExpiresAt)
	}
	if delta := time.Until(*currentRow.ExpiresAt); delta < 23*time.Hour || delta > 25*time.Hour {
		t.Fatalf("downgraded expires_at delta=%v want ~24h", delta)
	}
	// Other trusted sessions revoked; non-trusted sessions preserved.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(trustedToken2)), http.StatusUnauthorized, "other trusted session after disable")
	var trustedRow2 models.AuthSession
	if err := e.db.Where("id = ?", trustedSession2.ID).First(&trustedRow2).Error; err != nil {
		t.Fatal(err)
	}
	if trustedRow2.RevokedAt == nil || trustedRow2.RevokeReason != "2fa_disabled" {
		t.Fatalf("other trusted session revoke mismatch: revoked=%v reason=%q", trustedRow2.RevokedAt, trustedRow2.RevokeReason)
	}
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(standardToken2)), http.StatusOK, "non-trusted session preserved after disable")
	var standardRow2 models.AuthSession
	if err := e.db.Where("id = ?", standardSession2.ID).First(&standardRow2).Error; err != nil {
		t.Fatal(err)
	}
	if standardRow2.RevokedAt != nil {
		t.Fatal("non-trusted session revoked by disable")
	}
	// Downgraded current token still valid.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(enabled.token)), http.StatusOK, "downgraded current session")
	if status := authSecGetMFAStatus(t, e, enabled.token); status.Enabled || status.RecoveryCodesRemaining != 0 {
		t.Fatalf("status after disable: enabled=%v remaining=%d", status.Enabled, status.RecoveryCodesRemaining)
	}
	disabledEvents := e.auditEvents("auth.mfa.disabled")
	if len(disabledEvents) != 1 || disabledEvents[0].Result != "success" {
		t.Fatalf("auth.mfa.disabled events=%d", len(disabledEvents))
	}
	for name, model := range map[string]interface{}{
		"credentials":    &models.MfaCredential{},
		"recovery_codes": &models.MfaRecoveryCode{},
		"challenges":     &models.MfaChallenge{},
	} {
		var count int64
		if err := e.db.Model(model).Where("user_id = ?", e.user.ID).Count(&count).Error; err != nil {
			t.Fatal(err)
		}
		if count != 0 {
			t.Fatalf("%s remaining after disable: %d", name, count)
		}
	}
	// Password login no longer requires 2FA.
	w = e.login("admin", authSecPassword, authSecBoolPtr(false))
	env = authSecExpectStatus(t, w, http.StatusOK, "login after disable")
	var afterDisable authSecLoginData
	authSecUnmarshalData(t, env.Data, &afterDisable)
	if afterDisable.MfaRequired || afterDisable.Token == "" || afterDisable.Session == nil || afterDisable.Session.Kind != models.SessionKindStandard {
		t.Fatal("login after disable should issue standard session without challenge")
	}
}

func TestAuthSecTwoFactorDisableDowngradesKeepLogin(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)
	enabled := e.enable2FAForTest(true)
	e.resetTOTPStep()
	w := e.do(http.MethodPost, "/api/v1/account/2fa/disable", map[string]string{"password": authSecPassword, "code": authSecTotpCodeAt(t, enabled.secret, time.Now())}, authSecBearer(enabled.token))
	env := authSecExpectStatus(t, w, http.StatusOK, "disable 2fa for keep_login session")
	var okData struct {
		OK bool `json:"ok"`
	}
	authSecUnmarshalData(t, env.Data, &okData)
	if !okData.OK {
		t.Fatal("disable did not return ok")
	}
	cookie := authSecFindCookie(w, SessionCookieName)
	wantMaxAge := int(authservice.KeepLoginTTL / time.Second)
	if cookie == nil || cookie.MaxAge != wantMaxAge || !cookie.HttpOnly {
		t.Fatalf("keep_login downgrade cookie maxage mismatch (found=%v)", cookie != nil)
	}
	if !cookie.Expires.IsZero() {
		if delta := time.Until(cookie.Expires); delta < 29*24*time.Hour || delta > 31*24*time.Hour {
			t.Fatalf("keep_login downgraded cookie expires delta=%v", delta)
		}
	} else {
		t.Fatal("keep_login cookie must carry Expires")
	}
	sid := authSecSessionID(t, enabled.token)
	var row models.AuthSession
	if err := e.db.Where("id = ?", sid).First(&row).Error; err != nil {
		t.Fatal(err)
	}
	if row.Kind != models.SessionKindKeepLogin || row.ExpiresAt == nil {
		t.Fatalf("downgraded session kind=%q expires=%v", row.Kind, row.ExpiresAt)
	}
	if delta := time.Until(*row.ExpiresAt); delta < 29*24*time.Hour || delta > 31*24*time.Hour {
		t.Fatalf("downgraded expires_at delta=%v want ~30d", delta)
	}
	if status := authSecGetMFAStatus(t, e, enabled.token); status.Enabled {
		t.Fatal("2fa still enabled after disable")
	}
	// Subsequent keep_login login still returns keep_login.
	w = e.login("admin", authSecPassword, authSecBoolPtr(true))
	env = authSecExpectStatus(t, w, http.StatusOK, "login after disable keep_login")
	var after authSecLoginData
	authSecUnmarshalData(t, env.Data, &after)
	if after.Session == nil || after.Session.Kind != models.SessionKindKeepLogin {
		t.Fatal("keep_login login after disable mismatch")
	}
}

func TestAuthSecMFAErrorMappings(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")

	t.Run("setup expired returns 410", func(t *testing.T) {
		e := newAuthSecEnv(t)
		token := e.mustLoginToken("admin", authSecPassword, false)
		w := e.do(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecPassword}, authSecBearer(token))
		env := authSecExpectStatus(t, w, http.StatusOK, "2fa setup")
		var setup authSecMFASetupData
		authSecUnmarshalData(t, env.Data, &setup)
		past := time.Now().UTC().Add(-time.Minute)
		if err := e.db.Model(&models.MfaCredential{}).Where("user_id = ?", e.user.ID).UpdateColumn("setup_expires_at", past).Error; err != nil {
			t.Fatal(err)
		}
		w = e.do(http.MethodPost, "/api/v1/account/2fa/enable", map[string]string{"code": authSecTotpCodeAt(t, setup.Secret, time.Now())}, authSecBearer(token))
		authSecExpectErrorCode(t, w, http.StatusGone, "MFA_SETUP_EXPIRED", "enable expired setup")
	})

	t.Run("challenge expired and locked", func(t *testing.T) {
		e := newAuthSecEnv(t)
		enabled := e.enable2FAForTest(false)

		// Expired challenge -> 410 MFA_CHALLENGE_EXPIRED.
		mfaToken := e.requestMFAToken(false)
		past := time.Now().UTC().Add(-time.Minute)
		if err := e.db.Model(&models.MfaChallenge{}).Where("token_hash = ?", authSecSHA256Hex(mfaToken)).UpdateColumn("expires_at", past).Error; err != nil {
			t.Fatal(err)
		}
		w := e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": mfaToken, "code": authSecTotpCodeAt(t, enabled.secret, time.Now())}, nil)
		authSecExpectErrorCode(t, w, http.StatusGone, "MFA_CHALLENGE_EXPIRED", "expired challenge")
		verifyFailed := e.auditEvents("auth.mfa.verify_failed")
		if len(verifyFailed) != 1 || authSecMetadata(t, verifyFailed[0])["reason"] != "challenge_expired" {
			t.Fatalf("challenge_expired audit mismatch: count=%d", len(verifyFailed))
		}
		// Unknown challenge token -> same expired mapping.
		w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": "unknown-mfa-token", "code": "123456"}, nil)
		authSecExpectErrorCode(t, w, http.StatusGone, "MFA_CHALLENGE_EXPIRED", "unknown challenge")
		if len(e.auditEvents("auth.mfa.verify_failed")) != 2 {
			t.Fatal("unknown challenge not audited")
		}

		// Five wrong attempts lock the challenge with 429 MFA_CHALLENGE_LOCKED.
		lockedToken := e.requestMFAToken(false)
		bad := authSecWrongCodeAt(t, enabled.secret, time.Now())
		for attempt := 1; attempt <= 5; attempt++ {
			w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": lockedToken, "code": bad}, nil)
			if attempt < 5 {
				authSecExpectErrorCode(t, w, http.StatusUnauthorized, "MFA_INVALID_CODE", fmt.Sprintf("attempt %d", attempt))
				continue
			}
			authSecExpectErrorCode(t, w, http.StatusTooManyRequests, "MFA_CHALLENGE_LOCKED", "fifth attempt")
		}
		// Even a valid code is rejected while locked/rate-limited.
		w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": lockedToken, "code": authSecTotpCodeAt(t, enabled.secret, time.Now())}, nil)
		if w.Code != http.StatusTooManyRequests {
			t.Fatalf("sixth attempt: %s want 429", authSecSummary(w))
		}
		if w.Header().Get("Retry-After") == "" {
			t.Fatal("locked challenge response missing Retry-After")
		}
		var ch models.MfaChallenge
		if err := e.db.Where("token_hash = ?", authSecSHA256Hex(lockedToken)).First(&ch).Error; err != nil {
			t.Fatal(err)
		}
		if ch.FailedAttempts != authservice.MfaChallengeMaxAttempts || ch.ConsumedAt != nil {
			t.Fatalf("locked challenge state: failed=%d consumed=%v", ch.FailedAttempts, ch.ConsumedAt)
		}
		failedEvents := e.auditEvents("auth.mfa.verify_failed")
		// 2 expired/unknown challenges + 4 invalid attempts + 5th locked + 6th rate-limited locked.
		reasons := make([]string, 0, len(failedEvents))
		for _, fe := range failedEvents {
			reasons = append(reasons, fmt.Sprint(authSecMetadata(t, fe)["reason"]))
		}
		wantReasons := []string{"challenge_expired", "challenge_expired", "invalid_code", "invalid_code", "invalid_code", "invalid_code", "locked", "locked"}
		if len(reasons) != len(wantReasons) {
			t.Fatalf("verify_failed reasons=%v want %v", reasons, wantReasons)
		}
		for i := range wantReasons {
			if reasons[i] != wantReasons[i] {
				t.Fatalf("verify_failed reasons=%v want %v", reasons, wantReasons)
			}
		}
		if authSecMetadata(t, failedEvents[len(failedEvents)-1])["reason"] != "locked" {
			t.Fatal("last verify_failed event should be locked")
		}
	})
}

func TestAuthSecCSRFOriginHeaderAndBearer(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")
	e := newAuthSecEnv(t)
	token := e.mustLoginToken("admin", authSecPassword, false)
	wrongCreds := map[string]interface{}{"username": "admin", "password": authSecWrongPassword}

	// Cross-origin Origin on POST /auth/login (no cookie) rejected.
	w := e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "https://evil.example"}))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "cross-origin login origin")

	// Same-origin Origin passes CSRF and reaches the handler (401 bad credentials).
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "http://example.com"}))
	authSecExpectStatus(t, w, http.StatusUnauthorized, "same-origin login origin")

	// Origin: null is rejected.
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "null"}))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "null origin")

	// Sec-Fetch-Site: cross-site rejected even with Bearer token and no Origin.
	w = e.do(http.MethodPost, "/api/v1/account/logout-all", nil, authSecChain(authSecBearer(token), authSecHeaders(map[string]string{"Sec-Fetch-Site": "cross-site"})))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "cross-site fetch")
	// Blocked request must not have logged the session out.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(token)), http.StatusOK, "session intact after blocked logout-all")

	// Cookie auth without X-Requested-With rejected.
	emptyObject := map[string]string{}
	w = e.do(http.MethodPost, "/api/v1/account/password", emptyObject, authSecCookie(token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_HEADER_MISSING", "cookie without X-Requested-With")
	// Cookie auth with X-Requested-With passes CSRF and reaches handler (400 missing fields).
	xrw := map[string]string{"X-Requested-With": "XMLHttpRequest"}
	w = e.do(http.MethodPost, "/api/v1/account/password", emptyObject, authSecChain(authSecCookie(token), authSecHeaders(xrw)))
	authSecExpectStatus(t, w, http.StatusBadRequest, "cookie with X-Requested-With")
	// Bearer auth is exempt from X-Requested-With.
	w = e.do(http.MethodPost, "/api/v1/account/password", emptyObject, authSecBearer(token))
	authSecExpectStatus(t, w, http.StatusBadRequest, "bearer without X-Requested-With")

	// DELETE with cookie requires X-Requested-With; passing reaches handler 404.
	w = e.do(http.MethodDelete, "/api/v1/account/sessions/missing-session", nil, authSecCookie(token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_HEADER_MISSING", "cookie delete without X-Requested-With")
	w = e.do(http.MethodDelete, "/api/v1/account/sessions/missing-session", nil, authSecChain(authSecCookie(token), authSecHeaders(xrw)))
	authSecExpectErrorCode(t, w, http.StatusNotFound, "SESSION_NOT_FOUND", "cookie delete with X-Requested-With")

	// Safe methods pass without X-Requested-With and even with cross-origin Origin.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecCookie(token)), http.StatusOK, "GET cookie no XRW")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecChain(authSecCookie(token), authSecHeaders(map[string]string{"Origin": "https://evil.example"}))), http.StatusOK, "GET cookie cross-origin origin")

	// PATCH with cookie requires X-Requested-With.
	w = e.do(http.MethodPatch, "/api/v1/account", emptyObject, authSecCookie(token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_HEADER_MISSING", "PATCH cookie without X-Requested-With")
	w = e.do(http.MethodPatch, "/api/v1/account", emptyObject, authSecChain(authSecCookie(token), authSecHeaders(xrw)))
	authSecExpectStatus(t, w, http.StatusOK, "PATCH cookie with X-Requested-With")

	// EHOME_ALLOWED_ORIGINS exact match.
	t.Setenv("EHOME_ALLOWED_ORIGINS", "https://allowed.example.test")
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "https://allowed.example.test"}))
	authSecExpectStatus(t, w, http.StatusUnauthorized, "allowed origin login")
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "https://other.example.test"}))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "non-allowed origin")

	// Wildcard origin is ignored outside development mode.
	t.Setenv("EHOME_ALLOWED_ORIGINS", "*")
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "https://evil.example"}))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "wildcard in production")

	// Existing cookie on a public login POST still needs X-Requested-With.
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecCookie(token))
	authSecExpectErrorCode(t, w, http.StatusForbidden, "CSRF_HEADER_MISSING", "login with cookie without XRW")

	// Wildcard origin is honored in development mode.
	t.Setenv("EHOME_ENV", "development")
	t.Setenv("GIN_MODE", "debug")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "*")
	w = e.do(http.MethodPost, "/api/v1/auth/login", wrongCreds, authSecHeaders(map[string]string{"Origin": "https://evil.example"}))
	authSecExpectStatus(t, w, http.StatusUnauthorized, "wildcard in development")
}

func TestAuthSecSecurityHeadersHSTSAndSecureCookies(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_TRUSTED_PROXIES", "")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")
	e := newAuthSecEnv(t)

	checkBaseHeaders := func(w *httptest.ResponseRecorder, label string) {
		t.Helper()
		want := map[string]string{
			"X-Content-Type-Options":       "nosniff",
			"X-Frame-Options":              "DENY",
			"Referrer-Policy":              "no-referrer",
			"Permissions-Policy":           "camera=(), microphone=(), geolocation=(), payment=()",
			"Cross-Origin-Opener-Policy":   "same-origin",
			"Cross-Origin-Resource-Policy": "same-origin",
		}
		for k, v := range want {
			if got := w.Header().Get(k); got != v {
				t.Fatalf("%s: header %s=%q want %q", label, k, got, v)
			}
		}
	}

	w := e.do(http.MethodGet, "/health", nil, nil)
	authSecExpectStatus(t, w, http.StatusOK, "health")
	checkBaseHeaders(w, "health")
	if got := w.Header().Get("Content-Security-Policy"); got != defaultCSP {
		t.Fatalf("CSP=%q want default policy", got)
	}
	if got := w.Header().Get("Strict-Transport-Security"); got != "" {
		t.Fatalf("plain HTTP must not send HSTS, got %q", got)
	}

	// Direct TLS enables HSTS.
	w = e.do(http.MethodGet, "/health", nil, func(req *http.Request) { req.TLS = &tls.ConnectionState{} })
	if got := w.Header().Get("Strict-Transport-Security"); got != "max-age=31536000" {
		t.Fatalf("direct TLS HSTS=%q", got)
	}

	// Untrusted X-Forwarded-Proto=https is ignored (proxies empty).
	w = e.do(http.MethodGet, "/health", nil, authSecHeaders(map[string]string{"X-Forwarded-Proto": "https"}))
	if got := w.Header().Get("Strict-Transport-Security"); got != "" {
		t.Fatalf("untrusted XFP produced HSTS=%q", got)
	}
	// Secure cookie is not set from untrusted XFP.
	wLogin := e.do(http.MethodPost, "/api/v1/auth/login", map[string]interface{}{"username": "admin", "password": authSecPassword}, authSecHeaders(map[string]string{"X-Forwarded-Proto": "https"}))
	authSecExpectStatus(t, wLogin, http.StatusOK, "login untrusted XFP")
	untrustedCookie := authSecFindCookie(wLogin, SessionCookieName)
	if untrustedCookie == nil || untrustedCookie.Secure {
		t.Fatal("untrusted X-Forwarded-Proto must not mark cookie Secure")
	}

	// Trusted proxy via EHOME_TRUSTED_PROXIES is honored.
	t.Setenv("EHOME_TRUSTED_PROXIES", "192.0.2.1")
	if err := ConfigureTrustedProxiesFromEnv(e.r); err != nil {
		t.Fatalf("configure trusted proxies from env: %v", err)
	}
	w = e.do(http.MethodGet, "/health", nil, authSecHeaders(map[string]string{"X-Forwarded-Proto": "https"}))
	if got := w.Header().Get("Strict-Transport-Security"); got != "max-age=31536000" {
		t.Fatalf("trusted proxy XFP=https HSTS=%q", got)
	}
	w = e.do(http.MethodGet, "/health", nil, authSecHeaders(map[string]string{"X-Forwarded-Proto": "http"}))
	if got := w.Header().Get("Strict-Transport-Security"); got != "" {
		t.Fatalf("trusted proxy XFP=http must not send HSTS, got %q", got)
	}
	wLogin = e.do(http.MethodPost, "/api/v1/auth/login", map[string]interface{}{"username": "admin", "password": authSecPassword}, authSecHeaders(map[string]string{"X-Forwarded-Proto": "https"}))
	authSecExpectStatus(t, wLogin, http.StatusOK, "login trusted proxy https")
	trustedCookie := authSecFindCookie(wLogin, SessionCookieName)
	if trustedCookie == nil || !trustedCookie.Secure {
		t.Fatal("trusted proxy https must mark cookie Secure")
	}

	// Direct TLS also marks cookie Secure.
	wLogin = e.do(http.MethodPost, "/api/v1/auth/login", map[string]interface{}{"username": "admin", "password": authSecPassword}, func(req *http.Request) { req.TLS = &tls.ConnectionState{} })
	authSecExpectStatus(t, wLogin, http.StatusOK, "login direct TLS")
	tlsCookie := authSecFindCookie(wLogin, SessionCookieName)
	if tlsCookie == nil || !tlsCookie.Secure {
		t.Fatal("direct TLS must mark cookie Secure")
	}

	// Unauthenticated 401 responses still carry security headers.
	w = e.do(http.MethodGet, "/api/v1/account", nil, nil)
	authSecExpectStatus(t, w, http.StatusUnauthorized, "unauthenticated account")
	checkBaseHeaders(w, "401 account")
	if w.Header().Get("Content-Security-Policy") != defaultCSP {
		t.Fatal("401 response missing CSP")
	}

	// Development mode relaxes CSP only when BOTH env vars are set.
	t.Setenv("EHOME_ENV", "development")
	t.Setenv("GIN_MODE", "debug")
	w = e.do(http.MethodGet, "/health", nil, nil)
	devCSP := w.Header().Get("Content-Security-Policy")
	if !strings.Contains(devCSP, "unsafe-eval") || !strings.Contains(devCSP, "unsafe-inline") || !strings.Contains(devCSP, "frame-ancestors 'none'") {
		t.Fatalf("development CSP mismatch: %q", devCSP)
	}
	// Only one of the two env vars must keep the strict production CSP.
	t.Setenv("EHOME_ENV", "development")
	t.Setenv("GIN_MODE", "release")
	w = e.do(http.MethodGet, "/health", nil, nil)
	if got := w.Header().Get("Content-Security-Policy"); got != defaultCSP {
		t.Fatalf("CSP with GIN_MODE=release must be strict, got %q", got)
	}
}

func TestAuthSecTrustedProxiesClientIPAndLoginLimiter(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_ALLOWED_ORIGINS", "")

	t.Run("empty proxies ignore forged X-Forwarded-For", func(t *testing.T) {
		t.Setenv("EHOME_TRUSTED_PROXIES", "")
		e := newAuthSecEnv(t)
		for i := 0; i < 6; i++ {
			body := map[string]string{"username": fmt.Sprintf("ghost%d", i), "password": authSecWrongPassword}
			headers := map[string]string{"X-Forwarded-For": fmt.Sprintf("203.0.113.%d", i+1)}
			w := e.do(http.MethodPost, "/api/v1/auth/login", body, authSecHeaders(headers))
			if i < 5 {
				authSecExpectStatus(t, w, http.StatusUnauthorized, fmt.Sprintf("attempt %d", i+1))
				continue
			}
			if w.Code != http.StatusTooManyRequests {
				t.Fatalf("attempt 6: %s want 429", authSecSummary(w))
			}
			if w.Header().Get("Retry-After") == "" {
				t.Fatal("rate-limited response missing Retry-After")
			}
		}
		// 5 bad-credential failures + the 6th rate-limited attempt are all audited.
		events := e.auditEvents("auth.login.failed")
		if len(events) != 6 {
			snapshots := make([]string, 0, len(events))
			for _, ev := range events {
				snapshots = append(snapshots, ev.ActorSnapshot+"/"+ev.SourceIP)
			}
			t.Fatalf("login.failed events=%d want 6 snapshots=%v", len(events), snapshots)
		}
		for idx, ev := range events {
			if ev.SourceIP != "192.0.2.1" {
				t.Fatalf("forged XFF changed SourceIP to %q", ev.SourceIP)
			}
			wantUser := fmt.Sprintf("ghost%d", idx)
			if ev.Result != "failure" || ev.ActorType != "anonymous" || ev.ActorSnapshot != wantUser {
				t.Fatalf("failed-login audit shape mismatch: snapshot=%q want %q", ev.ActorSnapshot, wantUser)
			}
			wantReason := "bad_credentials"
			if idx == 5 {
				wantReason = "rate_limited"
			}
			meta := authSecMetadata(t, ev)
			if meta["reason"] != wantReason || meta["username"] != wantUser {
				t.Fatalf("failed-login audit metadata=%v want reason=%q username=%q", meta, wantReason, wantUser)
			}
			authSecAssertMetadataSafe(t, ev, authSecWrongPassword)
		}
	})

	t.Run("configured proxies trust X-Forwarded-For", func(t *testing.T) {
		t.Setenv("EHOME_TRUSTED_PROXIES", "192.0.2.1")
		e := newAuthSecEnv(t)
		if err := ConfigureTrustedProxiesFromEnv(e.r); err != nil {
			t.Fatalf("configure trusted proxies: %v", err)
		}
		for i := 0; i < 6; i++ {
			body := map[string]string{"username": fmt.Sprintf("guest%d", i), "password": authSecWrongPassword}
			headers := map[string]string{"X-Forwarded-For": fmt.Sprintf("203.0.113.%d", i+1)}
			w := e.do(http.MethodPost, "/api/v1/auth/login", body, authSecHeaders(headers))
			authSecExpectStatus(t, w, http.StatusUnauthorized, fmt.Sprintf("distinct client %d", i+1))
		}
		events := e.auditEvents("auth.login.failed")
		if len(events) != 6 {
			t.Fatalf("login.failed events=%d want 6", len(events))
		}
		for i, ev := range events {
			want := fmt.Sprintf("203.0.113.%d", i+1)
			if ev.SourceIP != want {
				t.Fatalf("event %d source_ip=%q want %q", i, ev.SourceIP, want)
			}
		}

		// Fixed XFF now hits the 5-failure IP window: 5 failures then 429.
		before := len(e.auditEvents("auth.login.failed"))
		for i := 0; i < 6; i++ {
			body := map[string]string{"username": fmt.Sprintf("fixed%d", i), "password": authSecWrongPassword}
			headers := map[string]string{"X-Forwarded-For": "198.51.100.7"}
			w := e.do(http.MethodPost, "/api/v1/auth/login", body, authSecHeaders(headers))
			if i < 5 {
				authSecExpectStatus(t, w, http.StatusUnauthorized, fmt.Sprintf("fixed client attempt %d", i+1))
				continue
			}
			if w.Code != http.StatusTooManyRequests {
				t.Fatalf("fixed client attempt 6: %s want 429", authSecSummary(w))
			}
			if w.Header().Get("Retry-After") == "" {
				t.Fatal("rate-limited response missing Retry-After")
			}
		}
		after := e.auditEvents("auth.login.failed")
		if len(after)-before != 6 {
			snapshots := make([]string, 0, len(after)-before)
			for _, ev := range after[before:] {
				snapshots = append(snapshots, ev.ActorSnapshot+"/"+ev.SourceIP)
			}
			t.Fatalf("audited failed attempts=%d want 6 snapshots=%v", len(after)-before, snapshots)
		}
		fixedEvents := after[before:]
		for idx, ev := range fixedEvents {
			if ev.SourceIP != "198.51.100.7" || ev.ActorSnapshot != fmt.Sprintf("fixed%d", idx) {
				t.Fatalf("fixed client audit %d mismatch: snapshot=%q source=%q", idx, ev.ActorSnapshot, ev.SourceIP)
			}
			wantReason := "bad_credentials"
			if idx == 5 {
				wantReason = "rate_limited"
			}
			if meta := authSecMetadata(t, ev); meta["reason"] != wantReason {
				t.Fatalf("fixed client audit %d reason=%v want %q", idx, meta["reason"], wantReason)
			}
		}
		if meta := authSecMetadata(t, fixedEvents[len(fixedEvents)-1]); meta["reason"] != "rate_limited" {
			t.Fatalf("last fixed client audit reason=%v want rate_limited", meta["reason"])
		}

		// CIDR trusted proxy: RemoteAddr inside the CIDR is trusted.
		t.Setenv("EHOME_TRUSTED_PROXIES", "10.0.0.0/8")
		if err := ConfigureTrustedProxiesFromEnv(e.r); err != nil {
			t.Fatalf("configure CIDR trusted proxy: %v", err)
		}
		body := map[string]string{"username": "cidr-user", "password": authSecWrongPassword}
		w := e.do(http.MethodPost, "/api/v1/auth/login", body, authSecChain(
			func(req *http.Request) { req.RemoteAddr = "10.1.2.3:5555" },
			authSecHeaders(map[string]string{"X-Forwarded-For": "203.0.113.200"}),
		))
		authSecExpectStatus(t, w, http.StatusUnauthorized, "CIDR proxy request")
		cidrEvents := e.auditEvents("auth.login.failed")
		if len(cidrEvents) == 0 || cidrEvents[len(cidrEvents)-1].SourceIP != "203.0.113.200" {
			t.Fatal("CIDR trusted proxy did not trust forwarded client IP")
		}
	})

	if err := ConfigureTrustedProxies(gin.New(), "not-an-ip"); err == nil {
		t.Fatal("invalid trusted proxy accepted")
	}
	if err := ConfigureTrustedProxies(gin.New(), "10.0.0.0/8,bad/cidr"); err == nil {
		t.Fatal("invalid trusted proxy CIDR accepted")
	}
}

func TestAuthSecMetricsTokenProtection(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	t.Setenv("EHOME_METRICS_TOKEN", "")
	e := newAuthSecEnv(t)
	w := e.do(http.MethodGet, "/metrics", nil, nil)
	if w.Code != http.StatusOK {
		t.Fatalf("metrics without token configured: status=%d want 200", w.Code)
	}

	const metricsToken = "metrics-test-token-123"
	t.Setenv("EHOME_METRICS_TOKEN", metricsToken)
	w = e.do(http.MethodGet, "/metrics", nil, nil)
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "METRICS_UNAUTHORIZED", "metrics missing token")
	w = e.do(http.MethodGet, "/metrics", nil, authSecBearer("wrong-token"))
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "METRICS_UNAUTHORIZED", "metrics wrong token")
	w = e.do(http.MethodGet, "/metrics", nil, authSecBearer(metricsToken))
	if w.Code != http.StatusOK {
		t.Fatalf("metrics with valid token: %s want 200", authSecSummary(w))
	}

	// A session Cookie must not satisfy /metrics authorization.
	token := e.mustLoginToken("admin", authSecPassword, false)
	w = e.do(http.MethodGet, "/metrics", nil, authSecCookie(token))
	authSecExpectErrorCode(t, w, http.StatusUnauthorized, "METRICS_UNAUTHORIZED", "metrics with session cookie")
}

func TestAuthSecTokenExtractionCookieBearerAndNoQueryToken(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)
	token := e.mustLoginToken("admin", authSecPassword, false)

	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(token)), http.StatusOK, "bearer auth")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecCookie(token)), http.StatusOK, "cookie auth")
	// ?token= query parameter support was removed.
	queryPath := "/api/v1/account?token=" + url.QueryEscape(token)
	authSecExpectStatus(t, e.do(http.MethodGet, queryPath, nil, nil), http.StatusUnauthorized, "query token must be ignored")
	// Bearer takes precedence over Cookie: an invalid bearer fails even with a valid cookie.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecChain(authSecCookie(token), authSecBearer("invalid-token"))), http.StatusUnauthorized, "invalid bearer precedence")
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecChain(authSecCookie(token), authSecBearer(token))), http.StatusOK, "valid bearer and cookie")
}

func TestAuthSecAuditSensitiveMetadataRejectedAndLoginFailureRecorded(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)
	writer := audit.NewWriter(e.db)
	for _, key := range []string{"password", "new_password", "token", "access_token", "authorization", "client_secret", "secret"} {
		err := writer.Write(audit.Event{ActorType: "admin", EventName: "test.audit.sensitive", Result: "failure", Metadata: map[string]interface{}{key: "value"}})
		if !errors.Is(err, audit.ErrSensitiveMetadata) {
			t.Fatalf("sensitive key %q: err=%v want ErrSensitiveMetadata", key, err)
		}
	}
	nested := writer.Write(audit.Event{ActorType: "admin", EventName: "test.audit.sensitive", Result: "failure", Metadata: map[string]interface{}{"outer": map[string]interface{}{"password": "value"}}})
	if !errors.Is(nested, audit.ErrSensitiveMetadata) {
		t.Fatalf("nested sensitive key: err=%v want ErrSensitiveMetadata", nested)
	}
	var sensitiveCount int64
	if err := e.db.Model(&models.SecurityAuditEvent{}).Where("event_name = ?", "test.audit.sensitive").Count(&sensitiveCount).Error; err != nil {
		t.Fatal(err)
	}
	if sensitiveCount != 0 {
		t.Fatalf("rejected sensitive audit rows persisted=%d", sensitiveCount)
	}

	// Failed login still returns 401 and records a best-effort audit row without secrets.
	w := e.login("admin", authSecWrongPassword, nil)
	authSecExpectStatus(t, w, http.StatusUnauthorized, "failed login")
	events := e.auditEvents("auth.login.failed")
	if len(events) != 1 {
		t.Fatalf("login.failed events=%d want 1", len(events))
	}
	ev := events[0]
	if ev.Result != "failure" || ev.ActorType != "anonymous" || ev.ActorSnapshot != "admin" || ev.SourceIP != "192.0.2.1" || ev.TargetType != "account" || ev.EventVersion != 1 {
		t.Fatalf("login.failed audit row mismatch: result=%q actor=%q snapshot=%q source=%q", ev.Result, ev.ActorType, ev.ActorSnapshot, ev.SourceIP)
	}
	meta := authSecMetadata(t, ev)
	if meta["reason"] != "bad_credentials" || meta["username"] != "admin" {
		t.Fatalf("login.failed metadata mismatch: %v", meta)
	}
	authSecAssertMetadataSafe(t, ev, authSecWrongPassword)

	// Successful login audit includes the actor and session id but no token/secret.
	w = e.login("admin", authSecPassword, nil)
	env := authSecExpectStatus(t, w, http.StatusOK, "successful login")
	var data authSecLoginData
	authSecUnmarshalData(t, env.Data, &data)
	successes := e.auditEvents("auth.login.succeeded")
	if len(successes) != 1 {
		t.Fatalf("login.succeeded events=%d want 1", len(successes))
	}
	sEv := successes[0]
	if sEv.Result != "success" || sEv.ActorUserID == nil || *sEv.ActorUserID != e.user.ID || sEv.ActorSnapshot != "admin" || sEv.TargetID != fmt.Sprint(e.user.ID) {
		t.Fatal("login.succeeded audit row mismatch")
	}
	sMeta := authSecMetadata(t, sEv)
	if sMeta["session_id"] != authSecSessionID(t, data.Token) {
		t.Fatal("login.succeeded metadata session id mismatch")
	}
	authSecAssertMetadataSafe(t, sEv, data.Token, authSecPassword)
}

func TestAuthSecAccountPasswordPolicy(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)
	if err := e.db.Model(&models.User{}).Where("id = ?", e.user.ID).UpdateColumn("username", "administrator").Error; err != nil {
		t.Fatal(err)
	}
	e.user.Username = "administrator"
	token := e.mustLoginToken("administrator", authSecPassword, false)

	change := func(oldPassword, newPassword string) *httptest.ResponseRecorder {
		return e.do(http.MethodPost, "/api/v1/account/password", map[string]string{"old_password": oldPassword, "new_password": newPassword}, authSecBearer(token))
	}
	authSecExpectStatus(t, change("not-the-old-password-123", "valid-new-password-456"), http.StatusForbidden, "password change wrong old password")
	authSecExpectStatus(t, change(authSecPassword, "short"), http.StatusForbidden, "password change too short")
	authSecExpectStatus(t, change(authSecPassword, strings.Repeat("x", 73)), http.StatusForbidden, "password change too long")
	authSecExpectStatus(t, change(authSecPassword, "administrator"), http.StatusForbidden, "password change equals username")
	authSecExpectStatus(t, change(authSecPassword, "Administrator"), http.StatusForbidden, "password change equals username case-insensitive")
	// Session still valid after rejected policy attempts.
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(token)), http.StatusOK, "session valid after policy rejections")

	newPassword := "twelve-chars"
	if len(newPassword) != 12 {
		t.Fatal("fixture new password must be 12 bytes")
	}
	w := change(authSecPassword, newPassword)
	env := authSecExpectStatus(t, w, http.StatusOK, "password change success")
	var changed struct {
		Reauthenticate bool `json:"reauthenticate"`
	}
	authSecUnmarshalData(t, env.Data, &changed)
	if !changed.Reauthenticate {
		t.Fatal("password change must request reauthentication")
	}
	clear := authSecFindCookie(w, SessionCookieName)
	if clear == nil || clear.Value != "" || clear.MaxAge >= 0 {
		t.Fatal("password change must clear session cookie")
	}
	authSecExpectStatus(t, e.do(http.MethodGet, "/api/v1/account", nil, authSecBearer(token)), http.StatusUnauthorized, "token after password change")
	authSecExpectStatus(t, e.login("administrator", authSecPassword, nil), http.StatusUnauthorized, "old password after change")
	w = e.login("administrator", newPassword, nil)
	authSecExpectStatus(t, w, http.StatusOK, "new password login")
}

func TestAuthSecNoStoreOnAuthAndAccountResponses(t *testing.T) {
	t.Setenv("EHOME_ENV", "")
	t.Setenv("GIN_MODE", "")
	e := newAuthSecEnv(t)

	// Public auth endpoints.
	w := e.do(http.MethodGet, "/api/v1/auth/initialization", nil, nil)
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("GET /auth/initialization Cache-Control=%q want no-store", got)
	}
	w = e.login("admin", authSecWrongPassword, nil)
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("POST /auth/login failure Cache-Control=%q want no-store", got)
	}

	token := e.mustLoginToken("admin", authSecPassword, false)
	checkNoStore := func(method, path string, body interface{}, mutate func(*http.Request), wantStatus int) {
		t.Helper()
		w := e.do(method, path, body, mutate)
		authSecExpectStatus(t, w, wantStatus, method+" "+path)
		if got := w.Header().Get("Cache-Control"); got != "no-store" {
			t.Fatalf("%s %s Cache-Control=%q want no-store", method, path, got)
		}
	}
	checkNoStore(http.MethodGet, "/api/v1/account", nil, authSecBearer(token), http.StatusOK)
	checkNoStore(http.MethodPatch, "/api/v1/account", map[string]string{}, authSecBearer(token), http.StatusOK)
	checkNoStore(http.MethodGet, "/api/v1/account/sessions", nil, authSecBearer(token), http.StatusOK)
	checkNoStore(http.MethodGet, "/api/v1/account/2fa", nil, authSecBearer(token), http.StatusOK)
	checkNoStore(http.MethodPost, "/api/v1/account/2fa/setup", map[string]string{"password": authSecWrongPassword}, authSecBearer(token), http.StatusForbidden)
	checkNoStore(http.MethodPost, "/api/v1/account/password", map[string]string{"old_password": authSecWrongPassword, "new_password": "twelve-chars"}, authSecBearer(token), http.StatusForbidden)
	checkNoStore(http.MethodDelete, "/api/v1/account/sessions/unknown-session-id", nil, authSecBearer(token), http.StatusNotFound)

	// logout-all response.
	w = e.do(http.MethodPost, "/api/v1/account/logout-all", nil, authSecBearer(token))
	authSecExpectStatus(t, w, http.StatusOK, "POST /api/v1/account/logout-all")
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("POST /account/logout-all Cache-Control=%q want no-store", got)
	}

	// /auth/logout lives on the authenticated v1 group and must also be no-store.
	token2 := e.mustLoginToken("admin", authSecPassword, false)
	w = e.do(http.MethodPost, "/api/v1/auth/logout", nil, authSecBearer(token2))
	authSecExpectStatus(t, w, http.StatusOK, "POST /api/v1/auth/logout")
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("POST /auth/logout Cache-Control=%q want no-store", got)
	}

	// 2FA challenge and verification error responses are no-store as well.
	e.enable2FAForTest(false)
	w = e.login("admin", authSecPassword, authSecBoolPtr(false))
	authSecExpectStatus(t, w, http.StatusOK, "2FA challenge login")
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2FA challenge Cache-Control=%q want no-store", got)
	}
	w = e.do(http.MethodPost, "/api/v1/auth/login/2fa", map[string]string{"mfa_token": "unknown-token", "code": "123456"}, nil)
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("2FA verify error Cache-Control=%q want no-store", got)
	}
}

// __AUTH_SECURITY_TESTS_END__
