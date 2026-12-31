package models

import "time"

// MfaPurposeLogin 是登录挑战的用途字面量（后续如新增其他用途在此枚举）。
const MfaPurposeLogin = "login"

// MfaCredential 保存 TOTP 密钥（AES-GCM 密文）与启用/待确认状态。
// ConfirmedAt 为 NULL 时处于待确认阶段，SetupExpiresAt 限制确认窗口。
type MfaCredential struct {
	UserID           uint       `gorm:"primaryKey" json:"user_id"`
	SecretCiphertext string     `gorm:"size:512;not null" json:"-"`
	ConfirmedAt      *time.Time `json:"confirmed_at,omitempty"`
	SetupExpiresAt   *time.Time `json:"setup_expires_at,omitempty"`
	LastUsedStep     int64      `gorm:"not null;default:0" json:"-"`
	CreatedAt        time.Time  `json:"created_at"`
	UpdatedAt        time.Time  `json:"updated_at"`
}

// MfaRecoveryCode 是一次性恢复码：仅保存 HMAC-SHA256 哈希，UsedAt 标记已消费。
type MfaRecoveryCode struct {
	ID        uint64     `gorm:"primaryKey" json:"id"`
	UserID    uint       `gorm:"not null;index" json:"user_id"`
	CodeHash  string     `gorm:"size:64;not null" json:"-"`
	UsedAt    *time.Time `json:"used_at,omitempty"`
	CreatedAt time.Time  `json:"created_at"`
}

// MfaChallenge 是 2FA 登录挑战：token_hash 为主键（只保存 SHA-256，不存原始 token）。
type MfaChallenge struct {
	TokenHash      string     `gorm:"primaryKey;size:64" json:"-"`
	UserID         uint       `gorm:"not null;index" json:"user_id"`
	Purpose        string     `gorm:"size:24;not null" json:"purpose"`
	KeepLoginPref  bool       `gorm:"not null;default:false" json:"-"`
	ExpiresAt      time.Time  `gorm:"index;not null" json:"expires_at"`
	ConsumedAt     *time.Time `json:"consumed_at,omitempty"`
	FailedAttempts int        `gorm:"not null;default:0" json:"failed_attempts"`
	CreatedAt      time.Time  `json:"created_at"`
}
