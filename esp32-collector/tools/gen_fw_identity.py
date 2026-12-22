#!/usr/bin/env python3
"""生成 72 字节 EHOMEID1 固件身份块的 C 源文件/头文件（构建目录生成物）。

规格真源：docs/设计/固件OTA.md §3.4（身份块布局）；
格式与黄金向量：protocol/firmware-identity/README.md 与 vectors/。

由 CMake 自定义命令在 ${CMAKE_BINARY_DIR}/generated/ 生成（不写源码树）：
  - fw_identity_block.c：const uint8_t ehome_fw_identity_block[72]（编译进应用只读段）
  - 头文件（可选）：编译事实宏，供 board_profile/fw_identity 使用

裸 idf.py build（未传 -DEHOME_HW_PROFILE）由 CMake 传 profile=unknown / version=0.0.0，
生成**结构合法**但目录外的占位块；打包器与服务端上传会拒绝。真实 profile 必须存在于
backend/internal/deviceprofile/profiles.json，且 chip_id/flash_mb/psram/ota_slot_bytes
必须与目录逐项一致（不一致直接失败，不猜）。

用法：
  gen_fw_identity.py --profile s3p-n16 --version 3.1.0 --chip-id 9 --flash-mb 16 \
      --psram 1 --ota-slot-bytes 6815744 \
      --out-c build/s3p-n16/generated/fw_identity_block.c \
      --out-h build/s3p-n16/generated/fw_identity_generated.h
"""
import argparse
import os
import re
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import profile_catalog  # noqa: E402

MAGIC = b"EHOMEID1"
BLOCK_SIZE = 72
FORMAT_VERSION = 1
PROFILE_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,14}$")
VERSION_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")
PLACEHOLDER_PROFILE = "unknown"
PLACEHOLDER_VERSION = "0.0.0"


class GenError(Exception):
    pass


def build_block(profile, version, chip_id, flash_mb, psram, ota_slot_bytes=0):
    """拼 72 字节身份块（布局与 protocol/firmware-identity/vectors/gen_vectors.py 一致）。"""
    del ota_slot_bytes  # 槽容量不进身份块；由目录/调用方持有
    if profile != PLACEHOLDER_PROFILE and not PROFILE_RE.match(profile):
        raise GenError("profile %r does not match %s" % (profile, PROFILE_RE.pattern))
    if profile == PLACEHOLDER_PROFILE:
        if not PROFILE_RE.match(profile):
            raise GenError("bad placeholder profile")
    if not VERSION_RE.match(version) or len(version) > 31:
        raise GenError("version %r is not X.Y.Z (max 31 chars)" % version)
    if not (0 <= chip_id <= 0xFFFF):
        raise GenError("chip_id %r out of uint16" % chip_id)
    if not (0 <= flash_mb <= 0xFFFF):
        raise GenError("flash_mb %r out of uint16" % flash_mb)
    if psram not in (0, 1):
        raise GenError("psram must be 0 or 1")
    profile_raw = profile.encode("ascii").ljust(16, b"\x00")
    version_raw = version.encode("ascii").ljust(32, b"\x00")
    body = bytearray()
    body += MAGIC
    body += bytes([FORMAT_VERSION, 0])
    body += int(chip_id).to_bytes(2, "little")
    body += int(flash_mb).to_bytes(2, "little")
    body += bytes([psram, 0])
    body += profile_raw
    body += version_raw
    body += b"\x00" * 4
    assert len(body) == 68, len(body)
    crc = zlib.crc32(bytes(body)) & 0xFFFFFFFF
    block = bytes(body) + crc.to_bytes(4, "little")
    assert len(block) == BLOCK_SIZE
    return block


def resolve_facts(args):
    """校验 profile 与目录/传入事实一致，返回 (profile, version, chip, chip_id, flash_mb, psram, slot)。"""
    profile = (args.profile or "").strip()
    version = (args.version or "").strip()
    if not profile:
        raise GenError("--profile is required (use 'unknown' for the bare-build placeholder)")
    if not VERSION_RE.match(version) or len(version) > 31:
        raise GenError("--version %r must be X.Y.Z and <= 31 chars" % version)
    if args.chip_id is None or args.flash_mb is None or args.psram is None:
        raise GenError("--chip-id, --flash-mb and --psram are required")
    chip_id = int(str(args.chip_id), 0)
    flash_mb = int(str(args.flash_mb), 0)
    psram = 1 if str(args.psram).lower() in ("1", "true", "yes", "y") else 0
    slot = int(str(args.ota_slot_bytes or "0"), 0)
    if profile == PLACEHOLDER_PROFILE:
        if version != PLACEHOLDER_VERSION:
            raise GenError("placeholder profile 'unknown' requires version %r (got %r)"
                           % (PLACEHOLDER_VERSION, version))
        if chip_id not in (0x0009, 0x000D):
            raise GenError("placeholder chip_id 0x%04x is not S3 (0x0009) or C6 (0x000D)" % chip_id)
        return profile, version, ("esp32s3" if chip_id == 0x0009 else "esp32c6"), chip_id, \
            flash_mb, psram, slot
    item = profile_catalog.lookup(profile, args.catalog)
    if item is None:
        raise GenError("profile %r is not in catalog %s"
                       % (profile, args.catalog or profile_catalog.DEFAULT_CATALOG))
    if chip_id != item["chip_id"]:
        raise GenError("chip_id %d != catalog %d for %s" % (chip_id, item["chip_id"], profile))
    if flash_mb != item["flash_mb"]:
        raise GenError("flash_mb %d != catalog %d for %s" % (flash_mb, item["flash_mb"], profile))
    if bool(psram) != bool(item["psram"]):
        raise GenError("psram %d != catalog %s for %s" % (psram, item["psram"], profile))
    if slot != item["ota_slot_bytes"]:
        raise GenError("ota_slot_bytes %d != catalog %d for %s"
                       % (slot, item["ota_slot_bytes"], profile))
    return profile, version, item["chip"], item["chip_id"], item["flash_mb"], \
        (1 if item["psram"] else 0), item["ota_slot_bytes"]


def render_c(block):
    lines = [
        "/* Auto-generated by esp32-collector/tools/gen_fw_identity.py. Do not edit. */",
        "/* Fixed 72-byte EHOMEID1 firmware identity block (protocol/firmware-identity). */",
        "#include <stdint.h>",
        "",
        "const uint8_t ehome_fw_identity_block[%d] __attribute__((aligned(4))) = {" % BLOCK_SIZE,
    ]
    for off in range(0, len(block), 12):
        chunk = block[off:off + 12]
        lines.append("    " + ", ".join("0x%02x" % b for b in chunk) + ",")
    lines += ["};", ""]
    return "\n".join(lines)


def render_h(profile, version, chip, chip_id, flash_mb, psram, slot):
    return "\n".join([
        "/* Auto-generated by esp32-collector/tools/gen_fw_identity.py. Do not edit. */",
        "#ifndef EHOME_FW_IDENTITY_GENERATED_H",
        "#define EHOME_FW_IDENTITY_GENERATED_H",
        "",
        "#define EHOME_FW_IDENTITY_PROFILE \"%s\"" % profile,
        "#define EHOME_FW_IDENTITY_CHIP \"%s\"" % chip,
        "#define EHOME_FW_IDENTITY_CHIP_ID %du" % chip_id,
        "#define EHOME_FW_IDENTITY_FLASH_MB %du" % flash_mb,
        "#define EHOME_FW_IDENTITY_PSRAM %d" % psram,
        "#define EHOME_FW_IDENTITY_VERSION \"%s\"" % version,
        "#define EHOME_FW_IDENTITY_OTA_SLOT_BYTES %du" % slot,
        "",
        "#endif /* EHOME_FW_IDENTITY_GENERATED_H */",
        "",
    ])


def write_if_changed(path, content):
    """只有内容变化才重写，避免无意义的时间戳变化触发下游重编/重复生成。"""
    path = os.path.abspath(path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    try:
        with open(path, "r", encoding="utf-8") as fp:
            if fp.read() == content:
                return False
    except OSError:
        pass
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fp:
        fp.write(content)
    os.replace(tmp, path)
    return True


def main(argv):
    parser = argparse.ArgumentParser(description="generate 72-byte firmware identity block C source")
    parser.add_argument("--profile", required=True,
                        help="hardware profile id from catalog, or 'unknown' for placeholder")
    parser.add_argument("--version", required=True, help="X.Y.Z firmware version")
    parser.add_argument("--chip-id", required=True, help="chip id: 0x0009 (S3) or 0x000D (C6)")
    parser.add_argument("--flash-mb", required=True, help="flash capacity in MB")
    parser.add_argument("--psram", required=True, help="0 or 1")
    parser.add_argument("--ota-slot-bytes", default="0", help="ota slot capacity (catalog fact)")
    parser.add_argument("--catalog", default=None, help="path to deviceprofile profiles.json")
    parser.add_argument("--out-c", default="", help="output C source path")
    parser.add_argument("--out-h", default="", help="output header path")
    args = parser.parse_args(argv)
    if not args.out_c and not args.out_h:
        parser.error("at least one of --out-c / --out-h is required")
    try:
        facts = resolve_facts(args)
        profile, version, chip, chip_id, flash_mb, psram, slot = facts
        block = build_block(profile, version, chip_id, flash_mb, psram, slot)
        if args.out_c:
            write_if_changed(args.out_c, render_c(block))
        if args.out_h:
            write_if_changed(args.out_h, render_h(profile, version, chip, chip_id,
                                                  flash_mb, psram, slot))
    except (GenError, profile_catalog.CatalogError) as exc:
        print("ERROR: gen_fw_identity: %s" % exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
