#!/usr/bin/env python3
"""flash_firmware.py 的回归用例（档位目录映射 + 烧录前身份块门禁）。

覆盖：
  - 六档位从 profiles.json 映射为 Profile（含 s3p-n8 / s3p-n16）；
  - 未知档位 / 档位目录缺失 / 目录损坏 → 中文错误 + 退出码 2，无 traceback；
  - --help 列出目录全部六档位；
  - verify_build_identity 接受正确镜像，拒绝错档位、缺身份块、坏身份块、非镜像；
  - 镜像齐全但 bootloader/partition/ota_data 为 0 字节时，在 esptool 前中文拒绝；
  - --dry-run 同样执行身份块门禁（错误在 dry-run 之前返回）。

约定：CLI 行为用子进程驱动（与 test_pack_firmware.py 相同）；目录错误用
monkeypatch profile_catalog.DEFAULT_CATALOG 在进程内验证；不依赖 IDF 构建。
"""
import os
import shutil
import subprocess
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))  # <repo>/esp32-collector/tools -> <repo>
ID_VECTORS = os.path.join(ROOT, "protocol", "firmware-identity", "vectors")
FLASH = os.path.join(HERE, "flash_firmware.py")

sys.path.insert(0, HERE)
import flash_firmware  # noqa: E402
import fwimage  # noqa: E402
import pack_firmware  # noqa: E402
import profile_catalog  # noqa: E402

ALL_PROFILES = ("c6-n8", "c6-n16", "s3-n8", "s3-n16", "s3p-n8", "s3p-n16")
MB = 1024 * 1024


def run_flash(*args):
    """跑一次 CLI。cwd 固定仓库根：用例里的相对路径都相对它。"""
    return subprocess.run([sys.executable, FLASH] + list(args), cwd=ROOT,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, check=False)


def write_sdkconfig(path, target="esp32s3", flash="16MB", spiram=True):
    """写一份最小 sdkconfig（gate_bin 只读 target/flash/spiram）。"""
    lines = ['CONFIG_IDF_TARGET="%s"' % target,
             'CONFIG_ESPTOOLPY_FLASHSIZE="%s"' % flash]
    if spiram is True:
        lines.append("CONFIG_SPIRAM=y")
    elif spiram is False:
        lines.append("# CONFIG_SPIRAM is not set")
    with open(path, "w", encoding="utf-8") as fp:
        fp.write("\n".join(lines) + "\n")
    return path


def make_build_dir(root, profile="s3p-n16", bin_file="image_ok.bin",
                   flash="16MB", spiram=True, include_sdkconfig=True):
    """临时构建目录：复制身份块向量镜像并写配套 sdkconfig。"""
    build_dir = root / profile
    build_dir.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(os.path.join(ID_VECTORS, bin_file),
                    build_dir / "ehome_collector.bin")
    if include_sdkconfig:
        write_sdkconfig(str(build_dir / "sdkconfig"), target="esp32s3",
                        flash=flash, spiram=spiram)
    return build_dir


def make_flashable_build(root, profile="s3p-n16", bin_file="image_ok.bin",
                         flash="16MB", include_sdkconfig=True):
    """在 make_build_dir 之上补 flash_args，让 manifest 检查先通过。"""
    build_dir = make_build_dir(root, profile=profile, bin_file=bin_file,
                               flash=flash, include_sdkconfig=include_sdkconfig)
    (build_dir / "flash_args").write_text(
        "--flash-mode dio --flash-freq 80m --flash-size %s\n"
        "0x10000 ehome_collector.bin\n" % flash,
        encoding="utf-8")
    return build_dir


def make_full_flashable_build(root, profile="s3p-n16", zero_file=None):
    """完整 flash_args 四镜像（bootloader/partition/ota_data/app）；zero_file 置 0 字节。"""
    build_dir = make_build_dir(root, profile=profile)
    payloads = {
        "bootloader/bootloader.bin": b"BL",
        "partition_table/partition-table.bin": b"PT",
        "ota_data_initial.bin": b"OTA",
    }
    for rel, payload in payloads.items():
        target = build_dir / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b"" if rel == zero_file else payload)
    (build_dir / "flash_args").write_text(
        "--flash-mode dio --flash-freq 80m --flash-size 16MB\n"
        "0x0 bootloader/bootloader.bin\n"
        "0x8000 partition_table/partition-table.bin\n"
        "0xd000 ota_data_initial.bin\n"
        "0x10000 ehome_collector.bin\n",
        encoding="utf-8")
    return build_dir


# ============================================================================
# 档位目录映射
# ============================================================================
def test_load_profiles_maps_all_six_from_catalog():
    profiles = flash_firmware.load_profiles()
    assert sorted(profiles) == sorted(ALL_PROFILES)

    expected = {
        "c6-n8": ("esp32c6", "ESP32-C6", "8MB", 8 * MB),
        "c6-n16": ("esp32c6", "ESP32-C6", "16MB", 16 * MB),
        "s3-n8": ("esp32s3", "ESP32-S3", "8MB", 8 * MB),
        "s3-n16": ("esp32s3", "ESP32-S3", "16MB", 16 * MB),
        "s3p-n8": ("esp32s3", "ESP32-S3", "8MB", 8 * MB),
        "s3p-n16": ("esp32s3", "ESP32-S3", "16MB", 16 * MB),
    }
    for name, (target, chip_name, flash_size, flash_bytes) in expected.items():
        p = profiles[name]
        assert p.name == name
        assert p.target == target
        assert p.chip_name == chip_name
        assert p.flash_size == flash_size
        assert p.flash_bytes == flash_bytes

    # 与 profiles.json 逐项对齐，防止映射值与目录漂移。
    catalog = profile_catalog.load_catalog()
    assert sorted(profiles) == sorted(item["id"] for item in catalog)
    for item in catalog:
        p = profiles[item["id"]]
        assert p.target == item["chip"]
        assert p.flash_bytes == item["flash_mb"] * MB
        assert p.flash_size == "%dMB" % item["flash_mb"]


def test_load_profiles_rejects_missing_catalog(tmp_path):
    with pytest.raises(profile_catalog.CatalogError):
        flash_firmware.load_profiles(str(tmp_path / "profiles.json"))


@pytest.mark.parametrize("content", ["{not json", "{}", "[]"])
def test_load_profiles_rejects_corrupt_catalog(tmp_path, content):
    path = tmp_path / "profiles.json"
    path.write_text(content, encoding="utf-8")
    with pytest.raises(profile_catalog.CatalogError):
        flash_firmware.load_profiles(str(path))


@pytest.mark.parametrize("content", [None, "{not json", "{}", "[]"])
def test_catalog_error_is_chinese_exit_2(tmp_path, monkeypatch, capsys, content):
    """目录缺失/损坏经 main() 转中文错误，退出码 2，无 traceback。"""
    catalog = tmp_path / "profiles.json"
    if content is not None:
        catalog.write_text(content, encoding="utf-8")
    monkeypatch.setattr(profile_catalog, "DEFAULT_CATALOG", str(catalog))
    rc = flash_firmware.main(["--profile", "c6-n8", "--dry-run"])
    captured = capsys.readouterr()
    assert rc == 2
    assert "错误:" in captured.err
    assert "档位目录" in captured.err
    assert "Traceback" not in captured.out + captured.err


# ============================================================================
# CLI：帮助与未知档位
# ============================================================================
def test_help_lists_all_six_profiles():
    result = run_flash("--help")
    assert result.returncode == 0, result.stdout + result.stderr
    compact = "".join(result.stdout.split())
    for name in ALL_PROFILES:
        assert name in compact, (name, result.stdout)
    assert "Traceback" not in result.stdout + result.stderr


def test_unknown_profile_lists_all_six_and_exits_2():
    result = run_flash("--profile", "nope-n99", "--dry-run")
    assert result.returncode == 2, result.stdout + result.stderr
    assert "错误:" in result.stderr
    assert "可选值" in result.stderr
    for name in ALL_PROFILES:
        assert name in result.stderr, (name, result.stderr)
    assert "Traceback" not in result.stdout + result.stderr


# ============================================================================
# 烧录前身份块门禁（verify_build_identity）
# ============================================================================
def test_verify_build_identity_accepts_matching_image(tmp_path):
    build_dir = make_build_dir(tmp_path)
    assert flash_firmware.verify_build_identity(build_dir, "s3p-n16") is None


@pytest.mark.parametrize("profile", ["s3-n16", "c6-n8"])
def test_verify_build_identity_rejects_wrong_profile(tmp_path, profile):
    build_dir = make_build_dir(tmp_path)
    with pytest.raises(pack_firmware.PackError) as exc:
        flash_firmware.verify_build_identity(build_dir, profile)
    assert "FW_PROFILE_UNSUPPORTED" in str(exc.value)


def test_verify_build_identity_rejects_missing_identity_block(tmp_path):
    build_dir = make_build_dir(tmp_path, bin_file="image_no_identity.bin")
    with pytest.raises(pack_firmware.PackError) as exc:
        flash_firmware.verify_build_identity(build_dir, "s3p-n16")
    assert "FW_IDENTITY_MISSING" in str(exc.value)


@pytest.mark.parametrize("bin_file", ["image_bad_crc.bin", "image_multi_block.bin"])
def test_verify_build_identity_rejects_corrupt_identity_block(tmp_path, bin_file):
    build_dir = make_build_dir(tmp_path, bin_file=bin_file)
    with pytest.raises(pack_firmware.PackError) as exc:
        flash_firmware.verify_build_identity(build_dir, "s3p-n16")
    assert "FW_IDENTITY_INVALID" in str(exc.value)


def test_verify_build_identity_rejects_non_image_bin(tmp_path):
    build_dir = make_build_dir(tmp_path)
    (build_dir / "ehome_collector.bin").write_bytes(b"not an esp image" * 20)
    with pytest.raises(fwimage.ImageError) as exc:
        flash_firmware.verify_build_identity(build_dir, "s3p-n16")
    assert exc.value.code == "FW_NOT_IMAGE"


def test_verify_build_identity_rejects_truncated_bin(tmp_path):
    build_dir = make_build_dir(tmp_path)
    (build_dir / "ehome_collector.bin").write_bytes(b"\xe9" * 16)
    with pytest.raises(fwimage.ImageError) as exc:
        flash_firmware.verify_build_identity(build_dir, "s3p-n16")
    assert exc.value.code == "FW_TRUNCATED"


def test_verify_build_identity_rejects_missing_sdkconfig(tmp_path):
    build_dir = make_build_dir(tmp_path, include_sdkconfig=False)
    with pytest.raises(fwimage.ImageError) as exc:
        flash_firmware.verify_build_identity(build_dir, "s3p-n16")
    assert exc.value.code == "SDKCONFIG"


# ============================================================================
# CLI：--dry-run 也过身份块门禁，错误转中文退出码 2
# ============================================================================
def test_dry_run_validates_identity_and_succeeds(tmp_path):
    make_flashable_build(tmp_path)
    result = run_flash("--profile", "s3p-n16", "--build-root", str(tmp_path),
                       "--dry-run")
    assert result.returncode == 0, result.stdout + result.stderr
    assert "身份块校验通过" in result.stdout
    assert "dry-run 结束" in result.stdout
    assert "Traceback" not in result.stdout + result.stderr


@pytest.mark.parametrize("zero_rel", [
    "bootloader/bootloader.bin",
    "partition_table/partition-table.bin",
    "ota_data_initial.bin",
])
def test_zero_byte_image_rejected_before_identity_gate_and_esptool(tmp_path, zero_rel):
    """镜像齐全但有 0 字节镜像：ensure_images_present 始终执行并在 esptool 前中文拒绝。"""
    make_full_flashable_build(tmp_path, zero_file=zero_rel)
    result = run_flash("--profile", "s3p-n16", "--build-root", str(tmp_path),
                       "--dry-run")
    assert result.returncode == 2, result.stdout + result.stderr
    assert "错误:" in result.stderr
    assert "空的（0 字节）" in result.stderr
    assert zero_rel in result.stderr
    assert "身份块校验通过" not in result.stdout
    assert "dry-run 结束" not in result.stdout
    assert "Traceback" not in result.stdout + result.stderr


def test_dry_run_still_rejects_identity_mismatch(tmp_path):
    make_flashable_build(tmp_path, profile="s3-n16")
    result = run_flash("--profile", "s3-n16", "--build-root", str(tmp_path),
                       "--dry-run")
    assert result.returncode == 2, result.stdout + result.stderr
    assert "固件镜像校验失败" in result.stderr
    assert "FW_PROFILE_UNSUPPORTED" in result.stderr
    assert "dry-run 结束" not in result.stdout
    assert "Traceback" not in result.stdout + result.stderr


def test_dry_run_reports_missing_sdkconfig_without_traceback(tmp_path):
    make_flashable_build(tmp_path, include_sdkconfig=False)
    result = run_flash("--profile", "s3p-n16", "--build-root", str(tmp_path),
                       "--dry-run")
    assert result.returncode == 2, result.stdout + result.stderr
    assert "错误:" in result.stderr
    assert "SDKCONFIG" in result.stderr
    assert "Traceback" not in result.stdout + result.stderr


def test_dry_run_rejects_non_image_bin_with_chinese_error(tmp_path):
    build_dir = make_flashable_build(tmp_path)
    (build_dir / "ehome_collector.bin").write_bytes(b"junk" * 80)
    result = run_flash("--profile", "s3p-n16", "--build-root", str(tmp_path),
                       "--dry-run")
    assert result.returncode == 2, result.stdout + result.stderr
    assert "错误:" in result.stderr
    assert "不是可识别的 ESP32 应用镜像" in result.stderr
    assert "FW_NOT_IMAGE" in result.stderr
    assert "Traceback" not in result.stdout + result.stderr
