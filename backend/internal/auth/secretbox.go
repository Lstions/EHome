package auth

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"errors"
	"fmt"
	"io"
	"strings"

	"golang.org/x/crypto/hkdf"
)

var ErrMFASecretInvalid = errors.New("invalid mfa secret material")

// mfaSecretVersion 是密文格式版本前缀，便于后续升级算法。
const mfaSecretVersion = "v1"

// DeriveMFAKey 用 HKDF-SHA256 从服务端主密钥派生用途隔离的子密钥。
// 主密钥来自 EHOME_JWT_SECRET；轮换它会使存量 2FA 密钥无法解密，
// 必须先用 `ehomectl auth reset-2fa` 重置（见运维指南）。
func DeriveMFAKey(jwtSecret []byte, info string) []byte {
	key := make([]byte, 32)
	reader := hkdf.New(sha256.New, jwtSecret, []byte("ehome"), []byte(info))
	if _, err := io.ReadFull(reader, key); err != nil {
		// HKDF 读取固定长度不会失败；保守兜底返回 nil 由调用方拒绝。
		return nil
	}
	return key
}

// mfaSecretAAD 把密文与用户 ID 绑定，防止跨用户密文替换。
func mfaSecretAAD(userID uint) []byte {
	return []byte(fmt.Sprintf("ehome:mfa:%d:%s", userID, mfaSecretVersion))
}

// EncryptMFACompact 用 AES-256-GCM 加密 TOTP 密钥，格式 `v1.<base64url(nonce||ciphertext)>`。
func EncryptMFASecret(key []byte, userID uint, plaintext []byte) (string, error) {
	if len(key) != 32 {
		return "", ErrMFASecretInvalid
	}
	block, err := aes.NewCipher(key)
	if err != nil {
		return "", err
	}
	gcm, err := cipher.NewGCM(block)
	if err != nil {
		return "", err
	}
	nonce := make([]byte, gcm.NonceSize())
	if _, err := rand.Read(nonce); err != nil {
		return "", err
	}
	ciphertext := gcm.Seal(nil, nonce, plaintext, mfaSecretAAD(userID))
	payload := append(nonce, ciphertext...)
	return mfaSecretVersion + "." + base64.RawURLEncoding.EncodeToString(payload), nil
}

// DecryptMFASecret 解密 EncryptMFASecret 生成的密文。
// 任何格式/密钥/认证失败都返回 ErrMFASecretInvalid（不泄露细节）。
func DecryptMFASecret(key []byte, userID uint, encoded string) ([]byte, error) {
	if len(key) != 32 {
		return nil, ErrMFASecretInvalid
	}
	prefix, payload, ok := strings.Cut(encoded, ".")
	if !ok || prefix != mfaSecretVersion {
		return nil, ErrMFASecretInvalid
	}
	raw, err := base64.RawURLEncoding.DecodeString(payload)
	if err != nil {
		return nil, ErrMFASecretInvalid
	}
	block, err := aes.NewCipher(key)
	if err != nil {
		return nil, ErrMFASecretInvalid
	}
	gcm, err := cipher.NewGCM(block)
	if err != nil {
		return nil, ErrMFASecretInvalid
	}
	if len(raw) < gcm.NonceSize() {
		return nil, ErrMFASecretInvalid
	}
	nonce, ciphertext := raw[:gcm.NonceSize()], raw[gcm.NonceSize():]
	plaintext, err := gcm.Open(nil, nonce, ciphertext, mfaSecretAAD(userID))
	if err != nil {
		return nil, ErrMFASecretInvalid
	}
	return plaintext, nil
}
