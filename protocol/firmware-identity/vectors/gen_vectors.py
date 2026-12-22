#!/usr/bin/env python3
"""生成 EHOMEID1 固件身份块 golden vectors（Go/Python/C/TypeScript 共用）。

格式真源：docs/设计/固件OTA.md §3.4（身份块布局/扫描规则）
与 protocol/firmware-identity/README.md。

**这些文件是二进制且进仓库**，必须能用一条命令重建、且重建结果逐字节相同
（--check 就是这条断言）。

## 独立实现
这里用最朴素的 struct + 逐位 CRC32 拼字节，**不 import** esp32-collector/tools 里的
任何模块（fwimage.py / pack_firmware.py）。同一份实现只能证明「它和自己一致」；
独立实现才能区分「打包器/解析器漂了」与「向量写错了」。

## 用法
    python3 protocol/firmware-identity/vectors/gen_vectors.py          # 重建全部向量
    python3 protocol/firmware-identity/vectors/gen_vectors.py --check  # 只比对，不写
"""
import argparse
import hashlib
import json
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))

# ---- 身份块格式常量（§3.2）----
MAGIC = b"EHOMEID1"
BLOCK_SIZE = 72
FORMAT_VERSION = 1
BLOCK_STRUCT = struct.Struct("<8sBBHHBB16s32s4s")  # 68 字节（CRC 之前）
assert BLOCK_STRUCT.size == 68

# chip_id -> 芯片名（沿用镜像头映射：S3=0x0009，C6=0x000D）
CHIP_BY_ID = {0x0009: "esp32s3", 0x000D: "esp32c6"}

# ---- 合成 ESP 镜像参数（偏移表与 firmware-package 向量一致）----
OFF_MAGIC = 0x00
OFF_SPI_SIZE = 0x03
OFF_CHIP_ID = 0x0C
OFF_DESC_MAGIC = 0x20
OFF_VERSION = 0x30
OFF_PROJECT = 0x50
OFF_TIME = 0x70
OFF_DATE = 0x80
OFF_IDF_VER = 0x90
OFF_ELF_SHA256 = 0xB0
HEADER_SIZE = 0xD0
IMAGE_MAGIC = 0xE9
DESC_MAGIC = 0xABCD5432
IMAGE_SIZE = 640
ELF_SEED = b"ehome-fw-identity-synthetic-image"

# 正例的身份事实：s3p-n16（非零 PSRAM，便于区分默认 0）
PROFILE = "s3p-n16"
VERSION = "3.1.0"
CHIP_ID = 0x0009
FLASH_MB = 16
PSRAM = True

SCAN_CHUNK_SIZES = [1, 5, 64, 71, 1024]


def crc32_ieee(data):
    """逐位实现 CRC-32 IEEE 802.3（多项式 0xEDB88320 反射，初值/异或 0xFFFFFFFF）。"""
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xEDB88320
            else:
                crc >>= 1
    return crc ^ 0xFFFFFFFF


# 与 zlib.crc32 逐位一致（生成时自检，防止手写实现漂移）
assert crc32_ieee(b"123456789") == zlib.crc32(b"123456789") & 0xFFFFFFFF


def fixed_cstr(text, width):
    """定宽 ASCII 字符串字段：NUL 补齐；编码后必须留 NUL 终止位。"""
    raw = text.encode("ascii")
    if len(raw) > width - 1:
        raise ValueError("text %r longer than %d chars" % (text, width - 1))
    return raw + b"\x00" * (width - len(raw))


def build_block(profile=PROFILE, version=VERSION, chip_id=CHIP_ID, flash_mb=FLASH_MB,
                psram=PSRAM, format_version=FORMAT_VERSION, flags=0,
                reserved0=0, reserved4=b"\x00\x00\x00\x00",
                profile_raw=None, version_raw=None, crc_override=None):
    """拼一个 72 字节身份块；raw 参数用于注入非法字段（CRC 默认按内容重算）。"""
    if profile_raw is None:
        profile_raw = fixed_cstr(profile, 16)
    if version_raw is None:
        version_raw = fixed_cstr(version, 32)
    if len(profile_raw) != 16 or len(version_raw) != 32:
        raise ValueError("raw string fields must be exactly 16/32 bytes")
    body = BLOCK_STRUCT.pack(
        MAGIC, format_version, flags, chip_id, flash_mb, 1 if psram else 0,
        reserved0, profile_raw, version_raw, reserved4)
    crc = crc32_ieee(body) if crc_override is None else crc_override
    block = body + struct.pack("<I", crc & 0xFFFFFFFF)
    assert len(block) == BLOCK_SIZE
    return block


def put_cstr(buf, offset, width, text):
    raw = text.encode("ascii")
    if len(raw) > width - 1:
        raise ValueError("field at 0x%02x: %r longer than %d" % (offset, text, width - 1))
    buf[offset:offset + width] = raw + b"\x00" * (width - len(raw))


def build_image(version=VERSION, chip_id=CHIP_ID, flash_mb=FLASH_MB, size=IMAGE_SIZE):
    """造一个最小可用 app 镜像（0xD0 头 + 确定性填充），用于扫描向量。"""
    spi_size = {8: 3, 16: 4}[flash_mb]
    header = bytearray(HEADER_SIZE)
    header[OFF_MAGIC] = IMAGE_MAGIC
    header[OFF_SPI_SIZE] = (spi_size << 4) & 0xF0
    struct.pack_into("<H", header, OFF_CHIP_ID, chip_id)
    struct.pack_into("<I", header, OFF_DESC_MAGIC, DESC_MAGIC)
    put_cstr(header, OFF_VERSION, 32, version)
    put_cstr(header, OFF_PROJECT, 32, "ehome_collector")
    put_cstr(header, OFF_TIME, 16, "00:00:00")
    put_cstr(header, OFF_DATE, 16, "2026-12-21")
    put_cstr(header, OFF_IDF_VER, 32, "v6.1.0")
    header[OFF_ELF_SHA256:OFF_ELF_SHA256 + 32] = hashlib.sha256(ELF_SEED).digest()
    body = bytes((i * 13 + 7) & 0xFF for i in range(size - HEADER_SIZE))
    image = bytes(header) + body
    assert len(image) == size
    # 确定性填充不得意外包含魔数
    assert MAGIC not in image
    return bytearray(image)


def identity_dict(profile=PROFILE, version=VERSION, chip_id=CHIP_ID, flash_mb=FLASH_MB,
                  psram=PSRAM, flags=0, format_version=FORMAT_VERSION):
    return {
        "format_version": format_version,
        "flags": flags,
        "chip_id": chip_id,
        "chip": CHIP_BY_ID[chip_id],
        "flash_mb": flash_mb,
        "psram": bool(psram),
        "profile": profile,
        "version": version,
    }


REQUIRED_CASE_KEYS = ("kind", "file", "size", "expect")


def _validate_cases(cases):
    problems = []
    for case in cases:
        missing = [key for key in REQUIRED_CASE_KEYS if key not in case]
        if missing:
            problems.append("%r missing %s" % (case.get("file", "<no file>"), ", ".join(missing)))
        if case.get("expect") == "ok":
            if "identity" not in case:
                problems.append("%r expect=ok without identity" % case.get("file"))
            if case.get("kind") == "image" and "offset" not in case:
                problems.append("%r expect=ok image without offset" % case.get("file"))
    if problems:
        raise SystemExit("ERROR: cases.json is malformed: " + "; ".join(problems))


def build_outputs():
    outputs = {}
    cases = []

    def add_block(file_name, data, expect, note, identity=None):
        assert len(data) <= BLOCK_SIZE
        outputs[file_name] = data
        case = {"kind": "block", "file": file_name, "size": len(data),
                "expect": expect, "note": note}
        if identity is not None:
            case["identity"] = identity
        cases.append(case)

    def add_image(file_name, image, expect, note, offset=None, identity=None):
        image = bytes(image)
        outputs[file_name] = image
        header_version = image[OFF_VERSION:OFF_VERSION + 32].split(b"\x00", 1)[0].decode("ascii")
        case = {"kind": "image", "file": file_name, "size": len(image),
                "expect": expect, "sha256": hashlib.sha256(image).hexdigest(),
                "image_version": header_version, "note": note}
        if offset is not None:
            case["offset"] = offset
        if identity is not None:
            case["identity"] = identity
        cases.append(case)

    ok_block = build_block()
    ok_image = build_image()

    # ---------------- 72 字节块向量（块级解析/校验） ----------------
    add_block("block_ok.bin", ok_block, "ok",
              "正例：s3p-n16 / 3.1.0 / chip_id 0x0009 / flash 16 / psram 1",
              identity_dict())
    add_block("block_ok_unknown.bin",
              build_block(profile="unknown", version="0.0.0", chip_id=0x000D, flash_mb=8,
                          psram=False),
              "ok",
              "结构合法但目录外：裸 idf.py build 占位块（profile=unknown）；解析层接受，"
              "打包器/服务端目录校验拒绝",
              identity_dict(profile="unknown", version="0.0.0", chip_id=0x000D,
                            flash_mb=8, psram=False))

    add_block("block_bad_crc.bin", build_block(crc_override=0xDEADBEEF), "identity_invalid",
              "仅 CRC 错（字段全合法）")
    add_block("block_truncated.bin", ok_block[:40], "identity_invalid",
              "截断：只有 40 字节（块级解析要求恰好 72 字节）")
    bad_nul_profile = b"s3p-n16\x00X" + b"\x00" * 7  # 首 NUL 之后仍有非零字节（共 16 B）
    add_block("block_bad_nul.bin", build_block(profile_raw=bad_nul_profile),
              "identity_invalid",
              "非法 NUL 填充：profile 首个 NUL 之后出现非零 'X'（CRC 已重算，只此一处问题）")
    bad_charset_version = b"3.1.0\x1f" + b"\x00" * 26  # 0x1f 非可打印 ASCII
    add_block("block_bad_charset.bin", build_block(version_raw=bad_charset_version),
              "identity_invalid",
              "非法字符集：version 含 0x1F 控制字符（非可打印 ASCII；CRC 已重算）")
    add_block("block_bad_profile_format.bin", build_block(profile="s3p_n16"),
              "identity_invalid",
              "profile 不匹配 ^[a-z0-9][a-z0-9-]{0,14}$（下划线；CRC 已重算）")
    add_block("block_bad_version_format.bin", build_block(version="3.1"),
              "identity_invalid",
              "version 不是 X.Y.Z（CRC 已重算）")
    add_block("block_bad_flags.bin", build_block(flags=0x01), "identity_invalid",
              "flags 必须为 0（CRC 已重算）")
    add_block("block_bad_reserved.bin", build_block(reserved0=0x01), "identity_invalid",
              "偏移 15 保留字节必须为 0（CRC 已重算）")
    add_block("block_bad_tail_reserved.bin", build_block(reserved4=b"\x00\x00\x00\x01"),
              "identity_invalid",
              "偏移 64..67 保留区必须全 0（CRC 已重算）")
    add_block("block_bad_format_version.bin", build_block(format_version=2),
              "identity_invalid",
              "格式版本 2 不受支持（当前必须为 1；CRC 已重算）")
    add_block("block_bad_psram.bin", _build_bad_psram(), "identity_invalid",
              "psram 字节必须为 0/1（此处 2；CRC 已重算）")

    # ---------------- 整镜像扫描向量（0xD0 合成镜像 + 身份块） ----------------
    block_ok = ok_block
    block_bad_crc = build_block(crc_override=0xDEADBEEF)
    block_bad_nul = build_block(profile_raw=bad_nul_profile)

    img = bytearray(ok_image)
    img[256:256 + 72] = block_ok
    add_image("image_ok.bin", img, "ok",
              "正例：合成镜像内偏移 256 处恰好一个合法身份块",
              offset=256, identity=identity_dict())

    img = bytearray(build_image(version="0.0.0", flash_mb=8, chip_id=0x000D))
    img[256:256 + 72] = build_block(profile="unknown", version="0.0.0", chip_id=0x000D,
                                    flash_mb=8, psram=False)
    add_image("image_unknown_profile.bin", img, "ok",
              "扫描层 ok：块结构合法但 profile=unknown（目录校验拒绝）",
              offset=256,
              identity=identity_dict(profile="unknown", version="0.0.0", chip_id=0x000D,
                                     flash_mb=8, psram=False))

    add_image("image_no_identity.bin", ok_image, "no_identity",
              "全镜像无 EHOMEID1 魔数")

    img = bytearray(ok_image)
    img[256:256 + 72] = block_bad_crc
    add_image("image_bad_crc.bin", img, "identity_invalid",
              "出现魔数但 CRC 错：必须判损坏，不得当作无身份块")

    img = bytearray(ok_image)
    img[256:256 + 72] = block_ok
    decoy = MAGIC + b"not-a-valid-block" + b"\x00" * 47
    assert len(decoy) == 72
    img[352:352 + 72] = decoy
    add_image("image_decoy_magic.bin", img, "identity_invalid",
              "魔数诱饵：偏移 256 有合法块，偏移 352 出现魔数但后续字段非法 → 整镜像判损坏")

    img = bytearray(ok_image)
    img[256:256 + 72] = block_ok
    img[400:400 + 72] = block_ok
    add_image("image_multi_block.bin", img, "identity_invalid",
              "重复块：偏移 256 与 400 各一个合法身份块 → 非法（合法块必须恰好一个）")

    img = bytearray(ok_image)
    # 清掉原 256 处的块，否则会变成两个块；必须先清再写（两段区间重叠 316..328）
    img[256:256 + 72] = bytes((i * 13 + 7) & 0xFF for i in range(72))
    # 316 mod 64 = 60：8 字节魔数跨 64 字节读取块边界（316..323 跨越 320）
    img[316:316 + 72] = block_ok
    add_image("image_cross_chunk.bin", img, "ok",
              "跨读取块边界：身份块起始偏移 316（mod 64 = 60），魔数跨越 64B 块边界；"
              "按 scan_chunk_sizes 逐一切块扫描都必须找到",
              offset=316, identity=identity_dict())

    img = bytearray(ok_image)
    img[256:256 + 72] = bytes((i * 13 + 7) & 0xFF for i in range(72))
    img = img[:512]
    img[497:512] = MAGIC + b"\x01\x02\x03\x04\x05\x06\x07"  # 魔数后仅 7 字节
    add_image("image_truncated_block.bin", img, "identity_invalid",
              "截断块：镜像末尾剩 15 字节且以魔数开头（块不足 72 字节且到 EOF）→ 损坏")

    img = bytearray(ok_image)
    img[256:256 + 72] = bytes((i * 13 + 7) & 0xFF for i in range(72))
    img[IMAGE_SIZE - 72:IMAGE_SIZE] = block_ok
    add_image("image_block_at_end.bin", img, "ok",
              "合法块恰好贴近镜像末尾（EOF 正好收满 72 字节，不得误判截断）",
              offset=IMAGE_SIZE - 72, identity=identity_dict())

    img = bytearray(ok_image)
    img[256:256 + 72] = block_bad_nul
    add_image("image_bad_nul.bin", img, "identity_invalid",
              "镜像内身份块 profile 非法 NUL 填充（CRC 已重算）")

    outputs["cases.json"] = (json.dumps({
        "generator": "protocol/firmware-identity/vectors/gen_vectors.py",
        "format": "ehome-fw-identity",
        "format_version": FORMAT_VERSION,
        "block_size": BLOCK_SIZE,
        "magic": MAGIC.decode("ascii"),
        "chip_by_id": {str(k): v for k, v in sorted(CHIP_BY_ID.items())},
        "scan_chunk_sizes": SCAN_CHUNK_SIZES,
        "note": ("kind=block 对 prepare_vectors 里 72 字节块做块级解析：expect=ok|identity_invalid；"
                 "kind=image 对整文件做扫描（按 scan_chunk_sizes 逐一切块必须同结果）："
                 "expect=ok|no_identity|identity_invalid，ok 时带 offset 与 identity。"
                 "parse 层不判目录归属（profile=unknown 结构合法）。"),
        "cases": cases,
    }, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    return outputs


def _build_bad_psram():
    """psram 字节 2：其余字段与正例相同，CRC 按内容重算。"""
    body = BLOCK_STRUCT.pack(
        MAGIC, FORMAT_VERSION, 0, CHIP_ID, FLASH_MB, 2,
        0, fixed_cstr(PROFILE, 16), fixed_cstr(VERSION, 32), b"\x00\x00\x00\x00")
    block = body + struct.pack("<I", crc32_ieee(body))
    assert len(block) == BLOCK_SIZE
    return block


def main(argv):
    parser = argparse.ArgumentParser(description="regenerate firmware identity golden vectors")
    parser.add_argument("--check", action="store_true",
                        help="compare against the files on disk instead of writing")
    args = parser.parse_args(argv)

    outputs = build_outputs()
    _validate_cases(json.loads(outputs["cases.json"].decode("utf-8"))["cases"])
    stale = []
    for name in sorted(outputs):
        path = os.path.join(HERE, name)
        current = None
        if os.path.isfile(path):
            with open(path, "rb") as fp:
                current = fp.read()
        if current == outputs[name]:
            continue
        if args.check:
            stale.append(name)
            continue
        with open(path, "wb") as fp:
            fp.write(outputs[name])
        print("wrote %s (%d B)" % (name, len(outputs[name])))

    if not args.check:
        return 0
    if stale:
        print("ERROR: vectors are stale: %s (rerun without --check)" % ", ".join(stale),
              file=sys.stderr)
        return 1
    print("vectors are up to date: %s" % ", ".join(sorted(outputs)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
