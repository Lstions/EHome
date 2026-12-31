package models

import "time"

// 会话类型（AuthSession.Kind）。
//   - standard  ：普通登录，24 小时绝对过期，浏览器会话 Cookie
//   - keep_login：勾选「保持登录」，30 天绝对过期，持久 Cookie
//   - trusted   ：通过 2FA 验证的设备会话，expires_at 为 NULL（永不过期）
const (
	SessionKindStandard  = "standard"
	SessionKindKeepLogin = "keep_login"
	SessionKindTrusted   = "trusted"
)

// AuthSession 是服务端会话记录：JWT 中的 sid 指向本行。
// 每次请求都会校验 revoked_at / expires_at，因此可按设备单独撤销。
type AuthSession struct {
	ID               string     `gorm:"primaryKey;size:64" json:"id"`
	UserID           uint       `gorm:"not null;index:idx_auth_sessions_user_revoked" json:"user_id"`
	Kind             string     `gorm:"size:16;not null" json:"kind"`
	KeepLoginPref    bool       `gorm:"not null;default:false" json:"keep_login_pref"`
	LoginMethod      string     `gorm:"size:24;not null" json:"login_method"`
	ExpiresAt        *time.Time `json:"expires_at,omitempty"`
	CreatedAt        time.Time  `json:"created_at"`
	LastSeenAt       time.Time  `json:"last_seen_at"`
	TokenRefreshedAt time.Time  `gorm:"not null" json:"token_refreshed_at"`
	RevokedAt        *time.Time `gorm:"index:idx_auth_sessions_user_revoked" json:"revoked_at,omitempty"`
	RevokeReason     string     `gorm:"size:32" json:"revoke_reason,omitempty"`
	IP               string     `gorm:"size:45" json:"ip"`
	UserAgent        string     `gorm:"size:255" json:"user_agent"`
}
