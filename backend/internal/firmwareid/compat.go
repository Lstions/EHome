// 闸门兼容判定：固件 × 节点硬件 × 版本方向（方案 §3.5 的 10 条分支）。
//
// 本文件是**纯函数 + 无 IO + 无 DB**：ota.Manager（建任务）与 ehomectl
// （`ota gate-check` 只读预检）都只调用 CheckCompat。
//
// 节点输入是 hw_profile + hw_source，固件输入是 profile；内部从 deviceprofile
// 档位目录展开芯片/Flash/PSRAM 事实后仍按原 10 条分支判定。旧 chip/flash_mb/
// psram/model_key 字段仅在兼容窗口作为响应投影保留，不参与新判定。
package firmwareid

import (
	"fmt"
	"strconv"
	"strings"

	"ehome/backend/internal/deviceprofile"
)

// 闸门机器码（唯一真源；前端置灰、e2e 与日志都按码断言）。
const (
	GateWithdrawn          = "OTA_GATE_WITHDRAWN"
	GateFirmwareUnverified = "OTA_GATE_FIRMWARE_UNVERIFIED"
	GateHardwareUnknown    = "OTA_GATE_HARDWARE_UNKNOWN"
	GateModelMismatch      = "OTA_GATE_MODEL_MISMATCH"
	GateFlashMismatch      = "OTA_GATE_FLASH_MISMATCH"
	GatePsramRequired      = "OTA_GATE_PSRAM_REQUIRED"
	GatePsramMismatch      = "OTA_GATE_PSRAM_MISMATCH"
	GateImageTooLarge      = "OTA_GATE_IMAGE_TOO_LARGE"
	GateNotAnUpgrade       = "OTA_GATE_NOT_AN_UPGRADE"
	GateBelowMinVersion    = "OTA_GATE_BELOW_MIN_VERSION"
)

// IdentityVerified 是「固件身份已验证」的取值，与 internal/dbschema 的
// IdentityVerified 同值。
const IdentityVerified = "verified"

// 节点档位来源（§3.4）。只有 reported/manual/backfill 可信；
// unknown（默认/空）与 mismatch 在闸门第 3 条拒绝。
const (
	HwSourceUnknown  = "unknown"
	HwSourceReported = "reported"
	HwSourceManual   = "manual"
	HwSourceMismatch = "mismatch"
	HwSourceBackfill = "backfill"
)

// 建任务来源（§3.6）：system = 系统回滚，跳过闸门第 9/10 条版本方向判定。
const (
	SourceUser   = "user"
	SourceSystem = "system"
)

// 10 条分支的序号（与 §3.5 表一致；gate-check 与日志按它报告「命中第几条」）。
const (
	BranchNone = 0

	BranchWithdrawn          = 1
	BranchFirmwareUnverified = 2
	BranchHardwareUnknown    = 3
	BranchModelMismatch      = 4
	BranchFlashMismatch      = 5
	BranchPsramRequired      = 6
	BranchPsramMismatch      = 7
	BranchImageTooLarge      = 8
	BranchNotAnUpgrade       = 9
	BranchBelowMinVersion    = 10
)

type gateBranchMeta struct {
	Code      string
	Forceable bool
}

var gateBranches = map[int]gateBranchMeta{
	BranchWithdrawn:          {Code: GateWithdrawn},
	BranchFirmwareUnverified: {Code: GateFirmwareUnverified},
	BranchHardwareUnknown:    {Code: GateHardwareUnknown},
	BranchModelMismatch:      {Code: GateModelMismatch},
	BranchFlashMismatch:      {Code: GateFlashMismatch},
	BranchPsramRequired:      {Code: GatePsramRequired},
	BranchPsramMismatch:      {Code: GatePsramMismatch},
	BranchImageTooLarge:      {Code: GateImageTooLarge},
	BranchNotAnUpgrade:       {Code: GateNotAnUpgrade, Forceable: true},
	BranchBelowMinVersion:    {Code: GateBelowMinVersion, Forceable: true},
}

// NodeHardware 是闸门看到的节点硬件档案。
//
// 新判定只读 Profile + HwSource（经目录展开事实）；JSON 形状即 409 的
// data.node_hw，兼容窗口保留旧 chip/flash_mb/psram 投影字段。
type NodeHardware struct {
	NodeID   string `json:"-"`
	Profile  string `json:"profile"`
	HwSource string `json:"hw_source"`
	Platform string `json:"chip"`
	FlashMB  uint16 `json:"flash_mb"`
	Psram    string `json:"psram"`
}

// FirmwareFacts 是闸门看到的固件身份（firmwares 行）。
//
// JSON 形状即 409 的 data.firmware：profile 为唯一判定输入；旧 chip/flash_mb/
// psram/model_key 在兼容窗口保留。
type FirmwareFacts struct {
	ID             uint   `json:"-"`
	Profile        string `json:"profile"`
	ModelKey       string `json:"model_key"`
	Chip           string `json:"chip"`
	FlashMB        uint16 `json:"flash_mb"`
	Psram          string `json:"psram"`
	Version        string `json:"version"`
	SizeBytes      uint64 `json:"size_bytes"`
	MinFromVersion string `json:"-"`
	IdentityState  string `json:"-"`
	Withdrawn      bool   `json:"-"`
}

// CompatRequest 是闸门的输入。
type CompatRequest struct {
	Node     NodeHardware
	Firmware FirmwareFacts
	// CurrentVersion 是节点当前运行的固件版本（nodes.firmware_version）。
	CurrentVersion string
	// Source 是任务来源：""/"user" 人工；"system" 系统回滚（跳过第 9/10 条）。
	Source string
}

// CompatResult 是闸门的输出。
type CompatResult struct {
	Compatible bool          `json:"compatible"`
	Branch     int           `json:"branch"`
	Code       string        `json:"code,omitempty"`
	Reasons    []string      `json:"reasons,omitempty"`
	Message    string        `json:"message,omitempty"`
	Forceable  bool          `json:"forceable"`
	NodeHW     NodeHardware  `json:"node_hw"`
	Firmware   FirmwareFacts `json:"firmware"`
	Fix        string        `json:"fix"`
}

// CompatData 是 409 响应 envelope.data 的形状。
type CompatData struct {
	Reasons   []string      `json:"reasons"`
	NodeHW    NodeHardware  `json:"node_hw"`
	Firmware  FirmwareFacts `json:"firmware"`
	Forceable bool          `json:"forceable"`
	Fix       string        `json:"fix"`
}

// CheckCompat 按 §3.5 的 10 条分支顺序判定，首个命中即返回。
func CheckCompat(req CompatRequest) CompatResult {
	nodeView := nodeSummary(req.Node)
	result := CompatResult{
		Compatible: true,
		Branch:     BranchNone,
		NodeHW:     nodeView,
		Firmware:   firmwareSummary(req.Firmware),
	}
	reject := func(branch int, message string) CompatResult {
		meta := gateBranches[branch]
		result.Compatible = false
		result.Branch = branch
		result.Code = meta.Code
		result.Reasons = []string{meta.Code}
		result.Message = message
		result.Forceable = meta.Forceable
		return result
	}

	// 1. 已撤回：不可 force。
	if req.Firmware.Withdrawn {
		return reject(BranchWithdrawn, "firmware has been withdrawn")
	}

	// 2. 固件身份未验证：legacy/duplicate 不可选；profile 缺失或不在目录同样
	//    属于身份不完整（fail-closed，不给误刷留通道）。
	if req.Firmware.IdentityState != IdentityVerified {
		return reject(BranchFirmwareUnverified, fmt.Sprintf(
			"firmware identity is not verified (identity_state=%q); re-upload it as a firmware package (.ehfw)",
			req.Firmware.IdentityState))
	}
	fwProfile, fwOK := deviceprofile.Lookup(req.Firmware.Profile)
	if !fwOK {
		return reject(BranchFirmwareUnverified, fmt.Sprintf(
			"firmware profile %q is not in the device profile catalog; re-upload it as a firmware package (.ehfw)",
			req.Firmware.Profile))
	}

	// 3. 节点硬件档案不完整/来源不可信（unknown/mismatch）。
	source := normalizeHwSource(req.Node.HwSource)
	if source == HwSourceMismatch {
		// mismatch 只能现场重刷正确档位恢复：不给可执行远程修复命令。
		result.NodeHW = nodeView
		return reject(BranchHardwareUnknown,
			"node hardware profile does not match the runtime probe; reflash the correct profile on site")
	}
	nodeProfile, nodeOK := deviceprofile.Lookup(req.Node.Profile)
	if !trustedHwSource(source) || !nodeOK {
		unknown := reject(BranchHardwareUnknown, "node hardware profile is incomplete or untrusted")
		unknown.Fix = nodeHardwareFix(req.Node)
		return unknown
	}

	// 4. 芯片不匹配。
	if fwProfile.Chip != nodeProfile.Chip {
		return reject(BranchModelMismatch, fmt.Sprintf(
			"firmware chip %q does not match node chip %q", fwProfile.Chip, nodeProfile.Chip))
	}

	// 5. 容量档位不匹配。
	if fwProfile.FlashMB != nodeProfile.FlashMB {
		return reject(BranchFlashMismatch, fmt.Sprintf(
			"firmware is built for %dMB flash but the node has %dMB", fwProfile.FlashMB, nodeProfile.FlashMB))
	}

	// 6. 固件要求 PSRAM，节点没有。
	if fwProfile.PSRAM && !nodeProfile.PSRAM {
		return reject(BranchPsramRequired, "firmware requires PSRAM but the node does not have it")
	}

	// 7. 固件无 PSRAM，节点有（s3 镜像刷进 s3p 板）。
	if !fwProfile.PSRAM && nodeProfile.PSRAM {
		return reject(BranchPsramMismatch, "firmware is built without PSRAM but the node has PSRAM")
	}

	// 8. 镜像超过该档位的应用槽上限。
	if req.Firmware.SizeBytes > nodeProfile.OtaSlotBytes {
		return reject(BranchImageTooLarge, fmt.Sprintf(
			"firmware image is %d bytes, larger than the %s slot capacity %d",
			req.Firmware.SizeBytes, nodeProfile.ID, nodeProfile.OtaSlotBytes))
	}

	// 9. 同版本或降级（系统回滚跳过）。
	if req.Source != SourceSystem {
		if CompareVersion(req.Firmware.Version, req.CurrentVersion) <= 0 {
			return reject(BranchNotAnUpgrade, fmt.Sprintf(
				"firmware version %q is not an upgrade over the running version %q",
				req.Firmware.Version, req.CurrentVersion))
		}
	}

	// 10. 低于最小可升级版本（系统回滚跳过）。
	if req.Source != SourceSystem && req.Firmware.MinFromVersion != "" {
		if CompareVersion(req.CurrentVersion, req.Firmware.MinFromVersion) < 0 {
			return reject(BranchBelowMinVersion, fmt.Sprintf(
				"running version %q is below the minimum upgradable version %q",
				req.CurrentVersion, req.Firmware.MinFromVersion))
		}
	}

	return result
}

// CompareVersion 比较两个 Major.Minor.Patch 版本的数值三元组（非数字段按 0 处理）：
// 返回 -1 / 0 / 1。全仓只保留这一份实现。
func CompareVersion(a, b string) int {
	aParts := strings.Split(a, ".")
	bParts := strings.Split(b, ".")
	for i := 0; i < 3; i++ {
		av, bv := 0, 0
		if i < len(aParts) {
			av, _ = strconv.Atoi(aParts[i])
		}
		if i < len(bParts) {
			bv, _ = strconv.Atoi(bParts[i])
		}
		if av < bv {
			return -1
		} else if av > bv {
			return 1
		}
	}
	return 0
}

// GateError 是闸门拒绝的 typed error。
type GateError struct {
	Branch    int
	Code      string
	Message   string
	Reasons   []string
	NodeHW    NodeHardware
	Firmware  FirmwareFacts
	Forceable bool
	Fix       string
}

func (e *GateError) Error() string {
	if e == nil {
		return ""
	}
	if e.Message == "" {
		return e.Code
	}
	return e.Code + ": " + e.Message
}

func (e *GateError) Data() CompatData {
	if e == nil {
		return CompatData{}
	}
	return CompatData{
		Reasons:   e.Reasons,
		NodeHW:    e.NodeHW,
		Firmware:  e.Firmware,
		Forceable: e.Forceable,
		Fix:       e.Fix,
	}
}

func (r CompatResult) Data() CompatData {
	return CompatData{
		Reasons:   r.Reasons,
		NodeHW:    r.NodeHW,
		Firmware:  r.Firmware,
		Forceable: r.Forceable,
		Fix:       r.Fix,
	}
}

// GateError 把不兼容结果转成 typed error；兼容时返回 nil。
func (r CompatResult) GateError() *GateError {
	if r.Compatible {
		return nil
	}
	return &GateError{
		Branch:    r.Branch,
		Code:      r.Code,
		Message:   r.Message,
		Reasons:   r.Reasons,
		NodeHW:    r.NodeHW,
		Firmware:  r.Firmware,
		Forceable: r.Forceable,
		Fix:       r.Fix,
	}
}

// nodeSummary 为兼容窗口补齐旧投影字段（仅在缺失时从目录派生；mismatch/
// unknown 节点不投影，保持原值）。
func nodeSummary(node NodeHardware) NodeHardware {
	if normalizeHwSource(node.HwSource) == HwSourceMismatch || !trustedHwSource(normalizeHwSource(node.HwSource)) {
		return node
	}
	prof, ok := deviceprofile.Lookup(node.Profile)
	if !ok {
		return node
	}
	if node.Platform == "" {
		node.Platform = prof.Chip
	}
	if node.FlashMB == 0 {
		node.FlashMB = prof.FlashMB
	}
	if node.Psram == "" {
		if prof.PSRAM {
			node.Psram = PSRAMYes
		} else {
			node.Psram = PSRAMNo
		}
	}
	return node
}

// firmwareSummary 为兼容窗口补齐旧投影字段（仅在缺失时从目录派生）。
func firmwareSummary(fw FirmwareFacts) FirmwareFacts {
	if prof, ok := deviceprofile.Lookup(fw.Profile); ok {
		if fw.Chip == "" {
			fw.Chip = prof.Chip
		}
		if fw.FlashMB == 0 {
			fw.FlashMB = prof.FlashMB
		}
		if fw.Psram == "" {
			if prof.PSRAM {
				fw.Psram = PSRAMYes
			} else {
				fw.Psram = PSRAMNo
			}
		}
	}
	if fw.ModelKey == "" {
		fw.ModelKey = ModelKey(fw.Chip, fw.FlashMB)
	}
	return fw
}

func normalizeHwSource(value string) string {
	v := strings.ToLower(strings.TrimSpace(value))
	if v == "" {
		return HwSourceUnknown
	}
	return v
}

func trustedHwSource(source string) bool {
	switch source {
	case HwSourceReported, HwSourceManual, HwSourceBackfill:
		return true
	default:
		return false
	}
}

// nodeHardwareFix 生成第 3 条（待识别节点）的更正命令；mismatch 不走这里。
func nodeHardwareFix(node NodeHardware) string {
	id := strings.TrimSpace(node.NodeID)
	if id == "" {
		id = "<node_id>"
	}
	return fmt.Sprintf("ehomectl node hw set --id %s --profile <id>", id)
}
