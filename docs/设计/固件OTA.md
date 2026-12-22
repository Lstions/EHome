# 固件OTA

> **状态**: 已实现（HTTPS + SHA256 + A/B 分区 + mark-valid 自动回滚 + Hello 对账；固件身份块与设备统一流式校验已落地）
> **版本**: v3.9
> **日期**: 2026-12-22
> **回滚能力边界（v3.7）**: 应用侧“确认”逻辑已就位，且判据**全部本地可达成**；自动回滚本身由
> `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` 编进 **bootloader.bin**，只有整片烧录 / 现场重烧过的
> 设备才具备。**未重烧设备没有自动回滚**（见 §8）。
> **关联**: [总体设计.md](总体设计.md) | [节点.md](节点.md) | [ESP32固件架构.md](ESP32固件架构.md) | [../协议/二进制帧协议.md](../协议/二进制帧协议.md) | [配置事务确定性设计-2026-10-05.md](配置事务确定性设计-2026-10-05.md)

## 1. 功能概述

节点固件远程升级：中心端上传固件 → 创建 OTA 任务 → 节点 HTTPS 下载 → SHA256 校验 → A/B 分区切换 → 重启 → 上线自动标记完成。

关键可靠性设计（v2.2 实测收敛至 100/100 成功）：

- **A/B 分区 + 30s 本地自检 mark-valid**：新镜像首次启动处于 `PENDING_VERIFY`；应用在
  `uptime ≥ 30s` 且**不在安全模式**且**本地关键初始化**完成（不含网络）后才标 `VALID`（判据**全部本地可达成**，
  不含联网 / Hello / StatusReport）。确认由独立任务 `ota_confirm_task` 驱动、在 `wifi_mgr_start()` 之前创建，
  **确认时刻不得被网络阻塞**（2026-11-19 实机修复：原实现被同步 WiFi 连接超时推迟到 31.9s）。
  未确认就复位 ⇒ 引导器下次启动置 `ABORTED` 并退回旧分区（需 bootloader 已开启回滚，见 §8）。
- **Hello 对账完成**：OTA 相关帧（progress/result）丢失时，节点重启后 Hello 上报 firmware_version（新固件同时上报 `hw_profile`/`flash_mb`/`psram`/`elf_sha256`），中心端按任务快照比对并标记 success——掉线不丢任务结局（见 §2.2）。
- **硬件档位与固件身份**：节点与固件的兼容性只看节点 `hw_profile` 与固件 `profile`；档位目录由 `backend/internal/deviceprofile/profiles.json` 唯一维护，经 `GET /api/v1/device-profiles` 只读提供。固件镜像内嵌 72 字节 `EHOMEID1` 身份块，`.ehfw` 上传强制校验；同一 `elf_sha256` 不得重复，同档位同版本的已验证固件唯一。
- **并发 supersede**：同一节点新 OTA 任务创建时，旧任务自动置 failed（`error_msg="Superseded by new attempt"`，ota.go:364-377；可查询遗留任务结果后由新任务接管）。
- **生产 TLS 不可降级**：HTTPS 下载强制；TLS 校验用 Mozilla CRT bundle（公网）/自签 cert（内网，Kconfig 显式声明）。

## 2. 数据模型与状态机

OTA 任务状态字面量**共 8 个**（backend/internal/ota/ota.go:24-33，入库非魔法数字）：

| 状态字面量 | 含义 | 终态 |
|-----------|------|------|
| `pending` | 任务已创建，等待设备确认/开始下载 | 否 |
| `downloading` | 设备正在 HTTPS 下载固件 | 否 |
| `verifying` | 校验阶段（**服务端扩展态**，见下） | 否 |
| `installing` | 写入/切换分区阶段 | 否 |
| `success` | 升级成功（由 Hello 对账置终态） | 是 |
| `failed` | 失败（**含用户取消**，见 §2.1） | 是 |
| `timeout` | 超时（timeoutScanner 写入，ota.go:193-228，条件更新在 221-223） | 是 |
| `needs_retry` | 需要重试（已定义，当前无写入点，见下） | 否¹ |

服务端视角状态机：

```
pending ──► downloading ──► installing ──► success
   │            │              │
   │            │              └──► failed / timeout
   │            └──► verifying ──► installing
   ──► failed / timeout

任一非终态 ─cancel（仅 pending/downloading）──► failed
                                         error_msg = "cancelled by user (during download)"
```

- 状态推进由 OtaProg 的 wire code 映射驱动（wire 0→downloading、1→installing、2→进度 100 且保持非终态、3→failed、4→verifying），服务端**不强制线性顺序**：未知 wire code 保持当前状态（fail-open）。`OtaProg status=2` 不再直接置 `success`，终态统一由 Hello 对账产生（§2.2）。
- `verifying` 由服务端扩展 wire code `4` 驱动；**当前 ESP32 固件不发 4**——其 OTA_STAGE_VERIFYING / OTA_STAGE_APPLYING 都映射到 `status=1`，故线上任务通常不经 `verifying` 直接进入 `installing`。
- ¹ **`needs_retry` 是已定义但当前无写入点**的字面量，且**不在后端 `terminalStates` 集合内**（该集合仅含 `success` / `failed` / `timeout`，ota.go:49-54）。它只在自动回滚的**失败计数集合**（ota.go:256、339，与 failed/timeout 一起计入）以及前端的不成功终态集合（OTAForm.vue:157，用于停止轮询）中被引用；前端映射表也已为它保留文案与问题态颜色。因无写入点，该状态当前**不可达**，此处按前向兼容记录。
- 超时扫描覆盖 `pending` / `downloading` / `installing`（ota.go:81-85），超阈值后置 `timeout` 并写 `completed_at`。

### 2.1 取消语义：不新增终态，复用 failed

**`cancelled` 不是状态字面量**——后端 8 个状态里没有它，数据库也不会出现该值，任何按状态过滤的查询都取不到它。用户取消**复用 `failed`**，靠 `error_msg` 区分：

| 项 | 值 |
|---|---|
| 任务状态 | `failed` |
| `error_msg` | `cancelled by user (during download)` |
| WS 事件 | `ota_progress`：`ota_id` / `status=failed` / `progress` / `reason="cancelled"` |

**取消允许窗口：仅 `pending` / `downloading`。**

- 窗口由 `cancellableStates = []string{StatusPending, StatusDownloading}` 定义（ota.go:61），判定用 `slices.Contains`（ota.go:733-735）。
- `verifying` / `installing` 阶段：服务端**拒绝**取消，返回 **HTTP 409 Conflict**（错误链含 `ErrTaskNotCancellable`，ota.go:63-65 的 sentinel；API 层 `errors.Is` → 409 在 handler_ota.go:111-118）。
- 终态（`success` / `failed` / `timeout`）：返回 400（`"task %s is already in terminal state %s"`，ota.go:729-731；terminalStates 见 ota.go:49-54）。
- 任务不存在：返回 400（`"task not found: %w"`，ota.go:726-728）。
- 并发竞态：取消走**条件更新**（`WHERE id=? AND status=<读取到的状态>`，ota.go:739-745），`RowsAffected != 1` 即判定状态已变并返回 `ErrTaskNotCancellable`（ota.go:749-753），绝不"先读后写整行 Save"。
- 取消成功时一并清理 ack 等待通道：`pendingMu` 内先查 `ok` 再 `delete` + `close(ch)`（ota.go:758-766），否则该等待协程要空等到 `ackTimeout(30s)×ackMaxRetries(3)`（ota.go:119-120）才退出。

**实现与测试出处（2026-09-19 收尾复核实测）**：实现 ota.go:724-778；API 路由与 409 映射 handler_ota.go:104-120。
单测：`ota_test.go` 的 `TestCancelTask`(257)、`_AlreadyTerminal`(306)、`_NotFound`(328)、`_RejectedDuringInstalling`(365)、`_RejectedDuringVerifying`(394)、`_DownloadingAllowed`(423)、`_ConditionalUpdateRejectsStaleState`(460)、`_ClearsPendingAckChannel`(525)；
API 层：`handler_ota_vendor_user_test.go` 的 `TestOTA_CancelTask_InvalidID`(129,400)、`_InstallingReturns409`(144)、`_VerifyingReturns409`(177)、`_PendingSucceeds`(199,200)。

**为什么这样切分**：进入写分区阶段（verifying/installing）后，服务端单方面把任务置为终态，只会制造"账上说已取消、设备照样刷入新固件"的**账实不符**——服务端再也无法与设备对账。下载阶段取消**不触碰引导分区**，可以安全地在服务端结账；而写分区阶段没有设备侧中止能力（见 §3.1），所以**不谎称已取消**。

> 历史沿革：`cancelled` 状态 + "用户主动取消"源自归档设计 [../archive/v4.0-重建前归档/实现/固件OTA.md](../archive/v4.0-重建前归档/实现/固件OTA.md) 的 P3 计划项（**未勾选、未实现**）。本文件此前把它写成既成事实，前端两处 OTA 映射表也照抄留下了死的 `'cancelled'` 条目，本次一并收回；归档目录本身是历史快照，不再改写。

### 2.2 升级成功判定（Hello 对账）

- 任务创建时从固件快照 `to_profile`、`to_elf_sha256`；历史任务由启动迁移只填空白快照（使用 Unscoped 查软删固件），已有值不改写；固件不存在或 `elf_sha256` 为空时快照留空并记录告警，运行时按版本兜底。
- 设备上线 Hello 携带字段 10–13 时（字段定义见 [../协议/二进制帧协议.md](../协议/二进制帧协议.md)）：
  - 任务不得仍为 `pending`，且 `to_version` 必须等于 Hello `firmware_version`。
  - `to_elf_sha256` 非空时，Hello 字段 13 的 32 字节 ELF 摘要转 64 位小写 hex 后必须相等；`to_elf_sha256` 为空时跳过 ELF 比对并记录告警。
  - 字段组存在且 `to_profile` 非空时，Hello `hw_profile` 必须等于 `to_profile`。
  - 字段 13 缺失（旧固件）时按版本号兜底。
- 进入 `verifying`/`installing` 后，目标版本已相同但 ELF 摘要与**非空** `to_elf_sha256` 不一致 → 任务置 `failed`（`error_msg=device build identity mismatch`）；下载阶段收到旧版本 Hello 不触发失败。空快照任务统一按版本兜底并记录告警，避免永久等待。
- `OtaProg status=2` 不再置成功（见 §2 状态映射）；成功终态唯一来源是上述 Hello 对账。
- 自动回滚仍由设备 bootloader 能力决定；本流程不改变“bootloader/分区表只能现场烧录”的边界。

## 3. 协议契约

- OtaCmd (0x0A)：`ota_id / url / checksum(SHA256 hex) / size / version / sequence`（sequence 用于重投去重）。
- OtaProg (0x0B)：`ota_id / status(0 下载中,1 安装中,2 安装完成(非终态),3 失败,4 校验中) / progress(0-100) / error_message`。服务端收到 `status=2` 只更新进度，不置成功终态。
- 容错：OtaChecksum 长度非 64 → WARN + 跳过校验（不卡死）；帧丢失 → Hello 补完成。

### 3.1 取消没有下行帧（**已知缺口**）

当前**不存在** OTA 取消下行帧：esp32-collector/components/frame/frame_codec.h:38-71 的 MSG 表中 OTA 相关只有 `MSG_OTA_CMD=0x0A`（SVR→ESP）与 `MSG_OTA_PROG=0x0B`（ESP→SVR），**没有取消/中止消息号**（实测该文件无 `CANCEL`/`ABORT` 任何匹配）。

因此现状是：

- 服务端"取消"**只是服务端语义**：置 DB 终态 + 清理 ack 等待通道 + 广播 `ota_progress` WS 事件（events.go:21）给前端，**全程不下发任何下行帧**——`CancelTask` 不调用 `SendOtaCommand`，MQTT 侧无对应 topic 消息。
- 设备侧**未实现中止**：components/ota/ota.c 全仓**无 `esp_ota_abort()` 调用**；且 `s_upgrading` 期间收到新的 `OtaCmd` 会被 `ota_classify_cmd`（ota.c:203-224）判为 `OTA_CMD_BUSY`，由 handler_data.c:84-88 **静默丢弃**（仅打 WARN 日志，无回执）。
- 结果：在 `pending`/`downloading` 阶段取消后，**设备仍会继续完成当前下载**，只是服务端不再跟踪该任务。

⇒ 这是**已知缺口**，不是既有能力：不得据此宣称"取消已下发给设备"或"设备会停止升级"。

### 3.2 硬件档位与兼容闸门

- 兼容性判定使用服务端唯一函数：节点输入 `hw_profile` + `hw_source`，固件输入 `profile`，内部由档位目录展开芯片/Flash/PSRAM 事实。`OTA_GATE_*` 机器码保持不变，10 条分支顺序：已撤回 → 固件身份未验证 → 节点硬件档案不完整或来源 `unknown`/`mismatch` → 芯片不匹配 → Flash 容量不匹配 → 固件要求 PSRAM 而节点没有 → 固件不带 PSRAM 而节点有 → 镜像超出槽容量 → 非升级方向 → 低于最低可升级版本。
- 硬件类不匹配不可 `force`；只有第 9、10 条可 `force` 并记录原因与审计。系统回滚跳过第 9、10 条，硬件类判定照常生效。
- 409 响应 `data.reasons` 为上述机器码；`data.node_hw` 增加 `profile`、`hw_source`，`data.firmware` 增加 `profile`，旧 `chip/flash_mb/psram/model_key` 在兼容窗口保留。`data.fix` 仅在存在可执行 CLI 命令时返回：待识别节点为 `ehomectl node hw set --id <node_id> --profile <id>`；`mismatch` 节点 `fix` 为空字符串（不可远程修复），由 `message` 与节点页说明“档位与运行探测不一致，需现场重刷正确档位”。前端只在 `fix` 非空时渲染命令块，`OTA_GATE_*` 文案使用硬件档位口径。
- 档位目录六个档位：`c6-n8`、`c6-n16`、`s3-n8`、`s3-n16`、`s3p-n8`、`s3p-n16`；每条包含 `id/chip/chip_id/flash_mb/psram/ota_slot_bytes/partition_table/ble_default/display_name`。`GET /api/v1/device-profiles` 为 JWT 保护的只读目录，按 `id` 升序、无分页，响应 `Cache-Control: private, max-age=300`。

### 3.3 固件包、上传校验与唯一性

`POST /api/v1/firmwares/upload` 使用 multipart 单字段 `file`，接受 `.ehfw` 及同格式 `.zip` 别名（按内容嗅探 `PK\x03\x04`，不看扩展名），成功返回 HTTP 201 与单条 `Firmware`（含 `profile` 与身份字段）。上传校验顺序与错误码：

| 顺序 | 条件 | error_code | HTTP |
|---|---|---|---|
| 1 | 不是 ZIP 且是裸 ESP 镜像（0xE9） | `FW_PKG_REQUIRED` | 400 |
| 2 | 既不是 ZIP 也不是 ESP 镜像 | `FW_NOT_IMAGE` | 400 |
| 3 | ZIP/清单结构不合法（条目数/名称/压缩方式） | `FW_PKG_INVALID` | 400 |
| 4 | 清单格式版本高于服务端支持 | `FW_PKG_UNSUPPORTED` | 400 |
| 5 | 包声明体积/压缩比超限或整包超 8 MiB | `FW_PKG_TOO_LARGE` | 413 |
| 6 | artifact 长度或 SHA-256 与清单不一致 | `FW_PKG_DIGEST_MISMATCH` | 400 |
| 7 | 镜像过短或头部截断 | `FW_TRUNCATED` | 400 |
| 8 | 项目名不是 `ehome_collector` | `FW_PROJECT_MISMATCH` | 400 |
| 9 | 芯片名不在档位目录支持范围 | `FW_CHIP_UNSUPPORTED` | 400 |
| 10 | Flash 容量不在档位目录支持范围 | `FW_FLASH_UNSUPPORTED` | 400 |
| 11 | 新上传镜像没有身份块 | `FW_IDENTITY_MISSING` | 400 |
| 12 | 身份块 CRC/格式/字符串/保留字节非法，或合法块多于一个 | `FW_IDENTITY_INVALID` | 400 |
| 13 | 身份块与镜像头的芯片/Flash/版本不一致 | `FW_IDENTITY_CONFLICT` | 400 |
| 14 | 清单 `profile/psram` 与镜像或身份块不一致，或无法由镜像事实还原 | `FW_PKG_CONFLICT` | 400 |
| 15 | 身份块/清单的 `profile` 不在档位目录，或目录事实不一致 | `FW_PROFILE_UNSUPPORTED` | 400 |
| 16 | 镜像长度超过该档位槽容量 | `FW_TOO_LARGE` | 413 |
| 17 | `elf_sha256` 已存在（相同构建） | `FW_DUPLICATE` | 409 |
| 18 | `(profile, version)` 已存在（不同构建、同档位同版本） | `FW_VERSION_DUPLICATE` | 409 |

- 新上传必须带合法身份块；历史已入库的 `verified` 固件不要求重传，`legacy`/`duplicate` 行继续不可选。
- 身份块固定 72 字节、小端，布局见 §3.4 与 [ESP32固件架构.md](ESP32固件架构.md) §6；扫描以 71 字节重叠流式查找魔数 `EHOMEID1`：魔数出现但任一格式字段/CRC 非法或合法块多于一个 → 身份块损坏；全镜像无魔数 → 无身份块；恰好一个合法块才与镜像头/清单/目录交叉核对。
- 上传先按 `elf_sha256` 查重（`FW_DUPLICATE`），再按 `(profile, version)` 查重（`FW_VERSION_DUPLICATE`）；数据库部分唯一索引冲突必须映射为对应 409。`(profile, version)` 唯一索引谓词为 `identity_state='verified' AND profile<>'' AND deleted_at IS NULL`；已撤回的 `verified` 行仍占用版本号，删除后释放。旧 `uq_firmwares_elf` 与旧索引在兼容窗口保留。
- 生命周期：`verified` 未撤回且无在途任务可选（再经闸门）、可撤回、可删除；有在途任务时不可撤回/删除（`FIRMWARE_IN_USE`）；已撤回或 `legacy`/`duplicate` 不可选，无在途任务时可删除。撤回、删除、强制放行、人工档位设置均写审计。

### 3.4 固件身份块与设备侧统一流式校验

固件镜像内嵌固定 72 字节 `EHOMEID1` 身份块（小端）：

| 偏移 | 长度 | 字段 |
|---|---|---|
| 0 | 8 | 魔数 `EHOMEID1` |
| 8 | 1 | 格式版本，当前为 `1` |
| 9 | 1 | 标志位，当前必须为 `0` |
| 10 | 2 | `chip_id`（`0x0009`=S3，`0x000D`=C6） |
| 12 | 2 | Flash 容量（MB） |
| 14 | 1 | PSRAM：`0` 无 / `1` 有 |
| 15 | 1 | 保留，必须为 `0` |
| 16 | 16 | `profile` ASCII，NUL 补齐 |
| 32 | 32 | `version` ASCII，NUL 补齐 |
| 64 | 4 | 保留，必须全 `0` |
| 68 | 4 | 前 68 字节的 CRC-32（IEEE 802.3，等价 zlib `crc32`） |

`profile` 为 ASCII 可打印字符、1–15 字符且匹配 `^[a-z0-9][a-z0-9-]{0,14}$`；`version` 为 `X.Y.Z` 且不超过 31 字符；首个 NUL 之后必须全为 0。解析层只校验结构与 CRC，`profile` 是否属于目录由打包器、上传与服务端判断（裸 `idf.py build` 的 `unknown` 占位块结构合法但目录外）。格式与黄金向量见 `protocol/firmware-identity/`，Go/Python/C/TypeScript 共用。

HTTP 与 BLE 共用 `components/fw_identity` 的流式校验 `fw_validate_image()`，由调用方提供读取回调、已有缓冲与 `fw_expected_t`（编译档位、目录事实、槽容量、运行时 Flash/PSRAM、期望版本、整镜像 SHA-256、期望大小、legacy 开关），返回 `fw_validate_result_t` 与解析出的身份。一次遍历完成：镜像头/app descriptor（magic、project、chip_id、spi_size、version、elf_sha256）→ 镜像头芯片/Flash 与设备档位目录事实比对 → 身份块扫描及 CRC/规范校验 → 身份块与镜像头交叉核对 → 身份块与目录事实一致 → `profile` 一致 → 运行时 Flash/PSRAM 与目录事实一致 → 总长度等于期望大小且不超过槽容量 → 整镜像 SHA-256 一致 → 期望版本一致（提供时）。不整镜像入内存，不新增静态大缓冲，不在栈上分配大于 1 KB 数组，复用 HTTP/BLE 现有缓冲。

结果映射：BLE 中 `NO_IDENTITY→12`、`IDENTITY_INVALID→13`、`IDENTITY_CONFLICT→14`、`PROFILE_MISMATCH→15`、`HARDWARE_MISMATCH→16`、`VERSION_MISMATCH→17`、`SIZE_MISMATCH→18`、`SLOT_EXCEEDED→3`、`SHA_MISMATCH→6`、`IMAGE_INVALID→7`、`IO_ERROR→5`；`esp_ota_end` 失败按 `IMAGE_INVALID=7`。HTTP 将结果映射为 OtaProg `status=3` 的具体 `error_msg`（如 `image identity missing`、`profile mismatch`、`sha mismatch`、`image read failed`）并停止重试。

- **HTTP 升级顺序**：所有字节写完 → `esp_ota_end()` → 从升级分区流式校验 → 检查原子中止标志 → `esp_ota_set_boot_partition()` → 重启；HTTPS 与 HTTP 两条下载路径使用同一顺序，任一步失败不得切换启动分区。`checksum` 必须存在且为 64 位 hex，`total_bytes` 必须等于 `OtaCmd.size`，镜像版本必须等于 `OtaCmd.version`。确定性校验失败直接状态 3 + 具体原因、不重试；只有网络/下载瞬时错误重试（最多 3 次）。
- **BLE 升级顺序**：`ota_local_finish()` 只完成 `esp_ota_end` + 统一校验并返回结果/身份，不调用 `esp_ota_set_boot_partition()`；`ble_ota_finish_checked()` 在状态锁内检查原子中止标志与校验结果，通过后才设置启动分区并落 `DONE`，否则保持旧分区并落 `ERROR`/`ABORTED`。状态只允许 `RECEIVING→VERIFYING→DONE/ERROR/ABORTED`；进入 `VERIFYING` 后的 abort/disconnect 只置原子中止标志，不直接改终态；启动分区切换前检查标志，已中止则释放句柄、落 `ABORTED` 且不切换；切换已完成时迟到的 abort 不得覆盖 `DONE`。
- **旧镜像过渡**：HTTP 路径 `allow_legacy_no_identity=true`，允许无身份块的历史镜像，但仍执行镜像头芯片/Flash、项目名、版本、大小、SHA-256 校验；无身份块无法校验 PSRAM 位，依赖服务端闸门。BLE 路径恒为 false，必须含合法身份块。
- 设备侧运行时 Flash/PSRAM 与编译档位不一致时如实上报，所有 OTA 入口拒绝升级；设备不自行修正。

### 3.5 BLE 本地升级契约

- 前端发送裸 `.bin`，但必须含合法身份块。浏览器按与后端相同的扫描/CRC/字符串规则解析身份块，并与 `.bin` 的 ESP 镜像头/app descriptor 交叉核对 `chip_id/flash_mb/version`；展示目标档位、版本、芯片、Flash、PSRAM。缺块、坏块、错配、固件档位与设备 `GET_INFO` 的 `hw_profile` 不一致、设备旧固件无 `hw_profile` 时均禁止开始。
- `GET_INFO` 响应追加字段 19 `hw_profile`（string，旧固件缺失）与 20 `fw_elf_sha256`（64 位小写 hex，旧固件缺失）；原字段 11 `hw_model`、12 `fw_version` 保留。前端将新字段视为可选；旧固件缺失时禁用 BLE 升级并提示先通过 HTTP 升级到支持档位校验的版本。
- `OTA_BEGIN` 的 `version` 字段保持可选：新前端发送身份块中的版本；设备收到时必须与镜像身份块/描述符版本相等，未收到时以镜像内版本为准。`OTA_END` 响应的 `version` 回显从镜像解析出的真实版本，不再回显 `OTA_BEGIN` 入参。
- BLE 作为现场维护通道允许同版本重刷和降级，但 UI 必须显示当前版本→目标版本并要求显式确认；HTTP 的方向仍由服务端闸门控制；BLE 本地升级历史不入库。
- 错误码扩展固定为：12 `IDENTITY_MISSING`、13 `IDENTITY_INVALID`、14 `IDENTITY_CONFLICT`、15 `PROFILE_MISMATCH`、16 `HARDWARE_MISMATCH`、17 `VERSION_MISMATCH`、18 `SIZE_MISMATCH`；沿用 3 `TOO_LARGE`、6 `SHA_MISMATCH`、7 `IMAGE_INVALID`、11 `INCOMPLETE`。`BLE_OTA_ERR_*` 与 `OTA_LOCAL_ERR_*` 数值对齐（`_Static_assert` 校验）。设备在发送 `OTA_END` 响应前将错误码写入 `OTA_STATUS.last_error`；`OTA_END` 返回失败响应时，前端追加一次 `OTA_STATUS` 查询并按 `last_error` 映射文案，查询失败再退回通用错误。前端 `otaErrorLabel` 覆盖 3/6/7/11/12–18。

## 4. API 摘要

| 端点 | 用途 |
|------|------|
| /device-profiles | 只读硬件档位目录（JWT；按 `id` 升序、无分页、`Cache-Control: private, max-age=300`） |
| /firmwares | 固件仓库（上传/列表/单删/批删）；列表参数 `profile/channel/q/include_withdrawn/node_id`，带 `node_id` 时逐行返回 `compatible/reasons/recommended` |
| /firmwares/upload | 上传 `.ehfw`（或同格式 `.zip`），校验顺序与错误码见 §3.3 |
| /firmwares/:id/download | 下载（一次性下载票据鉴权，防盗链） |
| /ota/tasks | 创建 OTA 任务 |
| /ota/tasks/:id/progress | 进度查询 |
| /ota/tasks/:id/cancel | 取消：仅 `pending`/`downloading` 可取消，复用 `failed` + `error_msg`；`verifying`/`installing` 返回 409；终态返回 400（见 §2.1） |
| /nodes/:id/ota/history | 节点 OTA 历史 |

`GET /api/v1/nodes` 支持 `profile`（目录 id 或 `unknown`，后者匹配 `hw_profile` 为空或不在目录的节点）与 `search`（名称/节点 ID/`hw_profile`/原始型号）；节点硬件档案字段与 `hw_source` 语义见 [节点.md](节点.md) §2.1、§4.5。

## 5. 前端

- 固件管理页（FirmwareManage.vue）：主筛选为「硬件档位（目录）+ 渠道 + 关键词 + 包含已撤回」；表格列显示版本、硬件档位、渠道、身份状态、兼容性（带 `node_id` 时显示 `compatible` 与原因，否则「—」）、大小、创建时间、撤回状态；保留分页与上传/编辑/撤回/删除。
- 固件上传：接受 `.ehfw`（或同格式 `.zip`），失败按 `error_code` 展示动作；`FW_IDENTITY_MISSING`、`FW_IDENTITY_INVALID`、`FW_IDENTITY_CONFLICT`、`FW_PROFILE_UNSUPPORTED`、`FW_VERSION_DUPLICATE` 已有对应文案；裸镜像与普通文件分别提示 `FW_PKG_REQUIRED`/`FW_NOT_IMAGE`。
- 节点页：统一显示「芯片平台」「硬件档位」「档位来源」「当前固件版本」；`hw_source` 映射 `reported`=设备上报、`manual`=人工设置、`backfill`=历史回填、`mismatch`=档位不一致、`unknown`/空=待识别；`mismatch` 提示“档位与运行探测不一致，需现场重刷”。节点列表按目录档位加合成「待识别（unknown）」筛选；搜索覆盖名称、节点 ID、`hw_profile` 与原始型号；目录加载失败时禁用档位下拉并显示重试/错误提示，不渲染空下拉。
- OTA 任务进度卡片（节点列表/详情可见）+ 历史列表；`ota_progress` WS 事件驱动进度条。取消按钮只在 `pending`/`downloading` 行渲染，取消确认/成功文案明确“仅停止平台跟踪，设备可能继续完成当前升级/下载”。
- OTA 弹窗（OTAForm.vue）：请求 `GET /firmwares?node_id=...` 返回全部在架固件，不兼容项置灰并显示原因；服务端按本次查询结果集给出 `recommended`（兼容、stable、未撤回、verified，按版本三段数字取最高，并列取最新创建），前端默认选中推荐项，无推荐项不默认选中并提示。节点 `hw_profile` 为空/不在目录或 `hw_source` 为 `unknown`/`mismatch` 时禁用创建任务并展示修复提示；`data.fix` 仅在有可执行 CLI 命令时渲染命令块，`mismatch` 只显示说明；升级成功日志改为“设备已重启并上报新版本”。
- BLE 升级页（device-ble）：显示设备 `hw_profile`、当前版本与文件身份（档位/版本/芯片/Flash/PSRAM），发送前完成身份块与镜像头交叉预检；缺块/坏块/档位不一致/设备旧固件无 `hw_profile` 时禁用开始；同版本或降级要求显式确认；展示 `OTA_END` 返回的真实版本；`OTA_END` 失败响应时追加读取 `OTA_STATUS.last_error` 并用新错误码映射文案；`BleClient.uploadFirmware` 第二参可选 `version` 并传入 `OTA_BEGIN`。
- OTA 状态文案/颜色映射覆盖后端 8 个状态（含 `timeout`、`needs_retry` 的展示），取消不新增 `cancelled` 终态。

## 6. 实现记录

| 关注点 | 位置 |
|--------|------|
| 后端 | internal/ota/ota.go（状态机/取消闸门/Hello 对账）、internal/api/handler_ota.go（取消路由 + 409 映射/上传）、firmware_download_ticket.go、internal/deviceprofile/（档位目录）、internal/firmwareid/（镜像/身份块/兼容闸门）、internal/dbschema/（新列/回填/唯一索引） |
| 后端接口 | internal/api/handler_device_profiles.go、handler_firmware_ops.go、handler_node.go、cmd/ehomectl/ |
| 前端 | views/firmware/FirmwareManage.vue、views/node/NodeDetail.vue、views/node/NodeOverview.vue、views/device-ble/、components/forms/OTAForm.vue、services/ble/fwIdentity.ts、api/deviceProfile.ts、stores/deviceProfile.ts、utils/deviceIdentity.ts |
| 固件 | components/fw_identity/（身份块/统一流式校验）、components/board_profile/、components/ota/（下载/校验/回滚、常驻任务与单槽命令邮箱）、components/ble_ota/、components/ble_proto/、components/msg_handler/hello_builder.*、components/frame/frame_codec.h（MSG 表：**无取消消息**）、A/B 分区表 partitions_*.csv |

Kconfig 三组合：生产 HTTPS + CRT bundle / 内网自签 cert / 开发降级（生产模式检测到降级必须拒绝）。

### 6.1 固件侧任务生命周期与命令邮箱（2026-12-18）

HTTP OTA 的下载/写入任务（`ota_task`）使用静态 TCB/栈，首次 `ota_start()` 创建后常驻，不再自删除或按次重建；BLE 本地 OTA 仍由 `ota_local` 与 `ble_ota` 的独立写入任务承担，不涉及 `ota_task`。与 scheduler/log_stream 的统一生命周期约束见 [配置事务确定性设计-2026-10-05.md](配置事务确定性设计-2026-10-05.md) §12。

- **启动与互斥**：`ota_start()` 先原子占用 `s_upgrading`，再检查 `ota_local_active()`（保持与 BLE 本地 OTA 的双向互斥顺序），确保常驻任务已创建后把命令写入单槽邮箱并通知任务。`ota_start()` 接管 `cmd` 所有权，所有拒绝路径都会释放 `cmd`。
- **单槽邮箱**：邮箱只保留一个待处理命令（`s_pending_cmd`，原子指针 + 任务通知，临界区保证双核可见性）；任务被通知唤醒后原子取走命令并先清空邮箱槽，再用局部命令执行既有的 3 次重试、下载、校验与写分区流程。任务通知采用计数锁存，不丢唤醒。
- **失败/重试耗尽**：完成 NVS 状态复位（`NONE`）、进度上报并释放命令后，**最后**清 `s_upgrading` 再回到等待；因此新 `ota_start()` 看到空闲时旧命令已完全释放、邮箱已空。失败后快速（<1 s）重试只复用已存在的常驻任务，不涉及任务删除或 TCB 复用。
- **成功路径**：设置下次启动分区 → 记录栈水位 → 上报进度 → 释放命令 → 延时 1 s → `esp_restart()`；不回到循环、不清 `s_upgrading`（重启后由启动确认流程接管）。
- **状态与观测**：`ota_is_upgrading()` / `ota_http_is_upgrading()` 语义不变；`uxTaskGetStackHighWaterMark` 变为跨多次 OTA 的历史最小剩余（保守最坏值），栈水位日志据此解读。

C6-n8 真机回归（2.10.0）：HTTP OTA 下载失败经 3 次失败耗尽（2 s/4 s 重试）后任务置为 failed；恢复固件文件后 0.01 s 内快速重试成功（下载约 1.8 MB、SHA-256 校验、切换启动分区、重启从 `ota_0` 启动并由 Hello 自动标记成功）；BLE OTA 全流程回归通过（1,819,744 B/94.9 s、`OTA_END` verified=1、重启 `ota_1`、30 s 本地确认 PASSED、certs 与 NVS 保留）；全程无 panic/WDT/assert。

### 6.2 硬件档位、身份块与升级对账

- 后端档位目录 `internal/deviceprofile/profiles.json` 内嵌加载，启动解析失败拒绝启动；六档位的 `chip_id`/Flash/PSRAM/槽容量/分区表与目录一致，`ota_slot_bytes` 必须等于对应分区表 `ota_0/ota_1` 大小。固件身份解析（镜像头/身份块/版本比较）委托 `internal/firmwareid/`，兼容闸门为纯函数，`ota` 与 `ehomectl ota gate-check` 共用。
- 启动迁移增列并回填：固件 `profile` 由 `build_profile` 或旧芯片/Flash/PSRAM 反推，不完整且原 `verified` 行标 `legacy`；节点 `hw_profile` 仅在旧来源为空/`unknown` 且解析无冲突、旧投影完整时回填为 `backfill`；任务 `to_profile`/`to_elf_sha256` 只填空；随后规范化 `(profile, version)` 去重并建部分唯一索引 `uq_firmwares_profile_version`，保留 `uq_firmwares_elf`。迁移单事务、幂等、失败拒绝启动，生产与测试调用点同步。
- 旧列投影：上传写 `profile` 时同时写 `model_key`（chip-flash，不含 p）与 `build_profile`；节点有效上报/人工设置按目录写 `hw_flash_mb`/`hw_psram` 与 `platform`；`mismatch` 清空旧投影。`ehomectl node hw set --profile` 在 `mismatch` 时拒绝，写审计事件 `node.hardware_profile.set`；旧 `--flash-mb/--psram` 仅在兼容窗口作为弃用别名。
- 设备侧统一校验由 `fw_identity` 实现，调用方提供读取回调与既有缓冲（HTTP 复用 `s_ota_io_buf`、BLE 复用 `ota_local` 的 512 B 缓冲）。身份块由 `gen_fw_identity.py` 在构建目录生成并加入 `fw_identity` 组件源文件；`build_firmware.sh` 从档位目录注入 `EHOME_HW_PROFILE`，最终 `.bin` 门禁校验恰好一个合法块并与 profile/sdkconfig/镜像头一致；`pack_firmware.py` 与服务端上传再次校验。

## 7. 验收标准

- [x] 上传 → 建任务 → 下载进度 → 校验 → 重启 → Hello 自动完成（实机 E2E）
- [x] 确认 → otadata `VALID` → 复位不回退（2026-11-19 真机全链路：2.8.0 → 2.9.0，证据见 [沙箱验证报告](../验证/固件与平台更新机制-沙箱验证-2026-11-18.md) §16）
- [x] 失败注入：checksum 错 → 失败 + 不切换分区
- [x] 节点侧常驻任务与单槽命令邮箱（2026-12-18，C6-n8 2.10.0 真机）：HTTP OTA 失败重试/耗尽与 0.01 s 快速重试成功；BLE OTA 全流程回归通过（1,819,744 B/94.9 s，`OTA_END` verified=1，重启 `ota_1`，30 s 本地确认 PASSED，certs/NVS 保留）；无 panic/WDT
- [x] 并发 OTA → supersede 语义
- [x] 帧丢失恢复：progress 丢帧不影响终态
- [x] 下载票据鉴权（非登录访问 401/403）
- [x] 100/100 压力验证（v2.2 发布记录）
- [x] 取消语义闭环（2026-09-19 收尾复核）：仅 `pending`/`downloading` 可取消；`verifying`/`installing` 返回 409；终态返回 400；并发竞态由条件更新拒绝；取消时清理 ack 等待通道。证据：实现 ota.go:724-778、handler_ota.go:104-120；测试 `TestCancelTask_RejectedDuringInstalling/Verifying`、`_ConditionalUpdateRejectsStaleState`、`_ClearsPendingAckChannel`（ota_test.go:365/394/460/525）与 `TestOTA_CancelTask_InstallingReturns409/VerifyingReturns409`（handler_ota_vendor_user_test.go:144/177）；`go test -race ./internal/ota/... ./internal/api/...` 两包均 ok
- [ ] 设备侧取消/中止（**未实现**）：无取消下行帧，设备不能中止进行中的下载（见 §3.1）
- [x] 回滚语义**实机**验证（2026-11-19，ESP32-C6 8MB / c6-n8）：FW-RB-01 坏镜像崩溃后引导器置 ABORTED 并回退；02 清 NVS 无 AP 仍确认（30.541s，早于 WiFi 连接超时 0.326s）；03 安全模式不确认、复位后回退；04 主动 invalid 立即回退。证据见 [沙箱验证报告](../验证/固件与平台更新机制-沙箱验证-2026-11-18.md) §13。
  未覆盖：`ESP_ERR_OTA_ROLLBACK_FAILED` 降级分支（需另一分区无可用镜像）。
- [x] 硬件档位目录接口与 10 分支兼容闸门：六档目录、`OTA_GATE_*` 机器码不变、仅第 9/10 条可 `force`、`mismatch` 的 `fix` 为空；后端测试覆盖闸门分支、槽容量边界与系统回滚跳过方向判定。
- [x] 固件上传：新包强制 `EHOMEID1` 身份块，18 步错误码映射，`elf_sha256` 与 `(profile, version)` 唯一（含并发冲突映射 409）；`legacy`/`duplicate` 不可选，已撤回仍占版本号；后端上传/迁移测试覆盖。
- [x] 设备侧统一流式校验：HTTP/BLE 共用 `fw_validate_image()`，校验顺序与结果映射、确定性失败不重试、BLE 校验中 abort/断连不切换启动分区；host tests 覆盖身份块（CRC/跨块扫描/诱饵/多块/截断/非法 NUL）、legacy、镜像头/版本/大小/SHA 错误与 BLE 中止状态机。
- [x] 升级成功判定：Hello 字段 10–13 对账（版本 + 非空 `elf_sha256` + `to_profile`）、`OtaProg status=2` 非终态、空快照/旧固件版本兜底、验证/安装阶段构建身份不一致置失败；后端测试覆盖。
- [x] BLE 协议：`GET_INFO` 字段 19/20、`OTA_END` 真实版本、错误码 12–18 与 `OTA_STATUS.last_error` 透出；固件与前端测试覆盖。

## 8. 已知限制

- 10MB 固件升级耗时目标 ≤5min（网络受限时超出，进度可靠展示）。
- 节点容量：A/B 双分区占用 flash 一半（S3/C6 各 4M/8M/16M 分区表可选）。
- **取消不通知设备**（已知缺口，见 §3.1，**task-1 落地后依然成立**）：服务端取消只结束服务端跟踪，不下发任何下行帧；设备侧无取消帧（frame_codec.h:38-71）、全仓无 `esp_ota_abort()`（实测仅归档文档提及），`s_upgrading` 期间新命令被 `ota_classify_cmd`(ota.c:203-224) 判 BUSY 后由 handler_data.c:84-88 静默丢弃 ⇒ 设备仍会完成当前下载。
- `needs_retry` 状态字面量已定义但当前无写入点（见 §2），前端映射已前向兼容。
- **自动回滚依赖 bootloader 版本（M3b 未完成）**：`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`
  编进 `bootloader.bin`，而 OTA 只写应用分区 ⇒ 只通过 OTA 升级到本版本（应用侧判据已就位）、
  bootloader 仍是旧固件的设备**不具备**自动回滚，须现场重烧（方案 D-1 / M3b）。
- **回滚触发条件对已确认镜像是“无回滚”**：镜像已被标 `VALID` 后，后续复位不会再退回旧分区；
  此时“能跑但确定不可用”只能靠主动 invalid（且要求另一分区有可用镜像，否则退化为普通复位）。
- **修复后真机回归**：C6-n8 与 S3P-n16 均已真机验证；S3P 于 2026-12-21 完成 BLE OTA 全流程（上传修复后 1,452,528 B、`OTA_END` 校验通过、切至 `ota_1`、30 s 本地确认通过，NVS/certs 保留）。
- **HTTP OTA 成功确认日志采集空窗**：2026-12-18 C6 回归中未采集到 `boot validation PASSED`/`App marked valid` 串口行；以重启复核从 `ota_0` 启动、无 `PENDING_VERIFY`、certs epoch1、`pending_crashes` 保持 4 作为镜像已标记 valid 的证据。
- **P3 兼容清理未做**：旧列/旧索引/旧字段/旧参数/旧 CLI flag（`model_key`、`build_profile`、`hw_flash_mb`、`hw_psram`、`chip/flash_mb/psram/model_key` 投影、`ehomectl` 旧档位参数）在兼容窗口保留；稳定运行至少一个发布周期且回滚窗口关闭后另立清理变更，清理前先备份。
- **旧固件与旧镜像**：无 Hello 字段 10–13 的固件上报保留既有节点档案并清空 `fw_elf_sha256`，任务按版本兜底；无 `hw_profile` 的旧固件设备禁止 BLE 本地升级，需先通过 HTTP 升级到支持档位校验的版本。HTTP 允许无身份块的 legacy 镜像但仍做镜像头芯片/Flash、项目、版本、大小、SHA-256 校验；无身份块无法校验 PSRAM 位，依赖服务端闸门。
- **硬件档位不一致（`mismatch`）**：设备如实上报编译档位与实际 Flash/PSRAM，设备侧所有 OTA 入口拒绝升级，服务端闸门拒绝且 `fix` 为空，需现场重刷正确档位；人工设置与 `force` 均不可绕过。
- **无签名与无自动升级**：本方案解决错刷与身份不一致，不防恶意篡改；固件签名、渠道灰度/自动升级策略、通过 OTA 修改 bootloader/分区表、OTA 中止下行协议均不在本期。HTTP 方向由服务端闸门控制，BLE 允许同版本/降级但要求 UI 显式确认；BLE 本地升级历史不入库。
