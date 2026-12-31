package auth

import (
	"errors"
	"strings"
)

// 密码策略：现代 NIST 口径——重长度上限而非复杂度。
// 下限 12 字节，上限 72 字节（bcrypt 的最大有效长度）。
const (
	PasswordMinLength = 12
	PasswordMaxBytes  = 72
)

var (
	ErrPasswordTooShort   = errors.New("password must be at least 12 bytes")
	ErrPasswordTooLong    = errors.New("password must be at most 72 bytes (bcrypt limit)")
	ErrPasswordEqualsUser = errors.New("password must not equal the username")
)

// ValidatePassword 校验新设置的密码（初始化/改密/主机重置共用）。
// 登录校验不受此策略限制，避免存量短密码无法登录。
func ValidatePassword(username, password string) error {
	if len(password) < PasswordMinLength {
		return ErrPasswordTooShort
	}
	if len(password) > PasswordMaxBytes {
		return ErrPasswordTooLong
	}
	if username != "" && strings.EqualFold(strings.TrimSpace(username), password) {
		return ErrPasswordEqualsUser
	}
	return nil
}
