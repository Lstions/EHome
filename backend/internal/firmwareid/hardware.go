package firmwareid

import (
	"strings"

	"ehome/backend/internal/deviceprofile"
)

// 硬件档案取值。flashMB=0 / psram="" 表示未识别（方案 §5.3）。
const (
	PSRAMYes = "yes"
	PSRAMNo  = "no"
)

// SlotCapacity 返回该容量档位的应用分区上限；未知容量返回 (0, false)。
//
// 委托 deviceprofile 目录（唯一真源），firmwareid 不再维护第二张槽容量表。
func SlotCapacity(flashMB uint16) (uint64, bool) {
	return deviceprofile.SlotCapacity(flashMB)
}

// ParseNodeHardware 从设备上报的 platform / model 串推导硬件档案。
//
// 芯片与 PSRAM 可从串里解析，容量只有串里显式带 -n8/-n16（档位串）时才有；
// 解析不出来一律留空/0，交给「硬件未识别」单条闸门，绝不猜（方案 §2.4 R5 / RK-7）。
// 芯片识别委托 deviceprofile.CanonicalChip（剥离 esp32 前缀与尾部 p）。
func ParseNodeHardware(platform, model string) (chip string, flashMB uint16, psram string) {
	// model 比 platform 信息多（带 p 位），优先它；platform 兜底芯片。
	for _, raw := range []string{model, platform} {
		if c, f, p, ok := parseHardwareToken(raw); ok {
			return c, f, p
		}
	}
	return "", 0, ""
}

func parseHardwareToken(raw string) (chip string, flashMB uint16, psram string, ok bool) {
	token := strings.ToLower(strings.TrimSpace(raw))
	if token == "" {
		return "", 0, "", false
	}
	chip = deviceprofile.CanonicalChip(token)
	if chip == "" {
		return "", 0, "", false
	}
	// 档位串里 "-" 与 "_" 都出现过（esp32c6-n8 / s3p_n16），统一拆分。
	parts := strings.FieldsFunc(token, func(r rune) bool { return r == '-' || r == '_' })
	if len(parts) == 0 {
		return "", 0, "", false
	}
	head := strings.TrimPrefix(parts[0], "esp32")
	withPSRAM := strings.HasSuffix(head, "p")
	// 串里没写 p 位就是「无 PSRAM」——固件只在真正探到 PSRAM 时才拼 "p"。
	psram = PSRAMNo
	if withPSRAM {
		psram = PSRAMYes
	}
	for _, part := range parts[1:] {
		switch part {
		case "n8":
			flashMB = 8
		case "n16":
			flashMB = 16
		}
	}
	return chip, flashMB, psram, true
}
