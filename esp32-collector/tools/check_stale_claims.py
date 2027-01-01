#!/usr/bin/env python3
"""门禁：注释里"某件事还没做"的声称，必须与代码事实一致（防过期清单）。

## 为什么需要（2026-10-07，round 87）

`EHOME_DEVICE_LINK_ENABLED` 的 Kconfig help 写着 "Two prerequisites are
still outstanding"，第一条是 "SNTP is not landed" —— 而 SNTP **早已落地**
（components/sntp_mgr + device_link_wiring.c 在 tls_esp 之前创建它）。
同样过期的话还出现在 main/device_link_wiring.h 与 components/tls_esp/include/tls_esp.h。

**过期清单比没有清单更糟**：读的人看到 "Two prerequisites" 会以为
  ① 清单是完整的；② 这两条都还没做。
于是既不会去核对第一条（其实已完成），也不会怀疑**漏了什么** ——
而这张清单当时确实漏了最致命的第三条（**上行成帧**，见 §134）：
两条"前置条件"都满足时，链路**仍然握不上手**。

这类"声称"是**可判定的**（不像 TODO 那样主观）：
  - 声称 X 未落地 ⇒ 检查 X 是否存在（文件 / 符号 / 调用点）；
  - 存在 ⇒ FAIL，并指出该处应更新。

## 判据（只查**能自动判定**的几条，不猜语义）
1. 某处声称 "SNTP 尚未落地" ⇒ 若 components/sntp_mgr 存在且
   device_link_wiring.c 调用了 sntp_mgr_create ⇒ FAIL；
2. 某处声称 "上行未成帧 / 没有帧头" ⇒ 若生产代码里存在成帧函数的**调用点** ⇒ FAIL。

## 口径与边界（重要）
- **不**扫描 TODO/FIXME：那是意图不是事实，无法自动判定；
- 允许显式豁免：行尾写 `[[stale-ok: 理由]]` 即跳过（要求写理由，不允许空豁免）；
- 叙述里**同时**说明"已修/已落地"的句子，视为在讲历史 ⇒ 不报错
  （否则修好之后反而无法描述它曾经坏过）；
- 命中为 0 时不得静默通过：必须证明**扫描器没瞎**（见下界断言）。

退出码 0 = 无过期声称；1 = 有过期声称；2 = 无法判定（前置缺失）。
"""

from __future__ import annotations

import os
import re
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_HERE)          # esp32-collector
MAIN = os.path.join(ROOT, "main")
COMP = os.path.join(ROOT, "components")

# 2026-10-08: SCAN_DIRS MUST include scripts/.
# scripts/*.py are tools that talk to the device directly, with HARDCODED
# message ids (e.g. `cmd = bytearray([0x0A])  # MSG_OTA_CMD`).
# Measured defect: both OTA scripts wrote `0x0C)  # MSG_OTA_RESULT`, but the
# authoritative table has `0x0C = MSG_SCAN_RPT` and NO MSG_OTA_RESULT symbol
# at all => the script prints "OTA Result received" on a SCAN report.
# This gate used to scan only main/+components/ with .c/.h => it was blind.
# Same family as "the criterion hides in a segment that never compiles":
# here the criterion hides in a directory that is never scanned.
SCAN_DIRS = [MAIN, COMP, os.path.join(ROOT, "scripts")]
# .py added because scripts/ is all Python.
# NOTE the comment prefixes must accept "#" too (see scan() and
# scan_message_ids()) or the files are scanned yet match nothing.
EXTS = (".c", ".h", ".py")
EXEMPT = "[[stale-ok:"

# 声称"SNTP 还没做"
CLAIM_SNTP = (
    "SNTP 尚未落地", "SNTP 未落地", "SNTP is not landed",
    "SNTP 还没有落地",
)

# 声称"上行没成帧"
CLAIM_FRAME = (
    "上行未成帧", "上行不成帧", "上行没有帧头",
    "uplink is unframed", "uplink not framed", "unframed uplink",
)

# 已修/已落地/已被指出过期的叙述（同一行出现即认为是在讲历史，不报错）。
#
# ⚠ "此前/原写/已过期/曾" 这几个也必须算 —— 否则**修好之后就再也无法描述它曾经坏过**：
# 本门禁第一次跑就抓到了我自己刚写的那句
#     "⚠ 这一段此前写的是"…SNTP 尚未落地" —— 写的时候是真的，但过期了"
# 它是**正确叙述**（说明了现状），却被判为过期声称。
# ⇒ 判据是"这句话在说现在还是过去"，不是"这句话里有没有那个短语"。
# 若只按短语判，唯一的通过方式是把历史抹掉 —— 那正是最坏的做法（§133 的教训：
# "把缺陷写进注释"比"把缺陷删掉"更安全）。
DONE_MARK = (
    "已修", "已落地", "已实现", "已修复", "FIXED", "LANDED",
    "already landed", "task-31", "task-32",
    "此前", "原写", "原为", "已过期", "过期了", "曾写", "曾经",
)



def comment_text(path, raw):
    """返回该行**属于注释的那部分**；不是注释行则返回 ""。

    ## 为什么需要它（2026-10-08 实测）
    C 的注释符（* / // / /*）**总是**整行注释，所以"整行以它开头"就够。
    但 Python 的 # 既用于整行注释，也用于**行尾注释**：
        elif msg_type == 0x0C:  # MSG_OTA_RESULT
    这行以 elif 开头 ⇒ 被"整行前缀"判据拒绝 ⇒ **脚本里的声称永远查不到**。
    我实测过：只把 "#" 加进前缀列表**不够**，注入变异后门禁仍 PASS（假绿）。

    ⇒ 正确做法：对 .py 取 "#" 之后的部分（真正的注释语义），
      而不是把整行当注释 —— 后者会把**字符串里的 #** 也当成声称。
    """
    s = raw.strip()
    if s.startswith("*") or s.startswith("//") or s.startswith("/*"):
        return s
    if path.endswith(".py"):
        i = raw.find("#")
        return raw[i:].strip() if i >= 0 else ""
    return ""

def iter_source_files():
    for base in SCAN_DIRS:
        if not os.path.isdir(base):
            continue
        for dp, dn, fn in os.walk(base):
            dn[:] = [d for d in dn if d not in ("build", "managed_components")]
            for f in fn:
                if f.endswith(EXTS):
                    yield os.path.join(dp, f)


def sntp_is_landed():
    comp = os.path.join(COMP, "sntp_mgr")
    if not os.path.isdir(comp):
        return None, "找不到 components/sntp_mgr"
    if not [f for f in os.listdir(comp) if f.endswith(".c")]:
        return None, "components/sntp_mgr 里没有 .c"
    main_c = os.path.join(MAIN, "main.c")
    if not os.path.exists(main_c):
        return None, "找不到 main/main.c"
    body = open(main_c, encoding="utf-8", errors="replace").read()
    if "sntp_mgr_create" not in body:
        return False, "main.c 未调用 sntp_mgr_create"
    return True, "components/sntp_mgr 存在且 main.c 调用了 sntp_mgr_create"


def framing_is_landed():
    """生产代码里出现成帧/发送函数的**调用点**（而非定义）⇒ 已修。

    R4.4 后生产成帧链为：device_link_tx.c:dl_tx_send_frame() 内调用
    devlink_encode_frame()，device_link.c 的 device_link_send()/devlink_send_payload()
    调用 dl_tx_send_frame()。只查定义会假绿，因此必须跳过定义行。
    """
    targets = [
        (os.path.join(COMP, "device_link", "device_link_tx.c"), "devlink_encode_frame"),
        (os.path.join(COMP, "device_link", "device_link.c"), "dl_tx_send_frame"),
    ]
    hits = []
    def_re = lambda name: re.compile(r"\b(?:int|void|bool|static)\s+" + re.escape(name) + r"\s*\(")
    for path, name in targets:
        if not os.path.exists(path):
            continue
        body = open(path, encoding="utf-8", errors="replace").read()
        for i, line in enumerate(body.splitlines(), 1):
            if name not in line:
                continue
            if def_re(name).search(line):
                continue          # 定义行，不是调用点
            if "(*" in line:
                continue          # 函数指针字段/声明
            if name + "(" not in line:
                continue
            hits.append("%s:%d" % (os.path.basename(path), i))
    return (len(hits) > 0), ("成帧/发送调用点: " + ", ".join(hits[:6]) if hits
                            else "未找到成帧/发送函数调用点")


def scan(claims):
    """返回 [(相对路径, 行号, 行内容)] —— 只报**未标注已修**的命中。"""
    out = []
    for p in iter_source_files():
        try:
            lines = open(p, encoding="utf-8", errors="replace").read().splitlines()
        except Exception:
            continue
        for i, raw in enumerate(lines, 1):
            if EXEMPT in raw:
                continue
            # ⚠ 统一走 comment_text()（认 C 注释 **与 Python 行尾 #**）。
            # 原先这里只认 C 前缀 ⇒ scripts/*.py 被静默跳过。
            s = comment_text(p, raw)
            if not s:
                continue
            if any(c in raw for c in claims):
                if any(d in raw for d in DONE_MARK):
                    continue          # 同一行说明了"已修" ⇒ 历史叙述
                out.append((os.path.relpath(p, ROOT), i, s[:110]))
    return out


# ── 规则 3：注释里的**消息 ID 声称**必须与权威表一致（2026-10-07）
#
# 为什么加它：`components/msg_handler/handler_data.c` 顶部写着
#     * Receives: MSG_OTA_CMD (0x0C)
# 而权威表 `components/frame/frame_codec.h:48` 是 `#define MSG_OTA_CMD 0x0A`。
# 这行**从写下那天起就是错的**，且它恰在一份"本文件收哪些消息"的清单里 ——
# 与规则 1/2 同族：**读的人会以为清单是可信的**。
#
# 判据是**可机械判定**的（不像 TODO）：从权威表取值，与注释里的声称比。
#
# ⚠ 只在**符号确实存在于表中**时判不一致；表里没有的符号只报 WARN ——
#   注释可能引用别的东西（协议名、外部规范），不能一律判错。
TABLE_H = os.path.join(COMP, "frame", "frame_codec.h")
# 两种写法都要认（2026-10-08 补第二种）：
#   ① `MSG_OTA_CMD (0x0A)`      —— C 注释里的常见写法
#   ② `0x0C:  # MSG_OTA_RESULT` —— **Python 脚本里的写法**（值在前、符号在后）
# ⚠ 只认①时，scripts/*.py 里**一条都匹配不到** ⇒ 扫了等于没扫（我实测过：
#   把 0x0C 标成 MSG_OTA_RESULT 注入回去，门禁仍 PASS）。
MSG_CLAIM = re.compile(r"\b(MSG_[A-Z_0-9]+)\s*\(\s*(0[xX][0-9A-Fa-f]+)\s*\)")
MSG_CLAIM_REV = re.compile(r"0[xX]([0-9A-Fa-f]{2})[^#\n]*#\s*(MSG_[A-Z_0-9]+)")


def claimed_message_ids(raw):
    """从一行里抽出所有 (符号, 声称值) —— 正反两种写法都认。"""
    out = [(n, v.lower()) for n, v in MSG_CLAIM.findall(raw)]
    out += [(n, "0x" + v.lower()) for v, n in MSG_CLAIM_REV.findall(raw)]
    return out


def message_ids_from_table():
    """权威表：{MSG_X: '0xnn'}。返回 (dict, error)。"""
    if not os.path.exists(TABLE_H):
        return None, "找不到权威表 %s" % TABLE_H
    body = open(TABLE_H, encoding="utf-8", errors="replace").read()
    out = {}
    for m in re.finditer(r"#define\s+(MSG_[A-Z_0-9]+)\s+(0[xX][0-9A-Fa-f]+)", body):
        out[m.group(1)] = m.group(2).lower()
    return out, None


def scan_message_ids(table):
    """返回 (mismatch, unknown)：[(相对路径, 行号, 符号, 声称, 实际)]。"""
    mism, unk, n_seen = [], [], 0
    for p in iter_source_files():
        try:
            lines = open(p, encoding="utf-8", errors="replace").read().splitlines()
        except Exception:
            continue
        for i, raw in enumerate(lines, 1):
            if EXEMPT in raw:
                continue
            # ⚠ 必须与 scan() 用**同一个**判据（comment_text）。
            # 我在 2026-10-08 实测过：只改 scan() 而漏改这里，
            # 注入"0x0C 标成 MSG_OTA_RESULT"的变异后门禁**仍然 PASS**（假绿）。
            s = comment_text(p, raw)
            if not s:
                continue
            for name, claimed in claimed_message_ids(raw):
                n_seen += 1
                real = table.get(name)
                rel = os.path.relpath(p, ROOT)
                if real is None:
                    unk.append((rel, i, name, claimed, "<不在表中>"))
                elif real != claimed.lower():
                    mism.append((rel, i, name, claimed, real))
    return mism, unk, n_seen


def main():
    # ── 下界断言：证明扫描器没瞎（否则"0 命中"可能只是路径错了）──
    n_files = sum(1 for _ in iter_source_files())
    if n_files < 20:
        print("FAIL 只扫到 %d 个源文件 —— 扫描路径错了，本门禁形同虚设" % n_files)
        print("     ROOT=%s" % ROOT)
        return 2

    bad = []

    landed, why = sntp_is_landed()
    if landed is None:
        print("FAIL 无法判定 SNTP 状态：%s" % why)
        return 2
    if landed:
        for f, i, s in scan(CLAIM_SNTP):
            bad.append((f, i, s, "SNTP 已落地（%s）" % why))

    framed, why_f = framing_is_landed()
    if framed:
        for f, i, s in scan(CLAIM_FRAME):
            bad.append((f, i, s, "上行成帧已修（%s）" % why_f))

        # 规则 3：消息 ID 声称 vs 权威表
        table, terr = message_ids_from_table()
        if table is None:
            print("FAIL 无法读取权威消息表：%s" % terr)
            return 2
        if len(table) < 20:
            # 下界断言：证明表解析器没瞎（否则"0 不一致"可能只是没解析到）
            print("FAIL 权威表只解析出 %d 项 —— 解析器错了，本规则形同虚设" % len(table))
            return 2
        mism, unk, n_seen = scan_message_ids(table)
        n_seen_msg = n_seen
        if n_seen < 5:
            # 下界断言：证明扫描器**确实看到了**注释里的声称。
            # ⚠ 不能用 len(mism)+len(unk) 做下界 —— 那等于"没有问题时判失败"，
            #   会把"全部正确"误判成"扫描器坏了"。（我第一版就是这么写的。）
            print("FAIL 只扫到 %d 条 MSG_X(0xNN) 注释声称 —— 扫描器错了，本规则形同虚设" % n_seen)
            return 2
        for f, i, name, claimed, real in mism:
            bad.append((f, i, "%s (%s)" % (name, claimed),
                        "权威表 %s = %s（见 frame_codec.h）" % (name, real)))
        # ⚠ 2026-10-08：**"符号不存在"必须判 FAIL，不能只 WARN**。
        #
        # 原实现只 WARN ⇒ 门禁**永远不会因此变红**。而我实测到的事实是：
        #   scripts/send_ota_cmd*.py 里写着 "0x0C)  # MSG_OTA_RESULT"，
        #   而 MSG_OTA_RESULT **在权威表里根本不存在**、0x0C 是 MSG_SCAN_RPT。
        #   后果是脚本把**扫描上报**当成 OTA 结果，还据此打印 "OTA successful!"。
        # ⇒ 一个"引用了不存在符号"的注释，恰恰是最该拦下的一类：它不是措辞陈旧，
        #   而是**指向了一个不存在的东西**（读的人会去找这个符号，然后找不到）。
        # ⚠ 只对"**看起来就是消息号声称**"的形态判 FAIL（形如 MSG_XXX (0xNN) 或
        #   0xNN: # MSG_XXX）—— 这正是 claimed_message_ids() 的判据，
        #   不会把"协议名/外部规范"误伤（那种写法不会被本正则匹配）。
        for f, i, name, claimed, _ in unk:
            bad.append((f, i, "%s (%s)" % (name, claimed),
                        "权威表里**没有** %s 这个符号（见 frame_codec.h 的消息号表）" % name))

    if bad:
        print("FAIL 以下注释的声称与代码事实**不一致**（过期清单）：")
        for f, i, s, truth in bad:
            print("    %s:%d" % (f, i))
            print("        声称: %s" % s)
            print("        事实: %s" % truth)
            print("        修法: 更新该注释（或行尾加 %s 理由]] 显式豁免）" % EXEMPT)
        print()
        print("    为什么这比『没有清单』更糟：过期清单让人以为它是完整的，")
        print("    于是既不去核对已完成的条目，也不会怀疑漏了什么。")
        return 1

    print("PASS 扫描 %d 个源文件，未发现过期的『未完成』声称" % n_files)
    print("     （SNTP: %s；成帧: %s）" % ("已落地" if landed else "未落地", why_f))
    print("     （消息 ID: 核对 %d 条注释声称 vs 权威表 %d 项，全部一致）"
          % (n_seen_msg, len(table)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
