package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"ehome/backend/internal/deviceprofile"
	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/firmwarepkg"
)

// firmwareUsage 是本子命令唯一的用法串：main.go 的 usage 直接引用它。
const firmwareUsage = "usage: ehomectl firmware verify --pkg <file.ehfw>\n" +
	"       ehomectl firmware inspect --pkg <file.ehfw>"

// runFirmwareCLI 是固件包的离线运维入口（§4.1 / §4.2）。
func runFirmwareCLI() {
	if len(os.Args) < 3 {
		fatal(firmwareUsage)
	}
	switch os.Args[2] {
	case "verify":
		runFirmwareVerify(os.Args[3:])
	case "inspect":
		runFirmwareInspect(os.Args[3:])
	default:
		fatal(firmwareUsage)
	}
}

// runFirmwareVerify 用与服务端**同一套规则**离线校验一个包，不通过即非零退出。
// 校验链：包结构/清单 → 清单摘要 → 镜像头/项目/芯片/Flash → EHOMEID1 身份块
// （必须存在且合法）→ 身份块与镜像头一致 → 清单与身份块一致 → 目录档位/事实 → 槽容量。
func runFirmwareVerify(args []string) {
	pkgPath := firmwarePkgFlag("firmware verify", args)
	info, err := loadFirmwarePackage(pkgPath)
	if err != nil {
		fatal(fmt.Sprintf("FAIL %s: %v", pkgPath, err))
	}
	if err := info.checkAgainstManifest(); err != nil {
		fatal(fmt.Sprintf("FAIL %s: %v", pkgPath, err))
	}
	manifest := info.Manifest
	fmt.Printf("OK %s\n", pkgPath)
	fmt.Printf("  artifact: %s (%d bytes, sha256 %s)\n", manifest.Artifact.Name, info.ArtifactSize, info.ArtifactSHA)
	fmt.Printf("  image:    version=%s chip=%s flash_mb=%d psram=%t profile=%s\n",
		info.Image.Version, info.Image.Chip, info.Image.FlashMB, manifest.Identity.PSRAMEnabled(), info.profileID())
	fmt.Printf("  manifest: format=%s format_version=%d packer=%s %s\n",
		manifest.Format, manifest.FormatVersion, manifest.Packer.Name, manifest.Packer.Version)
}

// runFirmwareInspect 打印包的清单 + 从 artifact 现读的镜像身份/身份块（不做通过判定）。
//
// 与 verify 的分工：verify 回答「能不能上传」，inspect 回答「这个包里到底是什么」。
func runFirmwareInspect(args []string) {
	pkgPath := firmwarePkgFlag("firmware inspect", args)
	info, err := loadFirmwarePackage(pkgPath)
	if err != nil {
		fatal(fmt.Sprintf("inspect %s: %v", pkgPath, err))
	}
	result := struct {
		Package  string                `json:"package"`
		Manifest *firmwarepkg.Manifest `json:"manifest"`
		Artifact firmwareArtifactDump  `json:"artifact"`
		Image    firmwareImageDump     `json:"image"`
	}{
		Package:  pkgPath,
		Manifest: info.Manifest,
		Artifact: firmwareArtifactDump{
			Name:       info.Manifest.Artifact.Name,
			SizeBytes:  info.ArtifactSize,
			SHA256:     info.ArtifactSHA,
			DigestOkay: info.digestMatches(),
		},
		Image: firmwareImageDump{
			Chip:          info.Image.Chip,
			ChipID:        info.Image.ChipID,
			FlashMB:       info.Image.FlashMB,
			Version:       info.Image.Version,
			Project:       info.Image.Project,
			ElfSHA256:     info.Image.ElfSHA256,
			IDFVersion:    info.Image.IDFVersion,
			BuiltAtRaw:    info.Image.BuiltAtRaw,
			SizeBytes:     info.Image.SizeBytes,
			Profile:       info.profileID(),
			BuildProfile:  firmwareid.BuildProfile(info.Image.Chip, info.Image.FlashMB, info.Manifest.Identity.PSRAMEnabled()),
			IdentityBlock: info.identityBlockDump(),
		},
	}
	encoded, err := json.MarshalIndent(result, "", "  ")
	if err != nil {
		fatal(fmt.Sprintf("encode inspect result: %v", err))
	}
	fmt.Println(string(encoded))
}

// firmwarePackageInfo 是「打开并解出过一个包」的结果。
type firmwarePackageInfo struct {
	Manifest     *firmwarepkg.Manifest
	Image        *firmwareid.Identity
	Block        firmwareid.IdentityBlock
	HasBlock     bool
	BlockErr     error
	ArtifactSize int64
	ArtifactSHA  string
}

func (i *firmwarePackageInfo) profileID() string {
	if i.HasBlock {
		return i.Block.Profile
	}
	return i.Manifest.Identity.Profile
}

func (i *firmwarePackageInfo) identityBlockDump() *firmwareIdentityBlockDump {
	if i.BlockErr != nil && firmwareid.Code(i.BlockErr) == firmwareid.CodeIdentityMissing {
		return &firmwareIdentityBlockDump{Present: false, Error: i.BlockErr.Error()}
	}
	dump := &firmwareIdentityBlockDump{Present: i.HasBlock || i.BlockErr != nil}
	if i.BlockErr != nil {
		dump.Error = i.BlockErr.Error()
		return dump
	}
	dump.Valid = i.HasBlock
	dump.Offset = i.Block.Offset
	dump.ChipID = i.Block.ChipID
	dump.FlashMB = i.Block.FlashMB
	dump.PSRAM = i.Block.PSRAM
	dump.Profile = i.Block.Profile
	dump.Version = i.Block.Version
	return dump
}

// firmwareArtifactDump / firmwareImageDump 是 inspect 的 JSON 形状。
type firmwareArtifactDump struct {
	Name       string `json:"name"`
	SizeBytes  int64  `json:"size_bytes"`
	SHA256     string `json:"sha256"`
	DigestOkay bool   `json:"digest_ok"`
}

type firmwareIdentityBlockDump struct {
	Present bool   `json:"present"`
	Valid   bool   `json:"valid"`
	Error   string `json:"error,omitempty"`
	Offset  int64  `json:"offset,omitempty"`
	ChipID  uint16 `json:"chip_id,omitempty"`
	FlashMB uint16 `json:"flash_mb,omitempty"`
	PSRAM   bool   `json:"psram"`
	Profile string `json:"profile,omitempty"`
	Version string `json:"version,omitempty"`
}

type firmwareImageDump struct {
	Chip          string                     `json:"chip"`
	ChipID        uint16                     `json:"chip_id"`
	FlashMB       uint16                     `json:"flash_mb"`
	Version       string                     `json:"version"`
	Project       string                     `json:"project"`
	ElfSHA256     string                     `json:"elf_sha256"`
	IDFVersion    string                     `json:"idf_ver"`
	BuiltAtRaw    string                     `json:"built_at_raw"`
	SizeBytes     int64                      `json:"size_bytes"`
	Profile       string                     `json:"profile"`
	BuildProfile  string                     `json:"build_profile"`
	IdentityBlock *firmwareIdentityBlockDump `json:"identity_block"`
}

func firmwarePkgFlag(command string, args []string) string {
	fs := flag.NewFlagSet(command, flag.ExitOnError)
	pkgPath := fs.String("pkg", "", "path to the .ehfw firmware package (required)")
	_ = fs.Parse(args)
	if *pkgPath == "" {
		fatal("usage: ehomectl " + command + " --pkg <file.ehfw>")
	}
	return *pkgPath
}

// loadFirmwarePackage 打开包、解出 artifact 到临时文件、解析镜像身份与身份块，然后清理临时文件。
func loadFirmwarePackage(pkgPath string) (*firmwarePackageInfo, error) {
	container, err := os.Open(pkgPath)
	if err != nil {
		return nil, err
	}
	defer func() { _ = container.Close() }()
	info, err := container.Stat()
	if err != nil {
		return nil, err
	}
	pkg, err := firmwarepkg.Open(container, info.Size(), firmwarepkg.DefaultLimits())
	if err != nil {
		return nil, err
	}

	tempDir, err := os.MkdirTemp("", "ehomectl-fwverify-")
	if err != nil {
		return nil, err
	}
	defer func() { _ = os.RemoveAll(tempDir) }()
	artifactPath := filepath.Join(tempDir, "artifact")
	artifact, err := os.Create(artifactPath)
	if err != nil {
		return nil, err
	}
	size, digest, extractErr := pkg.ExtractArtifactTo(artifact)
	closeErr := artifact.Close()
	if extractErr != nil {
		return nil, extractErr
	}
	if closeErr != nil {
		return nil, closeErr
	}

	image, err := os.Open(artifactPath)
	if err != nil {
		return nil, err
	}
	defer func() { _ = image.Close() }()
	ident, err := firmwareid.ReadIdentity(image, size)
	if err != nil {
		return nil, err
	}
	if _, err := image.Seek(0, io.SeekStart); err != nil {
		return nil, err
	}
	block, scanErr := firmwareid.ScanIdentityBlock(image)
	result := &firmwarePackageInfo{
		Manifest:     pkg.Manifest(),
		Image:        ident,
		BlockErr:     scanErr,
		ArtifactSize: size,
		ArtifactSHA:  digest,
	}
	if scanErr == nil {
		result.Block = block
		result.HasBlock = true
	}
	return result, nil
}

// digestMatches 是 INV-2 的判据（大小与 sha256 都要对）。
func (i *firmwarePackageInfo) digestMatches() bool {
	return i.ArtifactSize == i.Manifest.Artifact.Size &&
		strings.EqualFold(i.ArtifactSHA, i.Manifest.Artifact.SHA256)
}

// checkAgainstManifest 复现服务端 18 步校验中包/镜像/身份块/目录相关判定，让离线结论与线上一致。
func (i *firmwarePackageInfo) checkAgainstManifest() error {
	if !i.digestMatches() {
		return &firmwareid.Error{
			Code: firmwarepkg.CodePkgDigestMismatch,
			Detail: fmt.Sprintf("artifact is %d bytes / sha256 %s, manifest declares %d / %s",
				i.ArtifactSize, i.ArtifactSHA, i.Manifest.Artifact.Size, i.Manifest.Artifact.SHA256),
		}
	}
	if !i.HasBlock {
		if i.BlockErr != nil {
			return i.BlockErr
		}
		return &firmwareid.Error{Code: firmwareid.CodeIdentityMissing, Detail: "image has no EHOMEID1 identity block"}
	}
	if i.Block.ChipID != i.Image.ChipID || i.Block.FlashMB != i.Image.FlashMB || i.Block.Version != i.Image.Version {
		return &firmwareid.Error{
			Code: firmwareid.CodeIdentityConflict,
			Detail: fmt.Sprintf("identity block (chip_id=0x%04X flash_mb=%d version=%q) does not match image header (chip_id=0x%04X flash_mb=%d version=%q)",
				i.Block.ChipID, i.Block.FlashMB, i.Block.Version, i.Image.ChipID, i.Image.FlashMB, i.Image.Version),
		}
	}
	psram := i.Manifest.Identity.PSRAMEnabled()
	if i.Manifest.Identity.Profile != i.Block.Profile || psram != i.Block.PSRAM {
		return &firmwareid.Error{
			Code: firmwarepkg.CodePkgConflict,
			Detail: fmt.Sprintf("manifest identity (profile=%q psram=%t) does not match identity block (profile=%q psram=%t)",
				i.Manifest.Identity.Profile, psram, i.Block.Profile, i.Block.PSRAM),
		}
	}
	prof, ok := deviceprofile.Lookup(i.Block.Profile)
	if !ok {
		return &firmwareid.Error{
			Code:   firmwareid.CodeProfileUnsupported,
			Detail: fmt.Sprintf("identity block profile %q is not in the device profile catalog", i.Block.Profile),
		}
	}
	if prof.Chip != i.Image.Chip || prof.ChipID != i.Image.ChipID || prof.FlashMB != i.Image.FlashMB ||
		prof.PSRAM != psram || prof.ChipID != i.Block.ChipID || prof.FlashMB != i.Block.FlashMB || prof.PSRAM != i.Block.PSRAM {
		return &firmwareid.Error{
			Code:   firmwareid.CodeProfileUnsupported,
			Detail: fmt.Sprintf("profile %q catalog facts are inconsistent with image/manifest identity block", prof.ID),
		}
	}
	if uint64(i.Image.SizeBytes) > prof.OtaSlotBytes {
		return &firmwareid.Error{
			Code:   firmwareid.CodeTooLarge,
			Detail: fmt.Sprintf("firmware image is %d bytes, larger than the %s slot capacity %d", i.Image.SizeBytes, prof.ID, prof.OtaSlotBytes),
		}
	}
	return nil
}
