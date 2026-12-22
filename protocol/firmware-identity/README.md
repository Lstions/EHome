# 固件身份块 `EHOMEID1` 格式与 golden vectors

> 规格真源：[固件OTA](../../docs/设计/固件OTA.md) §3.4（身份块布局与扫描规则）。
> 本目录只放**格式契约**与**它的证据**（可执行的黄金向量），不放实现。

固件镜像内嵌一个固定 **72 字节**的身份块，自证构建时的硬件档位与版本。设备端（C，升级分区流式校验）、
打包器（Python）、服务端上传校验（Go）、BLE 页面预检（TypeScript）共用同一份格式与同一批向量。

## 身份块布局（固定 72 字节，小端）

| 偏移 | 长度 | 字段 | 约束 |
|---|---|---|---|
| 0 | 8 | 魔数 | ASCII `EHOMEID1` |
| 8 | 1 | 格式版本 | 当前必须为 `1` |
| 9 | 1 | 标志位 | 当前必须为 `0` |
| 10 | 2 | `chip_id` | `0x0009`=ESP32-S3，`0x000D`=ESP32-C6（`uint16` LE） |
| 12 | 2 | `flash_mb` | Flash 容量（MB，`uint16` LE） |
| 14 | 1 | `psram` | `0` 无 / `1` 有；其他值非法 |
| 15 | 1 | 保留 | 必须为 `0` |
| 16 | 16 | `profile` | ASCII，NUL 补齐；必须匹配 `^[a-z0-9][a-z0-9-]{0,14}$`（1–15 字符，保证 NUL 终止） |
| 32 | 32 | `version` | ASCII，NUL 补齐；必须匹配 `^[0-9]+\.[0-9]+\.[0-9]+$`（`X.Y.Z`，≤31 字符，保证 NUL 终止） |
| 64 | 4 | 保留 | 必须全 `0` |
| 68 | 4 | CRC-32 | 前 68 字节的 CRC-32 IEEE 802.3（`uint32` LE） |

CRC 定义：反射多项式 `0xEDB88320`、初值 `0xFFFFFFFF`、结果异或 `0xFFFFFFFF`（与 zlib `crc32`、
Python `zlib.crc32`、Go `hash/crc32.IEEE` 一致）。

字符串规则：

- 字段是 ASCII 可打印字符（`0x20`–`0x7E`）组成的 C 字符串，用 NUL 补齐到定宽；
- 首个 NUL 之后必须全为 `0`（不得出现 `"abc\0X"`）；
- `profile` 只允许小写字母、数字、连字符，且首字符为小写字母或数字；
- `version` 为 `X.Y.Z`（每段至少 1 位十进制数字，不限制段长度上限除总长 ≤31）；
- 解析层只做**结构/CRC** 校验（含以上字符串/保留字节/枚举规则）；`profile` 是否属于档位目录
  由打包器、服务端上传与设备校验单独判断，因此裸 `idf.py build` 的 `unknown` 占位块**结构合法**
  但目录外（见 `block_ok_unknown.bin` / `image_unknown_profile.bin`）。

C 端请按字节偏移读取（不要直接 `memcpy` 成结构体后依赖编译器对齐）；如用结构体请 `__attribute__((packed))`
并用 `static_assert(offsetof(...))` / 总长 72 断言。

## 扫描规则（整镜像）

按镜像实际长度以 **71 字节重叠**流式扫描，逐字节查找 8 字节魔数：

1. 每个魔数出现位置 `i` 都要当作身份块候选解析 72 字节（`[i, i+72)`）：
   - `i + 72 > 镜像长度`（魔数后不足 72 字节，含镜像末尾截断）→ **损坏**；
   - 格式版本/标志/保留字节/字符串/psram 枚举/CRC 任一非法 → **损坏**；
   - 合法 → 合法块计数 +1，扫描从 `i + 72` 继续（合法块内部不再找魔数）。
2. 只要出现过魔数但不合法，**立即**返回“身份块损坏”，不得当作无身份块（即使后面/前面还有合法块）。
3. 合法身份块多于一个 → **身份块损坏**。
4. 全镜像没有魔数 → **无身份块**。
5. 恰好一个合法块 → 返回该块，由调用方与镜像头/清单/档位目录交叉核对。

结果取值（`cases.json` 的 `expect`）：

| 值 | 含义 | 上传错误码（参考） | C `fw_validate_result_t` |
|---|---|---|---|
| `ok` | 恰好一个合法块 | — | 继续后续比对 |
| `no_identity` | 无魔数 | `FW_IDENTITY_MISSING` | `FW_VALIDATE_NO_IDENTITY`（HTTP legacy 放行时特殊处理） |
| `identity_invalid` | 魔数出现但任一块非法、截断或合法块多于一个 | `FW_IDENTITY_INVALID` | `FW_VALIDATE_IDENTITY_INVALID` |

块级解析（只有 72 字节候选）只有 `ok` / `identity_invalid` 两种结果：长度不等于 72（含截断向量）即非法。
跨读取块边界（`scan_chunk_sizes` 中的任意切块大小，含 1、5、64、71）必须得到与整文件扫描相同的结果。

## 向量清单

`cases.json` 是唯一契约（Go/Python/C/TypeScript 测试都读它）；每个用例显式带
`kind`（`block`/`image`）、`file`、`size`、`expect`、`note`；`expect=ok` 时带 `identity`
（`format_version/flags/chip_id/chip/flash_mb/psram/profile/version`），`kind=image` 的 ok 用例还带
`offset`（身份块起始偏移）；所有 image 用例还带整文件 `sha256` 与镜像头 `image_version`（供校验器测试构造 expected 输入，魔法常量不手抄）。`scan_chunk_sizes` 列出镜像扫描必须覆盖的读取块大小。

块级向量（72 字节，除 `block_truncated.bin`）：

| 文件 | 期望 | 覆盖 |
|---|---|---|
| `block_ok.bin` | ok | 正例（s3p-n16 / 3.1.0 / chip 0x0009 / flash 16 / psram 1） |
| `block_ok_unknown.bin` | ok | 结构合法的 `unknown` 占位块（裸构建；目录校验拒绝） |
| `block_bad_crc.bin` | identity_invalid | CRC 错 |
| `block_truncated.bin` | identity_invalid | 截断（仅 40 字节） |
| `block_bad_nul.bin` | identity_invalid | 首个 NUL 之后有非零字节 |
| `block_bad_charset.bin` | identity_invalid | version 含非可打印 ASCII（0x1F） |
| `block_bad_profile_format.bin` | identity_invalid | profile 不匹配 `^[a-z0-9][a-z0-9-]{0,14}$` |
| `block_bad_version_format.bin` | identity_invalid | version 不是 `X.Y.Z` |
| `block_bad_flags.bin` | identity_invalid | flags ≠ 0 |
| `block_bad_reserved.bin` | identity_invalid | 偏移 15 保留字节 ≠ 0 |
| `block_bad_tail_reserved.bin` | identity_invalid | 偏移 64..67 保留区 ≠ 0 |
| `block_bad_format_version.bin` | identity_invalid | 格式版本 2 |
| `block_bad_psram.bin` | identity_invalid | psram = 2 |

负例向量除被点名的那一处外，其余字段全部合法且 **CRC 已按内容重算**（避免被 CRC 检查提前掩盖）。

镜像扫描向量（640 字节合成镜像，`image_truncated_block.bin` 为 512 字节；0xD0 镜像头与
`protocol/firmware-package/vectors/gen_vectors.py` 同构，S3/16MB/版本 3.1.0）：

| 文件 | 期望 | 覆盖 |
|---|---|---|
| `image_ok.bin` | ok @256 | 正例：恰好一个合法块 |
| `image_unknown_profile.bin` | ok @256 | 结构合法、profile=unknown（目录外） |
| `image_no_identity.bin` | no_identity | 无魔数 |
| `image_bad_crc.bin` | identity_invalid | 有魔数但 CRC 错（不得当作无块） |
| `image_decoy_magic.bin` | identity_invalid | 魔数诱饵：合法块 + 偏移 352 的非法魔数 |
| `image_multi_block.bin` | identity_invalid | 两个合法块 |
| `image_cross_chunk.bin` | ok @316 | 块起始 316（mod 64=60），魔数跨 64B 读块边界 |
| `image_truncated_block.bin` | identity_invalid | 镜像末尾魔数后仅 7 字节（截断到 EOF） |
| `image_block_at_end.bin` | ok @568 | 块恰好占满镜像最后 72 字节（不得误判截断） |
| `image_bad_nul.bin` | identity_invalid | 镜像内块非法 NUL 填充 |

## 生成方法

`gen_vectors.py` **故意不复用** `esp32-collector/tools` 的任何实现（独立第三实现，逐位 CRC），
固定输入、确定性输出：

```bash
python3 protocol/firmware-identity/vectors/gen_vectors.py          # 重建全部向量
python3 protocol/firmware-identity/vectors/gen_vectors.py --check  # 只比对，不写
```

## 消费方与建议入口

| 消费方 | 位置 | 说明 |
|---|---|---|
| Go | `backend/internal/firmwareid`（身份块解析/扫描） | 读取 `protocol/firmware-identity/vectors/` 跑向量测试 |
| Python | `esp32-collector/tools/fwimage.py`、`profile_catalog.py`、`pack_firmware.py` | `fwimage` 提供块解析/扫描与镜像交叉核对 |
| C | `esp32-collector/components/fw_identity` | 块布局/CRC/流式扫描 + `fw_validate_image()` |
| TypeScript | `frontend-shared/src/services/ble/fwIdentity.ts` | BLE 页面预检（块 + 镜像头交叉核对） |

约定：消费方不要手抄用例里的常量；断言一律从 `cases.json` 读取。新增格式规则时必须同步新增向量并
在 `gen_vectors.py` 重建，四端测试都读同一批文件。

## 与其他格式的关系

- ESP 镜像头/app descriptor（`version`、`chip_id`、`spi_size`、`project`、`app_elf_sha256`）的偏移表
  真源在 `backend/internal/firmwareid/identity.go`，不属本目录身份块格式；身份块与镜像头的交叉核对
  （`chip_id/flash_mb/version` 一致）在扫描之上单独执行。
- 身份块是只读数据，编译进应用镜像只读段；**禁止**任何构建后对 `.bin` 回写身份块（会破坏 ESP-IDF
  镜像校验和/末尾 SHA-256，导致 `esp_ota_end` 拒绝）。
