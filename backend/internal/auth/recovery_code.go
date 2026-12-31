package auth

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"strings"
)

// recoveryAlphabet 去掉易混淆字符（0/O/1/I），共 32 个字符。
const recoveryAlphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"

// recoveryCodeLength 单个恢复码有效字符数（不含连字符），10 位 ≈ 50 bit 熵。
const recoveryCodeLength = 10

var ErrRecoveryCodeGenerate = errors.New("failed to generate recovery codes")

// GenerateRecoveryCodes 生成 count 个一次性恢复码，展示格式 XXXXX-XXXXX。
// 使用拒绝采样保证每个字符等概率（32 整除 256，实际无偏差）。
func GenerateRecoveryCodes(count int) ([]string, error) {
	codes := make([]string, 0, count)
	for i := 0; i < count; i++ {
		var sb strings.Builder
		for j := 0; j < recoveryCodeLength; j++ {
			if j == recoveryCodeLength/2 {
				sb.WriteByte('-')
			}
			var b [1]byte
			for {
				if _, err := rand.Read(b[:]); err != nil {
					return nil, ErrRecoveryCodeGenerate
				}
				if int(b[0]) < len(recoveryAlphabet) {
					sb.WriteByte(recoveryAlphabet[int(b[0])])
					break
				}
			}
		}
		codes = append(codes, sb.String())
	}
	return codes, nil
}

// NormalizeRecoveryCode 统一输入：大写、去除连字符/空白，仅保留字母数字。
func NormalizeRecoveryCode(raw string) string {
	var sb strings.Builder
	for _, r := range strings.ToUpper(strings.TrimSpace(raw)) {
		if (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') {
			sb.WriteRune(r)
		}
	}
	return sb.String()
}

// HashRecoveryCode 计算恢复码的 HMAC-SHA256（十六进制），用于持久化与常量时间比对。
func HashRecoveryCode(key []byte, normalized string) string {
	mac := hmac.New(sha256.New, key)
	_, _ = mac.Write([]byte(normalized))
	return hex.EncodeToString(mac.Sum(nil))
}

// EqualRecoveryHash 常量时间比较两个十六进制哈希。
func EqualRecoveryHash(a, b string) bool {
	return hmac.Equal([]byte(a), []byte(b))
}
