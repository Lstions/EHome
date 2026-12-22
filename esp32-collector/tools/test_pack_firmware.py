#!/usr/bin/env python3
"""pack_firmware.py / fwimage.py 的回归用例（CI 落点：backend job 的 pytest 一步）。

覆盖（方案 §3.2 / §3.3 / §7.5）：
  - 正例：带 72B EHOMEID1 身份块的合成镜像打包 → 自检 → 清单/条目元数据正确；
  - 确定性：同一输入连续打包两次字节相同（AC-P11）；
  - 黄金向量：identity 向量目录的生成器可逐字节重建；fwimage 扫描对齐所有向量；
  - 负例：旧包向量缺身份块/摘要不符/结构非法；身份块缺失/损坏/冲突/未知档位；
  - 打包前门禁：陈旧 .bin / 档位不符 / psram 矛盾 / sdkconfig 与镜像不符 / 版本不是 X.Y.Z；
  - 构建末尾门禁 --gate-bin：最终 .bin 与 profile/sdkconfig/镜像头一致。

约定：用例只通过 CLI 子进程驱动 pack_firmware.py（构建脚本同样的调用方式）。
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))  # <repo>/esp32-collector/tools -> <repo>
PKG_VECTORS = os.path.join(ROOT, "protocol", "firmware-package", "vectors")
PKG_GEN_VECTORS = os.path.join(PKG_VECTORS, "gen_vectors.py")
ID_VECTORS = os.path.join(ROOT, "protocol", "firmware-identity", "vectors")
ID_GEN_VECTORS = os.path.join(ID_VECTORS, "gen_vectors.py")
PACK = os.path.join(HERE, "pack_firmware.py")

sys.path.insert(0, HERE)
import fwimage  # noqa: E402
import profile_catalog  # noqa: E402


def run_pack(*args):
    """跑一次 CLI。cwd 固定仓库根：用例里的相对路径都相对它。"""
    return subprocess.run([sys.executable, PACK] + list(args),
                          cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, check=False)


def write_sdkconfig(path, target="esp32s3", flash="16MB", spiram=True):
    """写一份最小 sdkconfig（pack_firmware 只读三个符号）。"""
    lines = ['CONFIG_IDF_TARGET="%s"' % target,
             'CONFIG_ESPTOOLPY_FLASHSIZE="%s"' % flash]
    if spiram is True:
        lines.append("CONFIG_SPIRAM=y")
    elif spiram is False:
        lines.append("# CONFIG_SPIRAM is not set")
    with open(path, "w", encoding="utf-8") as fp:
        fp.write("\n".join(lines) + "\n")
    return path


def load_identity_cases():
    with open(os.path.join(ID_VECTORS, "cases.json"), "r", encoding="utf-8") as fp:
        return json.load(fp)


def load_pkg_cases():
    with open(os.path.join(PKG_VECTORS, "cases.json"), "r", encoding="utf-8") as fp:
        return json.load(fp)["cases"]


@pytest.fixture()
def s3p_build(tmp_path):
    """s3p-n16 / 3.1.0 合成镜像（protocol/firmware-identity/vectors/image_ok.bin）。"""
    src = os.path.join(ID_VECTORS, "image_ok.bin")
    bin_path = str(tmp_path / "ehome_collector.bin")
    shutil.copyfile(src, bin_path)
    sdkconfig = write_sdkconfig(str(tmp_path / "sdkconfig"), target="esp32s3",
                                flash="16MB", spiram=True)
    case = next(c for c in load_identity_cases()["cases"] if c["file"] == "image_ok.bin")
    return {"bin": bin_path, "sdkconfig": sdkconfig, "tmp": str(tmp_path),
            "case": case, "profile": "s3p-n16", "version": case["image_version"]}


# ============================================================================
# 正例
# ============================================================================
def test_pack_ok_writes_two_entry_package(s3p_build):
    out = os.path.join(s3p_build["tmp"], "ehome_collector-3.1.0-s3p-n16.ehfw")
    result = run_pack("--bin", s3p_build["bin"], "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", s3p_build["profile"], "--version", s3p_build["version"],
                      "--out", out)
    assert result.returncode == 0, result.stderr
    assert os.path.isfile(out)
    assert not os.path.exists(out + ".tmp"), "临时文件必须被 os.replace 消费掉"

    with zipfile.ZipFile(out, "r") as zf:
        infos = zf.infolist()
        assert [info.filename for info in infos] == sorted(info.filename for info in infos)
        assert len(infos) == 2
        names = {info.filename for info in infos}
        assert names == {"fw-manifest.json", "ehome_collector.bin"}
        for info in infos:
            assert info.date_time == (1980, 1, 1, 0, 0, 0), info.filename
            assert info.compress_type == zipfile.ZIP_STORED, info.filename
            assert info.create_system == 3, info.filename
            assert info.external_attr == 0o100644 << 16, info.filename
        manifest = json.loads(zf.read("fw-manifest.json").decode("utf-8"))
        artifact = zf.read("ehome_collector.bin")

    assert manifest["format"] == "ehome-firmware"
    assert manifest["format_version"] == 1
    assert manifest["packer"]["name"] == "pack_firmware.py"
    assert manifest["artifact"]["name"] == "ehome_collector.bin"
    assert manifest["artifact"]["size"] == len(artifact)
    assert manifest["artifact"]["sha256"] == fwimage.sha256_bytes(artifact)
    assert manifest["identity"] == {"psram": True, "profile": "s3p-n16"}
    assert "version" not in json.dumps(manifest["artifact"])

    check = run_pack("--verify", out)
    assert check.returncode == 0, check.stderr
    assert "profile=s3p-n16" in check.stdout
    assert "chip=esp32s3" in check.stdout


def test_pack_is_deterministic(s3p_build):
    digests = []
    for index in (1, 2):
        out = os.path.join(s3p_build["tmp"], "twice-%d.ehfw" % index)
        result = run_pack("--bin", s3p_build["bin"], "--sdkconfig", s3p_build["sdkconfig"],
                          "--profile", s3p_build["profile"], "--version", s3p_build["version"],
                          "--out", out)
        assert result.returncode == 0, result.stderr
        digests.append(fwimage.sha256_file(out))
    assert digests[0] == digests[1]


def test_pack_manifest_matches_identity_vector_cases_json(s3p_build):
    out = os.path.join(s3p_build["tmp"], "cross.ehfw")
    result = run_pack("--bin", s3p_build["bin"], "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", s3p_build["profile"], "--version", s3p_build["version"],
                      "--out", out)
    assert result.returncode == 0, result.stderr
    with zipfile.ZipFile(out, "r") as zf:
        manifest = json.loads(zf.read("fw-manifest.json").decode("utf-8"))
        artifact = zf.read("ehome_collector.bin")
    case = s3p_build["case"]
    assert manifest["artifact"]["size"] == len(artifact) == case["size"]
    assert manifest["artifact"]["sha256"] == fwimage.sha256_bytes(artifact) == case["sha256"]
    assert manifest["identity"]["profile"] == case["identity"]["profile"]
    assert manifest["identity"]["psram"] == case["identity"]["psram"]


# ============================================================================
# 黄金向量（protocol/firmware-identity）与 fwimage 交叉
# ============================================================================
def test_identity_vectors_are_reproducible():
    result = subprocess.run([sys.executable, ID_GEN_VECTORS, "--check"],
                            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, check=False)
    assert result.returncode == 0, result.stdout + result.stderr


def test_fwimage_matches_all_identity_vectors():
    doc = load_identity_cases()
    for case in doc["cases"]:
        path = os.path.join(ID_VECTORS, case["file"])
        with open(path, "rb") as fp:
            data = fp.read()
        if case["kind"] == "block":
            if case["expect"] == "ok":
                ident = fwimage.parse_identity_block(data)
                expected = case["identity"]
                for key in ("profile", "version", "chip_id", "flash_mb", "psram"):
                    assert ident[key] == expected[key], (case["file"], key)
            else:
                with pytest.raises(fwimage.ImageError) as exc:
                    fwimage.parse_identity_block(data)
                assert exc.value.code == "FW_IDENTITY_INVALID"
        else:
            for chunk in doc["scan_chunk_sizes"]:
                scanner = fwimage.IdentityScanner()
                for off in range(0, len(data), chunk):
                    scanner.feed(data[off:off + chunk])
                status, ident, offset = scanner.finish()
                assert status == case["expect"], (case["file"], chunk, status)
                if status == "ok":
                    assert offset == case["offset"], (case["file"], chunk)
                    expected = case["identity"]
                    for key in ("profile", "version", "chip_id", "flash_mb", "psram"):
                        assert ident[key] == expected[key], (case["file"], chunk, key)


def test_catalog_is_consistent_with_partition_tables():
    assert profile_catalog.verify_catalog() == []


# ============================================================================
# 负例（旧 .ehfw 向量：结构负例仍按原错误码；ok 向量因缺身份块被拒绝）
# ============================================================================
@pytest.mark.parametrize("case", [c for c in load_pkg_cases() if c["open_error"]],
                         ids=lambda case: case["file"])
def test_verify_rejects_old_vector_with_open_error(case):
    result = run_pack("--verify", os.path.join(PKG_VECTORS, case["file"]))
    assert result.returncode == 1
    assert case["open_error"] in result.stderr, result.stderr


@pytest.mark.parametrize("case", [c for c in load_pkg_cases()
                                  if c["handler_error"] and not c["open_error"]],
                         ids=lambda case: case["file"])
def test_verify_rejects_old_vector_with_handler_error(case):
    result = run_pack("--verify", os.path.join(PKG_VECTORS, case["file"]))
    assert result.returncode == 1
    assert case["handler_error"] in result.stderr, result.stderr
    assert "FW_PKG_INVALID" not in result.stderr


def test_verify_rejects_old_ok_vector_without_identity():
    """旧包向量（无身份块）在 P1 后必须拒绝：FW_IDENTITY_MISSING。"""
    result = run_pack("--verify", os.path.join(PKG_VECTORS, "ok_c6-n8.ehfw"))
    assert result.returncode == 1
    assert "FW_IDENTITY_MISSING" in result.stderr, result.stderr


def test_verify_rejects_raw_bin(s3p_build):
    result = run_pack("--verify", s3p_build["bin"])
    assert result.returncode == 1
    assert "FW_PKG_REQUIRED" in result.stderr
    assert "pack_firmware.py" in result.stderr


def test_pack_rejects_unknown_placeholder_identity(tmp_path):
    """裸 idf.py build 的 profile=unknown 占位块：打包必拒（目录外）。"""
    bin_path = str(tmp_path / "unknown.bin")
    shutil.copyfile(os.path.join(ID_VECTORS, "image_unknown_profile.bin"), bin_path)
    sdkconfig = write_sdkconfig(str(tmp_path / "sdkconfig"), target="esp32c6",
                                flash="8MB", spiram=None)
    out = str(tmp_path / "unknown.ehfw")
    result = run_pack("--bin", bin_path, "--sdkconfig", sdkconfig,
                      "--profile", "c6-n8", "--version", "0.0.0", "--out", out)
    assert result.returncode == 1
    assert "FW_PKG_CONFLICT" in result.stderr or "FW_PROFILE_UNSUPPORTED" in result.stderr
    assert "unknown" in result.stderr
    assert not os.path.exists(out)


def test_verify_rejects_package_with_corrupt_identity(s3p_build, tmp_path):
    """身份块字节被改（CRC 错）→ 打包拒绝 FW_IDENTITY_INVALID。"""
    bad_bin = str(tmp_path / "bad_id.bin")
    with open(s3p_build["bin"], "rb") as fp:
        data = bytearray(fp.read())
    data[256 + 68] ^= 0x01  # identity block CRC at offset 256+68
    with open(bad_bin, "wb") as fp:
        fp.write(data)
    out = str(tmp_path / "bad.ehfw")
    result = run_pack("--bin", bad_bin, "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", s3p_build["profile"], "--version", s3p_build["version"],
                      "--out", out)
    assert result.returncode == 1
    assert "FW_IDENTITY_INVALID" in result.stderr, result.stderr
    assert not os.path.exists(out)


def test_verify_rejects_package_with_identity_conflict(s3p_build, tmp_path):
    """身份块 version 与镜像头不一致（CRC 重算）→ FW_IDENTITY_CONFLICT。"""
    bad_bin = str(tmp_path / "conflict.bin")
    with open(s3p_build["bin"], "rb") as fp:
        data = bytearray(fp.read())
    # rewrite identity block version to 3.1.1 and fix its CRC
    block_off = 256
    data[block_off + 32:block_off + 64] = b"3.1.1".ljust(32, b"\x00")
    crc = zlib.crc32(bytes(data[block_off:block_off + 68])) & 0xFFFFFFFF
    data[block_off + 68:block_off + 72] = struct.pack("<I", crc)
    with open(bad_bin, "wb") as fp:
        fp.write(data)
    out = str(tmp_path / "conflict.ehfw")
    result = run_pack("--bin", bad_bin, "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", s3p_build["profile"], "--version", s3p_build["version"],
                      "--out", out)
    assert result.returncode == 1
    assert "FW_IDENTITY_CONFLICT" in result.stderr, result.stderr


# ============================================================================
# 打包前门禁
# ============================================================================
def _expect_reject(s3p_build, needle, **overrides):
    arguments = {"bin": s3p_build["bin"], "sdkconfig": s3p_build["sdkconfig"],
                 "profile": s3p_build["profile"], "version": s3p_build["version"]}
    arguments.update(overrides)
    out = os.path.join(s3p_build["tmp"], "should-not-exist.ehfw")
    cmd = [sys.executable, PACK,
           "--bin", arguments["bin"], "--sdkconfig", arguments["sdkconfig"],
           "--profile", arguments["profile"], "--version", arguments["version"],
           "--out", out]
    if "psram" in arguments:
        cmd += ["--psram", arguments["psram"]]
    result = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, check=False)
    assert result.returncode == 1, result.stdout
    assert needle in result.stderr, result.stderr
    assert not os.path.exists(out)
    assert not os.path.exists(out + ".tmp")
    return result


def test_pack_rejects_stale_bin(s3p_build):
    result = _expect_reject(s3p_build, "stale .bin", version="2.8.0")
    assert "3.1.0" in result.stderr


def test_pack_rejects_bad_version_shape(s3p_build):
    _expect_reject(s3p_build, "is not X.Y.Z", version="0.0.0-dev")


def test_pack_rejects_wrong_profile(s3p_build):
    result = _expect_reject(s3p_build, "--profile", profile="c6-n16")
    assert "s3p-n16" in result.stderr


def test_pack_rejects_psram_override_conflict(s3p_build):
    _expect_reject(s3p_build, "--psram", psram="no")


def test_pack_rejects_sdkconfig_image_mismatch(s3p_build, tmp_path):
    wrong = write_sdkconfig(str(tmp_path / "sdkconfig-c6"), target="esp32c6", flash="16MB",
                            spiram=None)
    result = _expect_reject(s3p_build, "CONFIG_IDF_TARGET", sdkconfig=wrong)
    assert "esp32c6" in result.stderr


def test_pack_rejects_missing_artifact(tmp_path):
    result = run_pack("--bin", str(tmp_path / "nope.bin"),
                      "--sdkconfig", write_sdkconfig(str(tmp_path / "sdkconfig")),
                      "--profile", "s3p-n16", "--version", "3.1.0",
                      "--out", str(tmp_path / "x.ehfw"))
    assert result.returncode == 1
    assert "FW_NOT_IMAGE" in result.stderr or "FW_TRUNCATED" in result.stderr


def test_verify_is_exclusive():
    result = run_pack("--verify", os.path.join(PKG_VECTORS, "ok_c6-n8.ehfw"),
                      "--profile", "c6-n8")
    assert result.returncode == 1
    assert "exclusive" in result.stderr


# ============================================================================
# 构建末尾门禁 --gate-bin
# ============================================================================
def test_gate_bin_accepts_matching_artifact(s3p_build):
    result = run_pack("--gate-bin", s3p_build["bin"],
                      "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", s3p_build["profile"],
                      "--version", s3p_build["version"])
    assert result.returncode == 0, result.stderr
    assert "OK gate" in result.stdout
    assert "profile=s3p-n16" in result.stdout


def test_gate_bin_rejects_wrong_profile(s3p_build):
    result = run_pack("--gate-bin", s3p_build["bin"],
                      "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", "s3-n16", "--version", s3p_build["version"])
    assert result.returncode == 1
    assert "FW_PROFILE_UNSUPPORTED" in result.stderr or "psram" in result.stderr


def test_gate_bin_rejects_corrupt_identity(s3p_build, tmp_path):
    bad_bin = str(tmp_path / "bad_gate.bin")
    with open(s3p_build["bin"], "rb") as fp:
        data = bytearray(fp.read())
    data[256 + 68] ^= 0x01
    with open(bad_bin, "wb") as fp:
        fp.write(data)
    result = run_pack("--gate-bin", bad_bin,
                      "--sdkconfig", s3p_build["sdkconfig"],
                      "--profile", s3p_build["profile"],
                      "--version", s3p_build["version"])
    assert result.returncode == 1
    assert "FW_IDENTITY_INVALID" in result.stderr, result.stderr


def test_gate_bin_rejects_missing_identity(s3p_build, tmp_path):
    """旧 firmware-package 合成镜像没有身份块 → gate 拒绝 FW_IDENTITY_MISSING。"""
    with zipfile.ZipFile(os.path.join(PKG_VECTORS, "ok_c6-n8.ehfw"), "r") as zf:
        raw = zf.read("ehome_collector.bin")
    legacy_bin = str(tmp_path / "legacy.bin")
    with open(legacy_bin, "wb") as fp:
        fp.write(raw)
    cfg = write_sdkconfig(str(tmp_path / "legacy.sdkconfig"), target="esp32c6",
                          flash="8MB", spiram=None)
    result = run_pack("--gate-bin", legacy_bin, "--sdkconfig", cfg,
                      "--profile", "c6-n8", "--version", "2.9.0")
    assert result.returncode == 1
    assert "FW_IDENTITY_MISSING" in result.stderr, result.stderr


def test_gate_bin_is_exclusive(s3p_build):
    result = run_pack("--gate-bin", s3p_build["bin"], "--out", "/tmp/x.ehfw")
    assert result.returncode == 1
    assert "exclusive" in result.stderr
