package nodemgr

import (
	"bytes"
	"encoding/hex"
	"testing"
	"time"

	"ehome/backend/internal/models"
	"ehome/backend/pkg/frame"

	"gorm.io/gorm"
)

func helloWithIdentity(deviceID, version, model, profile string, flashMB, psram uint64, elf []byte, extra ...func(*frame.Encoder)) []byte {
	enc := frame.NewEncoder(frame.MsgHello)
	enc.EncodeString(1, deviceID)
	enc.EncodeString(2, version)
	enc.EncodeString(3, model)
	enc.EncodeVarint(4, 2)
	enc.EncodeVarint(5, 7)
	enc.EncodeBool(6, true)
	enc.EncodeString(7, "manifest")
	enc.EncodeString(8, "2.6")
	enc.EncodeVarint(frame.HelloFieldHandshakeNonce, 42)
	if profile != "\x00none" {
		enc.EncodeString(frame.HelloFieldHwProfile, profile)
		enc.EncodeVarint(frame.HelloFieldFlashMB, flashMB)
		enc.EncodeVarint(frame.HelloFieldPsram, psram)
		enc.EncodeBytes(frame.HelloFieldElfSHA256, elf)
	}
	for _, fn := range extra {
		fn(enc)
	}
	return enc.Bytes()
}

func loadHelloNode(t *testing.T, db *gorm.DB, deviceID string) models.Node {
	t.Helper()
	var node models.Node
	if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
		t.Fatalf("load node %s: %v", deviceID, err)
	}
	return node
}

func TestHelloValidIdentityBlockReported(t *testing.T) {
	mgr, db, mock := newHelloTestManager(t)
	const deviceID = "sim-hello-valid"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)

	elf := bytes.Repeat([]byte{0xAB}, 32)
	// 模型 esp32s3p 必须规范化为 esp32s3 才能与 s3p-n16 目录芯片比对。
	payload := helloWithIdentity(deviceID, "3.1.0", "esp32s3p", "s3p-n16", 16, 1, elf)
	mgr.handleHello(deviceID, payload)
	mgr.wg.Wait()
	if acks := countHelloAcks(mock); acks != 1 {
		t.Fatalf("HelloAck count = %d, want 1", acks)
	}
	node := loadHelloNode(t, db, deviceID)
	if node.HwProfile != "s3p-n16" || node.HwSource != "reported" {
		t.Fatalf("hw_profile/source = %q/%q, want s3p-n16/reported", node.HwProfile, node.HwSource)
	}
	if node.HwReportedAt == nil {
		t.Fatal("hw_reported_at must be set for reported")
	}
	if node.FwElfSHA256 != hex.EncodeToString(elf) {
		t.Fatalf("fw_elf_sha256 = %q", node.FwElfSHA256)
	}
	if node.Platform != "ESP32S3" || node.HwFlashMB != 16 || node.HwPsram != "yes" {
		t.Fatalf("legacy projection = platform %q flash %d psram %q", node.Platform, node.HwFlashMB, node.HwPsram)
	}
	if node.Model != "esp32s3p" {
		t.Fatalf("raw model = %q, want esp32s3p preserved", node.Model)
	}
}

func TestHelloIdentitySemanticMismatchAcceptedWithAck(t *testing.T) {
	cases := []struct {
		name    string
		model   string
		profile string
		flashMB uint64
		psram   uint64
	}{
		{"profile outside catalog", "esp32c6", "unknown", 8, 0},
		{"empty profile", "esp32c6", "", 8, 0},
		{"flash 32", "esp32c6", "c6-n16", 32, 0},
		{"psram 2", "esp32c6", "c6-n8", 8, 2},
		{"model chip mismatch", "esp32s3p", "c6-n8", 8, 0},
		{"runtime flash mismatch", "esp32c6", "c6-n16", 8, 0},
		{"runtime psram mismatch", "esp32s3p", "s3-n16", 16, 1},
		{"profile empty and model mismatch", "esp32s3", "", 8, 1},
		{"max unknown profile length", "esp32c6", "abcdefghijklmno", 8, 0},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			mgr, db, mock := newHelloTestManager(t)
			deviceID := "sim-mismatch-" + tc.name
			nodeIDCache.Delete(deviceID)
			defer nodeIDCache.Delete(deviceID)
			elf := bytes.Repeat([]byte{0x11}, 32)
			mgr.handleHello(deviceID, helloWithIdentity(deviceID, "3.1.0", tc.model, tc.profile, tc.flashMB, tc.psram, elf))
			mgr.wg.Wait()
			if acks := countHelloAcks(mock); acks != 1 {
				t.Fatalf("semantic mismatch must be ACKed, got %d ACKs", acks)
			}
			node := loadHelloNode(t, db, deviceID)
			if node.HwSource != "mismatch" {
				t.Fatalf("hw_source = %q, want mismatch", node.HwSource)
			}
			if node.HwProfile != tc.profile {
				t.Fatalf("hw_profile = %q, want raw %q", node.HwProfile, tc.profile)
			}
			if node.HwReportedAt == nil {
				t.Fatal("hw_reported_at must be set for mismatch")
			}
			if node.FwElfSHA256 != hex.EncodeToString(elf) {
				t.Fatalf("fw_elf_sha256 = %q, want hex of syntactically valid elf", node.FwElfSHA256)
			}
			if node.HwFlashMB != 0 || node.HwPsram != "" {
				t.Fatalf("mismatch must clear legacy projection, got flash=%d psram=%q", node.HwFlashMB, node.HwPsram)
			}
			if node.Platform != "" {
				t.Fatalf("mismatch must not project platform, got %q", node.Platform)
			}
			if node.Model != tc.model {
				t.Fatalf("raw model = %q, want %q", node.Model, tc.model)
			}
		})
	}
}

func TestHelloIdentityProtocolBadFramesNoAck(t *testing.T) {
	elf := bytes.Repeat([]byte{0x22}, 32)
	base := func(deviceID string, mutate func(*frame.Encoder)) []byte {
		enc := frame.NewEncoder(frame.MsgHello)
		enc.EncodeString(1, deviceID)
		enc.EncodeString(2, "3.1.0")
		enc.EncodeString(3, "esp32c6")
		enc.EncodeVarint(4, 2)
		enc.EncodeVarint(5, 7)
		enc.EncodeBool(6, true)
		enc.EncodeString(7, "manifest")
		enc.EncodeString(8, "2.6")
		enc.EncodeVarint(frame.HelloFieldHandshakeNonce, 42)
		mutate(enc)
		return enc.Bytes()
	}
	cases := map[string]func(*frame.Encoder){
		"partial group profile only": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
		},
		"partial group missing elf": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
		},
		"duplicate profile": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
		},
		"duplicate elf": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
		},
		"wrong wire type profile": func(e *frame.Encoder) {
			e.EncodeVarint(frame.HelloFieldHwProfile, 1)
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
		},
		"wrong wire type flash": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeString(frame.HelloFieldFlashMB, "8")
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
		},
		"wrong wire type psram": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeString(frame.HelloFieldPsram, "no")
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
		},
		"wrong wire type elf": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeVarint(frame.HelloFieldElfSHA256, 123)
		},
		"profile too long": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "abcdefghijklmnop")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
		},
		"profile non-printable ascii": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-\x01n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf)
		},
		"elf 31 bytes": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, elf[:31])
		},
		"elf 33 bytes": func(e *frame.Encoder) {
			e.EncodeString(frame.HelloFieldHwProfile, "c6-n8")
			e.EncodeVarint(frame.HelloFieldFlashMB, 8)
			e.EncodeVarint(frame.HelloFieldPsram, 0)
			e.EncodeBytes(frame.HelloFieldElfSHA256, append(append([]byte{}, elf...), 0x00))
		},
	}
	for name, mutate := range cases {
		t.Run(name, func(t *testing.T) {
			mgr, db, mock := newHelloTestManager(t)
			deviceID := "sim-bad-" + name
			nodeIDCache.Delete(deviceID)
			defer nodeIDCache.Delete(deviceID)
			mgr.handleHello(deviceID, base(deviceID, mutate))
			mgr.wg.Wait()
			if acks := countHelloAcks(mock); acks != 0 {
				t.Fatalf("protocol bad frame got %d HelloAck(s), want 0", acks)
			}
			var count int64
			if err := db.Unscoped().Model(&models.Node{}).Where("node_id = ?", deviceID).Count(&count).Error; err != nil {
				t.Fatalf("count nodes: %v", err)
			}
			if count != 0 {
				t.Fatalf("protocol bad frame persisted %d node row(s), want 0", count)
			}
		})
	}
}

func TestHelloIgnoresUnknownFields14Plus(t *testing.T) {
	mgr, db, mock := newHelloTestManager(t)
	const deviceID = "sim-hello-unknown-fields"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)

	elf := bytes.Repeat([]byte{0x33}, 32)
	payload := helloWithIdentity(deviceID, "3.1.0", "esp32c6", "c6-n8", 8, 0, elf, func(enc *frame.Encoder) {
		enc.EncodeVarint(14, 123)
		enc.EncodeString(15, "future-field")
		enc.EncodeBytes(16, []byte{1, 2, 3})
	})
	mgr.handleHello(deviceID, payload)
	mgr.wg.Wait()
	if acks := countHelloAcks(mock); acks != 1 {
		t.Fatalf("unknown fields >=14 must be ignored, got %d ACKs", acks)
	}
	node := loadHelloNode(t, db, deviceID)
	if node.HwProfile != "c6-n8" || node.HwSource != "reported" {
		t.Fatalf("node = %q/%q, want c6-n8/reported", node.HwProfile, node.HwSource)
	}
}

func TestHelloFieldGroupAbsentLegacyBehavior(t *testing.T) {
	mgr, db, mock := newHelloTestManager(t)
	const deviceID = "sim-hello-legacy"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)

	// 旧固件（无字段组）：注册后保持 unknown/空，fw_elf_sha256 为空。
	mgr.handleHello(deviceID, encodedHelloFor(deviceID, 42))
	mgr.wg.Wait()
	if acks := countHelloAcks(mock); acks != 1 {
		t.Fatalf("legacy Hello ACK count = %d, want 1", acks)
	}
	node := loadHelloNode(t, db, deviceID)
	if node.HwProfile != "" || node.HwSource != "unknown" || node.FwElfSHA256 != "" || node.HwReportedAt != nil {
		t.Fatalf("legacy new node = %+v, want empty profile/unknown source/empty elf", node)
	}

	// 新固件上报后，再收到旧固件 Hello：不改 hw_profile/hw_source，只清 fw_elf_sha256。
	elf := bytes.Repeat([]byte{0x44}, 32)
	mgr.handleHello(deviceID, helloWithIdentity(deviceID, "3.1.0", "esp32c6", "c6-n8", 8, 0, elf))
	mgr.wg.Wait()
	node = loadHelloNode(t, db, deviceID)
	if node.HwProfile != "c6-n8" || node.HwSource != "reported" || node.FwElfSHA256 == "" {
		t.Fatalf("new firmware Hello not applied: %+v", node)
	}
	mgr.handleHello(deviceID, encodedHelloFor(deviceID, 43))
	mgr.wg.Wait()
	node = loadHelloNode(t, db, deviceID)
	if node.HwProfile != "c6-n8" || node.HwSource != "reported" {
		t.Fatalf("legacy Hello altered hw_profile/source: %+v", node)
	}
	if node.FwElfSHA256 != "" {
		t.Fatalf("legacy Hello must clear fw_elf_sha256, got %q", node.FwElfSHA256)
	}
	if acks := countHelloAcks(mock); acks != 3 {
		t.Fatalf("ACK count = %d, want 3", acks)
	}
}

func TestHelloMismatchRecoversOnValidReportAndManualOverwritten(t *testing.T) {
	mgr, db, mock := newHelloTestManager(t)
	const deviceID = "sim-hello-recover"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)

	elf := bytes.Repeat([]byte{0x55}, 32)
	mgr.handleHello(deviceID, helloWithIdentity(deviceID, "3.1.0", "esp32c6", "c6-n8", 32, 0, elf))
	mgr.wg.Wait()
	node := loadHelloNode(t, db, deviceID)
	if node.HwSource != "mismatch" {
		t.Fatalf("first report source = %q, want mismatch", node.HwSource)
	}
	// 现场重刷正确档位后一致 Hello 恢复 reported。
	elf2 := bytes.Repeat([]byte{0x56}, 32)
	mgr.handleHello(deviceID, helloWithIdentity(deviceID, "3.2.0", "esp32c6", "c6-n8", 8, 0, elf2))
	mgr.wg.Wait()
	node = loadHelloNode(t, db, deviceID)
	if node.HwSource != "reported" || node.HwProfile != "c6-n8" || node.HwFlashMB != 8 || node.HwPsram != "no" || node.Platform != "ESP32C6" {
		t.Fatalf("recovered node = %+v", node)
	}
	// 人工设置过的节点收到一致的有效上报也写 reported 并覆盖人工值。
	if err := db.Model(&models.Node{}).Where("node_id = ?", deviceID).Updates(map[string]interface{}{
		"hw_profile": "s3-n16", "hw_source": "manual", "hw_flash_mb": 16, "hw_psram": "no", "platform": "ESP32S3",
	}).Error; err != nil {
		t.Fatalf("simulate manual set: %v", err)
	}
	mgr.handleHello(deviceID, helloWithIdentity(deviceID, "3.3.0", "esp32c6", "c6-n8", 8, 0, elf))
	mgr.wg.Wait()
	node = loadHelloNode(t, db, deviceID)
	if node.HwSource != "reported" || node.HwProfile != "c6-n8" || node.Platform != "ESP32C6" || node.HwFlashMB != 8 {
		t.Fatalf("valid report must override manual: %+v", node)
	}
	if acks := countHelloAcks(mock); acks != 3 {
		t.Fatalf("ACK count = %d, want 3", acks)
	}
}

var _ = time.Now
