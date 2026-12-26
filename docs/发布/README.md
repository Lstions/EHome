# 发布目录

> **状态**: 生效中
> **版本**: v1.0
> **日期**: 2026-12-22
> **关联**: [../操作/ESP32刷机指南.md](../操作/ESP32刷机指南.md) | [../设计/固件OTA.md](../设计/固件OTA.md) | [../设计/ESP32固件架构.md](../设计/ESP32固件架构.md)

本目录存放版本发布报告（`vX.Y-发布报告.md`）。2026-08-22 体系重建前的历史报告在 `../archive/v4.0-重建前归档/发布/`；当前有效的版本规则、平台与固件发布步骤、回滚要点见下。

## 1. 版本源与 tag 规则

### 1.1 三端版本表

| 对象 | 版本源 | 发布 tag | 版本出现的位置 |
|---|---|---|---|
| 平台（后端 + 前端，同一镜像） | `deploy/release.json` 的 `version` 与 `notes`；`commit`/`build_time` 在仓库中留空，由 CI 构建时注入 | `vX.Y.Z` | Docker 镜像 tag/OCI label、`/api/v1/system/version`、`/health` 的 commit、`/api/*` 响应头 `X-EHome-Build`、前端界面显示的版本与构建时间 |
| ESP32 固件 | 仓库根 `VERSION`（本地兜底）；正式发布以 `fw-vX.Y.Z` tag 为准 | `fw-vX.Y.Z` | 镜像头 `version`、72 字节 `EHOMEID1` 身份块 `version`、`.ehfw` 文件名、平台 `firmwares.version`、节点 Hello 的 `fw_version` |
| 前端 | 无独立发布版本；版本显示取自后端 `/api/v1/system/version`，`frontend-shared/package.json` 的 `0.0.0` 仅为占位、不参与发布 | 随平台镜像发布 | 界面版本号/更新提示；构建时注入 `VITE_BUILD_ID`/`VITE_BUILD_TIME` |

### 1.2 通用规则

- 版本号必须是严格 SemVer `X.Y.Z`：各段为无前导零的非负整数（`0` 允许，`01` 不接受），不接受 `-dirty`、`+sha` 或预发布后缀；tag 名中的版本段同样不允许前导零。
- 平台与固件是**独立发布线**，版本号不要求相同；平台版本不写入固件身份块，固件版本也不影响平台镜像 tag。
- **tag 前缀隔离**：平台只使用 `vX.Y.Z`，固件只使用 `fw-vX.Y.Z`。`v*` tag 会触发平台 Docker 发布工作流，`fw-v*` tag 会触发固件发布工作流；不要混用。
- 发布 tag 一经使用即不可变：不可移动、删除后复用或覆盖同一版本产物；需要修正或重发时提升版本号并发布新 tag。
- 平台只有 `vX.Y.Z` tag 产出的镜像算正式发布；默认分支构建产出的 `main`/`master`/`latest` 只是开发快照，不能作为正式发布或回滚基线。
- 固件只有 `fw-vX.Y.Z` tag 产出的 Release 算正式发布；`workflow_dispatch` 只产出可下载的试构建 artifact，不创建 Release，也不属于正式发布。

### 1.3 当前基线

- 平台：`deploy/release.json` 的 `version` 当前为 `2.11.0`；下一平台发布应更新为新的 `X.Y.Z` 并打 `vX.Y.Z` tag。
- 固件：仓库根 `VERSION` 当前为 `2.11.0`，是已发布的固件基线；下一次固件发布需提升 `VERSION` 并打新的 `fw-vX.Y.Z` tag。固件与平台版本相互独立，不要求同号。
- 已发布的固件 tag/Release 见 GitHub Releases（`fw-v*`）；仓库本身不会自动创建或推送 tag，也不会自动改 `VERSION` 或 `deploy/release.json`。

## 2. 平台发布步骤（`vX.Y.Z`）

1. **更新版本源**：在发布提交中修改 `deploy/release.json` 的 `version` 为 `X.Y.Z` 并更新 `notes`（数组，最多 10 条、每条最多 120 字；空串会被忽略）。`commit`/`build_time` 保持空，由构建注入。提交前可运行 `scripts/verify-release.sh --notes-only` 校验 notes 结构。
2. **创建并推送 tag `vX.Y.Z`**：tag 必须是严格 `vX.Y.Z`（各段无前导零），且其所在提交的 `deploy/release.json` 的 `version` 必须等于 tag 去掉前缀后的 `X.Y.Z`；不一致时 `.github/workflows/docker-publish.yml` 直接失败，不产出带错版本标签的镜像。
3. **CI 构建与注入**：`docker-publish.yml` 用当前 commit 生成 `GIT_COMMIT`，用该 commit 的时间（`git show -s --format=%cI HEAD` 规范化为 UTC RFC 3339，不是构建机当前时间）生成 `BUILD_TIME`；两者作为 build-arg 传给 Dockerfile，同时进入后端 `-ldflags` 与前端构建，前端 `build_id` 由 `GIT_COMMIT` 前 7 位推导、与后端一致。
4. **镜像标签**：`vX.Y.Z` tag 构建产出 `vX.Y.Z`、`X.Y.Z`、`X.Y`、`X` 与 `sha-xxxxxxx` 镜像 tag（例如 `v2.10.0`、`2.10.0`、`2.10`、`2`、`sha-xxxxxxx`）；默认分支构建产出分支名、`latest` 与 `sha-xxxxxxx`，属于开发快照。镜像发布后按现有部署流程部署；部署过程应记录所用镜像 tag。
5. **部署后对账**：运行 `scripts/verify-release.sh --base-url http://<host>:<port>`（默认 `http://127.0.0.1:8080`），或用 `--from-file <发布清单>` 指定含期望 `commit` 的清单（仓库里的 `deploy/release.json` 是模板，`commit` 为空，直接用会返回 `unknown`）。结果：
   - `consistent`（退出码 0）：清单 commit == `/health` 的 commit == `/api/v1/system/version` 的 commit；
   - `drifted`（退出码 1）：运行镜像与清单不一致，回退镜像；
   - `unknown`（退出码 2）：清单缺 commit、端点不可达或响应不可解析，人工确认；
   - `notes-invalid`（退出码 3）：notes 超限或不是数组，修正 `deploy/release.json`。
   脚本只对账 commit；修改 notes 不视为漂移。
6. **前端版本核对**：前端显示的版本与构建时间来自 `/api/v1/system/version`；不要用 `frontend-shared/package.json` 的 `0.0.0` 判断线上版本。

## 3. 固件发布步骤（`fw-vX.Y.Z`）

1. **先配置仓库变量**：GitHub 仓库 Settings → Secrets and variables → Actions → Variables 设置 `EHOME_DEVICE_LINK_HOST`（必填）与 `EHOME_DEVICE_LINK_PORT`（可选，默认 8443）。这些是固件的编译期默认连接地址；缺失或不符合规则都会让工作流失败：
   - `EHOME_DEVICE_LINK_HOST` 只裁剪首尾空白，拒绝内部空白；必须是 IPv4 或域名，总长 ≤63 字节，不能带端口，不接受 IPv6。域名以点分段，每段 1..63 字符、只允许 `A-Za-z0-9_-`、段首尾不能是 `-`、不能有空段。`0.0.0.0`、`127.0.0.0/8`、`localhost` 与 RFC 5737 TEST-NET-1/2/3 网段（`192.0.2.0/24`、`198.51.100.0/24`、`203.0.113.0/24`）均拒绝。
   - `EHOME_DEVICE_LINK_PORT` 必须是 1–65535 的整数，省略时使用 8443。
2. **更新根 `VERSION`**：把根目录 `VERSION` 改为目标 `X.Y.Z` 并提交（必须是严格 `X.Y.Z`，各段无前导零）。可用 `make fw-version` 核对本地解析结果与来源。
3. **创建并推送 tag `fw-vX.Y.Z`**：tag 必须位于包含该 `VERSION` 的提交上（各段无前导零）。固件工作流校验 tag 版本等于根 `VERSION`，不一致直接失败；校验通过后以该版本调用 `make fw-all` 构建六档位。
4. **CI 构建**：工作流固定 ESP-IDF v6.1.1，默认启用 ccache，使用临时 `BUILD_ROOT`/`DIST_ROOT` 构建六个档位（`c6-n8`、`c6-n16`、`s3-n8`、`s3-n16`、`s3p-n8`、`s3p-n16`），并上传 artifact `ehome-firmware-<version>`：
   - `dist/<version>/`：六档位的 `.ehfw`、裸烧录产物与覆盖完整 dist 树的 `SHA256SUMS`（按路径排序）；
   - `factory/<version>/<profile>/`：`flash_args`、`bootloader/bootloader.bin`、`partition_table/partition-table.bin`、`ota_data_initial.bin`、`ehome_collector.bin`、`sdkconfig`。
5. **GitHub Release**：仅 tag 推送会在 `build` 成功后创建 Release `fw-v<version>`。Release job 下载 artifact，确认恰好六个 `.ehfw`，并生成一份只包含六个 `.ehfw` 基名的 Release 专用 `SHA256SUMS`，然后将六个 `.ehfw` 与这份 `SHA256SUMS` 作为附件上传；下载 Release 全部资产到同一目录后执行 `sha256sum -c SHA256SUMS` 应全部通过。artifact 里的 `dist/<version>/SHA256SUMS` 仍覆盖完整 dist 树，需在 `dist/<version>/` 目录校验。若同名 Release 已存在，工作流失败并拒绝覆盖；应提升版本后重新发布，不要删除后复用已发布 tag。
6. **手动试构建**：`workflow_dispatch` 输入严格 `X.Y.Z`（各段无前导零）版本可构建六档位并产出 artifact（包含 `dist` 与 `factory`），不创建 Release；所选 ref 为合法 `fw-vX.Y.Z` tag 时以 tag 版本为准。试构建产物不得作为正式发布分发。
7. **上传平台**：从 Release 下载对应档位的 `.ehfw`，通过现有固件管理页或 `POST /api/v1/firmwares/upload`（multipart 单字段 `file`）上传；每个档位一个包，**上传 `.ehfw` 而不是裸 `.bin`**。没有上传脚本，工作流也不会自动上传后端。上传前可在本地执行 `make fw-verify PKG=<.ehfw>` 或 `python3 esp32-collector/tools/pack_firmware.py --verify <.ehfw>`；服务端会再次校验身份块与 `(profile, version)`/ELF 摘要唯一性。之后在平台创建 OTA 任务，设备升级并 Hello 上报后完成。
8. **USB 烧录**：需要 USB 烧录时下载 Actions artifact（Release 资产只有六个 `.ehfw` 与只含这六个基名的 `SHA256SUMS`），把 `factory/<version>` 作为 `--build-root` 交给 `flash_firmware.py`；完整命令与校验见[ESP32刷机指南](../操作/ESP32刷机指南.md)。

## 4. 回滚与排障

### 4.1 平台

- **tag 与版本不一致**：Docker 工作流在构建前失败，不会产出镜像。修正 `deploy/release.json` 后提升版本并打新的 `vX.Y.Z` tag；已推送的 tag 不移动、不复用。
- **部署后 `verify-release.sh` 返回 `drifted`**：线上运行镜像与发布清单不是同一份代码，回退到上一版已验证镜像（例如上一版 `vX.Y.Z`/`X.Y.Z` 或 `sha-xxxxxxx` 标签的镜像），再排查部署来源。
- **`unknown`**：先确认传入的清单（`--from-file` 或 `deploy/release.json`）是否填了 `commit`，以及 `/health` 与 `/api/v1/system/version` 是否可达、可解析；`deploy/release.json` 模板的 `commit` 为空，默认会得到 `unknown`。
- **`notes-invalid`**：`notes` 必须是数组、不超过 10 条、每条不超过 120 字；修正后重新提交与打 tag。
- **镜像回滚**：重新部署上一版正式 tag 镜像；`main`/`latest` 只是开发快照，不作为正式回滚基线。涉及数据库迁移的发布按对应 `vX.Y-发布报告.md` 的回滚步骤执行，先做好数据库备份，必要时用 `pg_dump`/`pg_restore` 恢复。
- **回退后的数据兼容**：如果线上镜像回退后仍与迁移后的数据结构不兼容，按该版本发布报告的前滚修复或备份恢复方案处理，不要只更换镜像标签。

### 4.2 固件

- **Release 已存在或版本重复**：一个 `fw-vX.Y.Z` Release 不可覆盖；平台固件库也按 `(profile, version)` 与 `elf_sha256` 唯一（已撤回版本仍占版本号）。需要重发时提升根 `VERSION` 并打新 tag，重新构建六档位、重新生成并上传 `.ehfw`。
- **tag 与 `VERSION` 不一致**：工作流失败；更新根 `VERSION` 到与 tag 一致并提交，再创建新 tag（不移动旧 tag）。若根 `VERSION` 与实际最新固件基线不一致，先校准 `VERSION` 再打 tag。
- **服务器地址变量缺失或非法**：工作流在生成 host defaults 阶段失败；按 §3 的规则配置 `EHOME_DEVICE_LINK_HOST`（IPv4 或域名，≤63 字节，无端口/IPv6/内部空白，域名段合法，且非 `0.0.0.0`、`127.0.0.0/8`、`localhost`、TEST-NET-1/2/3）与 `EHOME_DEVICE_LINK_PORT`（1–65535，默认 8443）后重新触发。已经用占位地址构建的固件无法连接后端，必须用真实地址重新构建并重新下发/重烧。
- **构建失败/校验失败**：在本地用同一环境复现（IDF v6.1.1、`EXTRA_SDKCONFIG_DEFAULTS` 指向真实 host、`make fw-all`）；若报身份块/静态内存/IRAM 门禁失败，按构建日志修正档位或代码，不可跳过门禁；若 `sha256sum -c` 或 `pack_firmware.py --verify` 失败，重新下载或重新构建，不使用校验失败的包；校验目录要匹配清单：Release 的 `SHA256SUMS` 只含六个 `.ehfw` 基名，应与六个 `.ehfw` 放在同一目录校验，artifact 的 `dist/<version>/SHA256SUMS` 覆盖完整 dist 树，应在 `dist/<version>/` 目录校验。
- **设备回滚**：平台 OTA 不升级 bootloader/分区表，自动回滚依赖 bootloader 的 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`；旧 bootloader 设备需要用 `factory` 产物 USB 整片重烧。平台 OTA 的升级方向由闸门控制（仅“非升级方向”“低于最低可升级版本”可带原因 `force`，硬件档位不匹配不可 `force`）；BLE 本地升级可同版本重刷或降级（需显式确认，且不升级 bootloader）。需要确定回退到旧固件时优先 USB 烧录对应的 `factory` 构建产物。
- **长期留存 USB 烧录文件**：Release 附件只有 `.ehfw` 与 `SHA256SUMS`，`factory` 仅在 Actions artifact 中并有保留期限制；需要长期保存 `factory/<version>/` 时另行归档。
