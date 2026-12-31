package api

import (
	"errors"
	"net/http"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// sessionListItem 是登录设备列表项（不暴露令牌/哈希）。
type sessionListItem struct {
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

// currentSessionID 读取会话中间件注入的当前会话 ID。
func currentSessionID(c *gin.Context) string {
	value, exists := c.Get("session_id")
	if !exists {
		return ""
	}
	sid, _ := value.(string)
	return sid
}

// registerAccountSecurityRoutes 注册登录设备管理与 2FA 管理端点。
func registerAccountSecurityRoutes(v1 *gin.RouterGroup, db *gorm.DB, sessionSvc *authservice.SessionService, mfaSvc *authservice.MFAService) {
	sec := v1.Group("")
	sec.Use(noStoreMiddleware())

	sec.GET("/account/sessions", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		sessions, err := sessionSvc.ListActive(user.ID)
		if err != nil {
			Error(c, http.StatusInternalServerError, "failed to list sessions")
			return
		}
		current := currentSessionID(c)
		items := make([]sessionListItem, 0, len(sessions))
		for _, s := range sessions {
			items = append(items, sessionListItem{
				ID:          s.ID,
				Current:     s.ID == current,
				Kind:        s.Kind,
				Trusted:     s.Kind == models.SessionKindTrusted,
				LoginMethod: s.LoginMethod,
				IP:          s.IP,
				UserAgent:   s.UserAgent,
				CreatedAt:   s.CreatedAt,
				LastSeenAt:  s.LastSeenAt,
				ExpiresAt:   s.ExpiresAt,
			})
		}
		Success(c, gin.H{"items": items})
	})

	sec.DELETE("/account/sessions/:id", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		target := c.Param("id")
		if target == "" {
			Error(c, http.StatusBadRequest, "session id is required")
			return
		}
		err := sessionSvc.Revoke(user.ID, target, "user_revoked")
		if errors.Is(err, authservice.ErrSessionNotFound) {
			ErrorWithCode(c, http.StatusNotFound, "SESSION_NOT_FOUND", "session not found")
			return
		}
		if err != nil {
			Error(c, http.StatusInternalServerError, "failed to revoke session")
			return
		}
		if target == currentSessionID(c) {
			clearSessionCookie(c)
		}
		notifySessionRevoked(target)
		authAudit(db, c, "auth.session.revoked", "success", "admin", &user, map[string]interface{}{"session_id": target, "reason": "user_revoked"})
		Success(c, gin.H{"ok": true})
	})

	sec.GET("/account/2fa", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		status, err := mfaSvc.Status(user.ID)
		if err != nil {
			Error(c, http.StatusInternalServerError, "failed to load 2fa status")
			return
		}
		Success(c, status)
	})

	sec.POST("/account/2fa/setup", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		var req struct {
			Password string `json:"password" binding:"required"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			Error(c, http.StatusBadRequest, "password is required")
			return
		}
		if err := authservice.VerifyPassword(user, req.Password); err != nil {
			ErrorWithCode(c, http.StatusForbidden, "INVALID_PASSWORD", "invalid password")
			return
		}
		secret, uri, expiresAt, err := mfaSvc.BeginSetup(user.ID, user.Username)
		if err != nil {
			if errors.Is(err, authservice.ErrMFAAlreadyEnabled) {
				ErrorWithCode(c, http.StatusConflict, "MFA_ALREADY_ENABLED", "two-factor authentication is already enabled")
				return
			}
			Error(c, http.StatusInternalServerError, "failed to begin two-factor setup")
			return
		}
		authAudit(db, c, "auth.mfa.setup_started", "success", "admin", &user, nil)
		Success(c, gin.H{"secret": secret, "otpauth_uri": uri, "expires_at": expiresAt})
	})

	sec.POST("/account/2fa/enable", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		var req struct {
			Code string `json:"code" binding:"required"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			Error(c, http.StatusBadRequest, "verification code is required")
			return
		}
		codes, err := mfaSvc.ConfirmSetup(user.ID, req.Code)
		if err != nil {
			switch {
			case errors.Is(err, authservice.ErrMFAAlreadyEnabled):
				ErrorWithCode(c, http.StatusConflict, "MFA_ALREADY_ENABLED", "two-factor authentication is already enabled")
			case errors.Is(err, authservice.ErrMFASetupExpired):
				ErrorWithCode(c, http.StatusGone, "MFA_SETUP_EXPIRED", "setup expired, please start again")
			case errors.Is(err, authservice.ErrMFAInvalidCode):
				ErrorWithCode(c, http.StatusUnprocessableEntity, "MFA_INVALID_CODE", "invalid verification code")
			case errors.Is(err, authservice.ErrMFANotEnabled):
				ErrorWithCode(c, http.StatusConflict, "MFA_NOT_ENABLED", "two-factor setup has not been started")
			default:
				Error(c, http.StatusInternalServerError, "failed to enable two-factor authentication")
			}
			return
		}
		sid := currentSessionID(c)
		token, sess, err := sessionSvc.PromoteTrusted(user, sid)
		if err != nil {
			Error(c, http.StatusInternalServerError, "failed to update current session")
			return
		}
		setSessionCookie(c, token, sess.Kind)
		authAudit(db, c, "auth.mfa.enabled", "success", "admin", &user, nil)
		Success(c, gin.H{"recovery_codes": codes})
	})

	sec.POST("/account/2fa/disable", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		var req struct {
			Password string `json:"password" binding:"required"`
			Code     string `json:"code" binding:"required"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			Error(c, http.StatusBadRequest, "password and verification code are required")
			return
		}
		if err := authservice.VerifyPassword(user, req.Password); err != nil {
			ErrorWithCode(c, http.StatusForbidden, "INVALID_PASSWORD", "invalid password")
			return
		}
		err := mfaSvc.Disable(user.ID, req.Code)
		if err != nil {
			switch {
			case errors.Is(err, authservice.ErrMFANotEnabled):
				ErrorWithCode(c, http.StatusConflict, "MFA_NOT_ENABLED", "two-factor authentication is not enabled")
			case errors.Is(err, authservice.ErrMFAInvalidCode):
				ErrorWithCode(c, http.StatusForbidden, "MFA_VERIFICATION_FAILED", "verification failed")
			default:
				Error(c, http.StatusInternalServerError, "failed to disable two-factor authentication")
			}
			return
		}
		sid := currentSessionID(c)
		if _, err := sessionSvc.RevokeTrustedExcept(user.ID, sid, "2fa_disabled"); err != nil {
			Error(c, http.StatusInternalServerError, "failed to revoke trusted sessions")
			return
		}
		newToken, sess, changed, derr := sessionSvc.DowngradeIfTrusted(user, sid)
		if derr != nil {
			// 降级失败时宁可撤销当前可信会话，也不能让「无 2FA 却永不过期」的会话残留。
			_ = sessionSvc.Revoke(user.ID, sid, "2fa_disabled")
			clearSessionCookie(c)
		} else if changed {
			setSessionCookie(c, newToken, sess.Kind)
		}
		authAudit(db, c, "auth.mfa.disabled", "success", "admin", &user, nil)
		Success(c, gin.H{"ok": true})
	})

	sec.POST("/account/2fa/recovery-codes/regenerate", func(c *gin.Context) {
		user, ok := currentSubject(c, db)
		if !ok {
			return
		}
		var req struct {
			Password string `json:"password" binding:"required"`
			Code     string `json:"code" binding:"required"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			Error(c, http.StatusBadRequest, "password and verification code are required")
			return
		}
		if err := authservice.VerifyPassword(user, req.Password); err != nil {
			ErrorWithCode(c, http.StatusForbidden, "INVALID_PASSWORD", "invalid password")
			return
		}
		codes, err := mfaSvc.RegenerateRecoveryCodes(user.ID, req.Code)
		if err != nil {
			switch {
			case errors.Is(err, authservice.ErrMFANotEnabled):
				ErrorWithCode(c, http.StatusConflict, "MFA_NOT_ENABLED", "two-factor authentication is not enabled")
			case errors.Is(err, authservice.ErrMFAInvalidCode):
				ErrorWithCode(c, http.StatusForbidden, "MFA_VERIFICATION_FAILED", "verification failed")
			default:
				Error(c, http.StatusInternalServerError, "failed to regenerate recovery codes")
			}
			return
		}
		authAudit(db, c, "auth.mfa.recovery_code_regenerated", "success", "admin", &user, map[string]interface{}{"remaining": len(codes)})
		Success(c, gin.H{"recovery_codes": codes})
	})
}
