package auth

import (
	"crypto/rand"
	"encoding/base64"
	"errors"
	"time"

	"ehome/backend/internal/models"

	"gorm.io/gorm"
)

var ErrSessionNotFound = errors.New("session not found")

// 会话有效期：普通 24 小时、保持登录固定 30 天、2FA 可信设备永不过期。
// trusted 会话 JWT/Cookie 按 400 天签发（浏览器持久 Cookie 上限附近），
// 剩余不足 30 天且距上次重签超过 24 小时时自动重签。
const (
	StandardTTL            = 24 * time.Hour
	KeepLoginTTL           = 30 * 24 * time.Hour
	TrustedTokenTTL        = 400 * 24 * time.Hour
	TrustedRefreshWindow   = 30 * 24 * time.Hour
	TrustedRefreshInterval = 24 * time.Hour
	LastSeenTouchInterval  = 5 * time.Minute
)

// SessionCreateOptions 描述一次会话签发请求。
type SessionCreateOptions struct {
	Kind        string // 空时由 KeepLogin 推导 standard/keep_login；trusted 仅由 2FA 验证后传入
	KeepLogin   bool
	LoginMethod string // password | password_2fa | recovery_code
	IP          string
	UserAgent   string
}

// SessionContext 是每次请求校验通过后的会话上下文。
type SessionContext struct {
	User           models.User
	Session        models.AuthSession
	UserID         uint
	SessionID      string
	SessionVersion int64
	TokenExpiresAt time.Time
	JTI            string
}

// SessionService 管理服务端会话行与 JWT 的签发/校验/撤销。
type SessionService struct {
	db     *gorm.DB
	secret []byte
	now    func() time.Time
}

func NewSessionService(db *gorm.DB, secret []byte) *SessionService {
	return &SessionService{db: db, secret: secret, now: time.Now}
}

// NewSessionServiceWithClock 供测试注入固定时间源。
func NewSessionServiceWithClock(db *gorm.DB, secret []byte, now func() time.Time) *SessionService {
	return &SessionService{db: db, secret: secret, now: now}
}

func randomSessionID() (string, error) {
	data := make([]byte, 24)
	if _, err := rand.Read(data); err != nil {
		return "", err
	}
	return base64.RawURLEncoding.EncodeToString(data), nil
}

func truncateString(s string, max int) string {
	if len(s) <= max {
		return s
	}
	return s[:max]
}

// Issue 创建服务端会话行并签发绑定 sid 的 JWT。
func (s *SessionService) Issue(user models.User, opt SessionCreateOptions) (string, models.AuthSession, error) {
	now := s.now().UTC()
	kind := opt.Kind
	if kind == "" {
		if opt.KeepLogin {
			kind = models.SessionKindKeepLogin
		} else {
			kind = models.SessionKindStandard
		}
	}
	var ttl time.Duration
	var expiresAt *time.Time
	switch kind {
	case models.SessionKindTrusted:
		ttl = TrustedTokenTTL
	case models.SessionKindKeepLogin:
		ttl = KeepLoginTTL
		expires := now.Add(ttl)
		expiresAt = &expires
	default:
		kind = models.SessionKindStandard
		ttl = StandardTTL
		expires := now.Add(ttl)
		expiresAt = &expires
	}
	sessionID, err := randomSessionID()
	if err != nil {
		return "", models.AuthSession{}, err
	}
	token, err := SignSessionToken(user, sessionID, s.secret, ttl, now)
	if err != nil {
		return "", models.AuthSession{}, err
	}
	sess := models.AuthSession{
		ID:               sessionID,
		UserID:           user.ID,
		Kind:             kind,
		KeepLoginPref:    opt.KeepLogin,
		LoginMethod:      opt.LoginMethod,
		ExpiresAt:        expiresAt,
		CreatedAt:        now,
		LastSeenAt:       now,
		TokenRefreshedAt: now,
		IP:               opt.IP,
		UserAgent:        truncateString(opt.UserAgent, 255),
	}
	if err := s.db.Create(&sess).Error; err != nil {
		return "", models.AuthSession{}, err
	}
	return token, sess, nil
}

// Authenticate 校验 JWT 与数据库权威状态（AuthState、用户、sv、会话行、过期）。
func (s *SessionService) Authenticate(rawToken string) (SessionContext, error) {
	now := s.now().UTC()
	claims, err := ParseSessionToken(rawToken, s.secret, now)
	if err != nil || claims.SessionID == "" {
		return SessionContext{}, ErrInvalidSession
	}
	user, err := ValidateSessionClaims(s.db, claims)
	if err != nil {
		return SessionContext{}, ErrInvalidSession
	}
	var sess models.AuthSession
	if err := s.db.Where("id = ?", claims.SessionID).First(&sess).Error; err != nil {
		return SessionContext{}, ErrInvalidSession
	}
	if sess.UserID != user.ID || sess.RevokedAt != nil {
		return SessionContext{}, ErrInvalidSession
	}
	if sess.ExpiresAt != nil && !now.Before(*sess.ExpiresAt) {
		return SessionContext{}, ErrInvalidSession
	}
	if now.Sub(sess.LastSeenAt) >= LastSeenTouchInterval {
		if err := s.db.Model(&models.AuthSession{}).Where("id = ?", sess.ID).UpdateColumn("last_seen_at", now).Error; err != nil {
			return SessionContext{}, err
		}
		sess.LastSeenAt = now
	}
	return SessionContext{
		User:           user,
		Session:        sess,
		UserID:         user.ID,
		SessionID:      sess.ID,
		SessionVersion: user.SessionVersion,
		TokenExpiresAt: claims.ExpiresAt.Time,
		JTI:            claims.ID,
	}, nil
}

// RefreshIfNeeded 为临近过期的 trusted 会话重签 JWT（同一 sid）。
func (s *SessionService) RefreshIfNeeded(ctx SessionContext) (string, bool, error) {
	if ctx.Session.Kind != models.SessionKindTrusted {
		return "", false, nil
	}
	now := s.now().UTC()
	if ctx.TokenExpiresAt.Sub(now) >= TrustedRefreshWindow {
		return "", false, nil
	}
	if now.Sub(ctx.Session.TokenRefreshedAt) < TrustedRefreshInterval {
		return "", false, nil
	}
	token, err := SignSessionToken(ctx.User, ctx.SessionID, s.secret, TrustedTokenTTL, now)
	if err != nil {
		return "", false, err
	}
	if err := s.db.Model(&models.AuthSession{}).Where("id = ?", ctx.SessionID).UpdateColumn("token_refreshed_at", now).Error; err != nil {
		return "", false, err
	}
	return token, true, nil
}

// ListActive 返回该用户所有未撤销且未过期的会话。
func (s *SessionService) ListActive(userID uint) ([]models.AuthSession, error) {
	now := s.now().UTC()
	var sessions []models.AuthSession
	err := s.db.Where("user_id = ? AND revoked_at IS NULL AND (expires_at IS NULL OR expires_at > ?)", userID, now).Order("created_at DESC").Find(&sessions).Error
	return sessions, err
}

// Revoke 撤销单个会话（只能撤销 own 用户的会话）。
func (s *SessionService) Revoke(userID uint, sessionID, reason string) error {
	now := s.now().UTC()
	res := s.db.Model(&models.AuthSession{}).Where("id = ? AND user_id = ? AND revoked_at IS NULL", sessionID, userID).
		Updates(map[string]interface{}{"revoked_at": now, "revoke_reason": reason})
	if res.Error != nil {
		return res.Error
	}
	if res.RowsAffected == 0 {
		return ErrSessionNotFound
	}
	return nil
}

// RevokeOtherSessions 撤销该用户除 keepSessionID 外的全部会话，返回撤销数量。
func (s *SessionService) RevokeOtherSessions(userID uint, keepSessionID, reason string) (int64, error) {
	now := s.now().UTC()
	res := s.db.Model(&models.AuthSession{}).Where("user_id = ? AND id <> ? AND revoked_at IS NULL", userID, keepSessionID).
		Updates(map[string]interface{}{"revoked_at": now, "revoke_reason": reason})
	return res.RowsAffected, res.Error
}

// RevokeTrustedExcept 撤销该用户除 keepSessionID 外的 trusted 会话。
func (s *SessionService) RevokeTrustedExcept(userID uint, keepSessionID, reason string) (int64, error) {
	now := s.now().UTC()
	res := s.db.Model(&models.AuthSession{}).Where("user_id = ? AND kind = ? AND id <> ? AND revoked_at IS NULL", userID, models.SessionKindTrusted, keepSessionID).
		Updates(map[string]interface{}{"revoked_at": now, "revoke_reason": reason})
	return res.RowsAffected, res.Error
}

// PromoteTrusted 在开启 2FA 后将当前会话升级为 trusted 并撤销其他会话；返回重签的 JWT。
func (s *SessionService) PromoteTrusted(user models.User, sessionID string) (string, models.AuthSession, error) {
	now := s.now().UTC()
	// 先重签令牌，签名失败时不修改任何会话状态。
	token, err := SignSessionToken(user, sessionID, s.secret, TrustedTokenTTL, now)
	if err != nil {
		return "", models.AuthSession{}, err
	}
	var sess models.AuthSession
	err = s.db.Transaction(func(tx *gorm.DB) error {
		if err := tx.Where("id = ? AND user_id = ? AND revoked_at IS NULL", sessionID, user.ID).First(&sess).Error; err != nil {
			if errors.Is(err, gorm.ErrRecordNotFound) {
				return ErrSessionNotFound
			}
			return err
		}
		if err := tx.Model(&models.AuthSession{}).Where("user_id = ? AND id <> ? AND revoked_at IS NULL", user.ID, sessionID).
			Updates(map[string]interface{}{"revoked_at": now, "revoke_reason": "2fa_enabled"}).Error; err != nil {
			return err
		}
		return tx.Model(&models.AuthSession{}).Where("id = ?", sessionID).
			Updates(map[string]interface{}{"kind": models.SessionKindTrusted, "expires_at": nil, "token_refreshed_at": now}).Error
	})
	if err != nil {
		return "", models.AuthSession{}, err
	}
	sess.Kind = models.SessionKindTrusted
	sess.ExpiresAt = nil
	sess.TokenRefreshedAt = now
	return token, sess, nil
}

// DowngradeIfTrusted 关闭 2FA 后把当前 trusted 会话降级为普通/保持登录会话；
// 返回 changed=false 表示当前会话本来就不是 trusted。
func (s *SessionService) DowngradeIfTrusted(user models.User, sessionID string) (string, models.AuthSession, bool, error) {
	now := s.now().UTC()
	var sess models.AuthSession
	if err := s.db.Where("id = ? AND user_id = ? AND revoked_at IS NULL", sessionID, user.ID).First(&sess).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return "", models.AuthSession{}, false, ErrSessionNotFound
		}
		return "", models.AuthSession{}, false, err
	}
	if sess.Kind != models.SessionKindTrusted {
		return "", sess, false, nil
	}
	newKind := models.SessionKindStandard
	ttl := StandardTTL
	if sess.KeepLoginPref {
		newKind = models.SessionKindKeepLogin
		ttl = KeepLoginTTL
	}
	expiresAt := now.Add(ttl)
	token, err := SignSessionToken(user, sessionID, s.secret, ttl, now)
	if err != nil {
		return "", models.AuthSession{}, false, err
	}
	if err := s.db.Model(&models.AuthSession{}).Where("id = ?", sessionID).
		Updates(map[string]interface{}{"kind": newKind, "expires_at": expiresAt, "token_refreshed_at": now}).Error; err != nil {
		return "", models.AuthSession{}, false, err
	}
	sess.Kind = newKind
	sess.ExpiresAt = &expiresAt
	sess.TokenRefreshedAt = now
	return token, sess, true, nil
}

// ValidateSessionID 供 WebSocket 复核：会话未撤销、未过期、用户与 sv 仍有效。
func (s *SessionService) ValidateSessionID(sessionID string, userID uint, sv int64) bool {
	if sessionID == "" {
		return false
	}
	state, err := models.LoadAuthState(s.db)
	if err != nil || state.State != models.AuthStateInitialized {
		return false
	}
	var user models.User
	if err := s.db.Where("id = ? AND subject_key = ? AND retired_at IS NULL AND enabled = ?", userID, models.SystemAdminSubjectKey, true).First(&user).Error; err != nil {
		return false
	}
	if user.SessionVersion != sv {
		return false
	}
	var sess models.AuthSession
	if err := s.db.Where("id = ? AND user_id = ? AND revoked_at IS NULL", sessionID, userID).First(&sess).Error; err != nil {
		return false
	}
	now := s.now().UTC()
	if sess.ExpiresAt != nil && !now.Before(*sess.ExpiresAt) {
		return false
	}
	return true
}

// Prune 清理已过期超过 7 天或已撤销超过 30 天的会话行。
func (s *SessionService) Prune(now time.Time) error {
	return s.db.Where("(expires_at IS NOT NULL AND expires_at < ?) OR (revoked_at IS NOT NULL AND revoked_at < ?)",
		now.Add(-7*24*time.Hour), now.Add(-30*24*time.Hour)).Delete(&models.AuthSession{}).Error
}

// revokeSessionsTx 在事务内撤销某用户全部未撤销会话行（供改密/全量撤销复用）。
func revokeSessionsTx(tx *gorm.DB, userID uint, reason string, now time.Time) error {
	return tx.Model(&models.AuthSession{}).Where("user_id = ? AND revoked_at IS NULL", userID).
		Updates(map[string]interface{}{"revoked_at": now, "revoke_reason": reason}).Error
}

// LoadActiveSubject 按 ID 加载唯一活动管理员主体（2FA 登录完成后签发会话用）。
func LoadActiveSubject(db *gorm.DB, userID uint) (models.User, error) {
	state, err := models.LoadAuthState(db)
	if err != nil || state.State != models.AuthStateInitialized {
		return models.User{}, ErrInvalidSession
	}
	var user models.User
	if err := db.Where("id = ? AND subject_key = ? AND retired_at IS NULL AND enabled = ?", userID, models.SystemAdminSubjectKey, true).First(&user).Error; err != nil {
		return models.User{}, ErrInvalidSession
	}
	return user, nil
}
