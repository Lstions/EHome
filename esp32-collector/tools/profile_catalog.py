#!/usr/bin/env python3
"""硬件档位目录读取（唯一来源：backend/internal/deviceprofile/profiles.json）。

后端 deviceprofile 包用 go:embed 加载同一份目录；ESP32 构建脚本、打包器与
构建门禁通过本模块读取它，因此档位清单不再在 build_firmware.sh /
mem_budget.json / pack_firmware.py 里各维护一份。

目录形状（顶层 JSON 数组，按 id 升序）：
  {
    "id": "s3p-n16",
    "chip": "esp32s3",
    "chip_id": 9,
    "flash_mb": 16,
    "psram": true,
    "ota_slot_bytes": 6815744,
    "partition_table": "partitions/ota_16m.csv",
    "ble_default": true,
    "display_name": "ESP32-S3 16MB + PSRAM"
  }

用法：
  profile_catalog.py [--catalog PATH] list
  profile_catalog.py [--catalog PATH] show <id>
  profile_catalog.py [--catalog PATH] shell <id>   # key=value 行（供 bash eval）
  profile_catalog.py [--catalog PATH] verify       # 校验目录 + 分区表槽容量一致
"""
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
COLLECTOR_DIR = os.path.dirname(HERE)            # esp32-collector/
REPO_ROOT = os.path.dirname(COLLECTOR_DIR)
DEFAULT_CATALOG = os.path.join(REPO_ROOT, "backend", "internal", "deviceprofile",
                               "profiles.json")

PROFILE_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,14}$")
CHIP_IDS = {"esp32s3": 0x0009, "esp32c6": 0x000D}
CHIP_SHORT = {"esp32c6": "c6", "esp32s3": "s3"}
REQUIRED_FIELDS = ("id", "chip", "chip_id", "flash_mb", "psram", "ota_slot_bytes",
                   "partition_table", "ble_default", "display_name")


class CatalogError(Exception):
    """目录文件缺失/结构非法/与分区表不一致。"""


def load_catalog(catalog_path=None):
    """读取并做结构校验。失败抛 CatalogError（不猜、不静默跳过坏项）。"""
    path = os.path.abspath(catalog_path or DEFAULT_CATALOG)
    if not os.path.isfile(path):
        raise CatalogError("profile catalog not found: %s" % path)
    try:
        with open(path, "r", encoding="utf-8") as fp:
            data = json.load(fp)
    except (OSError, ValueError) as exc:
        raise CatalogError("cannot parse %s: %s" % (path, exc))
    if not isinstance(data, list):
        raise CatalogError("%s: top-level JSON must be an array of profiles" % path)
    seen = set()
    profiles = []
    for index, item in enumerate(data):
        where = "%s[%d]" % (path, index)
        if not isinstance(item, dict):
            raise CatalogError("%s: entry is %s, want object" % (where, type(item).__name__))
        for key in REQUIRED_FIELDS:
            if key not in item:
                raise CatalogError("%s: missing required field %r" % (where, key))
        pid = item["id"]
        if not isinstance(pid, str) or not PROFILE_RE.match(pid):
            raise CatalogError("%s: id %r does not match %s" % (where, pid, PROFILE_RE.pattern))
        if pid in seen:
            raise CatalogError("%s: duplicate profile id %r" % (where, pid))
        seen.add(pid)
        chip = item["chip"]
        if chip not in CHIP_IDS:
            raise CatalogError("%s: chip %r not in %s" % (where, chip, sorted(CHIP_IDS)))
        chip_id = item["chip_id"]
        if isinstance(chip_id, bool) or not isinstance(chip_id, int):
            raise CatalogError("%s: chip_id %r is not an integer" % (where, chip_id))
        if chip_id != CHIP_IDS[chip]:
            raise CatalogError("%s: chip_id %d != %d for %s"
                               % (where, chip_id, CHIP_IDS[chip], chip))
        flash_mb = item["flash_mb"]
        if isinstance(flash_mb, bool) or not isinstance(flash_mb, int) or flash_mb <= 0:
            raise CatalogError("%s: flash_mb %r is not a positive integer" % (where, flash_mb))
        if not isinstance(item["psram"], bool):
            raise CatalogError("%s: psram %r is not a boolean" % (where, item["psram"]))
        slot = item["ota_slot_bytes"]
        if isinstance(slot, bool) or not isinstance(slot, int) or slot <= 0:
            raise CatalogError("%s: ota_slot_bytes %r is not a positive integer"
                               % (where, slot))
        pt = item["partition_table"]
        if not isinstance(pt, str) or not pt or os.path.isabs(pt) or ".." in pt.split("/"):
            raise CatalogError("%s: partition_table %r must be a relative path inside "
                               "esp32-collector/" % (where, pt))
        if not isinstance(item["ble_default"], bool):
            raise CatalogError("%s: ble_default %r is not a boolean" % (where, item["ble_default"]))
        if not isinstance(item["display_name"], str) or not item["display_name"].strip():
            raise CatalogError("%s: display_name must be a non-empty string" % where)
        profiles.append(dict(item))
    return profiles


def lookup(profile, catalog_path=None):
    """按 id 查档位；未命中返回 None（调用方决定报错文案）。"""
    for item in load_catalog(catalog_path):
        if item["id"] == profile:
            return item
    return None


def parse_partition_table(path):
    """解析 ESP-IDF 分区 CSV（Name, Type, SubType, Offset, Size, Flags）。"""
    parts = []
    with open(path, "r", encoding="utf-8") as fp:
        for lineno, line in enumerate(fp, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            fields = [f.strip() for f in line.split(",")]
            if len(fields) < 5:
                raise CatalogError("%s:%d: expected at least 5 comma-separated fields"
                                   % (path, lineno))
            name, ptype, subtype, offset, size = fields[:5]

            def _num(text, what):
                text = text.strip()
                if not text:
                    return None
                try:
                    return int(text, 0)
                except ValueError:
                    raise CatalogError("%s:%d: %s %r is not a number"
                                       % (path, lineno, what, text))

            parts.append({
                "name": name,
                "type": ptype,
                "subtype": subtype,
                "offset": _num(offset, "offset"),
                "size": _num(size, "size"),
            })
    return parts


def verify_catalog(catalog_path=None, collector_dir=None):
    """校验目录与分区表一致；返回错误字符串列表（空 = 通过）。"""
    errors = []
    base = os.path.abspath(collector_dir or COLLECTOR_DIR)
    try:
        profiles = load_catalog(catalog_path)
    except CatalogError as exc:
        return [str(exc)]
    if not profiles:
        return ["catalog is empty: %s" % (catalog_path or DEFAULT_CATALOG)]
    for p in profiles:
        pid = p["id"]
        table_path = os.path.join(base, p["partition_table"])
        if not os.path.isfile(table_path):
            errors.append("%s: partition table not found: %s" % (pid, table_path))
            continue
        try:
            parts = parse_partition_table(table_path)
        except CatalogError as exc:
            errors.append(str(exc))
            continue
        ota_sizes = [part["size"] for part in parts
                     if part["type"] == "app" and part["subtype"] in ("ota_0", "ota_1")]
        if len(ota_sizes) != 2 or any(s is None for s in ota_sizes):
            errors.append("%s: %s must define ota_0 and ota_1 with explicit sizes"
                          % (pid, p["partition_table"]))
            continue
        if ota_sizes[0] != ota_sizes[1]:
            errors.append("%s: ota_0/ota_1 size mismatch in %s (%s != %s)"
                          % (pid, p["partition_table"], ota_sizes[0], ota_sizes[1]))
        if p["ota_slot_bytes"] != ota_sizes[0]:
            errors.append("%s: ota_slot_bytes %d != partition table %s ota_0 size %d"
                          % (pid, p["ota_slot_bytes"], p["partition_table"], ota_sizes[0]))
        flash_bytes = p["flash_mb"] * 1024 * 1024
        for part in parts:
            if part["size"] is not None and part["offset"] is not None:
                if part["offset"] + part["size"] > flash_bytes:
                    errors.append("%s: partition %s exceeds %d MB flash"
                                  % (pid, part["name"], p["flash_mb"]))
    return errors


def shell_values(profile, catalog_path=None):
    """给 build_firmware.sh 的 key=value 行。值只来自受校验的目录字段。"""
    item = lookup(profile, catalog_path)
    if item is None:
        raise CatalogError("unknown profile %r (not in %s)" % (profile, catalog_path or DEFAULT_CATALOG))
    chip = item["chip"]
    flash = item["flash_mb"]
    psram = bool(item["psram"])
    model_defaults = "esp32s3psram" if (chip == "esp32s3" and psram) else ""
    values = [
        ("id", item["id"]),
        ("chip", chip),
        ("chip_id", str(item["chip_id"])),
        ("target", chip),
        ("flash_mb", str(flash)),
        ("flash_profile", "n%d" % flash),
        ("psram", "1" if psram else "0"),
        ("ota_slot_bytes", str(item["ota_slot_bytes"])),
        ("partition_table", item["partition_table"]),
        ("ble_default", "1" if item["ble_default"] else "0"),
        ("model_defaults", model_defaults),
        ("model_psram", "y" if psram else ""),
        ("display_name", item["display_name"]),
    ]
    return values


def _main(argv):
    parser = argparse.ArgumentParser(description="read/verify device profile catalog")
    parser.add_argument("--catalog", default=None, help="path to profiles.json")
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("list", help="print profile ids, one per line")
    p_show = sub.add_parser("show", help="print one profile as JSON")
    p_show.add_argument("profile")
    p_shell = sub.add_parser("shell", help="print key=value lines for build scripts")
    p_shell.add_argument("profile")
    p_verify = sub.add_parser("verify", help="verify catalog against partition tables")
    p_verify.add_argument("--collector-dir", default=None)
    args = parser.parse_args(argv)

    try:
        if args.command == "list":
            for item in load_catalog(args.catalog):
                print(item["id"])
            return 0
        if args.command == "show":
            item = lookup(args.profile, args.catalog)
            if item is None:
                raise CatalogError("unknown profile %r" % (args.profile,))
            print(json.dumps(item, indent=2, ensure_ascii=False))
            return 0
        if args.command == "shell":
            for key, value in shell_values(args.profile, args.catalog):
                print("%s=%s" % (key, value))
            return 0
        if args.command == "verify":
            errors = verify_catalog(args.catalog, args.collector_dir)
            if errors:
                for err in errors:
                    print("ERROR: %s" % err, file=sys.stderr)
                return 1
            print("profile catalog OK (%d profiles, partition tables consistent)"
                  % len(load_catalog(args.catalog)))
            return 0
    except CatalogError as exc:
        print("ERROR: profile_catalog: %s" % exc, file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    sys.exit(_main(sys.argv[1:]))
