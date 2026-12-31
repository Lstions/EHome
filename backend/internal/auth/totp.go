package auth

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha1"
	"crypto/subtle"
	"encoding/base32"
	"encoding/binary"
	"fmt"
	"net/url"
	"strings"
	"time"
)

// TOTP 参数：RFC 6238 标准配置（SHA-1 / 6 位 / 30 秒）。
const (
	TotpPeriod    = 30 * time.Second
	TotpDigits    = 6
	TotpSkewSteps = 1
)

// GenerateTotpSecret 生成 20 字节随机密钥；返回原始字节与 Base32（无填充）文本。
func GenerateTotpSecret() ([]byte, string, error) {
	raw := make([]byte, 20)
	if _, err := rand.Read(raw); err != nil {
		return nil, "", err
	}
	return raw, base32.StdEncoding.WithPadding(base32.NoPadding).EncodeToString(raw), nil
}

// decodeTotpSecret 解析 Base32（无填充）密钥；兼容带填充输入。
func decodeTotpSecret(base32Secret string) ([]byte, error) {
	normalized := strings.ToUpper(strings.TrimSpace(base32Secret))
	normalized = strings.TrimRight(normalized, "=")
	return base32.StdEncoding.WithPadding(base32.NoPadding).DecodeString(normalized)
}

// TotpCode 计算给定时刻的 TOTP 码与时间步。
func TotpCode(secret []byte, t time.Time) (int64, string) {
	step := t.UTC().Unix() / int64(TotpPeriod/time.Second)
	return step, totpCodeAtStep(secret, step)
}

// totpCodeAtStep 按 RFC 4226 动态截断计算 6 位码。
func totpCodeAtStep(secret []byte, step int64) string {
	var counter [8]byte
	binary.BigEndian.PutUint64(counter[:], uint64(step))
	mac := hmac.New(sha1.New, secret)
	_, _ = mac.Write(counter[:])
	sum := mac.Sum(nil)
	offset := sum[len(sum)-1] & 0x0f
	value := (int32(sum[offset]&0x7f) << 24) |
		(int32(sum[offset+1]&0xff) << 16) |
		(int32(sum[offset+2]&0xff) << 8) |
		int32(sum[offset+3]&0xff)
	return fmt.Sprintf("%0*d", TotpDigits, value%1_000_000)
}

// VerifyTotpCode 校验验证码（允许 ±1 步漂移）。
// lastUsedStep 用于防重放：只接受时间步大于它的验证码；返回匹配到的时间步。
// 校验采用常量时间比较，避免计时侧信道。
func VerifyTotpCode(secret []byte, code string, now time.Time, lastUsedStep int64) (int64, bool) {
	code = strings.TrimSpace(code)
	if len(code) != TotpDigits {
		return 0, false
	}
	for i := 0; i < len(code); i++ {
		if code[i] < '0' || code[i] > '9' {
			return 0, false
		}
	}
	currentStep := now.UTC().Unix() / int64(TotpPeriod/time.Second)
	for offset := -TotpSkewSteps; offset <= TotpSkewSteps; offset++ {
		step := currentStep + int64(offset)
		if step <= lastUsedStep {
			continue
		}
		expected := totpCodeAtStep(secret, step)
		if subtle.ConstantTimeCompare([]byte(expected), []byte(code)) == 1 {
			return step, true
		}
	}
	return 0, false
}

// OtpauthURI 生成供验证器 App 扫描/手动录入的 otpauth URI。
func OtpauthURI(issuer, account, base32Secret string) string {
	label := url.PathEscape(issuer + ":" + account)
	params := url.Values{}
	params.Set("secret", base32Secret)
	params.Set("issuer", issuer)
	params.Set("algorithm", "SHA1")
	params.Set("digits", fmt.Sprint(TotpDigits))
	params.Set("period", fmt.Sprint(int(TotpPeriod/time.Second)))
	return "otpauth://totp/" + label + "?" + params.Encode()
}
