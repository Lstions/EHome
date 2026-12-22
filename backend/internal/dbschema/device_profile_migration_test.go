package dbschema_test

import (
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/dbschema"
	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"gorm.io/gorm"
)

func loadNode(t *testing.T, db *gorm.DB, nodeID string) models.Node {
	t.Helper()
	var node models.Node
	if err := db.Where("node_id = ?", nodeID).First(&node).Error; err != nil {
		t.Fatalf("load node %s: %v", nodeID, err)
	}
	return node
}

func TestBackfillNodeHardware_GuardedMatchesCatalog(t *testing.T) {
	db := testutil.OpenTestDB(t)
	seed := []models.Node{
		{NodeID: "N-OK-S3P", Name: "ok s3p", Platform: "esp32s3", Model: "esp32s3p", HwFlashMB: 16, HwPsram: "yes"},
		{NodeID: "N-OK-C6", Name: "ok c6", Platform: "ESP32C6", Model: "esp32c6", HwFlashMB: 8, HwPsram: "no"},
		{NodeID: "N-OK-MODELPROFILE", Name: "profile", Platform: "", Model: "s3p-n16", HwFlashMB: 16, HwPsram: "yes"},
		{NodeID: "N-INCOMPLETE", Name: "incomplete", Platform: "esp32s3", Model: "esp32s3p"},
		{NodeID: "N-CONFLICT-CHIP", Name: "conflict", Platform: "esp32c6", Model: "esp32s3p", HwFlashMB: 16, HwPsram: "yes"},
		{NodeID: "N-CONFLICT-PSRAM", Name: "conflict psram", Platform: "esp32s3", Model: "esp32s3p", HwFlashMB: 16, HwPsram: "no"},
		{NodeID: "N-UNKNOWN", Name: "unknown", Platform: "ESP32", Model: "ESP32"},
	}
	for i := range seed {
		if err := db.Create(&seed[i]).Error; err != nil {
			t.Fatalf("seed node %s: %v", seed[i].NodeID, err)
		}
	}
	if _, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir()); err != nil {
		t.Fatalf("MigrateFirmwareIdentity: %v", err)
	}

	check := func(nodeID, profile, source, platform string, flash uint16, psram string) {
		t.Helper()
		n := loadNode(t, db, nodeID)
		if n.HwProfile != profile || n.HwSource != source || (platform != "*" && n.Platform != platform) || n.HwFlashMB != flash || n.HwPsram != psram {
			t.Fatalf("%s = profile=%q source=%q platform=%q flash=%d psram=%q, want profile=%q source=%q platform=%q flash=%d psram=%q",
				nodeID, n.HwProfile, n.HwSource, n.Platform, n.HwFlashMB, n.HwPsram, profile, source, platform, flash, psram)
		}
	}
	check("N-OK-S3P", "s3p-n16", "backfill", "ESP32S3", 16, "yes")
	check("N-OK-C6", "c6-n8", "backfill", "ESP32C6", 8, "no")
	check("N-OK-MODELPROFILE", "s3p-n16", "backfill", "ESP32S3", 16, "yes")
	// 不完整/冲突/未知：保持空/unknown，旧投影清空，不猜值。
	for _, id := range []string{"N-INCOMPLETE", "N-CONFLICT-CHIP", "N-CONFLICT-PSRAM", "N-UNKNOWN"} {
		check(id, "", "unknown", "*", 0, "")
	}

	// 第二次运行幂等：不产生新的 profile 回填。
	report, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir())
	if err != nil {
		t.Fatalf("second migration: %v", err)
	}
	if report.NodeHardwareBackfilled != 0 {
		t.Fatalf("second report.NodeHardwareBackfilled = %d, want 0", report.NodeHardwareBackfilled)
	}
	check("N-OK-S3P", "s3p-n16", "backfill", "ESP32S3", 16, "yes")
}

func TestBackfillNodeHardware_PreservesExistingSources(t *testing.T) {
	db := testutil.OpenTestDB(t)
	now := time.Now().UTC().Truncate(time.Second)
	seed := []models.Node{
		{NodeID: "N-REPORTED", Name: "reported", Platform: "ESP32C6", Model: "esp32c6", HwProfile: "c6-n8", HwSource: "reported", HwReportedAt: &now, HwFlashMB: 8, HwPsram: "no", FwElfSHA256: strings.Repeat("a", 64)},
		{NodeID: "N-MANUAL", Name: "manual", Platform: "ESP32S3", Model: "esp32s3", HwProfile: "s3-n8", HwSource: "manual", HwFlashMB: 8, HwPsram: "no"},
		{NodeID: "N-MISMATCH", Name: "mismatch", Platform: "ESP32C6", Model: "esp32c6p", HwProfile: "c6-n8", HwSource: "mismatch", HwReportedAt: &now, HwFlashMB: 0, HwPsram: ""},
		{NodeID: "N-MISMATCH-EMPTY", Name: "mismatch empty", Platform: "ESP32C6", Model: "esp32c6", HwProfile: "", HwSource: "mismatch", HwFlashMB: 8, HwPsram: "no"},
		{NodeID: "N-BACKFILL", Name: "backfill", Platform: "ESP32C6", Model: "esp32c6", HwProfile: "c6-n16", HwSource: "backfill", HwFlashMB: 16, HwPsram: "no"},
	}
	for i := range seed {
		if err := db.Create(&seed[i]).Error; err != nil {
			t.Fatalf("seed node %s: %v", seed[i].NodeID, err)
		}
	}
	snapshot := func() map[string]models.Node {
		out := map[string]models.Node{}
		for _, n := range seed {
			out[n.NodeID] = loadNode(t, db, n.NodeID)
		}
		return out
	}
	before := snapshot()
	for i := 0; i < 2; i++ {
		if _, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir()); err != nil {
			t.Fatalf("migration run %d: %v", i, err)
		}
	}
	after := snapshot()
	for id, b := range before {
		a := after[id]
		if a.HwProfile != b.HwProfile || a.HwSource != b.HwSource || a.HwFlashMB != b.HwFlashMB || a.HwPsram != b.HwPsram ||
			a.Platform != b.Platform || a.Model != b.Model || (a.HwReportedAt == nil) != (b.HwReportedAt == nil) {
			t.Fatalf("%s changed across migration: before=%+v after=%+v", id, b, a)
		}
	}
}

func TestBackfillFirmwareProfiles(t *testing.T) {
	db := testutil.OpenTestDB(t)
	rows := []models.Firmware{
		{Version: "1.0.0", Checksum: "c", URL: "http://x/1", BuildProfile: "s3p-n16", IdentityState: "verified", ElfSHA256: strings.Repeat("1", 64)},
		{Version: "1.0.0", Checksum: "c", URL: "http://x/2", Chip: "esp32c6", FlashMB: 8, Psram: "no", IdentityState: "verified", ElfSHA256: strings.Repeat("2", 64)},
		{Version: "1.0.0", Checksum: "c", URL: "http://x/3", Chip: "esp32c6", FlashMB: 8, Psram: "", IdentityState: "verified", ElfSHA256: strings.Repeat("3", 64)},
		{Version: "1.0.0", Checksum: "c", URL: "http://x/4", Chip: "", FlashMB: 0, Psram: "", IdentityState: "legacy", ElfSHA256: strings.Repeat("4", 64)},
		{Version: "2.0.0", Checksum: "c", URL: "http://x/5", Profile: "c6-n16", BuildProfile: "legacy-value", IdentityState: "verified", ElfSHA256: strings.Repeat("5", 64)},
	}
	for i := range rows {
		if err := db.Create(&rows[i]).Error; err != nil {
			t.Fatalf("seed firmware %d: %v", i, err)
		}
	}
	report, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir())
	if err != nil {
		t.Fatalf("MigrateFirmwareIdentity: %v", err)
	}
	if report.FirmwareProfileBackfilled != 2 || report.FirmwareMarkedLegacy != 1 {
		t.Fatalf("report profile_backfilled=%d marked_legacy=%d, want 2/1", report.FirmwareProfileBackfilled, report.FirmwareMarkedLegacy)
	}

	load := func(id uint) models.Firmware {
		var fw models.Firmware
		if err := db.First(&fw, id).Error; err != nil {
			t.Fatalf("load firmware %d: %v", id, err)
		}
		return fw
	}
	r1 := load(rows[0].ID)
	if r1.Profile != "s3p-n16" || r1.Chip != "esp32s3" || r1.FlashMB != 16 || r1.Psram != "yes" ||
		r1.ModelKey != "esp32s3-n16" || r1.BuildProfile != "s3p-n16" || r1.IdentityState != "verified" {
		t.Fatalf("build_profile row = %+v", r1)
	}
	r2 := load(rows[1].ID)
	if r2.Profile != "c6-n8" || r2.Chip != "esp32c6" || r2.FlashMB != 8 || r2.Psram != "no" ||
		r2.ModelKey != "esp32c6-n8" || r2.BuildProfile != "c6-n8" || r2.IdentityState != "verified" {
		t.Fatalf("facts row = %+v", r2)
	}
	r3 := load(rows[2].ID)
	if r3.Profile != "" || r3.IdentityState != "legacy" {
		t.Fatalf("incomplete verified row = profile %q state %q, want empty/legacy", r3.Profile, r3.IdentityState)
	}
	r4 := load(rows[3].ID)
	if r4.IdentityState != "legacy" || r4.Profile != "" {
		t.Fatalf("legacy row changed: %+v", r4)
	}
	// 已有 profile 的行不覆盖、不改状态。
	r5 := load(rows[4].ID)
	if r5.Profile != "c6-n16" || r5.BuildProfile != "legacy-value" || r5.IdentityState != "verified" {
		t.Fatalf("existing profile row was modified: %+v", r5)
	}

	// 幂等：第二次运行不再回填/标记。
	second, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir())
	if err != nil {
		t.Fatalf("second migration: %v", err)
	}
	if second.FirmwareProfileBackfilled != 0 || second.FirmwareMarkedLegacy != 0 {
		t.Fatalf("second migration not idempotent: %+v", second)
	}
}

func TestDedupeFirmwareProfileVersion_PriorityAndIndex(t *testing.T) {
	db := testutil.OpenTestDB(t)
	// 模拟迁移前的历史库：先去掉新唯一索引，才能插入重复 (profile, version)。
	if err := db.Migrator().DropIndex("firmwares", "uq_firmwares_profile_version"); err != nil {
		t.Fatalf("drop profile_version index: %v", err)
	}
	withdrawn := time.Now().UTC()
	seed := []models.Firmware{
		// 同档位同版本：id 较小的已撤回，应保留未撤回行（id 较大）。
		{Version: "2.0.0", Checksum: "c", URL: "http://x/1", Profile: "c6-n8", IdentityState: "verified", WithdrawnAt: &withdrawn, ElfSHA256: strings.Repeat("a", 64)},
		{Version: "2.0.0", Checksum: "c", URL: "http://x/2", Profile: "c6-n8", IdentityState: "verified", ElfSHA256: strings.Repeat("b", 64)},
		// 全部已撤回：保留最小 id。
		{Version: "3.0.0", Checksum: "c", URL: "http://x/3", Profile: "s3-n8", IdentityState: "verified", WithdrawnAt: &withdrawn, ElfSHA256: strings.Repeat("c", 64)},
		{Version: "3.0.0", Checksum: "c", URL: "http://x/4", Profile: "s3-n8", IdentityState: "verified", WithdrawnAt: &withdrawn, ElfSHA256: strings.Repeat("d", 64)},
		// 不同档位同版本：不冲突。
		{Version: "2.0.0", Checksum: "c", URL: "http://x/5", Profile: "c6-n16", IdentityState: "verified", ElfSHA256: strings.Repeat("e", 64)},
	}
	for i := range seed {
		if err := db.Create(&seed[i]).Error; err != nil {
			t.Fatalf("seed firmware %d: %v", i, err)
		}
	}
	report, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir())
	if err != nil {
		t.Fatalf("MigrateFirmwareIdentity: %v", err)
	}
	if report.VersionDeduplicated != 2 {
		t.Fatalf("VersionDeduplicated = %d, want 2", report.VersionDeduplicated)
	}
	state := func(id uint) string {
		var fw models.Firmware
		if err := db.First(&fw, id).Error; err != nil {
			t.Fatalf("load firmware %d: %v", id, err)
		}
		return fw.IdentityState
	}
	if got := state(seed[0].ID); got != "duplicate" {
		t.Errorf("withdrawn smaller id state = %q, want duplicate", got)
	}
	if got := state(seed[1].ID); got != "verified" {
		t.Errorf("non-withdrawn row state = %q, want verified", got)
	}
	if got := state(seed[2].ID); got != "verified" {
		t.Errorf("all-withdrawn smallest id state = %q, want verified", got)
	}
	if got := state(seed[3].ID); got != "duplicate" {
		t.Errorf("all-withdrawn larger id state = %q, want duplicate", got)
	}
	if got := state(seed[4].ID); got != "verified" {
		t.Errorf("different profile same version state = %q, want verified", got)
	}

	// 部分唯一索引生效：verified 同 (profile,version) 被拒；已撤回仍占键；
	// legacy/duplicate 不进入索引；软删后释放版本号。
	if err := db.Create(&models.Firmware{
		Version: "2.0.0", Checksum: "c", URL: "http://x/6", Profile: "c6-n8", IdentityState: "verified", ElfSHA256: strings.Repeat("f", 64),
	}).Error; err == nil {
		t.Fatal("duplicate (profile, version) was accepted; unique partial index not in force")
	}
	// 已撤回行仍占用版本号。
	softDel := models.Firmware{
		Version: "4.0.0", Checksum: "c", URL: "http://x/7", Profile: "c6-n8", IdentityState: "verified", WithdrawnAt: &withdrawn, ElfSHA256: strings.Repeat("7", 64),
	}
	if err := db.Create(&softDel).Error; err != nil {
		t.Fatalf("seed withdrawn firmware: %v", err)
	}
	if err := db.Create(&models.Firmware{
		Version: "4.0.0", Checksum: "c", URL: "http://x/8", Profile: "c6-n8", IdentityState: "verified", ElfSHA256: strings.Repeat("8", 64),
	}).Error; err == nil {
		t.Fatal("withdrawn firmware did not keep occupying (profile, version)")
	}
	// legacy 行不进入唯一索引。
	if err := db.Create(&models.Firmware{
		Version: "5.0.0", Checksum: "c", URL: "http://x/9", Profile: "c6-n16", IdentityState: "legacy", ElfSHA256: strings.Repeat("9", 64),
	}).Error; err != nil {
		t.Fatalf("legacy row rejected: %v", err)
	}
	if err := db.Create(&models.Firmware{
		Version: "5.0.0", Checksum: "c", URL: "http://x/a", Profile: "c6-n16", IdentityState: "verified", ElfSHA256: strings.Repeat("a1", 32),
	}).Error; err != nil {
		t.Fatalf("verified row collided with legacy row: %v", err)
	}
	// 软删后释放版本号。
	if err := db.Delete(&softDel).Error; err != nil {
		t.Fatalf("soft delete withdrawn firmware: %v", err)
	}
	if err := db.Create(&models.Firmware{
		Version: "4.0.0", Checksum: "c", URL: "http://x/b", Profile: "c6-n8", IdentityState: "verified", ElfSHA256: strings.Repeat("b1", 32),
	}).Error; err != nil {
		t.Fatalf("soft-deleted firmware still occupies (profile, version): %v", err)
	}
	// 重启重跑迁移仍幂等（索引重建同义）。
	if _, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir()); err != nil {
		t.Fatalf("rerun migration: %v", err)
	}
}

func TestBackfillOTATaskSnapshots(t *testing.T) {
	db := testutil.OpenTestDB(t)
	normal := models.Firmware{Version: "2.0.0", Checksum: "c", URL: "http://x/n", Profile: "c6-n8", IdentityState: "verified", ElfSHA256: strings.Repeat("a", 64)}
	if err := db.Create(&normal).Error; err != nil {
		t.Fatalf("seed firmware: %v", err)
	}
	deleted := models.Firmware{Version: "2.0.0", Checksum: "c", URL: "http://x/d", Profile: "s3-n16", IdentityState: "verified", ElfSHA256: strings.Repeat("b", 64)}
	if err := db.Create(&deleted).Error; err != nil {
		t.Fatalf("seed deleted firmware: %v", err)
	}
	if err := db.Delete(&deleted).Error; err != nil {
		t.Fatalf("soft delete firmware: %v", err)
	}
	emptyElf := models.Firmware{Version: "2.0.0", Checksum: "c", URL: "http://x/e", Profile: "c6-n16", IdentityState: "legacy"}
	if err := db.Create(&emptyElf).Error; err != nil {
		t.Fatalf("seed empty-elf firmware: %v", err)
	}
	tasks := []models.OTATask{
		{OtaID: "ota-1", NodeID: "N1", FirmwareID: normal.ID, Status: "success", ToVersion: "2.0.0"},
		{OtaID: "ota-2", NodeID: "N1", FirmwareID: deleted.ID, Status: "success", ToVersion: "2.0.0"},
		{OtaID: "ota-3", NodeID: "N1", FirmwareID: emptyElf.ID, Status: "failed", ToVersion: "2.0.0"},
		{OtaID: "ota-4", NodeID: "N1", FirmwareID: 999999, Status: "failed", ToVersion: "2.0.0"},
		// 已有快照不覆盖。
		{OtaID: "ota-5", NodeID: "N1", FirmwareID: normal.ID, Status: "failed", ToVersion: "2.0.0", ToProfile: "s3p-n16", ToElfSHA256: strings.Repeat("f", 64)},
	}
	for i := range tasks {
		if err := db.Create(&tasks[i]).Error; err != nil {
			t.Fatalf("seed task %d: %v", i, err)
		}
	}
	if _, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir()); err != nil {
		t.Fatalf("MigrateFirmwareIdentity: %v", err)
	}
	load := func(id uint) models.OTATask {
		var task models.OTATask
		if err := db.First(&task, id).Error; err != nil {
			t.Fatalf("load task %d: %v", id, err)
		}
		return task
	}
	t1 := load(tasks[0].ID)
	if t1.ToProfile != "c6-n8" || t1.ToElfSHA256 != strings.Repeat("a", 64) {
		t.Fatalf("task1 snapshot = %q/%q", t1.ToProfile, t1.ToElfSHA256)
	}
	t2 := load(tasks[1].ID)
	if t2.ToProfile != "s3-n16" || t2.ToElfSHA256 != strings.Repeat("b", 64) {
		t.Fatalf("soft-deleted firmware snapshot = %q/%q (Unscoped lookup required)", t2.ToProfile, t2.ToElfSHA256)
	}
	t3 := load(tasks[2].ID)
	if t3.ToProfile != "c6-n16" || t3.ToElfSHA256 != "" {
		t.Fatalf("empty elf snapshot = %q/%q, want c6-n16/empty", t3.ToProfile, t3.ToElfSHA256)
	}
	t4 := load(tasks[3].ID)
	if t4.ToProfile != "" || t4.ToElfSHA256 != "" {
		t.Fatalf("missing firmware snapshot = %q/%q, want empty", t4.ToProfile, t4.ToElfSHA256)
	}
	t5 := load(tasks[4].ID)
	if t5.ToProfile != "s3p-n16" || t5.ToElfSHA256 != strings.Repeat("f", 64) {
		t.Fatalf("existing snapshot overwritten: %q/%q", t5.ToProfile, t5.ToElfSHA256)
	}
	second, err := dbschema.MigrateFirmwareIdentity(db, t.TempDir())
	if err != nil {
		t.Fatalf("second migration: %v", err)
	}
	if second.TaskSnapshotBackfilled != 0 {
		t.Fatalf("second TaskSnapshotBackfilled = %d, want 0", second.TaskSnapshotBackfilled)
	}
}
