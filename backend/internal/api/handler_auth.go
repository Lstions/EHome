package api

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"net/http"
	"strconv"
	"strings"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// LoginRequest 是登录请求体。KeepLogin 是「保持登录」；RememberMe 为旧字段别名（已废弃）。
type LoginRequest struct {
	Username   string `json:"username" binding:"required"`
	Password   string `json:"password" binding:"required"`
	KeepLogin  *bool  `json:"keepLogin"`
	RememberMe *bool  `json:"rememberMe"`
}

// keepLogin 解析「保持登录」意愿：KeepLogin 优先，未给出时兼容旧的 rememberMe。
func (r LoginRequest) keepLogin() bool {
	if r.KeepLogin != nil {
		return *r.KeepLogin
	}
	if r.RememberMe != nil {
		return *r.RememberMe
	}
	return false
}

// LoginUser 是登录响应里的用户信息。
type LoginUser struct {
	ID       uint   `json:"id"`
	Username string `json:"username"`
	Email    string `json:"email,omitempty"`
}

// SessionSummary 描述签发后的会话类型与到期时间（trusted 为 null=永不过期）。
type SessionSummary struct {
	Kind      string     `json:"kind"`
	Trusted   bool       `json:"trusted"`
	ExpiresAt *time.Time `json:"expires_at"`
}

// LoginResponse 是登录/2FA 登录的统一响应。
type LoginResponse struct {
	Token       string          `json:"token,omitempty"`
	User        *LoginUser      `json:"user,omitempty"`
	MfaRequired bool            `json:"mfa_required,omitempty"`
	MfaToken    string          `json:"mfa_token,omitempty"`
	ExpiresIn   int             `json:"expires_in,omitempty"`
	Session     *SessionSummary `json:"session,omitempty"`
}

func sessionSummary(sess models.AuthSession) *SessionSummary {
	return &SessionSummary{Kind: sess.Kind, Trusted: sess.Kind == models.SessionKindTrusted, ExpiresAt: sess.ExpiresAt}
}

func sha256HexOf(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}

func abortRetryAfter(c *gin.Context, retryAfter time.Duration) {
	seconds := int(retryAfter.Seconds())
	if seconds < 1 {
		seconds = 1
	}
	c.Header("Retry-After", strconv.Itoa(seconds))
	AbortError(c, http.StatusTooManyRequests, "too many login attempts")
}

// registerAuthRoutes sets up authentication routes (no JWT required)
func registerAuthRoutes(r *gin.Engine, db *gorm.DB) {
	registerAuthRoutesWithLimiter(r, db, authservice.NewLoginLimiter(5, 15*time.Minute))
}

func registerAuthRoutesWithLimiter(r *gin.Engine, db *gorm.DB, limiter *authservice.LoginLimiter) {
	sessionSvc := NewSessionService(db)
	mfaSvc := NewMFAService(db)
	loginIPLimiter := authservice.NewLoginLimiter(30, 15*time.Minute)
	initIPLimiter := authservice.NewLoginLimiter(10, 15*time.Minute)
	mfaChallengeLimiter := authservice.NewLoginLimiter(5, 5*time.Minute)
	mfaIPLimiter := authservice.NewLoginLimiter(30, 5*time.Minute)
	auth := r.Group("/api/v1/auth")
	auth.Use(noStoreMiddleware())
	{
		auth.GET("/initialization", func(c *gin.Context) {
			state, err := models.LoadAuthState(db)
			if err != nil {
				// 原先回 {"code":"AUTH_UNAVAILABLE","data":{"state":"unavailable"}}：
				// 该 data 在应用内**不可达** —— 503 会被 axios 当错误抛出，前端拦截器
				// 只读 message（client.ts:80），Login.vue 又是 .catch() 兜底。
				// 故机器可读原因改走 envelope 的 error_code 字段，不再伪造 data。
				ErrorWithCode(c, http.StatusServiceUnavailable, "AUTH_UNAVAILABLE", "auth state unavailable")
				return
			}
			// Fresh database: persist the uninitialized row so the
			// POST /initialize endpoint can find it.
			if state.State == models.AuthStateUninitialized {
				if err := models.InstallAuthState(db); err != nil {
					ErrorWithCode(c, http.StatusServiceUnavailable, "AUTH_UNAVAILABLE", "auth state unavailable")
					return
				}
			}
			Success(c, gin.H{"state": state.State})
		})
		auth.POST("/initialize", func(c *gin.Context) {
			ipKey := "auth:initialize:ip:" + c.ClientIP()
			if blocked, retry := initIPLimiter.Blocked(ipKey); blocked {
				abortRetryAfter(c, retry)
				return
			}
			var request struct {
				Credential string `json:"credential" binding:"required"`
				Username   string `json:"username" binding:"required"`
				Password   string `json:"password" binding:"required"`
				Email      string `json:"email"`
			}
			if err := c.ShouldBindJSON(&request); err != nil {
				Error(c, http.StatusBadRequest, "invalid initialization request")
				return
			}
			user, err := authservice.InitializeSystem(db, authservice.InitializeRequest{Credential: request.Credential, Username: request.Username, Password: request.Password, Email: request.Email})
			if err != nil {
				initIPLimiter.AllowKeys(ipKey)
				ErrorWithCode(c, http.StatusConflict, "AUTH_INITIALIZATION_REJECTED", "initialization rejected")
				return
			}
			initIPLimiter.ResetKeys(ipKey)
			SuccessWithCodeMsg(c, http.StatusCreated, gin.H{"id": user.ID, "username": user.Username}, "initialized")
		})
		auth.POST("/login", func(c *gin.Context) {
			var req LoginRequest
			if err := c.ShouldBindJSON(&req); err != nil {
				Error(c, http.StatusBadRequest, "username and password required")
				return
			}
			ip := c.ClientIP()
			keys := authservice.LoginLimiterKeys(ip, req.Username)
			ipGlobalKey := "auth:login:ip:" + ip
			user, err := authservice.AuthenticateSingleUser(db, req.Username, req.Password)
			if err != nil {
				// 只对失败尝试计数：已锁定的失败尝试直接 429；正确口令仍可通过并重置计数（防误锁真实用户）。
				allowed, retry, _ := limiter.AllowFailure(c.Request.Context(), ip, req.Username)
				ipAllowed, ipRetry := loginIPLimiter.AllowKeys(ipGlobalKey)
				blocked := !allowed || !ipAllowed
				reason := "bad_credentials"
				if blocked {
					reason = "rate_limited"
				}
				authAudit(db, c, "auth.login.failed", "failure", "anonymous", nil, map[string]interface{}{"username": strings.TrimSpace(req.Username), "reason": reason})
				if blocked {
					if allowed {
						retry = ipRetry
					}
					abortRetryAfter(c, retry)
					return
				}
				Error(c, http.StatusUnauthorized, "用户名或密码错误")
				return
			}
			limiter.ResetKeys(keys...)
			loginIPLimiter.ResetKeys(ipGlobalKey)
			status, err := mfaSvc.Status(user.ID)
			if err != nil {
				Error(c, http.StatusInternalServerError, "failed to load security settings")
				return
			}
			if status.Enabled {
				rawToken, expiresAt, err := mfaSvc.CreateLoginChallenge(user.ID, req.keepLogin())
				if err != nil {
					Error(c, http.StatusInternalServerError, "failed to create login challenge")
					return
				}
				Success(c, LoginResponse{MfaRequired: true, MfaToken: rawToken, ExpiresIn: int(time.Until(expiresAt).Seconds())})
				return
			}
			kind := models.SessionKindStandard
			if req.keepLogin() {
				kind = models.SessionKindKeepLogin
			}
			token, sess, err := sessionSvc.Issue(user, authservice.SessionCreateOptions{Kind: kind, KeepLogin: req.keepLogin(), LoginMethod: "password", IP: ip, UserAgent: c.Request.UserAgent()})
			if err != nil {
				Error(c, http.StatusInternalServerError, "failed to create session")
				return
			}
			setSessionCookie(c, token, sess.Kind)
			authAudit(db, c, "auth.login.succeeded", "success", "admin", &user, map[string]interface{}{"method": "password", "keep_login": req.keepLogin(), "session_id": sess.ID, "trusted": false})
			Success(c, LoginResponse{Token: token, User: &LoginUser{ID: user.ID, Username: user.Username, Email: user.Email}, Session: sessionSummary(sess)})
		})
		auth.POST("/login/2fa", func(c *gin.Context) {
			var req struct {
				MfaToken string `json:"mfa_token" binding:"required"`
				Code     string `json:"code" binding:"required"`
			}
			if err := c.ShouldBindJSON(&req); err != nil {
				Error(c, http.StatusBadRequest, "mfa_token and code are required")
				return
			}
			ip := c.ClientIP()
			challengeKey := "auth:mfa:challenge:" + sha256HexOf(req.MfaToken)
			ipKey := "auth:mfa:ip:" + ip
			result, err := mfaSvc.VerifyLoginChallenge(req.MfaToken, req.Code)
			if err != nil {
				reason := "invalid_code"
				if errors.Is(err, authservice.ErrMFAChallengeExpired) {
					reason = "challenge_expired"
				} else if errors.Is(err, authservice.ErrMFAChallengeLocked) {
					reason = "locked"
				}
				reject429 := false
				var retry time.Duration
				if !errors.Is(err, authservice.ErrMFAChallengeExpired) {
					if ok, d := mfaChallengeLimiter.AllowKeys(challengeKey); !ok {
						reject429 = true
						retry = d
					}
					if ok, d := mfaIPLimiter.AllowKeys(ipKey); !ok {
						reject429 = true
						if d > retry {
							retry = d
						}
					}
				}
				authAudit(db, c, "auth.mfa.verify_failed", "failure", "anonymous", nil, map[string]interface{}{"reason": reason})
				if reject429 {
					abortRetryAfter(c, retry)
					return
				}
				switch {
				case errors.Is(err, authservice.ErrMFAChallengeExpired):
					ErrorWithCode(c, http.StatusGone, "MFA_CHALLENGE_EXPIRED", "verification expired, please sign in again")
				case errors.Is(err, authservice.ErrMFAChallengeLocked):
					ErrorWithCode(c, http.StatusTooManyRequests, "MFA_CHALLENGE_LOCKED", "too many verification attempts")
				default:
					ErrorWithCode(c, http.StatusUnauthorized, "MFA_INVALID_CODE", "invalid verification code")
				}
				return
			}
			mfaChallengeLimiter.ResetKeys(challengeKey)
			mfaIPLimiter.ResetKeys(ipKey)
			user, err := authservice.LoadActiveSubject(db, result.UserID)
			if err != nil {
				Error(c, http.StatusUnauthorized, "invalid or expired token")
				return
			}
			method := authservice.MfaMethodPassword2FA
			if result.Method == authservice.MfaMethodRecovery {
				method = "recovery_code"
			}
			token, sess, err := sessionSvc.Issue(user, authservice.SessionCreateOptions{Kind: models.SessionKindTrusted, KeepLogin: result.KeepLoginPref, LoginMethod: method, IP: ip, UserAgent: c.Request.UserAgent()})
			if err != nil {
				Error(c, http.StatusInternalServerError, "failed to create session")
				return
			}
			setSessionCookie(c, token, sess.Kind)
			meta := map[string]interface{}{"method": method, "keep_login": result.KeepLoginPref, "session_id": sess.ID, "trusted": true}
			authAudit(db, c, "auth.login.succeeded", "success", "admin", &user, meta)
			if result.Method == authservice.MfaMethodRecovery {
				authAudit(db, c, "auth.mfa.recovery_code_used", "success", "admin", &user, nil)
			}
			Success(c, LoginResponse{Token: token, User: &LoginUser{ID: user.ID, Username: user.Username, Email: user.Email}, Session: sessionSummary(sess)})
		})
	}
}
