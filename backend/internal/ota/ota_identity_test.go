package ota

import (
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"
)

func TestCreateTaskSnapshotsProfileAndElf(t *testing.T) {
	_, mgr, node, fw := newGateFixture(t, "SNAP-1")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	if task.ToProfile != "c6-n8" {
		t.Errorf("to_profile = %q, want c6-n8", task.ToProfile)
	}
	if task.ToElfSHA256 != fw.ElfSHA256 {
		t.Errorf("to_elf_sha256 = %q, want %q", task.ToElfSHA256, fw.ElfSHA256)
	}
}

func TestHandleHelloIdentitySuccessRequiresVersionElfProfile(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-OK")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	setTaskStatus(t, db, task.ID, StatusInstalling)

	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-id-ok", fw.Version, HelloOTAIdentity{
		GroupPresent: true,
		Profile:      "c6-n8",
		ElfSHA256:    fw.ElfSHA256,
	})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusSuccess {
		t.Fatalf("status = %s, want success", got.Status)
	}
}

func TestHandleHelloIdentityElfMismatchFailsInInstallingOnly(t *testing.T) {
	t.Run("installing fails with build identity mismatch", func(t *testing.T) {
		db, mgr, node, fw := newGateFixture(t, "ID-ELF-BAD")
		task := createHelloTask(t, mgr, node.NodeID, fw.ID)
		setTaskStatus(t, db, task.ID, StatusInstalling)

		mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-elf-bad", fw.Version, HelloOTAIdentity{
			GroupPresent: true,
			Profile:      "c6-n8",
			ElfSHA256:    strings.Repeat("b", 64),
		})
		got := reloadTask(t, db, task.ID)
		if got.Status != StatusFailed {
			t.Fatalf("status = %s, want failed", got.Status)
		}
		if got.ErrorMsg != errorMsgBuildIdentityMismatch {
			t.Errorf("error_msg = %q, want %q", got.ErrorMsg, errorMsgBuildIdentityMismatch)
		}
		if got.CompletedAt == nil {
			t.Error("completed_at must be set")
		}
	})

	t.Run("downloading does not fail", func(t *testing.T) {
		db, mgr, node, fw := newGateFixture(t, "ID-ELF-DL")
		task := createHelloTask(t, mgr, node.NodeID, fw.ID)
		setTaskStatus(t, db, task.ID, StatusDownloading)

		mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-elf-dl", fw.Version, HelloOTAIdentity{
			GroupPresent: true,
			Profile:      "c6-n8",
			ElfSHA256:    strings.Repeat("b", 64),
		})
		got := reloadTask(t, db, task.ID)
		if got.Status != StatusDownloading {
			t.Fatalf("downloading task must not fail on elf mismatch, got %s (%q)", got.Status, got.ErrorMsg)
		}
	})
}

func TestHandleHelloIdentityEmptyElfSnapshotFallsBackToVersion(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-EMPTY-ELF")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	if err := db.Model(&models.OTATask{}).Where("id = ?", task.ID).Update("to_elf_sha256", "").Error; err != nil {
		t.Fatalf("clear elf snapshot: %v", err)
	}
	setTaskStatus(t, db, task.ID, StatusInstalling)

	// Hello 带字段 13（不同 elf），但空快照必须跳过 elf 比对且不触发失败。
	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-empty-elf", fw.Version, HelloOTAIdentity{
		GroupPresent: true,
		Profile:      "c6-n8",
		ElfSHA256:    strings.Repeat("d", 64),
	})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusSuccess {
		t.Fatalf("empty elf snapshot must fall back to version success, got %s (%q)", got.Status, got.ErrorMsg)
	}
}

func TestHandleHelloIdentityOldFirmwareVersionFallback(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-OLD")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	setTaskStatus(t, db, task.ID, StatusInstalling)

	// 字段 13 缺失（旧固件）：保留现有版本号判定，即使任务有 elf 快照。
	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-old", fw.Version, HelloOTAIdentity{})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusSuccess {
		t.Fatalf("old firmware Hello must use version-only success, got %s (%q)", got.Status, got.ErrorMsg)
	}
}

func TestHandleHelloIdentityProfileMismatchBlocksSuccess(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-PROF")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	setTaskStatus(t, db, task.ID, StatusInstalling)

	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-prof", fw.Version, HelloOTAIdentity{
		GroupPresent: true,
		Profile:      "c6-n16",
		ElfSHA256:    fw.ElfSHA256,
	})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusInstalling {
		t.Fatalf("profile mismatch must not mark success, got %s", got.Status)
	}
	if got.ErrorMsg != "" {
		t.Errorf("profile mismatch should not write error_msg, got %q", got.ErrorMsg)
	}
}

func TestHandleHelloIdentityEmptyProfileSnapshotFallsBack(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-EMPTY-PROF")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	if err := db.Model(&models.OTATask{}).Where("id = ?", task.ID).Update("to_profile", "").Error; err != nil {
		t.Fatalf("clear profile snapshot: %v", err)
	}
	setTaskStatus(t, db, task.ID, StatusInstalling)

	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-empty-prof", fw.Version, HelloOTAIdentity{
		GroupPresent: true,
		Profile:      "s3p-n16",
		ElfSHA256:    fw.ElfSHA256,
	})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusSuccess {
		t.Fatalf("empty profile snapshot must not block success, got %s (%q)", got.Status, got.ErrorMsg)
	}
}

func TestHandleHelloIdentityPendingNeverSucceeds(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-PEND")
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-pend", fw.Version, HelloOTAIdentity{
		GroupPresent: true,
		Profile:      "c6-n8",
		ElfSHA256:    fw.ElfSHA256,
	})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusPending {
		t.Fatalf("pending task must stay pending, got %s", got.Status)
	}
}

func TestHandleHelloIdentityRollbackStillDetectedWithGroup(t *testing.T) {
	db, mgr, node, fw := newGateFixture(t, "ID-RB")
	seedPreviousSuccess(t, db, node.NodeID, node.FirmwareVersion)
	task := createHelloTask(t, mgr, node.NodeID, fw.ID)
	setTaskStatus(t, db, task.ID, StatusInstalling)

	mgr.HandleHelloOTACompletionWithIdentity(node.NodeID, "dev-id-rb", node.FirmwareVersion, HelloOTAIdentity{
		GroupPresent: true,
		Profile:      "c6-n8",
		ElfSHA256:    strings.Repeat("e", 64),
	})
	got := reloadTask(t, db, task.ID)
	if got.Status != StatusFailed || got.ErrorMsg != errorMsgDeviceRolledBack {
		t.Fatalf("rollback detection with identity group failed: status=%s msg=%q", got.Status, got.ErrorMsg)
	}
}

var _ = time.Now
var _ = firmwareid.ChipC6
