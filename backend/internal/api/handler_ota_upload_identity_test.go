package api

import (
	"bytes"
	"encoding/binary"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/dbschema"
	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"
)

func uploadStatus(t *testing.T, r http.Handler, pkg []byte, name string) (int, string, string) {
	t.Helper()
	w := httptest.NewRecorder()
	r.ServeHTTP(w, firmwareUploadWithPackage(t, name, pkg))
	_, errCode := decodeEnvelopeErrorCode(t, w.Body.String())
	return w.Code, errCode, w.Body.String()
}

func TestFirmwareUpload_MissingIdentityStrictAndP0(t *testing.T) {
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-upload-test.local")
	image := firmwareTestImage(0x000D, 3, "2.8.0", "missing-identity")
	manifest := firmwareTestManifest(t, "ehome_collector.bin", image, false, "c6-n8")
	pkg := firmwareTestPackageFromManifest(t, manifest, "ehome_collector.bin", image)

	t.Run("P1 strict rejects missing identity", func(t *testing.T) {
		t.Chdir(t.TempDir())
		r, db, _ := setupOTATest(t)
		status, code, body := uploadStatus(t, r, pkg, "missing.ehfw")
		if status != http.StatusBadRequest || code != firmwareid.CodeIdentityMissing {
			t.Fatalf("status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeIdentityMissing, truncateBody(body))
		}
		var n int64
		db.Model(&models.Firmware{}).Count(&n)
		if n != 0 {
			t.Fatalf("rejected upload wrote %d firmware rows", n)
		}
		assertNoFirmwareOrphans(t)
	})

	t.Run("P0 policy allows missing identity but validates manifest profile", func(t *testing.T) {
		t.Chdir(t.TempDir())
		r, db, _ := setupOTATestWithUploadPolicy(t, nil, FirmwareUploadPolicy{AllowMissingIdentityBlock: true})
		status, code, body := uploadStatus(t, r, pkg, "missing-p0.ehfw")
		if status != http.StatusCreated {
			t.Fatalf("P0 missing-block upload status=%d code=%q: %s", status, code, truncateBody(body))
		}
		var fw models.Firmware
		if err := db.First(&fw).Error; err != nil {
			t.Fatalf("load firmware: %v", err)
		}
		if fw.Profile != "c6-n8" || fw.BuildProfile != "c6-n8" || fw.ModelKey != "esp32c6-n8" || fw.IdentityState != "verified" {
			t.Fatalf("P0 uploaded firmware = profile=%q build_profile=%q model_key=%q state=%q", fw.Profile, fw.BuildProfile, fw.ModelKey, fw.IdentityState)
		}
	})

	t.Run("P0 still rejects bad block", func(t *testing.T) {
		t.Chdir(t.TempDir())
		badBlock := firmwareTestIdentityBlock(0x000D, 8, false, "c6-n8", "2.8.0")
		badBlock[71] ^= 0xFF // break CRC
		badImage := append(append([]byte(nil), image...), badBlock...)
		badPkg := firmwareTestPackageFromManifest(t, firmwareTestManifest(t, "ehome_collector.bin", badImage, false, "c6-n8"), "ehome_collector.bin", badImage)
		r, _, _ := setupOTATestWithUploadPolicy(t, nil, FirmwareUploadPolicy{AllowMissingIdentityBlock: true})
		status, code, body := uploadStatus(t, r, badPkg, "badexplicitp0.ehfw")
		if status != http.StatusBadRequest || code != firmwareid.CodeIdentityInvalid {
			t.Fatalf("P0 bad block: status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeIdentityInvalid, truncateBody(body))
		}
	})

	t.Run("P0 missing profile outside catalog is FW_PROFILE_UNSUPPORTED", func(t *testing.T) {
		t.Chdir(t.TempDir())
		// c6 + PSRAM 没有目录档位（c6p-n8 可推导但不在目录）。
		badProfileImage := firmwareTestImage(0x000D, 3, "2.8.0", "missing-unknown-profile")
		badPkg := firmwareTestPackageFromManifest(t, firmwareTestManifest(t, "ehome_collector.bin", badProfileImage, true, "c6p-n8"), "ehome_collector.bin", badProfileImage)
		r, _, _ := setupOTATestWithUploadPolicy(t, nil, FirmwareUploadPolicy{AllowMissingIdentityBlock: true})
		status, code, body := uploadStatus(t, r, badPkg, "badprofilep0.ehfw")
		if status != http.StatusBadRequest || code != firmwareid.CodeProfileUnsupported {
			t.Fatalf("P0 unknown profile: status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeProfileUnsupported, truncateBody(body))
		}
	})
}

func TestFirmwareUpload_InvalidIdentityBlocks(t *testing.T) {
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-upload-test.local")
	base := firmwareTestImage(0x000D, 3, "2.8.0", "identity-invalid")
	good := firmwareTestIdentityBlock(0x000D, 8, false, "c6-n8", "2.8.0")

	withBlock := func(blocks ...[]byte) []byte {
		img := append([]byte(nil), base...)
		for _, b := range blocks {
			img = append(img, b...)
		}
		return img
	}
	badCRC := append([]byte(nil), good...)
	badCRC[71] ^= 0x01
	badMagic := append([]byte(nil), good...)
	badMagic[9] = 1 // 保留魔数但 flags 非法（魔数诱饵）

	cases := []struct {
		name  string
		image []byte
	}{
		{"bad crc", withBlock(badCRC)},
		{"bad profile regex in block", withBlock(func() []byte {
			b := append([]byte(nil), good...)
			copy(b[16:32], "C6_N8\x00")
			binary.LittleEndian.PutUint32(b[68:72], crc32Checksum(b[:68]))
			return b
		}())},
		{"two valid blocks", withBlock(good, good)},
		{"truncated block at eof", append(append([]byte(nil), base...), good[:40]...)},
		{"magic decoy after valid block", withBlock(good, badMagic)},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			t.Chdir(t.TempDir())
			r, _, _ := setupOTATest(t)
			manifest := firmwareTestManifest(t, "ehome_collector.bin", tc.image, false, "c6-n8")
			pkg := firmwareTestPackageFromManifest(t, manifest, "ehome_collector.bin", tc.image)
			status, code, body := uploadStatus(t, r, pkg, "invalid.ehfw")
			if status != http.StatusBadRequest || code != firmwareid.CodeIdentityInvalid {
				t.Fatalf("status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeIdentityInvalid, truncateBody(body))
			}
			assertNoFirmwareOrphans(t)
		})
	}
}

func TestFirmwareUpload_IdentityConflictWithImageHeader(t *testing.T) {
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-upload-test.local")
	cases := []struct {
		name  string
		block []byte
		psram bool
		prf   string
	}{
		{"chip mismatch", firmwareTestIdentityBlock(0x0009, 8, false, "s3-n8", "2.8.0"), false, "s3-n8"},
		{"flash mismatch", firmwareTestIdentityBlock(0x000D, 16, false, "c6-n16", "2.8.0"), false, "c6-n16"},
		{"version mismatch", firmwareTestIdentityBlock(0x000D, 8, false, "c6-n8", "2.9.0"), false, "c6-n8"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			t.Chdir(t.TempDir())
			r, _, _ := setupOTATest(t)
			img := append(firmwareTestImage(0x000D, 3, "2.8.0", "identity-conflict-"+tc.name), tc.block...)
			manifest := firmwareTestManifest(t, "ehome_collector.bin", img, tc.psram, tc.prf)
			pkg := firmwareTestPackageFromManifest(t, manifest, "ehome_collector.bin", img)
			status, code, body := uploadStatus(t, r, pkg, "conflict.ehfw")
			if status != http.StatusBadRequest || code != firmwareid.CodeIdentityConflict {
				t.Fatalf("status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeIdentityConflict, truncateBody(body))
			}
		})
	}
}

func TestFirmwareUpload_ProfileUnsupported(t *testing.T) {
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-upload-test.local")
	t.Run("unknown placeholder block and manifest", func(t *testing.T) {
		t.Chdir(t.TempDir())
		r, _, _ := setupOTATest(t)
		img := append(firmwareTestImage(0x000D, 3, "0.0.0", "identity-unknown"),
			firmwareTestIdentityBlock(0x000D, 8, false, "unknown", "0.0.0")...)
		manifest := firmwareTestManifest(t, "ehome_collector.bin", img, false, "unknown")
		pkg := firmwareTestPackageFromManifest(t, manifest, "ehome_collector.bin", img)
		status, code, body := uploadStatus(t, r, pkg, "unknown.ehfw")
		if status != http.StatusBadRequest || code != firmwareid.CodeProfileUnsupported {
			t.Fatalf("status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeProfileUnsupported, truncateBody(body))
		}
	})
	t.Run("catalog fact mismatch", func(t *testing.T) {
		t.Chdir(t.TempDir())
		r, _, _ := setupOTATest(t)
		// 块声明 c6-n16，但镜像/块事实是 8MB。
		img := append(firmwareTestImage(0x000D, 3, "2.8.0", "identity-fact-mismatch"),
			firmwareTestIdentityBlock(0x000D, 8, false, "c6-n16", "2.8.0")...)
		manifest := firmwareTestManifest(t, "ehome_collector.bin", img, false, "c6-n16")
		pkg := firmwareTestPackageFromManifest(t, manifest, "ehome_collector.bin", img)
		status, code, body := uploadStatus(t, r, pkg, "factmismatch.ehfw")
		if status != http.StatusBadRequest || code != firmwareid.CodeProfileUnsupported {
			t.Fatalf("status=%d code=%q, want 400/%s (%s)", status, code, firmwareid.CodeProfileUnsupported, truncateBody(body))
		}
	})
}

func TestFirmwareUpload_VersionDuplicateRules(t *testing.T) {
	t.Chdir(t.TempDir())
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-upload-test.local")
	r, db, _ := setupOTATest(t)

	upload := func(seed, version string) (int, string, string) {
		img := firmwareTestImageWithIdentity(0x000D, 3, version, seed, "c6-n8", false)
		pkg := firmwareTestPackage(t, "ehome_collector.bin", img, false, "c6-n8")
		return uploadStatus(t, r, pkg, seed+".ehfw")
	}
	status, code, body := upload("ver-dup-a", "2.8.0")
	if status != http.StatusCreated {
		t.Fatalf("first upload status=%d code=%q (%s)", status, code, truncateBody(body))
	}
	// 不同构建（elf 不同）、同档位同版本 → FW_VERSION_DUPLICATE。
	status, code, body = upload("ver-dup-b", "2.8.0")
	if status != http.StatusConflict || code != firmwareid.CodeVersionDuplicate {
		t.Fatalf("second upload status=%d code=%q (%s), want 409/%s", status, code, truncateBody(body), firmwareid.CodeVersionDuplicate)
	}
	// 已撤回行仍占用版本号。
	var first models.Firmware
	if err := db.First(&first).Error; err != nil {
		t.Fatalf("load first: %v", err)
	}
	now := time.Now()
	if err := db.Model(&first).Update("withdrawn_at", &now).Error; err != nil {
		t.Fatalf("withdraw first: %v", err)
	}
	status, code, body = upload("ver-dup-c", "2.8.0")
	if status != http.StatusConflict || code != firmwareid.CodeVersionDuplicate {
		t.Fatalf("withdrawn version reuse status=%d code=%q (%s), want 409/%s", status, code, truncateBody(body), firmwareid.CodeVersionDuplicate)
	}
	// 不同档位同版本允许。
	s3img := firmwareTestImageWithIdentity(0x0009, 4, "2.8.0", "ver-dup-other-profile", "s3-n16", false)
	s3pkg := firmwareTestPackage(t, "ehome_collector.bin", s3img, false, "s3-n16")
	status, code, body = uploadStatus(t, r, s3pkg, "s3-n16.ehfw")
	if status != http.StatusCreated {
		t.Fatalf("different profile same version status=%d code=%q (%s), want 201", status, code, truncateBody(body))
	}
	// 删除已撤回行后释放版本号。
	if err := db.Delete(&first).Error; err != nil {
		t.Fatalf("delete first: %v", err)
	}
	status, code, body = upload("ver-dup-d", "2.8.0")
	if status != http.StatusCreated {
		t.Fatalf("released version upload status=%d code=%q (%s), want 201", status, code, truncateBody(body))
	}
}

func TestFirmwareUpload_ConcurrentUniqueConflictMapping(t *testing.T) {
	db := setupTestDB(t)
	if err := dbschema.EnsureFirmwareIdentityIndex(db); err != nil {
		t.Fatalf("ensure indexes: %v", err)
	}
	first := models.Firmware{
		Version: "1.0.0", Checksum: "c", URL: "http://x/1", Profile: "c6-n8",
		IdentityState: "verified", ElfSHA256: strings.Repeat("a", 64),
	}
	if err := db.Create(&first).Error; err != nil {
		t.Fatalf("seed firmware: %v", err)
	}
	// 并发同 elf（不同 profile/version）→ DB 唯一冲突映射 FW_DUPLICATE。
	dupElf := models.Firmware{
		Version: "2.0.0", Checksum: "c", URL: "http://x/2", Profile: "c6-n16",
		IdentityState: "verified", ElfSHA256: strings.Repeat("a", 64),
	}
	err := db.Create(&dupElf).Error
	if err == nil {
		t.Fatal("duplicate elf create succeeded; unique index not in force")
	}
	if code, ok := classifyFirmwareCreateConflict(db, err, dupElf.ElfSHA256, dupElf.Profile, dupElf.Version); !ok || code != firmwareid.CodeDuplicate {
		t.Fatalf("elf conflict mapped to (%q,%v), want %q,true (err=%v)", code, ok, firmwareid.CodeDuplicate, err)
	}
	// 并发同 (profile, version) 不同 elf → FW_VERSION_DUPLICATE。
	dupVer := models.Firmware{
		Version: "1.0.0", Checksum: "c", URL: "http://x/3", Profile: "c6-n8",
		IdentityState: "verified", ElfSHA256: strings.Repeat("b", 64),
	}
	err = db.Create(&dupVer).Error
	if err == nil {
		t.Fatal("duplicate (profile, version) create succeeded; unique index not in force")
	}
	if code, ok := classifyFirmwareCreateConflict(db, err, dupVer.ElfSHA256, dupVer.Profile, dupVer.Version); !ok || code != firmwareid.CodeVersionDuplicate {
		t.Fatalf("version conflict mapped to (%q,%v), want %q,true (err=%v)", code, ok, firmwareid.CodeVersionDuplicate, err)
	}
}

func TestFirmwareUpload_MultipartBodyOver8MiB(t *testing.T) {
	t.Chdir(t.TempDir())
	r, _, _ := setupOTATest(t)
	var body bytes.Buffer
	writer := multipart.NewWriter(&body)
	part, err := writer.CreateFormFile("file", "huge.ehfw")
	if err != nil {
		t.Fatalf("create form file: %v", err)
	}
	if _, err := part.Write(bytes.Repeat([]byte("A"), (8<<20)+1024)); err != nil {
		t.Fatalf("write huge payload: %v", err)
	}
	if err := writer.Close(); err != nil {
		t.Fatalf("close multipart: %v", err)
	}
	req := httptest.NewRequest(http.MethodPost, "/api/v1/firmwares/upload", &body)
	req.Header.Set("Content-Type", writer.FormDataContentType())
	req.Header.Set("Authorization", authHeader(t))
	w := httptest.NewRecorder()
	r.ServeHTTP(w, req)
	if w.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("status=%d, want 413 (%s)", w.Code, truncateBody(w.Body.String()))
	}
	if _, code := decodeEnvelopeErrorCode(t, w.Body.String()); code != "FW_PKG_TOO_LARGE" {
		t.Fatalf("error_code = %q, want FW_PKG_TOO_LARGE", code)
	}
}

func TestFirmwareUpload_P0PolicyStillRejectsManifestConflict(t *testing.T) {
	t.Chdir(t.TempDir())
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-upload-test.local")
	r, _, _ := setupOTATestWithUploadPolicy(t, nil, FirmwareUploadPolicy{AllowMissingIdentityBlock: true})
	img := firmwareTestImage(0x0009, 3, "2.8.0", "p0-conflict")
	// 缺块时清单 profile 必须能由镜像事实还原：s3/8MB/no-psram 应为 s3-n8。
	pkg := firmwareTestPackageFromManifest(t, firmwareTestManifest(t, "ehome_collector.bin", img, false, "s3p-n16"), "ehome_collector.bin", img)
	status, code, body := uploadStatus(t, r, pkg, "p0conflict.ehfw")
	if status != http.StatusBadRequest || code != "FW_PKG_CONFLICT" {
		t.Fatalf("status=%d code=%q, want 400/FW_PKG_CONFLICT (%s)", status, code, truncateBody(body))
	}
}

// helpers for constructing crafted blocks in tests.
func crc32Checksum(data []byte) uint32 {
	var table [256]uint32
	for i := range table {
		c := uint32(i)
		for k := 0; k < 8; k++ {
			if c&1 != 0 {
				c = 0xEDB88320 ^ (c >> 1)
			} else {
				c >>= 1
			}
		}
		table[i] = c
	}
	crc := uint32(0xFFFFFFFF)
	for _, b := range data {
		crc = table[byte(crc)^b] ^ (crc >> 8)
	}
	return ^crc
}
