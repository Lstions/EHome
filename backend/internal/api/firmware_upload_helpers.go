package api

import (
	"errors"
	"io"
	"os"
	"strings"

	"ehome/backend/internal/dbschema"
	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"

	"gorm.io/gorm"
)

// errFirmwareArtifactExists 表示目标落盘名已被占用（并发同 elf 上传）。
var errFirmwareArtifactExists = errors.New("firmware artifact destination already exists")

// scanUploadIdentityBlock 从落盘 artifact 流式扫描 EHOMEID1 身份块。
// 缺块返回 firmwareid.CodeIdentityMissing；坏块/多块返回 FW_IDENTITY_INVALID。
func scanUploadIdentityBlock(path string) (firmwareid.IdentityBlock, bool, error) {
	file, err := os.Open(path)
	if err != nil {
		return firmwareid.IdentityBlock{}, false, err
	}
	defer func() { _ = file.Close() }()
	block, err := firmwareid.ScanIdentityBlock(file)
	if err != nil {
		return firmwareid.IdentityBlock{}, false, err
	}
	return block, true, nil
}

// placeFirmwareArtifact 把已校验的 artifact 放到正式目录，**不覆盖**已有文件。
// 先尝试硬链接（同文件系统原子独占），失败再退化为 O_EXCL 复制。
func placeFirmwareArtifact(src, dst string) error {
	if err := os.Link(src, dst); err == nil {
		if rmErr := os.Remove(src); rmErr != nil && !os.IsNotExist(rmErr) {
			logger.Warnf("failed to remove firmware upload temp %s after link: %v", src, rmErr)
		}
		return nil
	} else if errors.Is(err, os.ErrExist) {
		return errFirmwareArtifactExists
	} else {
		logger.Warnf("hard link %s -> %s failed (%v); falling back to exclusive copy", src, dst, err)
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer func() { _ = in.Close() }()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		if errors.Is(err, os.ErrExist) {
			return errFirmwareArtifactExists
		}
		return err
	}
	_, copyErr := io.Copy(out, in)
	closeErr := out.Close()
	if copyErr != nil {
		_ = os.Remove(dst)
		return copyErr
	}
	if closeErr != nil {
		_ = os.Remove(dst)
		return closeErr
	}
	if rmErr := os.Remove(src); rmErr != nil && !os.IsNotExist(rmErr) {
		logger.Warnf("failed to remove firmware upload temp %s after copy: %v", src, rmErr)
	}
	return nil
}

// isUniqueViolationErr 判定 SQLite/PG 的唯一索引冲突（不能变成 500）。
func isUniqueViolationErr(err error) bool {
	if err == nil {
		return false
	}
	msg := strings.ToLower(err.Error())
	return strings.Contains(msg, "unique constraint failed") ||
		strings.Contains(msg, "duplicate key value violates unique constraint") ||
		strings.Contains(msg, "sqlstate 23505") ||
		strings.Contains(msg, "unique constraint violated") ||
		strings.Contains(msg, "duplicate key")
}

// classifyFirmwareCreateConflict 把数据库部分唯一索引冲突映射为 409 机器码。
// 先看约束名/错误文本，再回查库确认（并发下另一种冲突可能是 elf 或 profile+version）。
func classifyFirmwareCreateConflict(db *gorm.DB, err error, elf string, profileID, version string) (string, bool) {
	if !isUniqueViolationErr(err) {
		return "", false
	}
	msg := strings.ToLower(err.Error())
	if strings.Contains(msg, "uq_firmwares_profile_version") ||
		(strings.Contains(msg, "profile") && strings.Contains(msg, "version") && strings.Contains(msg, "unique")) {
		return firmwareid.CodeVersionDuplicate, true
	}
	if strings.Contains(msg, "uq_firmwares_elf") || strings.Contains(msg, "elf_sha256") {
		return firmwareid.CodeDuplicate, true
	}
	var count int64
	if db.Model(&models.Firmware{}).Where("elf_sha256 = ?", elf).Count(&count).Error == nil && count > 0 {
		return firmwareid.CodeDuplicate, true
	}
	if db.Model(&models.Firmware{}).
		Where("profile = ? AND version = ? AND identity_state = ?", profileID, version, dbschema.IdentityVerified).
		Count(&count).Error == nil && count > 0 {
		return firmwareid.CodeVersionDuplicate, true
	}
	// 唯一冲突但并发行暂不可见：按 profile+version 冲突处理（仍是 409 而非 500）。
	return firmwareid.CodeVersionDuplicate, true
}

// classifyFirmwarePlacementConflict 在独占落盘发现同名文件已被占用时判定重复类型。
func classifyFirmwarePlacementConflict(db *gorm.DB, elf, profileID, version string) string {
	var count int64
	if db.Model(&models.Firmware{}).Where("elf_sha256 = ?", elf).Count(&count).Error == nil && count > 0 {
		return firmwareid.CodeDuplicate
	}
	if db.Model(&models.Firmware{}).
		Where("profile = ? AND version = ? AND identity_state = ?", profileID, version, dbschema.IdentityVerified).
		Count(&count).Error == nil && count > 0 {
		return firmwareid.CodeVersionDuplicate
	}
	return firmwareid.CodeDuplicate
}
