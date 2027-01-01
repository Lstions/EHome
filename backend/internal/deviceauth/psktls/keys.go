package psktls

import (
	"bytes"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"strings"
)

const (
	// PSKLen is the only accepted PSK length (32 bytes = 256 bits).
	PSKLen = 32
	// MaxIdentityLen caps the PSK identity (node_id) length.
	MaxIdentityLen = 64
	// MaxKeyIdentityLen caps the identity length KeyManager will generate for.
	// 与设备 node_id 列宽一致：超出 32 字节的 identity 无法成为合法 node_id。
	MaxKeyIdentityLen = 32
)

// LoadKeyFile reads and parses the PSK key file. The path is included in
// errors; key bytes and parsed key material are never included.
func LoadKeyFile(path string) (map[string][]byte, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("psktls: read psk file %q: %w", path, err)
	}
	// 解析完成后立即清零原始十六进制密钥材料（含错误路径），避免长期留在内存。
	defer clear(data)
	keys, err := ParseKeys(data)
	if err != nil {
		return nil, fmt.Errorf("psktls: psk file %q: %w", path, err)
	}
	return keys, nil
}

// LoadKeyFileAllowEmpty 读取 key 文件并允许“空文件/仅注释”返回空 map。
//
// 仅 KeyManager 启动路径使用：全新部署允许使用空/仅注释的 link-psk.keys，
// 运行时由 EnsureKey 按需生成；缺失、不可读、格式非法仍然 fail-closed。
// ParseKeys 的严格语义（空文件报错）保持不变，避免既有调用方被放宽。
func LoadKeyFileAllowEmpty(path string) (map[string][]byte, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("psktls: read psk file %q: %w", path, err)
	}
	defer clear(data)
	keys, err := ParseKeysAllowEmpty(data)
	if err != nil {
		return nil, fmt.Errorf("psktls: psk file %q: %w", path, err)
	}
	return keys, nil
}

// ParseKeys parses the key file format:
//
//	# comment
//	node_id=<64 hex chars>
//
// Blank lines and lines whose first non-space character is '#' are ignored.
// Identities must be 1..64 printable ASCII characters with no whitespace.
// Keys must be exactly 64 hex characters (32 bytes). Duplicate identities,
// malformed lines and empty files are errors; no line is partially accepted.
//
// Error messages deliberately carry only the line number and the reason,
// never the line content (it may contain key material).
func ParseKeys(data []byte) (map[string][]byte, error) {
	keys, err := ParseKeysAllowEmpty(data)
	if err != nil {
		return nil, err
	}
	if len(keys) == 0 {
		return nil, errors.New("no PSK entries found")
	}
	return keys, nil
}

// ParseKeysAllowEmpty 与 ParseKeys 同格式、同错误信息，但允许空文件/仅注释
// 返回空 map。仅供 KeyManager 启动路径使用（见 LoadKeyFileAllowEmpty）。
func ParseKeysAllowEmpty(data []byte) (map[string][]byte, error) {
	keys := make(map[string][]byte)
	lines := bytes.Split(data, []byte("\n"))
	for i, raw := range lines {
		lineNo := i + 1
		line := strings.TrimSuffix(string(raw), "\r")
		trimmed := strings.TrimSpace(line)
		if trimmed == "" || strings.HasPrefix(trimmed, "#") {
			continue
		}
		eq := strings.IndexByte(line, '=')
		if eq <= 0 {
			return nil, fmt.Errorf("line %d: want node_id=<64 hex chars>", lineNo)
		}
		identity := line[:eq]
		keyHex := line[eq+1:]
		if err := ValidateIdentity(identity); err != nil {
			return nil, fmt.Errorf("line %d: %w", lineNo, err)
		}
		if len(keyHex) != PSKLen*2 {
			return nil, fmt.Errorf("line %d: key must be exactly %d hex characters (%d bytes)",
				lineNo, PSKLen*2, PSKLen)
		}
		key := make([]byte, PSKLen)
		if _, err := hex.Decode(key, []byte(keyHex)); err != nil {
			return nil, fmt.Errorf("line %d: key is not valid hex", lineNo)
		}
		if _, dup := keys[identity]; dup {
			return nil, fmt.Errorf("line %d: duplicate identity", lineNo)
		}
		keys[identity] = key
	}
	return keys, nil
}

// ValidateKeyIdentity 校验 KeyManager 生成 key 所用 identity（node_id）：
// 1..32 个可打印 ASCII（0x21..0x7e），并拒绝空白、'=' 和 '#'。
// '=' 是 key 文件的分隔符，'#' 是注释前缀；两者或空白写入 identity 后
// 会让生成的文件无法按既有格式被 ParseKeys 读回。
func ValidateKeyIdentity(identity string) error {
	if len(identity) == 0 {
		return errors.New("identity is empty")
	}
	if len(identity) > MaxKeyIdentityLen {
		return fmt.Errorf("identity exceeds %d characters", MaxKeyIdentityLen)
	}
	for i := 0; i < len(identity); i++ {
		c := identity[i]
		if c < 0x21 || c > 0x7e {
			return fmt.Errorf("identity contains a non-printable or whitespace character at byte %d", i)
		}
		if c == '=' || c == '#' {
			return fmt.Errorf("identity contains a reserved character %q at byte %d", c, i)
		}
	}
	return nil
}

// ValidateIdentity enforces the PSK identity constraints: 1..64 printable
// ASCII characters (0x21..0x7e), so no whitespace or control characters.
func ValidateIdentity(identity string) error {
	if len(identity) == 0 {
		return errors.New("identity is empty")
	}
	if len(identity) > MaxIdentityLen {
		return fmt.Errorf("identity exceeds %d characters", MaxIdentityLen)
	}
	for i := 0; i < len(identity); i++ {
		c := identity[i]
		if c < 0x21 || c > 0x7e {
			return fmt.Errorf("identity contains a non-printable or whitespace character at byte %d", i)
		}
	}
	return nil
}
