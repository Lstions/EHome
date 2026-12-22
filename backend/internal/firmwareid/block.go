package firmwareid

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"regexp"
)

// 固件身份块（§3.2 / protocol/firmware-identity/README.md）。
const (
	IdentityMagic         = "EHOMEID1"
	IdentityBlockSize     = 72
	IdentityFormatVersion = 1
	identityHeaderSize    = 68 // CRC 覆盖前 68 字节
)

var (
	// profile: ^[a-z0-9][a-z0-9-]{0,14}$（1–15 字符，保证 char[16] NUL 终止）
	identityProfilePattern = regexp.MustCompile("^[a-z0-9][a-z0-9-]{0,14}$")
	// version: X.Y.Z（每段至少 1 位十进制数字；总长 <=31，保证 char[32] NUL 终止）
	identityVersionPattern = regexp.MustCompile(`^[0-9]+\.[0-9]+\.[0-9]+$`)
)

// IdentityBlock 是镜像内嵌的 72 字节硬件/构建身份块。
//
// 解析层只做结构/CRC 校验；profile 是否属于档位目录由打包器、服务端上传与
// 设备校验另行判断（FW_PROFILE_UNSUPPORTED / PROFILE_MISMATCH）。
type IdentityBlock struct {
	ChipID        uint16
	FlashMB       uint16
	PSRAM         bool
	Profile       string
	Version       string
	FormatVersion uint8
	Flags         uint8
	Offset        int64 // 扫描时在镜像内的起始偏移
}

// ParseIdentityBlock 解析恰好 72 字节的身份块候选。
//
// 任何不合法（长度、魔数、格式版本、标志、保留字节、psram 枚举、字符串/NUL/
// 字符集/格式、CRC）都返回 FW_IDENTITY_INVALID。
func ParseIdentityBlock(buf []byte) (IdentityBlock, error) {
	var block IdentityBlock
	if len(buf) != IdentityBlockSize {
		return block, newError(CodeIdentityInvalid, "identity block is %d bytes, want %d", len(buf), IdentityBlockSize)
	}
	if string(buf[0:8]) != IdentityMagic {
		return block, newError(CodeIdentityInvalid, "identity block magic %q, want %q", string(buf[0:8]), IdentityMagic)
	}
	if buf[8] != IdentityFormatVersion {
		return block, newError(CodeIdentityInvalid, "identity block format_version %d is not supported (want %d)", buf[8], IdentityFormatVersion)
	}
	if buf[9] != 0 {
		return block, newError(CodeIdentityInvalid, "identity block flags 0x%02X must be 0", buf[9])
	}
	chipID := binary.LittleEndian.Uint16(buf[10:12])
	flashMB := binary.LittleEndian.Uint16(buf[12:14])
	psramByte := buf[14]
	if psramByte > 1 {
		return block, newError(CodeIdentityInvalid, "identity block psram byte %d must be 0 or 1", psramByte)
	}
	if buf[15] != 0 {
		return block, newError(CodeIdentityInvalid, "identity block reserved byte 15 is 0x%02X, want 0", buf[15])
	}
	profile, err := decodeIdentityString(buf[16:32], "profile")
	if err != nil {
		return block, err
	}
	if !identityProfilePattern.MatchString(profile) {
		return block, newError(CodeIdentityInvalid, "identity block profile %q does not match %s", profile, identityProfilePattern.String())
	}
	version, err := decodeIdentityString(buf[32:64], "version")
	if err != nil {
		return block, err
	}
	if len(version) > 31 || !identityVersionPattern.MatchString(version) {
		return block, newError(CodeIdentityInvalid, "identity block version %q is not X.Y.Z (<=31 chars)", version)
	}
	for _, b := range buf[64:68] {
		if b != 0 {
			return block, newError(CodeIdentityInvalid, "identity block reserved bytes 64..67 must be all zero")
		}
	}
	wantCRC := binary.LittleEndian.Uint32(buf[68:72])
	gotCRC := crc32.ChecksumIEEE(buf[:identityHeaderSize])
	if wantCRC != gotCRC {
		return block, newError(CodeIdentityInvalid, "identity block crc32 0x%08X != computed 0x%08X", wantCRC, gotCRC)
	}
	return IdentityBlock{
		ChipID:        chipID,
		FlashMB:       flashMB,
		PSRAM:         psramByte == 1,
		Profile:       profile,
		Version:       version,
		FormatVersion: buf[8],
		Flags:         buf[9],
	}, nil
}

// decodeIdentityString 按字段规则解码定宽 C 字符串：
// ASCII 可打印（0x20..0x7E）、NUL 终止、首个 NUL 之后必须全为 0、非空。
func decodeIdentityString(field []byte, name string) (string, error) {
	idx := bytes.IndexByte(field, 0)
	if idx < 0 {
		return "", newError(CodeIdentityInvalid, "identity block %s is not NUL-terminated within %d bytes", name, len(field))
	}
	for i := idx + 1; i < len(field); i++ {
		if field[i] != 0 {
			return "", newError(CodeIdentityInvalid, "identity block %s has non-zero byte 0x%02X after NUL", name, field[i])
		}
	}
	for i := 0; i < idx; i++ {
		if field[i] < 0x20 || field[i] > 0x7E {
			return "", newError(CodeIdentityInvalid, "identity block %s contains non-printable ASCII 0x%02X", name, field[i])
		}
	}
	if idx == 0 {
		return "", newError(CodeIdentityInvalid, "identity block %s is empty", name)
	}
	return string(field[:idx]), nil
}

// ScanIdentityBlockBytes 对内存中的完整镜像执行身份块扫描。
func ScanIdentityBlockBytes(data []byte) (IdentityBlock, error) {
	return ScanIdentityBlock(bytes.NewReader(data))
}

// ScanIdentityBlock 按 §3.2 扫描规则流式扫描整镜像（71 字节重叠）：
//   - 逐字节找 8 字节魔数；每个魔数出现位置取 72 字节候选解析；
//   - 魔数后不足 72 字节（含 EOF 截断）或任一字段/CRC 非法 → 身份块损坏（立即返回）；
//   - 合法块计数 > 1 → 身份块损坏；
//   - 全镜像无魔数 → FW_IDENTITY_MISSING；
//   - 恰好一个合法块 → 返回该块（Offset 为块起始偏移）。
//
// 合法块内部不再找魔数：扫描从 i+72 继续。
func ScanIdentityBlock(r io.Reader) (IdentityBlock, error) {
	if r == nil {
		return IdentityBlock{}, newError(CodeIdentityInvalid, "identity scan: nil reader")
	}
	magic := []byte(IdentityMagic)
	const readChunk = 32 * 1024
	tmp := make([]byte, readChunk)
	buf := make([]byte, 0, readChunk+IdentityBlockSize)
	var base int64
	var found IdentityBlock
	haveFound := false
	eof := false
	emptyReads := 0

	readMore := func() (bool, error) {
		n, err := r.Read(tmp)
		if n > 0 {
			buf = append(buf, tmp[:n]...)
			emptyReads = 0
		} else if err == nil {
			emptyReads++
			if emptyReads >= 100 {
				return false, errors.New("reader returned no data repeatedly")
			}
		}
		if err != nil {
			if errors.Is(err, io.EOF) {
				eof = true
				return true, nil
			}
			return false, err
		}
		return true, nil
	}

	for {
		if len(buf) > 0 {
			idx := bytes.Index(buf, magic)
			if idx >= 0 {
				if len(buf) < idx+IdentityBlockSize {
					if eof {
						return IdentityBlock{}, newError(CodeIdentityInvalid,
							"identity block at offset %d is truncated (%d bytes to EOF, need %d)",
							base+int64(idx), len(buf)-idx, IdentityBlockSize)
					}
					ok, err := readMore()
					if err != nil {
						return IdentityBlock{}, newError(CodeIdentityInvalid, "identity scan read failed: %v", err)
					}
					if ok {
						continue
					}
					continue
				}
				block, err := ParseIdentityBlock(buf[idx : idx+IdentityBlockSize])
				if err != nil {
					return IdentityBlock{}, newError(CodeIdentityInvalid, "identity block at offset %d is invalid: %s",
						base+int64(idx), errorDetail(err))
				}
				if haveFound {
					return IdentityBlock{}, newError(CodeIdentityInvalid,
						"multiple identity blocks found (offsets %d and %d)", found.Offset, base+int64(idx))
				}
				block.Offset = base + int64(idx)
				found = block
				haveFound = true
				consumed := idx + IdentityBlockSize
				buf = buf[consumed:]
				base += int64(consumed)
				continue
			}
			// 当前缓冲没有完整魔数：保留尾部最多 7 字节作为跨块重叠。
			if eof {
				if haveFound {
					return found, nil
				}
				return IdentityBlock{}, newError(CodeIdentityMissing, "no %s identity block found in image", IdentityMagic)
			}
			if len(buf) > len(magic)-1 {
				drop := len(buf) - (len(magic) - 1)
				buf = buf[drop:]
				base += int64(drop)
			}
		}
		if eof {
			if haveFound {
				return found, nil
			}
			return IdentityBlock{}, newError(CodeIdentityMissing, "no %s identity block found in image", IdentityMagic)
		}
		if _, err := readMore(); err != nil {
			return IdentityBlock{}, newError(CodeIdentityInvalid, "identity scan read failed: %v", err)
		}
	}
}

func errorDetail(err error) string {
	if fwErr, ok := err.(*Error); ok && fwErr.Detail != "" {
		return fwErr.Detail
	}
	return fmt.Sprint(err)
}
