package firmwareid

import "ehome/backend/internal/deviceprofile"

// BuildProfile 由芯片/容量/PSRAM 经目录反推构建档位 id（如 s3p-n16 / c6-n8）。
//
// 委托 deviceprofile（唯一档位真源）；目录外组合返回 ""（不猜，方案 §2.4 R5）。
func BuildProfile(chip string, flashMB uint16, psram bool) string {
	return deviceprofile.BuildProfile(chip, flashMB, psram)
}
