package auth

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"math"
	"strings"
	"time"

	"ehome/backend/internal/audit"
	"ehome/backend/internal/models"

	"gorm.io/gorm"
)

// 2FA 参数：setup 待确认 10 分钟、登录挑战 5 分钟、每挑战最多 5 次尝试、10 个恢复码。
const (
	MFAIssuer               = "EHomeSystem"
	MfaSetupTTL             = 10 * time.Minute
	MfaChallengeTTL         = 5 * time.Minute
	MfaChallengeMaxAttempts = 5
	MfaRecoveryCodeCount    = 10
)

// 验证方式字面量（写入会话的 login_method / 审计 metadata）。
const (
	MfaMethodTotp        = "totp"
	MfaMethodRecovery    = "recovery_code"
	MfaMethodPassword2FA = "password_2fa"
)

var (
	ErrMFANotEnabled         = errors.New("mfa not enabled")
	ErrMFAAlreadyEnabled     = errors.New("mfa already enabled")
	ErrMFASetupExpired       = errors.New("mfa setup expired")
	ErrMFAInvalidCode        = errors.New("invalid mfa code")
	ErrMFAChallengeExpired   = errors.New("mfa challenge expired")
	ErrMFAChallengeLocked    = errors.New("mfa challenge locked")
	ErrMFAVerificationFailed = errors.New("mfa verification failed")
)

// MFAStatus 是对外暴露的 2FA 状态（不含密钥/哈希）。
type MFAStatus struct {
	Enabled                bool       `json:"enabled"`
	ConfirmedAt            *time.Time `json:"confirmed_at,omitempty"`
	RecoveryCodesRemaining int        `json:"recovery_codes_remaining"`
}

// MFAChallengeResult 是登录挑战验证成功的结果。
type MFAChallengeResult struct {
	UserID        uint
	KeepLoginPref bool
	Method        string // totp | recovery_code
}

// MFAService 管理 TOTP 密钥、恢复码、登录挑战与启用/关闭流程。
type MFAService struct {
	db          *gorm.DB
	totpKey     []byte
	recoveryKey []byte
	now         func() time.Time
}

func NewMFAService(db *gorm.DB, jwtSecret []byte) *MFAService {
	return &MFAService{
		db:          db,
		totpKey:     DeriveMFAKey(jwtSecret, "ehome/mfa/totp-secret/v1"),
		recoveryKey: DeriveMFAKey(jwtSecret, "ehome/mfa/recovery-code/v1"),
		now:         time.Now,
	}
}

// NewMFAServiceWithClock 供测试注入固定时间源。
func NewMFAServiceWithClock(db *gorm.DB, jwtSecret []byte, now func() time.Time) *MFAService {
	s := NewMFAService(db, jwtSecret)
	s.now = now
	return s
}

// Status 返回 2FA 启用状态与恢复码剩余数量。
func (s *MFAService) Status(userID uint) (MFAStatus, error) {
	var cred models.MfaCredential
	err := s.db.Where("user_id = ?", userID).First(&cred).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return MFAStatus{}, nil
	}
	if err != nil {
		return MFAStatus{}, err
	}
	status := MFAStatus{Enabled: cred.ConfirmedAt != nil, ConfirmedAt: cred.ConfirmedAt}
	if status.Enabled {
		var count int64
		if err := s.db.Model(&models.MfaRecoveryCode{}).Where("user_id = ? AND used_at IS NULL", userID).Count(&count).Error; err != nil {
			return MFAStatus{}, err
		}
		status.RecoveryCodesRemaining = int(count)
	}
	return status, nil
}

// BeginSetup 生成新的待确认 TOTP 密钥并持久化（覆盖未确认的旧 setup）。
func (s *MFAService) BeginSetup(userID uint, username string) (secret string, otpauthURI string, expiresAt time.Time, err error) {
	now := s.now().UTC()
	var existing models.MfaCredential
	err = s.db.Where("user_id = ?", userID).First(&existing).Error
	if err == nil && existing.ConfirmedAt != nil {
		return "", "", time.Time{}, ErrMFAAlreadyEnabled
	}
	if err != nil && !errors.Is(err, gorm.ErrRecordNotFound) {
		return "", "", time.Time{}, err
	}
	raw, base32Secret, err := GenerateTotpSecret()
	if err != nil {
		return "", "", time.Time{}, err
	}
	ciphertext, err := EncryptMFASecret(s.totpKey, userID, raw)
	if err != nil {
		return "", "", time.Time{}, err
	}
	expiresAt = now.Add(MfaSetupTTL)
	cred := models.MfaCredential{
		UserID:           userID,
		SecretCiphertext: ciphertext,
		SetupExpiresAt:   &expiresAt,
		CreatedAt:        now,
		UpdatedAt:        now,
	}
	if err := s.db.Transaction(func(tx *gorm.DB) error {
		if err := tx.Where("user_id = ?", userID).Delete(&models.MfaCredential{}).Error; err != nil {
			return err
		}
		return tx.Create(&cred).Error
	}); err != nil {
		return "", "", time.Time{}, err
	}
	return base32Secret, OtpauthURI(MFAIssuer, username, base32Secret), expiresAt, nil
}

// loadCredentialTx 在事务内加载凭证（确认状态由调用方检查）。
func loadCredentialTx(tx *gorm.DB, userID uint) (models.MfaCredential, error) {
	var cred models.MfaCredential
	if err := tx.Where("user_id = ?", userID).First(&cred).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return models.MfaCredential{}, ErrMFANotEnabled
		}
		return models.MfaCredential{}, err
	}
	return cred, nil
}

// verifyCredentialCodeTx 校验验证码并消费防重放状态（TOTP 时间步 / 恢复码一次性）。
// allowRecovery=false 时只接受 TOTP（用于重新生成恢复码等管理操作）。
func (s *MFAService) verifyCredentialCodeTx(tx *gorm.DB, cred *models.MfaCredential, code string, now time.Time, allowRecovery bool) (string, error) {
	code = strings.TrimSpace(code)
	if len(code) == TotpDigits && isAllDigits(code) {
		secret, err := DecryptMFASecret(s.totpKey, cred.UserID, cred.SecretCiphertext)
		if err != nil {
			return "", ErrMFAInvalidCode
		}
		step, ok := VerifyTotpCode(secret, code, now, cred.LastUsedStep)
		if !ok {
			return "", ErrMFAInvalidCode
		}
		res := tx.Model(&models.MfaCredential{}).Where("user_id = ? AND last_used_step < ?", cred.UserID, step).
			UpdateColumn("last_used_step", step)
		if res.Error != nil {
			return "", res.Error
		}
		if res.RowsAffected != 1 {
			// 并发重放：另一个请求已消费该时间步。
			return "", ErrMFAInvalidCode
		}
		cred.LastUsedStep = step
		return MfaMethodTotp, nil
	}
	if !allowRecovery {
		return "", ErrMFAInvalidCode
	}
	normalized := NormalizeRecoveryCode(code)
	if len(normalized) != recoveryCodeLength {
		return "", ErrMFAInvalidCode
	}
	computed := HashRecoveryCode(s.recoveryKey, normalized)
	var codes []models.MfaRecoveryCode
	if err := tx.Where("user_id = ? AND used_at IS NULL", cred.UserID).Find(&codes).Error; err != nil {
		return "", err
	}
	for _, row := range codes {
		if !EqualRecoveryHash(row.CodeHash, computed) {
			continue
		}
		res := tx.Model(&models.MfaRecoveryCode{}).Where("id = ? AND used_at IS NULL", row.ID).
			UpdateColumn("used_at", now)
		if res.Error != nil {
			return "", res.Error
		}
		if res.RowsAffected != 1 {
			return "", ErrMFAInvalidCode
		}
		return MfaMethodRecovery, nil
	}
	return "", ErrMFAInvalidCode
}

func isAllDigits(s string) bool {
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}

// replaceRecoveryCodesTx 删除旧恢复码并写入新一批（返回明文，仅供一次性展示）。
func (s *MFAService) replaceRecoveryCodesTx(tx *gorm.DB, userID uint, now time.Time) ([]string, error) {
	if err := tx.Where("user_id = ?", userID).Delete(&models.MfaRecoveryCode{}).Error; err != nil {
		return nil, err
	}
	codes, err := GenerateRecoveryCodes(MfaRecoveryCodeCount)
	if err != nil {
		return nil, err
	}
	rows := make([]models.MfaRecoveryCode, 0, len(codes))
	for _, code := range codes {
		rows = append(rows, models.MfaRecoveryCode{
			UserID:    userID,
			CodeHash:  HashRecoveryCode(s.recoveryKey, NormalizeRecoveryCode(code)),
			CreatedAt: now,
		})
	}
	if err := tx.Create(&rows).Error; err != nil {
		return nil, err
	}
	return codes, nil
}

// ConfirmSetup 用待确认密钥的 TOTP 码确认启用 2FA，并生成一批恢复码（一次性返回明文）。
func (s *MFAService) ConfirmSetup(userID uint, code string) ([]string, error) {
	var recoveryCodes []string
	err := s.db.Transaction(func(tx *gorm.DB) error {
		cred, err := loadCredentialTx(tx, userID)
		if err != nil {
			return err
		}
		if cred.ConfirmedAt != nil {
			return ErrMFAAlreadyEnabled
		}
		now := s.now().UTC()
		if cred.SetupExpiresAt == nil || now.After(*cred.SetupExpiresAt) {
			return ErrMFASetupExpired
		}
		if _, err := s.verifyCredentialCodeTx(tx, &cred, code, now, false); err != nil {
			return err
		}
		if err := tx.Model(&models.MfaCredential{}).Where("user_id = ?", userID).Updates(map[string]interface{}{
			"confirmed_at":     now,
			"setup_expires_at": nil,
			"updated_at":       now,
		}).Error; err != nil {
			return err
		}
		codes, err := s.replaceRecoveryCodesTx(tx, userID, now)
		if err != nil {
			return err
		}
		recoveryCodes = codes
		return nil
	})
	return recoveryCodes, err
}

// verifyCode 在事务内校验已启用 2FA 的验证码。
func (s *MFAService) verifyCode(userID uint, code string, allowRecovery bool) error {
	return s.db.Transaction(func(tx *gorm.DB) error {
		cred, err := loadCredentialTx(tx, userID)
		if err != nil {
			return err
		}
		if cred.ConfirmedAt == nil {
			return ErrMFANotEnabled
		}
		_, err = s.verifyCredentialCodeTx(tx, &cred, code, s.now().UTC(), allowRecovery)
		return err
	})
}

// VerifyTotp 校验当前 TOTP 码（不接受恢复码；消费时间步防重放）。
func (s *MFAService) VerifyTotp(userID uint, code string) error {
	return s.verifyCode(userID, code, false)
}

// VerifyTotpOrRecovery 校验 TOTP 或一次性恢复码（关闭 2FA 时使用）。
func (s *MFAService) VerifyTotpOrRecovery(userID uint, code string) error {
	return s.verifyCode(userID, code, true)
}

// Disable 校验 TOTP/恢复码后删除全部 2FA 材料。
func (s *MFAService) Disable(userID uint, code string) error {
	return s.db.Transaction(func(tx *gorm.DB) error {
		cred, err := loadCredentialTx(tx, userID)
		if err != nil {
			return err
		}
		if cred.ConfirmedAt == nil {
			return ErrMFANotEnabled
		}
		if _, err := s.verifyCredentialCodeTx(tx, &cred, code, s.now().UTC(), true); err != nil {
			return err
		}
		if err := tx.Where("user_id = ?", userID).Delete(&models.MfaRecoveryCode{}).Error; err != nil {
			return err
		}
		if err := tx.Where("user_id = ?", userID).Delete(&models.MfaCredential{}).Error; err != nil {
			return err
		}
		return tx.Where("user_id = ?", userID).Delete(&models.MfaChallenge{}).Error
	})
}

// RegenerateRecoveryCodes 校验当前 TOTP 后重新生成一批恢复码（旧码全部失效）。
func (s *MFAService) RegenerateRecoveryCodes(userID uint, code string) ([]string, error) {
	var codes []string
	err := s.db.Transaction(func(tx *gorm.DB) error {
		cred, err := loadCredentialTx(tx, userID)
		if err != nil {
			return err
		}
		if cred.ConfirmedAt == nil {
			return ErrMFANotEnabled
		}
		now := s.now().UTC()
		if _, err := s.verifyCredentialCodeTx(tx, &cred, code, now, false); err != nil {
			return err
		}
		newCodes, err := s.replaceRecoveryCodesTx(tx, userID, now)
		if err != nil {
			return err
		}
		codes = newCodes
		return nil
	})
	return codes, err
}

// CreateLoginChallenge 在密码校验通过且 2FA 已启用后签发短时登录挑战。
func (s *MFAService) CreateLoginChallenge(userID uint, keepLoginPref bool) (string, time.Time, error) {
	now := s.now().UTC()
	raw := make([]byte, 24)
	if _, err := rand.Read(raw); err != nil {
		return "", time.Time{}, err
	}
	rawToken := base64.RawURLEncoding.EncodeToString(raw)
	expiresAt := now.Add(MfaChallengeTTL)
	if err := s.db.Transaction(func(tx *gorm.DB) error {
		if err := tx.Where("user_id = ? AND expires_at < ?", userID, now).Delete(&models.MfaChallenge{}).Error; err != nil {
			return err
		}
		return tx.Create(&models.MfaChallenge{
			TokenHash:     sha256Hex(rawToken),
			UserID:        userID,
			Purpose:       models.MfaPurposeLogin,
			KeepLoginPref: keepLoginPref,
			ExpiresAt:     expiresAt,
			CreatedAt:     now,
		}).Error
	}); err != nil {
		return "", time.Time{}, err
	}
	return rawToken, expiresAt, nil
}

// VerifyLoginChallenge 校验登录挑战：token 未过期/未消费/未超尝试次数，验证码为 TOTP 或一次性恢复码。
// 失败会提交失败计数（即使返回错误），避免事务回滚吞掉计数。
func (s *MFAService) VerifyLoginChallenge(rawToken, code string) (MFAChallengeResult, error) {
	var result MFAChallengeResult
	var resultErr error
	now := s.now().UTC()
	if strings.TrimSpace(rawToken) == "" {
		return result, ErrMFAChallengeExpired
	}
	tokenHash := sha256Hex(rawToken)
	err := s.db.Transaction(func(tx *gorm.DB) error {
		var ch models.MfaChallenge
		if err := tx.Where("token_hash = ?", tokenHash).First(&ch).Error; err != nil {
			if errors.Is(err, gorm.ErrRecordNotFound) {
				resultErr = ErrMFAChallengeExpired
				return nil
			}
			return err
		}
		if ch.ConsumedAt != nil || ch.Purpose != models.MfaPurposeLogin || now.After(ch.ExpiresAt) {
			resultErr = ErrMFAChallengeExpired
			return nil
		}
		if ch.FailedAttempts >= MfaChallengeMaxAttempts {
			resultErr = ErrMFAChallengeLocked
			return nil
		}
		cred, err := loadCredentialTx(tx, ch.UserID)
		if err != nil || cred.ConfirmedAt == nil {
			if err != nil && !errors.Is(err, ErrMFANotEnabled) {
				return err
			}
			// 2FA 已被关闭：挑战作废。
			if err := tx.Model(&models.MfaChallenge{}).Where("token_hash = ?", tokenHash).UpdateColumn("consumed_at", now).Error; err != nil {
				return err
			}
			resultErr = ErrMFAChallengeExpired
			return nil
		}
		method, verifyErr := s.verifyCredentialCodeTx(tx, &cred, code, now, true)
		if verifyErr != nil {
			if !errors.Is(verifyErr, ErrMFAInvalidCode) {
				return verifyErr
			}
			attempts := ch.FailedAttempts + 1
			if err := tx.Model(&models.MfaChallenge{}).Where("token_hash = ? AND consumed_at IS NULL", tokenHash).UpdateColumn("failed_attempts", attempts).Error; err != nil {
				return err
			}
			if attempts >= MfaChallengeMaxAttempts {
				resultErr = ErrMFAChallengeLocked
			} else {
				resultErr = ErrMFAInvalidCode
			}
			return nil
		}
		res := tx.Model(&models.MfaChallenge{}).Where("token_hash = ? AND consumed_at IS NULL", tokenHash).UpdateColumn("consumed_at", now)
		if res.Error != nil {
			return res.Error
		}
		if res.RowsAffected != 1 {
			resultErr = ErrMFAChallengeExpired
			return nil
		}
		result = MFAChallengeResult{UserID: ch.UserID, KeepLoginPref: ch.KeepLoginPref, Method: method}
		return nil
	})
	if err != nil {
		return MFAChallengeResult{}, err
	}
	if resultErr != nil {
		return MFAChallengeResult{}, resultErr
	}
	return result, nil
}

// Prune 清理超过 1 天的过期挑战。
func (s *MFAService) Prune(now time.Time) error {
	return s.db.Where("expires_at < ?", now.Add(-24*time.Hour)).Delete(&models.MfaChallenge{}).Error
}

// Reset2FAHostLocal 供 ehomectl 本机恢复：清除 2FA 材料、撤销全部会话、sv+1 并写审计。
func Reset2FAHostLocal(db *gorm.DB) (models.User, error) {
	var updated models.User
	err := db.Transaction(func(tx *gorm.DB) error {
		var user models.User
		if err := tx.Where("subject_key = ? AND retired_at IS NULL AND enabled = ?", models.SystemAdminSubjectKey, true).First(&user).Error; err != nil {
			return err
		}
		if err := tx.Where("user_id = ?", user.ID).Delete(&models.MfaCredential{}).Error; err != nil {
			return err
		}
		if err := tx.Where("user_id = ?", user.ID).Delete(&models.MfaRecoveryCode{}).Error; err != nil {
			return err
		}
		if err := tx.Where("user_id = ?", user.ID).Delete(&models.MfaChallenge{}).Error; err != nil {
			return err
		}
		if user.SessionVersion >= math.MaxInt64 {
			return ErrSessionVersionOverflow
		}
		now := time.Now().UTC()
		result := tx.Model(&models.User{}).Where("id = ? AND session_version = ?", user.ID, user.SessionVersion).
			UpdateColumn("session_version", gorm.Expr("session_version + 1"))
		if result.Error != nil {
			return result.Error
		}
		if result.RowsAffected != 1 {
			return gorm.ErrInvalidTransaction
		}
		if err := tx.First(&updated, user.ID).Error; err != nil {
			return err
		}
		if err := writeRevocationOutbox(tx, updated, "host_2fa_reset"); err != nil {
			return err
		}
		if err := revokeSessionsTx(tx, updated.ID, "host_2fa_reset", now); err != nil {
			return err
		}
		return audit.NewWriter(tx).Write(audit.Event{ActorType: "system", ActorSnapshot: "ehomectl", EventName: "auth.2fa.reset_host_local", Result: "success", TargetType: "account", TargetID: fmt.Sprint(updated.ID)})
	})
	return updated, err
}

// sha256Hex 计算字符串的 SHA-256 十六进制摘要（挑战 token 只存哈希）。
func sha256Hex(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}
