package main

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"hash/crc32"
	"os"
	"path/filepath"
	"testing"

	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"

	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
)

func openCtlTestDB(t *testing.T) *gorm.DB {
	t.Helper()
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if err := db.AutoMigrate(&models.Node{}, &models.Firmware{}, &models.SecurityAuditEvent{}); err != nil {
		t.Fatalf("automigrate: %v", err)
	}
	return db
}

func TestApplyNodeHWSetProfileAndAudit(t *testing.T) {
	db := openCtlTestDB(t)
	if err := db.Create(&models.Node{
		NodeID: "N-SET", Name: "set", Platform: "ESP32C6", Model: "esp32c6", HwSource: "unknown",
	}).Error; err != nil {
		t.Fatalf("seed node: %v", err)
	}
	prof, oldProfile, oldSource, deprecated, err := applyNodeHWSet(db, "N-SET", "s3p-n16", -1, "", "tester")
	if err != nil {
		t.Fatalf("applyNodeHWSet: %v", err)
	}
	if prof.ID != "s3p-n16" || oldProfile != "" || oldSource != "unknown" || deprecated {
		t.Fatalf("result = prof=%q oldProfile=%q oldSource=%q deprecated=%v", prof.ID, oldProfile, oldSource, deprecated)
	}
	var node models.Node
	if err := db.Where("node_id = ?", "N-SET").First(&node).Error; err != nil {
		t.Fatalf("reload node: %v", err)
	}
	if node.HwProfile != "s3p-n16" || node.HwSource != "manual" || node.Platform != "ESP32S3" ||
		node.HwFlashMB != 16 || node.HwPsram != "yes" || node.HwReportedAt != nil {
		t.Fatalf("node after set = %+v", node)
	}
	var event models.SecurityAuditEvent
	if err := db.Where("event_name = ?", "node.hardware_profile.set").First(&event).Error; err != nil {
		t.Fatalf("audit event missing: %v", err)
	}
	if event.ActorType != "cli" || event.TargetType != "node" || event.TargetID != "N-SET" || event.Result != "success" {
		t.Fatalf("audit envelope = %+v", event)
	}
	var meta map[string]interface{}
	if err := json.Unmarshal([]byte(event.Metadata), &meta); err != nil {
		t.Fatalf("audit metadata: %v", err)
	}
	for key, want := range map[string]string{
		"old_profile": "", "new_profile": "s3p-n16", "old_source": "unknown", "new_source": "manual", "actor": "tester", "node_id": "N-SET",
	} {
		if meta[key] != want {
			t.Errorf("audit metadata[%q] = %v, want %q", key, meta[key], want)
		}
	}
}

func TestApplyNodeHWSetRejectsMismatchEvenWithAliases(t *testing.T) {
	db := openCtlTestDB(t)
	if err := db.Create(&models.Node{
		NodeID: "N-MIS", Name: "mis", Platform: "ESP32C6", Model: "esp32c6p",
		HwProfile: "c6-n8", HwSource: "mismatch",
	}).Error; err != nil {
		t.Fatalf("seed node: %v", err)
	}
	cases := []struct {
		name    string
		profile string
		flash   int
		psram   string
	}{
		{"--profile", "c6-n8", -1, ""},
		{"legacy aliases", "", 8, "no"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, _, _, _, err := applyNodeHWSet(db, "N-MIS", tc.profile, tc.flash, tc.psram, "tester")
			if !errors.Is(err, errNodeHWMismatch) {
				t.Fatalf("err = %v, want errNodeHWMismatch", err)
			}
			var audits int64
			db.Model(&models.SecurityAuditEvent{}).Count(&audits)
			if audits != 0 {
				t.Fatalf("rejected set wrote %d audit row(s)", audits)
			}
		})
	}
}

func TestApplyNodeHWSetDeprecatedAliases(t *testing.T) {
	db := openCtlTestDB(t)
	if err := db.Create(&models.Node{
		NodeID: "N-ALIAS", Name: "alias", Platform: "ESP32C6", Model: "esp32c6", HwSource: "unknown",
	}).Error; err != nil {
		t.Fatalf("seed node: %v", err)
	}
	prof, _, _, deprecated, err := applyNodeHWSet(db, "N-ALIAS", "", 16, "no", "tester")
	if err != nil {
		t.Fatalf("alias apply: %v", err)
	}
	if prof.ID != "c6-n16" || !deprecated {
		t.Fatalf("alias result = %q deprecated=%v, want c6-n16/deprecated", prof.ID, deprecated)
	}
	var node models.Node
	db.Where("node_id = ?", "N-ALIAS").First(&node)
	if node.HwProfile != "c6-n16" || node.HwSource != "manual" || node.HwFlashMB != 16 || node.HwPsram != "no" {
		t.Fatalf("node after alias set = %+v", node)
	}

	// 别名无法由目录还原完整档位时必须失败。
	bad := []models.Node{
		{NodeID: "N-BAD-CHIP", Name: "badchip", Platform: "ESP32", Model: "ESP32", HwSource: "unknown"},
		{NodeID: "N-BAD-FLASH", Name: "badflash", Platform: "ESP32C6", Model: "esp32c6", HwSource: "unknown"},
	}
	for i := range bad {
		if err := db.Create(&bad[i]).Error; err != nil {
			t.Fatalf("seed %s: %v", bad[i].NodeID, err)
		}
	}
	if _, _, _, _, err := applyNodeHWSet(db, "N-BAD-CHIP", "", 8, "no", "tester"); err == nil {
		t.Error("aliases with unknown chip must fail")
	}
	if _, _, _, _, err := applyNodeHWSet(db, "N-BAD-FLASH", "", -1, "no", "tester"); err == nil {
		t.Error("aliases with incomplete flash must fail")
	}
	if _, _, _, _, err := applyNodeHWSet(db, "N-ALIAS", "c6-n8", 8, "no", "tester"); err == nil {
		t.Error("--profile combined with legacy aliases must fail")
	}
	if _, _, _, _, err := applyNodeHWSet(db, "N-ALIAS", "not-a-profile", -1, "", "tester"); err == nil {
		t.Error("unknown --profile must fail")
	}
}

func ctlToyImage(chipID uint16, spiSize uint8, version, elfSeed string) []byte {
	if elfSeed == "" {
		elfSeed = version
	}
	buf := make([]byte, 640)
	buf[0] = 0xE9
	buf[3] = spiSize << 4
	binary.LittleEndian.PutUint16(buf[0x0C:], chipID)
	binary.LittleEndian.PutUint32(buf[0x20:], 0xABCD5432)
	copy(buf[0x30:0x50], version)
	copy(buf[0x50:0x70], "ehome_collector")
	copy(buf[0x70:0x80], "07:37:54")
	copy(buf[0x80:0x90], "Oct  5 2026")
	copy(buf[0x90:0xB0], "v6.1")
	sum := sha256.Sum256([]byte(elfSeed))
	copy(buf[0xB0:0xD0], sum[:])
	return buf
}

func ctlIdentityBlock(chipID, flashMB uint16, psram bool, profile, version string) []byte {
	b := make([]byte, 72)
	copy(b[0:8], firmwareid.IdentityMagic)
	b[8] = 1
	binary.LittleEndian.PutUint16(b[10:12], chipID)
	binary.LittleEndian.PutUint16(b[12:14], flashMB)
	if psram {
		b[14] = 1
	}
	copy(b[16:32], profile)
	copy(b[32:64], version)
	binary.LittleEndian.PutUint32(b[68:72], crc32.ChecksumIEEE(b[:68]))
	return b
}

func writeCtlPackage(t *testing.T, image []byte, psram bool, profile string) string {
	t.Helper()
	sum := sha256.Sum256(image)
	manifest := map[string]interface{}{
		"format": "ehome-firmware", "format_version": 1,
		"packer": map[string]interface{}{"name": "pack_firmware.py", "version": "1.0.0"},
		"artifact": map[string]interface{}{
			"name": "ehome_collector.bin", "size": len(image), "sha256": hex.EncodeToString(sum[:]),
		},
		"identity": map[string]interface{}{"psram": psram, "profile": profile},
	}
	raw, _ := json.Marshal(manifest)
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for _, e := range []struct {
		name string
		data []byte
	}{{"fw-manifest.json", raw}, {"ehome_collector.bin", image}} {
		w, err := zw.CreateHeader(&zip.FileHeader{Name: e.name, Method: zip.Store})
		if err != nil {
			t.Fatalf("zip header: %v", err)
		}
		if _, err := w.Write(e.data); err != nil {
			t.Fatalf("zip write: %v", err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatalf("zip close: %v", err)
	}
	path := filepath.Join(t.TempDir(), "fw.ehfw")
	if err := os.WriteFile(path, buf.Bytes(), 0o600); err != nil {
		t.Fatalf("write pkg: %v", err)
	}
	return path
}

func TestFirmwareVerifyChecksIdentityBlock(t *testing.T) {
	base := ctlToyImage(0x0009, 4, "3.1.0", "verify")
	withBlock := func(block []byte) []byte { return append(append([]byte(nil), base...), block...) }

	t.Run("valid", func(t *testing.T) {
		img := withBlock(ctlIdentityBlock(0x0009, 16, true, "s3p-n16", "3.1.0"))
		path := writeCtlPackage(t, img, true, "s3p-n16")
		info, err := loadFirmwarePackage(path)
		if err != nil {
			t.Fatalf("load: %v", err)
		}
		if err := info.checkAgainstManifest(); err != nil {
			t.Fatalf("check: %v", err)
		}
		if info.profileID() != "s3p-n16" {
			t.Fatalf("profileID = %q", info.profileID())
		}
		dump := info.identityBlockDump()
		if !dump.Present || !dump.Valid || dump.Profile != "s3p-n16" || !dump.PSRAM {
			t.Fatalf("block dump = %+v", dump)
		}
	})

	t.Run("missing identity", func(t *testing.T) {
		path := writeCtlPackage(t, base, true, "s3p-n16")
		info, err := loadFirmwarePackage(path)
		if err != nil {
			t.Fatalf("load: %v", err)
		}
		if code := firmwareid.Code(info.checkAgainstManifest()); code != firmwareid.CodeIdentityMissing {
			t.Fatalf("code = %q, want %s", code, firmwareid.CodeIdentityMissing)
		}
		if dump := info.identityBlockDump(); dump == nil || dump.Present || dump.Valid {
			t.Fatalf("dump = %+v, want absent", dump)
		}
	})

	t.Run("bad crc", func(t *testing.T) {
		block := ctlIdentityBlock(0x0009, 16, true, "s3p-n16", "3.1.0")
		block[71] ^= 0xFF
		path := writeCtlPackage(t, withBlock(block), true, "s3p-n16")
		info, _ := loadFirmwarePackage(path)
		if code := firmwareid.Code(info.checkAgainstManifest()); code != firmwareid.CodeIdentityInvalid {
			t.Fatalf("code = %q, want %s", code, firmwareid.CodeIdentityInvalid)
		}
	})

	t.Run("header conflict", func(t *testing.T) {
		block := ctlIdentityBlock(0x0009, 16, true, "s3p-n16", "3.2.0")
		path := writeCtlPackage(t, withBlock(block), true, "s3p-n16")
		info, _ := loadFirmwarePackage(path)
		if code := firmwareid.Code(info.checkAgainstManifest()); code != firmwareid.CodeIdentityConflict {
			t.Fatalf("code = %q, want %s", code, firmwareid.CodeIdentityConflict)
		}
	})

	t.Run("manifest conflict", func(t *testing.T) {
		img := withBlock(ctlIdentityBlock(0x0009, 16, true, "s3p-n16", "3.1.0"))
		path := writeCtlPackage(t, img, false, "s3-n16")
		info, _ := loadFirmwarePackage(path)
		if code := firmwareid.Code(info.checkAgainstManifest()); code != "FW_PKG_CONFLICT" {
			t.Fatalf("code = %q, want FW_PKG_CONFLICT", code)
		}
	})

	t.Run("profile unsupported", func(t *testing.T) {
		base0 := ctlToyImage(0x000D, 3, "0.0.0", "verify-unknown")
		img := append(append([]byte(nil), base0...), ctlIdentityBlock(0x000D, 8, false, "unknown", "0.0.0")...)
		path := writeCtlPackage(t, img, false, "unknown")
		info, _ := loadFirmwarePackage(path)
		if code := firmwareid.Code(info.checkAgainstManifest()); code != firmwareid.CodeProfileUnsupported {
			t.Fatalf("code = %q, want %s", code, firmwareid.CodeProfileUnsupported)
		}
	})
}
