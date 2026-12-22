package main

import (
	"errors"
	"flag"
	"fmt"
	"os"
	"strings"

	"ehome/backend/internal/audit"
	"ehome/backend/internal/dbschema"
	"ehome/backend/internal/deviceprofile"
	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"

	"gorm.io/gorm"
)

// nodeHardwareProfileSetEventName 是人工设置档位的审计事件名（§3.4）。
const nodeHardwareProfileSetEventName = "node.hardware_profile.set"

// runNodeCLI 是节点硬件档案的更正入口（§3.4 / §3.5 data.fix）。
func runNodeCLI() {
	if len(os.Args) < 4 || os.Args[2] != "hw" {
		fatal("usage: ehomectl node hw <set|backfill>")
	}
	switch os.Args[3] {
	case "set":
		runNodeHWSet(os.Args[4:])
	case "backfill":
		runNodeHWBackfill(os.Args[4:])
	default:
		fatal("usage: ehomectl node hw <set|backfill>")
	}
}

var errNodeHWMismatch = errors.New("node hw_source is mismatch: manual hardware profile set is refused (reflash the correct profile on site)")

// resolveNodeHWSetProfile 解析 --profile 或已弃用的 --flash-mb/--psram 别名。
//
// 返回 (profile, deprecatedAliasUsed, error)；alias 只有在能由目录还原完整档位时生效。
func resolveNodeHWSetProfile(node *models.Node, profileFlag string, flashMB int, psramFlag string) (deviceprofile.Profile, bool, error) {
	profileFlag = strings.TrimSpace(profileFlag)
	hasLegacy := flashMB >= 0 || strings.TrimSpace(psramFlag) != ""
	if profileFlag != "" && hasLegacy {
		return deviceprofile.Profile{}, false, fmt.Errorf("--profile cannot be combined with deprecated --flash-mb/--psram")
	}
	if profileFlag != "" {
		prof, ok := deviceprofile.Lookup(profileFlag)
		if !ok {
			return deviceprofile.Profile{}, false, fmt.Errorf("--profile %q is not in the device profile catalog (valid: %s)", profileFlag, profileIDs())
		}
		return prof, false, nil
	}
	if !hasLegacy {
		return deviceprofile.Profile{}, false, fmt.Errorf("either --profile or deprecated --flash-mb/--psram is required (valid profiles: %s)", profileIDs())
	}
	// 弃用别名：与节点现有旧投影合并后，必须能由目录还原完整档位。
	effectiveFlash := node.HwFlashMB
	if flashMB >= 0 {
		if flashMB != 8 && flashMB != 16 {
			return deviceprofile.Profile{}, true, fmt.Errorf("--flash-mb must be 8 or 16 (got %d)", flashMB)
		}
		effectiveFlash = uint16(flashMB)
	}
	effectivePSRAM := strings.ToLower(strings.TrimSpace(node.HwPsram))
	if ps := strings.ToLower(strings.TrimSpace(psramFlag)); ps != "" {
		if ps != firmwareid.PSRAMYes && ps != firmwareid.PSRAMNo {
			return deviceprofile.Profile{}, true, fmt.Errorf("--psram must be yes or no (got %q)", psramFlag)
		}
		effectivePSRAM = ps
	}
	chip, _, _ := firmwareid.ParseNodeHardware(node.Platform, node.Model)
	if chip == "" {
		if existing, ok := deviceprofile.Lookup(node.HwProfile); ok {
			chip = existing.Chip
		}
	}
	if chip == "" {
		return deviceprofile.Profile{}, true, fmt.Errorf("cannot resolve node chip from platform=%q model=%q; use --profile", node.Platform, node.Model)
	}
	if (effectiveFlash != 8 && effectiveFlash != 16) || (effectivePSRAM != firmwareid.PSRAMYes && effectivePSRAM != firmwareid.PSRAMNo) {
		return deviceprofile.Profile{}, true, fmt.Errorf("--flash-mb/--psram cannot reconstruct a complete profile (flash=%d psram=%q); use --profile", effectiveFlash, effectivePSRAM)
	}
	prof, ok := deviceprofile.Default().LookupFacts(chip, effectiveFlash, effectivePSRAM == firmwareid.PSRAMYes)
	if !ok {
		return deviceprofile.Profile{}, true, fmt.Errorf("no device profile matches chip=%s flash_mb=%d psram=%s; use --profile", chip, effectiveFlash, effectivePSRAM)
	}
	return prof, true, nil
}

func profileIDs() string {
	list := deviceprofile.Default().List()
	ids := make([]string, 0, len(list))
	for _, p := range list {
		ids = append(ids, p.ID)
	}
	return strings.Join(ids, "/")
}

// runNodeHWSet 人工补录单台节点的硬件档案（--profile）。
//
// 闸门 OTA_GATE_HARDWARE_UNKNOWN 的人工出口；hw_source=mismatch 时直接拒绝
// （旧 --flash-mb/--psram 别名同样不能绕过）。写审计 node.hardware_profile.set。
func runNodeHWSet(args []string) {
	fs := flag.NewFlagSet("node hw set", flag.ExitOnError)
	nodeID := fs.String("id", "", "node_id, e.g. F0F5BD02F35C (required)")
	profileFlag := fs.String("profile", "", "hardware profile id (e.g. c6-n8, s3p-n16)")
	flashMB := fs.Int("flash-mb", -1, "deprecated: hardware flash size in MB: 8 or 16")
	psram := fs.String("psram", "", "deprecated: yes|no")
	_ = fs.Parse(args)
	if *nodeID == "" || (*profileFlag == "" && *flashMB < 0 && *psram == "") {
		fatal("usage: ehomectl node hw set --id <node_id> --profile <profile_id> [--flash-mb 8|16 --psram yes|no (deprecated)]")
	}

	db := connectDBNoMigrate()
	requireFirmwareIdentitySchema(db, "node hw set")
	actor := os.Getenv("USER")
	prof, oldProfile, oldSource, deprecated, err := applyNodeHWSet(db, *nodeID, *profileFlag, *flashMB, *psram, actor)
	if err != nil {
		if errors.Is(err, errNodeHWMismatch) {
			fatal(fmt.Sprintf("node %s: %v", *nodeID, err))
		}
		fatal(err.Error())
	}
	if deprecated {
		fmt.Fprintln(os.Stderr, "warning: --flash-mb/--psram are deprecated; use --profile <profile_id>")
	}
	newPSRAM := firmwareid.PSRAMNo
	if prof.PSRAM {
		newPSRAM = firmwareid.PSRAMYes
	}
	fmt.Printf("node %s hardware profile updated: profile=%s platform=%s flash_mb=%d psram=%s source=%s (was profile=%q source=%q)\n",
		*nodeID, prof.ID, deviceprofile.LegacyPlatform(prof.Chip), prof.FlashMB, newPSRAM, firmwareid.HwSourceManual, oldProfile, oldSource)
}

// applyNodeHWSet 是 node hw set --profile 的事务实现（便于单测）：
// 读取节点当前 hw_source（mismatch 拒绝）→ 解析/校验档位 → 写 manual 投影 + 审计。
func applyNodeHWSet(db *gorm.DB, nodeID, profileFlag string, flashMB int, psramFlag, actor string) (
	prof deviceprofile.Profile, oldProfile, oldSource string, deprecated bool, err error,
) {
	var node models.Node
	if err := db.Where("node_id = ?", nodeID).First(&node).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return prof, "", "", false, fmt.Errorf("node %s not found", nodeID)
		}
		return prof, "", "", false, err
	}
	if strings.ToLower(strings.TrimSpace(node.HwSource)) == firmwareid.HwSourceMismatch {
		return prof, "", "", false, errNodeHWMismatch
	}
	prof, deprecated, err = resolveNodeHWSetProfile(&node, profileFlag, flashMB, psramFlag)
	if err != nil {
		return prof, "", "", deprecated, err
	}
	oldProfile = node.HwProfile
	oldSource = node.HwSource
	newPSRAM := firmwareid.PSRAMNo
	if prof.PSRAM {
		newPSRAM = firmwareid.PSRAMYes
	}
	updates := map[string]interface{}{
		"hw_profile":     prof.ID,
		"hw_source":      firmwareid.HwSourceManual,
		"hw_reported_at": nil,
		"hw_flash_mb":    prof.FlashMB,
		"hw_psram":       newPSRAM,
		"platform":       deviceprofile.LegacyPlatform(prof.Chip),
	}
	if strings.TrimSpace(actor) == "" {
		actor = "ehomectl"
	}
	err = db.Transaction(func(tx *gorm.DB) error {
		res := tx.Model(&models.Node{}).Where("node_id = ?", nodeID).Updates(updates)
		if res.Error != nil {
			return res.Error
		}
		if res.RowsAffected != 1 {
			return fmt.Errorf("node %s update affected %d row(s)", nodeID, res.RowsAffected)
		}
		return audit.NewWriter(tx).Write(audit.Event{
			ActorType:     "cli",
			ActorSnapshot: actor,
			EventName:     nodeHardwareProfileSetEventName,
			EventVersion:  1,
			Result:        "success",
			TargetType:    "node",
			TargetID:      nodeID,
			Metadata: map[string]interface{}{
				"node_id":     nodeID,
				"old_profile": oldProfile,
				"new_profile": prof.ID,
				"old_source":  oldSource,
				"new_source":  firmwareid.HwSourceManual,
				"actor":       actor,
			},
		})
	})
	return prof, oldProfile, oldSource, deprecated, err
}

// runNodeHWBackfill 批量回填空档位节点（与启动迁移同一只填空守卫）。
//
// 只处理 hw_profile=” 且 hw_source in (”,'unknown') 的行；已有
// reported/manual/mismatch/backfill 行不改写。
func runNodeHWBackfill(args []string) {
	fs := flag.NewFlagSet("node hw backfill", flag.ExitOnError)
	_ = fs.Parse(args)

	db := connectDBNoMigrate()
	requireFirmwareIdentitySchema(db, "node hw backfill")
	updated := 0
	if err := db.Transaction(func(tx *gorm.DB) error {
		count, err := dbschema.BackfillNodeHardware(tx)
		updated = count
		return err
	}); err != nil {
		fatal(err.Error())
	}
	fmt.Printf("node hardware backfilled: %d row(s)\n", updated)
}

// requireFirmwareIdentitySchema 给只读/半只读命令一个可执行的失败信息。
//
// 这类命令不跑迁移（本仓既有纪律：自称只读的工具绝不偷偷改 schema），
// 列不存在时必须说清「先让新版本服务完成迁移」。
func requireFirmwareIdentitySchema(db *gorm.DB, command string) {
	if !db.Migrator().HasTable("firmwares") {
		fatal(fmt.Sprintf("%s: firmwares table does not exist yet; start the new backend once so migrations run", command))
	}
	if !db.Migrator().HasTable("nodes") {
		fatal(fmt.Sprintf("%s: nodes table does not exist yet; start the new backend once so migrations run", command))
	}
	for _, column := range []string{"profile", "identity_state", "elf_sha256", "channel"} {
		if !db.Migrator().HasColumn("firmwares", column) {
			fatal(fmt.Sprintf("%s: firmwares.%s is missing; start the new backend once so firmware identity migrations run, then retry", command, column))
		}
	}
	for _, column := range []string{"hw_profile", "hw_source", "hw_reported_at", "fw_elf_sha256"} {
		if !db.Migrator().HasColumn("nodes", column) {
			fatal(fmt.Sprintf("%s: nodes.%s is missing; start the new backend once so firmware identity migrations run, then retry", command, column))
		}
	}
}
