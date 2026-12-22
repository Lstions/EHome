package dbschema

import (
	"fmt"
	"strings"

	"ehome/backend/internal/deviceprofile"
	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"

	"gorm.io/gorm"
)

// ── 硬件档位与运行身份迁移扩展（只填空守卫；见 docs/设计/固件OTA.md §6.2）──
//
// 全部操作只在函数内部按条件收敛，不静默丢弃数据：
//   - 固件 profile 只处理 profile='' 的行；已有合法 profile 的行一律不改写；
//   - 节点只处理 hw_profile='' AND hw_source IN ('','unknown') 的行；
//     reported/manual/mismatch/backfill 行一律不改写（mismatch 不因重启清成 unknown）；
//   - 任务快照只填空值，历史固件用 Unscoped 查（兼容软删行）。

// FirmwareProfileBackfillReport 是 BackfillFirmwareProfiles 的计数。
type FirmwareProfileBackfillReport struct {
	Backfilled   int
	MarkedLegacy int
	LegacyIDs    []uint
	Unresolved   []uint
}

// resolveFirmwareProfile 按 §4.2 步骤 2 从 build_profile 或 chip/flash_mb/psram 反推目录档位。
func resolveFirmwareProfile(row *models.Firmware) (deviceprofile.Profile, bool) {
	if id := strings.TrimSpace(row.BuildProfile); id != "" {
		if prof, ok := deviceprofile.Lookup(id); ok {
			return prof, true
		}
	}
	psram := strings.ToLower(strings.TrimSpace(row.Psram))
	if psram != firmwareid.PSRAMYes && psram != firmwareid.PSRAMNo {
		return deviceprofile.Profile{}, false
	}
	chip := deviceprofile.CanonicalChip(row.Chip)
	if chip == "" || row.FlashMB == 0 {
		return deviceprofile.Profile{}, false
	}
	return deviceprofile.Default().LookupFacts(chip, row.FlashMB, psram == firmwareid.PSRAMYes)
}

// BackfillFirmwareProfiles 只处理 profile=” 的固件行：
//   - 优先取已有 build_profile（必须是目录合法 id）；
//   - 为空时由 chip/flash_mb/psram 经目录反推；
//   - 仍不完整且原 identity_state='verified' 的行改为 legacy（不可选、不进入唯一索引）；
//   - 按新 profile 重算旧投影列（chip/flash_mb/psram/model_key/build_profile）。
//
// 已有 profile 的行完全不动（幂等、不覆盖）。
func BackfillFirmwareProfiles(tx *gorm.DB) (FirmwareProfileBackfillReport, error) {
	var report FirmwareProfileBackfillReport
	var rows []models.Firmware
	if err := tx.Where("profile = '' OR profile IS NULL").Order("id ASC").Find(&rows).Error; err != nil {
		return report, fmt.Errorf("firmware identity: step profile load firmwares without profile: %w", err)
	}
	for i := range rows {
		row := &rows[i]
		prof, ok := resolveFirmwareProfile(row)
		if !ok {
			if row.IdentityState == IdentityVerified {
				if err := tx.Model(&models.Firmware{}).Where("id = ? AND profile = ''", row.ID).
					Update("identity_state", IdentityLegacy).Error; err != nil {
					return report, fmt.Errorf("firmware identity: step profile mark legacy id=%d: %w", row.ID, err)
				}
				report.MarkedLegacy++
				report.LegacyIDs = append(report.LegacyIDs, row.ID)
				logger.Warnf("[firmware-migrate] id=%d %q has no resolvable profile; marked legacy: build_profile=%q chip=%q flash_mb=%d psram=%q",
					row.ID, row.Filename, row.BuildProfile, row.Chip, row.FlashMB, row.Psram)
			} else {
				report.Unresolved = append(report.Unresolved, row.ID)
			}
			continue
		}
		updates := firmwareProjectionUpdates(prof)
		updates["profile"] = prof.ID
		if err := tx.Model(&models.Firmware{}).Where("id = ? AND (profile = '' OR profile IS NULL)", row.ID).
			Updates(updates).Error; err != nil {
			return report, fmt.Errorf("firmware identity: step profile backfill id=%d: %w", row.ID, err)
		}
		report.Backfilled++
		logger.Infof("[firmware-migrate] id=%d profile backfilled: %q (chip=%s flash_mb=%d psram=%t)",
			row.ID, prof.ID, prof.Chip, prof.FlashMB, prof.PSRAM)
	}
	return report, nil
}

// firmwareProjectionUpdates 由目录 profile 生成旧投影列（兼容窗口双写）。
func firmwareProjectionUpdates(prof deviceprofile.Profile) map[string]interface{} {
	psram := firmwareid.PSRAMNo
	if prof.PSRAM {
		psram = firmwareid.PSRAMYes
	}
	return map[string]interface{}{
		"chip":          prof.Chip,
		"flash_mb":      prof.FlashMB,
		"psram":         psram,
		"model_key":     firmwareid.ModelKey(prof.Chip, prof.FlashMB),
		"build_profile": prof.ID,
	}
}

// nodeFactsFromToken 解析单个 platform/model 串（复用 firmwareid.ParseNodeHardware 的口径）。
func nodeFactsFromToken(raw string) (chip string, flashMB uint16, psram string, ok bool) {
	if strings.TrimSpace(raw) == "" {
		return "", 0, "", false
	}
	chip, flashMB, psram = firmwareid.ParseNodeHardware(raw, "")
	if chip == "" {
		return "", 0, "", false
	}
	return chip, flashMB, psram, true
}

// resolveNodeProfile 按 §4.2 步骤 3 判断节点是否可安全回填：
// platform/model 解析不冲突，旧 hw_flash_mb/hw_psram 完整且能匹配目录。
func resolveNodeProfile(node *models.Node) (deviceprofile.Profile, bool) {
	flashMB := node.HwFlashMB
	if flashMB != deviceprofile.FlashMB8 && flashMB != deviceprofile.FlashMB16 {
		return deviceprofile.Profile{}, false
	}
	psram := strings.ToLower(strings.TrimSpace(node.HwPsram))
	if psram != firmwareid.PSRAMYes && psram != firmwareid.PSRAMNo {
		return deviceprofile.Profile{}, false
	}

	modelChip, modelFlash, modelPSRAM, modelOK := nodeFactsFromToken(node.Model)
	platChip, platFlash, platPSRAM, platOK := nodeFactsFromToken(node.Platform)
	var chip string
	switch {
	case modelOK && platOK:
		if modelChip != platChip {
			return deviceprofile.Profile{}, false
		}
		chip = modelChip
	case modelOK:
		chip = modelChip
	case platOK:
		chip = platChip
	default:
		return deviceprofile.Profile{}, false
	}
	if modelOK && modelFlash != 0 && modelFlash != flashMB {
		return deviceprofile.Profile{}, false
	}
	if platOK && platFlash != 0 && platFlash != flashMB {
		return deviceprofile.Profile{}, false
	}
	// model 串的 p 位是 PSRAM 事实；与旧投影冲突时不猜值（platform 通常不含 p）。
	if modelOK && modelPSRAM != "" && modelPSRAM != psram {
		return deviceprofile.Profile{}, false
	}
	// platform 一般不带 p 位；但若显式带了 p（esp32s3p）则必须与旧投影一致。
	if platOK && platPSRAM == firmwareid.PSRAMYes && psram != firmwareid.PSRAMYes {
		return deviceprofile.Profile{}, false
	}
	return deviceprofile.Default().LookupFacts(chip, flashMB, psram == firmwareid.PSRAMYes)
}

// BackfillNodeHardware 回填 nodes 的硬件档案（只填空/规则守卫）。
//
// 只处理 hw_profile=” AND hw_source IN (”,'unknown') 的行；
// 已有 reported/manual/mismatch/backfill 行一律不改写。
// 可解析且旧投影完整匹配目录 → hw_profile=目录 id、hw_source=backfill、
// 生成旧投影；否则保持空/unknown、清理旧投影（不留半可信值）。
func BackfillNodeHardware(tx *gorm.DB) (int, error) {
	var nodes []models.Node
	if err := tx.Where("hw_profile = '' AND hw_source IN ('', 'unknown')").Order("id ASC").Find(&nodes).Error; err != nil {
		return 0, fmt.Errorf("firmware identity: step node load eligible nodes: %w", err)
	}
	updated := 0
	var unresolvedIDs []string
	for i := range nodes {
		node := &nodes[i]
		prof, ok := resolveNodeProfile(node)
		if !ok {
			unresolvedIDs = append(unresolvedIDs, node.NodeID)
			updates := map[string]interface{}{}
			if node.HwFlashMB != 0 {
				updates["hw_flash_mb"] = 0
			}
			if node.HwPsram != "" {
				updates["hw_psram"] = ""
			}
			if strings.TrimSpace(node.HwSource) == "" {
				updates["hw_source"] = firmwareid.HwSourceUnknown
			}
			if len(updates) == 0 {
				continue
			}
			if err := tx.Model(&models.Node{}).Where("id = ?", node.ID).Updates(updates).Error; err != nil {
				return updated, fmt.Errorf("firmware identity: step node clear unresolved node %s: %w", node.NodeID, err)
			}
			updated++
			continue
		}
		psram := firmwareid.PSRAMNo
		if prof.PSRAM {
			psram = firmwareid.PSRAMYes
		}
		updates := map[string]interface{}{
			"hw_profile":     prof.ID,
			"hw_source":      firmwareid.HwSourceBackfill,
			"hw_flash_mb":    prof.FlashMB,
			"hw_psram":       psram,
			"platform":       deviceprofile.LegacyPlatform(prof.Chip),
			"hw_reported_at": nil,
		}
		if err := tx.Model(&models.Node{}).Where("id = ? AND hw_profile = '' AND hw_source IN ('', 'unknown')", node.ID).
			Updates(updates).Error; err != nil {
			return updated, fmt.Errorf("firmware identity: step node backfill node %s: %w", node.NodeID, err)
		}
		updated++
		logger.Infof("[firmware-migrate] node %s hardware profile backfilled: %s (chip=%s flash_mb=%d psram=%s)",
			node.NodeID, prof.ID, prof.Chip, prof.FlashMB, psram)
	}
	if len(unresolvedIDs) > 0 {
		logger.Warnf("[firmware-migrate] %d node(s) have no resolvable hardware profile and remain unknown: %s",
			len(unresolvedIDs), strings.Join(unresolvedIDs, ","))
	}
	return updated, nil
}

// BackfillOTATaskSnapshots 只填空值：用 Unscoped 按 firmware_id 查固件
// （兼容软删历史行），填 to_profile、to_elf_sha256；已有值不改写。
// 固件不存在或 elf_sha256 为空时留空并记录告警（运行时按版本兜底）。
func BackfillOTATaskSnapshots(tx *gorm.DB) (int, error) {
	var tasks []models.OTATask
	if err := tx.Where("to_profile = '' OR to_elf_sha256 = ''").Order("id ASC").Find(&tasks).Error; err != nil {
		return 0, fmt.Errorf("firmware identity: step task snapshot load tasks: %w", err)
	}
	updated := 0
	for i := range tasks {
		task := &tasks[i]
		if task.FirmwareID == 0 {
			logger.Warnf("[firmware-migrate] ota task id=%d (ota_id=%s) has firmware_id=0; snapshot left empty (version fallback)", task.ID, task.OtaID)
			continue
		}
		var fw models.Firmware
		err := tx.Unscoped().Where("id = ?", task.FirmwareID).First(&fw).Error
		if err != nil {
			logger.Warnf("[firmware-migrate] ota task id=%d (ota_id=%s) firmware_id=%d not found (including soft-deleted); snapshot left empty (version fallback)",
				task.ID, task.OtaID, task.FirmwareID)
			continue
		}
		updates := map[string]interface{}{}
		if task.ToProfile == "" && fw.Profile != "" {
			updates["to_profile"] = fw.Profile
		}
		if task.ToElfSHA256 == "" && fw.ElfSHA256 != "" {
			updates["to_elf_sha256"] = fw.ElfSHA256
		} else if task.ToElfSHA256 == "" && fw.ElfSHA256 == "" {
			logger.Warnf("[firmware-migrate] ota task id=%d (ota_id=%s) firmware_id=%d has empty elf_sha256; to_elf_sha256 left empty (version fallback)",
				task.ID, task.OtaID, task.FirmwareID)
		}
		if len(updates) == 0 {
			continue
		}
		if err := tx.Model(&models.OTATask{}).Where("id = ?", task.ID).Updates(updates).Error; err != nil {
			return updated, fmt.Errorf("firmware identity: step task snapshot update task %d: %w", task.ID, err)
		}
		updated++
	}
	return updated, nil
}

// DedupeFirmwareProfileVersion 对 identity_state='verified' 且 profile<>” 的
// (profile, version) 分组去重（不含软删行）：优先保留未撤回行，其次最小 id；
// 其余标记 duplicate（不进入唯一索引、不可选）。
func DedupeFirmwareProfileVersion(tx *gorm.DB) (int, error) {
	type profileVersionGroup struct {
		Profile string
		Version string
		Cnt     int64
	}
	var groups []profileVersionGroup
	if err := tx.Model(&models.Firmware{}).
		Select("profile, version, COUNT(*) AS cnt").
		Where("profile <> '' AND identity_state = ? AND deleted_at IS NULL", IdentityVerified).
		Group("profile, version").
		Having("COUNT(*) > 1").
		Scan(&groups).Error; err != nil {
		return 0, fmt.Errorf("firmware identity: step profile-version group duplicates: %w", err)
	}
	moved := 0
	for _, group := range groups {
		var rows []models.Firmware
		if err := tx.Where("profile = ? AND version = ? AND identity_state = ? AND deleted_at IS NULL",
			group.Profile, group.Version, IdentityVerified).
			Order("id ASC").Find(&rows).Error; err != nil {
			return moved, fmt.Errorf("firmware identity: step profile-version list %s/%s: %w", group.Profile, group.Version, err)
		}
		if len(rows) <= 1 {
			continue
		}
		keepIdx := -1
		for i := range rows {
			if rows[i].WithdrawnAt == nil {
				keepIdx = i
				break
			}
		}
		if keepIdx < 0 {
			keepIdx = 0
		}
		dupIDs := make([]uint, 0, len(rows)-1)
		for i := range rows {
			if i != keepIdx {
				dupIDs = append(dupIDs, rows[i].ID)
			}
		}
		if err := tx.Model(&models.Firmware{}).Where("id IN ?", dupIDs).
			Update("identity_state", IdentityDuplicate).Error; err != nil {
			return moved, fmt.Errorf("firmware identity: step profile-version mark duplicates %v: %w", dupIDs, err)
		}
		logger.Warnf("[firmware-migrate] profile=%s version=%s has %d rows: kept id=%d, marked duplicate ids=%v",
			group.Profile, group.Version, group.Cnt, rows[keepIdx].ID, dupIDs)
		moved += len(dupIDs)
	}
	return moved, nil
}
