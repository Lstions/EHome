# ESP32刷机指南

> **状态**: 已实现
> **版本**: v2.0
> **日期**: 2026-12-22
> **2026-12-31 更新**：仅蓝牙一键配网、通用镜像、HMAC 加密 NVS、移除 SoftAP 与编译期 PSK/BLE key/WiFi 凭据；旧明文 NVS 升级必须现场擦 NVS
> **关联**: [../发布/README.md](../发布/README.md) | [../设计/ESP32固件架构.md](../设计/ESP32固件架构.md) | [../设计/固件OTA.md](../设计/固件OTA.md) | [../设计/节点.md](../设计/节点.md)

本指南覆盖 ESP32 采集器固件从构建、GitHub Actions 出货、平台上传到 USB 烧录与现场验证的操作流程。设备到平台的后端地址是编译期常量，构建前必须提供真实地址；档位列表、烧录工具和发布工作流都以同一份档位目录为准。

## 1. 档位与环境

### 1.1 硬件档位（六档）

| 档位 | 芯片 | Flash | PSRAM | 默认 BLE |
|---|---|---|---|---|
| `c6-n8` | ESP32-C6 | 8 MB | 否 | 开 |
| `c6-n16` | ESP32-C6 | 16 MB | 否 | 开 |
| `s3-n8` | ESP32-S3 | 8 MB | 否 | 开（NimBLE INTERNAL + controller 留 IRAM） |
| `s3-n16` | ESP32-S3 | 16 MB | 否 | 开（NimBLE INTERNAL + controller 留 IRAM） |
| `s3p-n8` | ESP32-S3 | 8 MB | 是 | 开 |
| `s3p-n16` | ESP32-S3 | 16 MB | 是 | 开 |

档位目录唯一来源是 `backend/internal/deviceprofile/profiles.json`，可用 `python3 esp32-collector/tools/profile_catalog.py list` 查看。默认 BLE 来自目录的 `ble_default`（六档位默认均为开）；构建时可用 `EHOME_BLE=0` 或 `EHOME_BLE=1` 覆盖。BLE 片段：`c6-*` 用 `config/ble/esp32c6.defaults`、`s3-*` 用 `config/ble/esp32s3.defaults`（无 PSRAM：NimBLE INTERNAL、controller 留 IRAM、关闭 `SPI_FLASH_AUTO_SUSPEND`）、`s3p-*` 用 `config/ble/esp32s3psram.defaults`；`all` 支持 BLE 开启。

**自 2026-12-31（凭据入加密 NVS + 仅蓝牙配网）起**，固件不再编译期注入 PSK、BLE 鉴权 key 或 WiFi 凭据，六档位均可通过蓝牙首配网；`s3-n8`/`s3-n16` 使用无 PSRAM 的精简 BLE 配置（NimBLE INTERNAL、controller 留 IRAM、关闭 auto suspend），其真实无 PSRAM 硬件的完整复测仍是发布前待办，S3P 代理板验证数据见 [ESP32-S3蓝牙与组件内存优化验证记录](../验证/ESP32-S3蓝牙与组件内存优化-验证记录-2027-01-01.md)。

### 1.2 工具链与串口

- ESP-IDF 版本固定为 **v6.1.1**：GitHub Actions 固件工作流拉取并安装该版本（`esp32c6,esp32s3`）；本地开发使用同一版本并在构建前执行 `source ~/esp/esp-idf/export.sh`（路径按本机 IDF 位置调整）。
- 构建目录绑定配置时的 IDF 版本与 Python 解释器；跨 IDF 版本复用会报错并要求删除该档位的构建目录，或改用新的 `BUILD_ROOT`。
- 烧录工具使用选定的 Python 解释器执行 `-m esptool`，并按 `IDF_PYTHON_ENV_PATH` → Windows 默认 IDF Python 目录 → 当前 Python 的顺序查找环境。Linux 上需要先 source IDF 的 `export.sh`（会设置 `IDF_PYTHON_ENV_PATH`）或显式设置该变量；`--monitor` 还需要该环境里有 `pyserial`。
- 串口：板载 CP210x（通常 `/dev/ttyUSB0`、Windows `COMx`）与芯片原生 USB-Serial-JTAG（通常 `/dev/ttyACM0`）可能同时出现；自动探测到多个候选时工具会要求显式 `--port`。

### 1.3 ccache

`esp32-collector/build_firmware.sh` 在构建时默认导出 `IDF_CCACHE_ENABLE=1`，不需要手动传变量；显式设置 `IDF_CCACHE_ENABLE=0` 可关闭。若 `ccache` 不在 `PATH` 中，脚本打印警告并把本次构建回退为 `0`，构建继续。`--help`/`--version` 是只读查询，不触发 ccache 检查或构建。

## 2. 固件版本与 tag

- 版本解析顺序（单一真源）：`FW_VERSION` 环境变量 → 当前提交上精确的 `fw-v*` tag → 仓库根 `VERSION` 文件 → 都没有则失败。`make fw-version` 打印解析结果与来源。
- 版本必须是严格 `X.Y.Z`：各段为无前导零的非负整数（`0` 允许，`01` 不接受），不接受 `-dirty`/`+sha`/预发布后缀；带后缀会被版本比较当成同一版本，导致 OTA 闸门误判。当前根 `VERSION` 为 `2.11.1`（已发布基线）；下一次固件发布需提升 `VERSION` 并打新的 `fw-vX.Y.Z` tag。
- 正式发布：把根 `VERSION` 更新为目标 `X.Y.Z` 并提交，然后推送 tag `fw-vX.Y.Z`。工作流校验 tag 版本必须等于根 `VERSION`，不一致则失败；校验通过后以该版本作为 `FW_VERSION` 构建六档位。tag 一经发布不可移动、不可复用；需要重新发布时提升版本。
- 本地临时测试构建可以用 `FW_VERSION=x.y.z`，但不属于正式发布；同一版本只有一个来源。
- 固件版本与平台版本是两条独立发布线：平台用 `deploy/release.json` 与 `vX.Y.Z` tag，固件用根 `VERSION` 与 `fw-vX.Y.Z` tag，两者不要求同号，tag 前缀互不混用。详见[发布目录规则](../发布/README.md)。
- 同一版本下，镜像头 `version`、身份块 `EHOMEID1` 的 `version`、`.ehfw` 文件名、平台 `firmwares.version` 与节点 Hello 上报的 `fw_version` 一致；平台按 `(profile, version)` 与 ELF 摘要做唯一性校验。

## 3. 本地构建

### 3.1 编译期后端地址（必须提供真实值）

- `CONFIG_EHOME_DEVICE_LINK_HOST` / `CONFIG_EHOME_DEVICE_LINK_PORT` 仍保留为编译期出厂默认连接地址；**首次蓝牙配网时由 `PROVISION` 下发的 `link_host`/`link_port` 写入 NVS `link_cfg` 并优先使用**（材料来自后端 `device.public_host`/`device.public_port`）。Kconfig 默认值 `192.0.2.1` 属 RFC 5737 TEST-NET-1 占位地址；构建仍应提供真实值，占位固件在缺省回退时无法连接后端，只能视为不可用产物。
- GitHub Actions 固件工作流强制校验仓库变量，校验失败直接中止，不会产出指向无效地址的固件：
  - `EHOME_DEVICE_LINK_HOST` 必填，只裁剪首尾空白并拒绝内部空白；必须是 IPv4 或域名，总长 ≤63 字节，不能带端口，不接受 IPv6。域名以点分段，每段 1..63 字符，只允许 `A-Za-z0-9_-`，段首尾不能是 `-`，不能有空段（连续点或首尾点都拒绝）。`0.0.0.0`、`127.0.0.0/8`、`localhost`、RFC 5737 TEST-NET-1/2/3 网段（`192.0.2.0/24`、`198.51.100.0/24`、`203.0.113.0/24`）均拒绝。
  - `EHOME_DEVICE_LINK_PORT` 省略时默认 `8443`，必须是 1–65535 的整数。
- **本地构建脚本不校验 host 是否占位**：构建者必须自己提供真实的 `EXTRA_SDKCONFIG_DEFAULTS` 文件。推荐方式：

```bash
mkdir -p .fwbuild-conf
cat > .fwbuild-conf/prod_host.defaults <<'EOF'
CONFIG_EHOME_DEVICE_LINK_HOST="<真实后端 IP 或域名>"
CONFIG_EHOME_DEVICE_LINK_PORT=8443
EOF
export EXTRA_SDKCONFIG_DEFAULTS="$PWD/.fwbuild-conf/prod_host.defaults"
```

`.fwbuild*` 已在 `.gitignore` 中排除。带 `EXTRA_SDKCONFIG_DEFAULTS` 构建时脚本会删除该档位的派生 `sdkconfig` 并按默认值链重新生成；要改后端地址就带上真实文件重新构建，并在构建后用 `CONFIG_EHOME_DEVICE_LINK_HOST/PORT` 核对 `esp32-collector/build/<profile>/sdkconfig`。

- **不再注入设备凭据**：`CONFIG_EHOME_DEVICE_LINK_PSK_HEX`、`CONFIG_EHOME_DEVICE_BLE_AUTH_KEY_HEX` 与 `CONFIG_COLLECTOR_WIFI_SSID/PASSWORD` 已删除；同一档位固件对所有设备通用，PSK/BLE key/WiFi 凭据由蓝牙配网下发（禁止再往镜像/defaults 里塞设备密钥）。

### 3.2 构建命令

先 source IDF 环境（见 §1.2），在仓库根执行：

```bash
make fw-version
make fw-package PROFILE=c6-n8
make fw-all
```

- `make fw-package PROFILE=<档位>` 构建单个档位；`make fw-all` 构建全部六档位（约 25–40 分钟）并做 dist 完整性检查。
- 不要绕过 `build_firmware.sh` 直接跑 `idf.py build`：脚本负责档位目录校验、目标 defaults 链、身份块生成、Wi-Fi ISR IRAM 安全检查、静态内存预算门禁、最终 `.bin` 身份块门禁、打包自检与 `SHA256SUMS`。
- 常用环境变量：`BUILD_ROOT`（默认 `esp32-collector/build`）、`DIST_ROOT`（默认 `esp32-collector/dist`）、`FW_VERSION`（临时测试版本）、`EXTRA_SDKCONFIG_DEFAULTS`（后端地址覆盖）、`EHOME_BLE=0|1`（BLE 开关）、`IDF_CCACHE_ENABLE=0|1`（ccache）。
- 离线校验任意包：`make fw-verify PKG=<.ehfw 路径>`，规则与服务端上传校验一致。

### 3.3 产物

```text
esp32-collector/build/<profile>/                     # 构建目录：sdkconfig、ELF、bootloader/、partition_table/ 等
esp32-collector/dist/<version>/
  <profile>/
    ehome_collector-<version>-<profile>.ehfw        # 平台上传/OTA 用的单文件包
    ehome_collector.bin
    bootloader.bin
    partition-table.bin
    flash_args
  SHA256SUMS                                         # 覆盖完整 dist 树，按路径排序
```

`dist/<version>/SHA256SUMS` 覆盖完整 dist 树（六档位的 `.ehfw` 与裸产物），在 `dist/<version>/` 下校验：`cd esp32-collector/dist/<version> && sha256sum -c SHA256SUMS`；Actions artifact 保留这份清单。GitHub Release 另附的 `SHA256SUMS` 只覆盖六个 `.ehfw` 基名（见 §4.3）。注意 `dist/<version>/<profile>/` 不含 `sdkconfig`；USB 烧录从本地构建目录（`build/<profile>/`，含 `sdkconfig`）或工作流组装的 `factory/<version>/<profile>/` 进行。

## 4. GitHub Actions 固件发布与产出

### 4.1 触发与版本校验

`firmware-release.yml` 有两种入口：

- **推送 tag `fw-vX.Y.Z`**：正式发布路径。tag 必须是严格 `fw-vX.Y.Z`（各段无前导零）；工作流从 tag 解析版本，要求该版本等于根 `VERSION`；校验通过后构建六档位，并在 tag 推送时创建 GitHub Release。
- **手动 `workflow_dispatch`**：输入 `version`（严格 `X.Y.Z`，各段无前导零）用于试构建；只产出 Actions artifact，不创建 Release。若所选 ref 是合法的 `fw-vX.Y.Z` tag，以 tag 版本为准；否则使用输入的 version。

### 4.2 构建环境与仓库变量

- 运行在 `ubuntu-latest`，超时 120 分钟；从 `espressif/esp-idf` 拉取 `v6.1.1` 并安装 `esp32c6,esp32s3` 工具链；缓存 IDF 源码、工具链与 ccache，不缓存 `build/` 目录。
- 仓库变量（GitHub 仓库 Settings → Secrets and variables → Actions → Variables）：`EHOME_DEVICE_LINK_HOST` 必填，须符合 §3.1 的 IPv4/域名规则（≤63 字节、无端口、无 IPv6、仅裁剪首尾空白、拒绝回环/占位/localhost）；`EHOME_DEVICE_LINK_PORT` 可选（默认 `8443`，1–65535）。工作流把它们写入 runner 临时的 `prod_host.defaults`，通过 `EXTRA_SDKCONFIG_DEFAULTS` 传给 `make fw-all`；缺失、格式非法或被拒绝的地址都会失败。
- 构建使用 runner 临时目录作为 `BUILD_ROOT`/`DIST_ROOT`，不向仓库写入构建产物。

### 4.3 Artifact 与 Release

- 每次构建上传 artifact `ehome-firmware-<version>`，内容包含 `dist/<version>/`（六档位 `.ehfw`、裸产物与覆盖完整 dist 树的 `SHA256SUMS`）与 `factory/<version>/<profile>/`：
  - `flash_args`
  - `bootloader/bootloader.bin`
  - `partition_table/partition-table.bin`
  - `ota_data_initial.bin`
  - `ehome_collector.bin`
  - `sdkconfig`
- 缺少任一档位的任一文件，或 `.ehfw` 数量不是 6，构建步骤直接失败。
- **只有 tag 推送**才会在 `build` 成功后运行 `release` job：下载 artifact，确认恰好六个 `.ehfw`，并以这六个 `.ehfw` 生成**只包含其基名**的 Release 专用 `SHA256SUMS`；随后创建 GitHub Release `fw-v<version>`。Release 附件只包含六个 `.ehfw` 与这份 `SHA256SUMS`（不是 artifact 中覆盖完整 dist 树的 `dist/<version>/SHA256SUMS`）；把 Release 全部资产下载到同一目录后执行 `sha256sum -c SHA256SUMS` 应全部通过。`factory` 目录只在 Actions artifact 中，其保留期按 GitHub 设置。
- 若同名 Release `fw-v<version>` 已存在，工作流拒绝覆盖并失败。同一版本不重复发布；需要重新发布就提升版本并打新 tag。
- 工作流不执行任何 EHome 后端上传，也不持有平台 token；`.ehfw` 由操作者下载后通过现有页面/接口上传。

## 5. 平台上传与升级边界

### 5.1 平台上传（固件库）

- 仍走现有固件管理页，或现有接口 `POST /api/v1/firmwares/upload`（multipart 单字段 `file`）。没有上传脚本，也不提供自动上传后端。
- 上传文件是每个档位一个的 `.ehfw`（服务端也接受同格式的 `.zip` 别名，按内容识别），**不是裸 `.bin`**；裸镜像会被拒绝并提示 `FW_PKG_REQUIRED`。六档位需要分别上传六个包。
- 上传前可离线自检：`make fw-verify PKG=<.ehfw>` 或 `python3 esp32-collector/tools/pack_firmware.py --verify <.ehfw>`。
- 服务端校验身份块、档位目录、镜像头、版本与 `(profile, version)`/`elf_sha256` 唯一性；已撤回的版本号仍占用，冲突或重复上传会失败。上传成功后在平台创建 OTA 任务，设备通过 HTTPS 下载 `.ehfw`、流式校验并切换 A/B 分区，重启后由 Hello 对账版本完成。
- 平台版本与固件版本是独立发布线；平台页面显示的固件版本取自固件包/镜像，不是平台版本号。

### 5.2 升级边界

- **平台 OTA** 只更新应用分区：不升级 bootloader、不重写分区表；自动回滚能力依赖 bootloader 中的 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`，bootloader 仍是旧固件的设备必须现场 USB 整片重烧才能获得。
- 兼容闸门按硬件档位判定：节点 `hw_profile` 与固件 `profile` 不匹配、节点档位来源为 `unknown`/`mismatch` 等硬件类不匹配不可 `force`，`mismatch` 需现场重刷正确档位；只有“非升级方向”和“低于最低可升级版本”两条可带原因 `force` 并留审计。
- **BLE 本地升级**（前端 BLE 升级页）发送的是含合法 `EHOMEID1` 身份块的裸应用 `.bin`，不是 `.ehfw`；不升级 bootloader/分区表、无断点续传、不写平台升级历史。`c6-*`、`s3p-*` 已验证可用；`s3-n8`/`s3-n16` 也已按方案 A（controller 留 IRAM + 关闭 auto suspend）在 S3P 代理板运行 s3-n16 配置验证 BLE OTA 成功（镜像 1,486,896 B、145.06 s、切 `ota_1`、30 s 确认）；真实无 PSRAM s3 硬件复测待补。设备固件缺少 `hw_profile`（旧固件）时禁止 BLE 升级，需先通过平台 HTTP OTA 升级到支持档位校验的版本。BLE 允许同版本重刷与降级，但界面要求显式确认。
- 新板首次烧录、设备无法联网恢复、bootloader 升级、硬件档位 `mismatch` 修复、需要明确降级时，用 §6 的 USB 烧录。
- **升级到加密 NVS 固件（2026-12-31 起）**：旧固件的明文 NVS（WiFi 连接凭据/link_cfg）在 NVS 加密开启后不可读，**不能通过 OTA 或保留 NVS 的 USB 重刷无损迁移**；必须现场 USB 擦除 NVS 分区（或 `--erase` 整片擦除）后重新蓝牙配网。OTA 到该固件同样会因旧明文 NVS 不可读而降级，现场升级前需评估。

## 6. USB 烧录

烧录工具是 `esp32-collector/tools/flash_firmware.py`，档位从 `profiles.json` 读取（支持全部六档位），默认档位 `c6-n8`、默认波特率 `460800`。先用 `--dry-run` 检查产物与命令，再真实烧录：

```bash
# 只校验并打印将执行的 esptool 命令，不碰串口
python3 esp32-collector/tools/flash_firmware.py --profile s3p-n16 --build-root esp32-collector/build --dry-run

# 真实烧录，烧完抓 20 秒启动日志
python3 esp32-collector/tools/flash_firmware.py --profile s3p-n16 --build-root esp32-collector/build --port /dev/ttyACM0 --monitor 20
```

- `--build-root` 的默认值是 `esp32-collector/build`（也可用 `BUILD_ROOT` 环境变量），工具在其下找 `<profile>/`。用下载的 artifact 时改为 `<解压目录>/factory/<version>`。
- 其他参数：`--port` 指定串口（省略时自动探测）；`--baud` 烧录波特率；`--monitor N` 烧录后抓 N 秒启动日志并判定 `BOOT_OK`/`BOOT_FAIL`（可加 `--no-reset`）；`--erase` 烧录前执行整片擦除。
- **烧录前校验（`--dry-run` 也执行）**：镜像文件齐全且非空；`flash_args` 声明的 flash 容量与档位一致；最终 `ehome_collector.bin` 的身份块 `EHOMEID1` 与档位、`sdkconfig`、镜像头版本一致（复用打包器 `gate_bin`）。真实烧录前还会用 esptool 读取实际的芯片型号与 Flash 容量，必须与档位匹配，否则拒绝烧录。
- **NVS 保留与迁移**：默认不做整片擦除，只按镜像清单写入；已启用加密 NVS 的设备再次刷写通用镜像会保留 Wi-Fi/服务器配置与密钥（需与板上 eFuse HMAC key 匹配）。但从旧明文 NVS 固件升级或给已有旧 NVS 数据的板子刷本轮固件时，**必须先擦除 NVS 分区**（按分区表确认偏移/大小，常见 16MB/8MB 档位为从 `0x9000` 起 `0x4000`；最省事是 `--erase` 整片擦除），否则启动后旧 NVS 不可读、设备无法配网；擦除后需在节点页「添加节点」重新蓝牙配网。`certs` 分区已不再使用，默认不读写、不擦除；PSK 与 BLE 鉴权 key 由配网材料下发，不再构建期注入。
- 退出码：`0` 成功；`1` 运行期错误（esptool 失败、串口打开失败等）；`2` 参数或校验错误（档位非法、缺镜像、芯片/容量不匹配、身份块不符、档位目录读取失败等）；`3` `--monitor` 判定 `BOOT_FAIL`。
- 工具不依赖 `PATH` 中的 esptool，改用选定 Python 的 `-m esptool`；无法找到带 esptool 的解释器时会给出明确错误，按 §1.2 设置 `IDF_PYTHON_ENV_PATH`。

## 7. 上电、配网与现场验证

### 7.1 配网与恢复出厂

- **仅蓝牙一键配网**（2026-12-31 起，无 SoftAP/WiFi 热点/网页配网）：刷入通用镜像后首启广播 BLE `EHome-<node_id>`；登录平台后在节点列表页点击「添加节点」打开弹窗：选择该蓝牙设备，填写节点名称、WiFi SSID/密码与服务器地址/端口（默认当前服务器配置，可修改）后点击「添加节点」；后端创建内部添加会话并下发配网材料（BLE key、PSK、host/port），Web/APP 通过 ECDH/HMAC 会话加密下发 WiFi SSID/密码、服务器 host/port、PSK 与 BLE 鉴权 key；设备逐环节校验（参数 → 候选 WiFi 关联并获取 IP → 服务器 TLS 1.3 PSK 握手探针）全部通过后才写入加密 NVS 并热生效（不重启），连上 WiFi 后以 TLS 1.3 PSK 上报 Hello，节点自动出现在节点列表（名称生效）；校验失败不落盘、不重启、原配置保持，输入保留可直接重试，无待配网/取消认领操作。
- 已配置设备使用 BLE 本地管理需 HMAC 握手（BLE 鉴权 key 已存 NVS）；重置后的设备回到未配置 ECDH 配网流程。节点列表页提供「添加节点」主入口；已有节点可在节点详情→蓝牙本地管理页点「重新配网」。添加失败时前端自动释放本次内部会话，无待配网列表/取消认领操作；未上线的内部会话由服务端 TTL 自动清理。
- 恢复出厂：**BOOT 键长按 5 秒**（S3 GPIO0 / C6 GPIO9）或已认证的 BLE `FACTORY_RESET` 清除 NVS 白名单 6 个命名空间（`wifi_cfg`/`config`/`ota`/`link_cfg`/`link_psk`/`ble_auth`）并重启；eFuse 中的 NVS 加密 key 与 `certs` 分区保留；后端 Node/BLE key/PSK 不自动删除。重置后需重新蓝牙配网。
- 现场配网写入的 WiFi/服务器 host/port 与各类密钥均持久化在加密 NVS；重新烧录默认不清 NVS，只有 `--erase`、擦 NVS 或恢复出厂会清掉。NVS 加密要求 eFuse `BLOCK_KEY0` 为 HMAC key（首启自动烧写，不可逆）；`BLOCK_KEY0` 被占用或旧明文 NVS 未擦时设备不可配网。

### 7.2 上线验证

1. LED 状态灯：不同颜色/快闪代表启动、连接、OTA、异常等阶段，按固件 RGB 状态机对照。
2. Wi-Fi：设备通过 BLE 配网写入的 STA 凭据获得 IP（串口/系统日志可见连接结果）。
3. Hello 握手：平台节点列表出现该节点并显示 online；Hello 上报固件版本与硬件档位/Flash/PSRAM/ELF 摘要（新固件字段 10–13）。
4. 数据：配置总线/通道与边缘设备后，节点数据面板有数据。
5. 心跳：StatusReport 约 1 秒一次；服务端 3 秒无心跳判离线（检测 tick 1 秒），最坏可见离线时延约 5 秒。

### 7.3 串口与日志

- USB-Serial-JTAG（通常 `/dev/ttyACM0`）挂启动日志；CP210x（通常 `/dev/ttyUSB0`）为另一路串口。两者可能并存，烧录前用 `--dry-run` 确认镜像与档位，烧录用 `--port` 明确指定。
- 线上诊断优先用平台“系统日志”页的远程日志（Log V2），不必插串口。
- 需要抓启动日志：`flash_firmware.py --monitor N`（自动发送复位并判定 `BOOT_OK`/`BOOT_FAIL`），或用串口工具/pyserial 读取对应端口。

## 8. 常见故障

| 现象 | 处理 |
|---|---|
| 固件工作流报 `push trigger requires a strict fw-vX.Y.Z tag`、tag 格式非法或 tag 与 `VERSION` 不一致 | tag 必须是 `fw-vX.Y.Z`（各段无前导零）且其提交的根 `VERSION` 为同一 `X.Y.Z`；修正后提升版本并打新 tag，不要移动已推送的 tag |
| 工作流报 `EHOME_DEVICE_LINK_HOST is not set` 或 host/port 校验失败 | 在 GitHub 仓库 Settings → Secrets and variables → Actions → Variables 按 §3.1 配置：host 只能是 IPv4 或合法域名、≤63 字节、无端口/IPv6/内部空白，且不是 `0.0.0.0`、`127.0.0.0/8`、`localhost` 或 TEST-NET-1/2/3 网段；port 为 1–65535（默认 8443） |
| 手动试构建未提供合法版本 | `workflow_dispatch` 的 `version` 必须是严格 `X.Y.Z`（各段无前导零）；或先选一个 `fw-vX.Y.Z` tag 再触发 |
| Release 已存在 | 工作流拒绝覆盖 `fw-vX.Y.Z` 并失败；提升根 `VERSION` 后打新 tag 重新发布，不复用旧 tag |
| 本地或 CI 报构建目录配置了另一个 ESP-IDF 或 Python | 删除对应档位的构建目录（`rm -rf esp32-collector/build/<profile>`）或换新的 `BUILD_ROOT`，并统一使用 ESP-IDF v6.1.1 |
| ccache 警告 `ccache not found on PATH; using IDF_CCACHE_ENABLE=0 for this build` | 本次自动回退为不使用 ccache，构建可继续；安装 ccache 后可恢复；需要彻底关闭时显式设置 `IDF_CCACHE_ENABLE=0` |
| 固件烧录后一直连不上平台 | 确认已完成蓝牙配网并通过逐环节校验（节点页添加节点→配网→已生效）；检查后端 `device.public_host/public_port` 是否为设备可达的链路地址；确认 `config.yaml` 的 `psk_file` 与设备配网拿到的 PSK 一致；旧明文 NVS 未擦或 eFuse `BLOCK_KEY0` 被占用时先擦 NVS 再刷；BLE 配网六档位均支持（`c6-*`/`s3-*`/`s3p-*`） |
| 蓝牙配网提示 `wifi_auth_failed`/`wifi_connect_timeout`/`wifi_no_ip`/`server_unreachable`/`server_tls_failed`/`apply_failed` | 按错误码检查 WiFi 密码/覆盖与 AP DHCP、服务器 host/port 可达性与防火墙、服务器 PSK/TLS 1.3 配置；失败不会写入设备配置也不会重启，修正后在同一连接直接重试 |
| 刷入后启动日志显示 NVS 初始化失败/设备无法配网 | 旧明文 NVS 未擦、`BLOCK_KEY0` 被其他用途占用或 eFuse HMAC key 不匹配：USB 擦除 NVS 分区（或 `--erase` 整片擦除）后重刷通用镜像，再在节点页「添加节点」蓝牙配网；正常日志应出现 `NVS ready: encrypted (HMAC key protection, eFuse auto-provisioned if empty)` |
| 节点页「添加节点」发现不了/不能配网 | 确认固件为六档位中任一带 BLE 的构建（`c6-*`/`s3-*`/`s3p-*` 默认均开 BLE）；确认固件 `GET_INFO` 上报 `caps` bit0/bit1；已配置设备可在节点详情→蓝牙本地管理页点「重新配网」（同一 GATT 连接 HMAC 握手），无需先恢复出厂；恢复出厂后回未配置态走 ECDH 首次配网；确认浏览器支持 Web Bluetooth 且蓝牙适配器可用 |
| 烧录工具退出码 2（参数或校验错误） | 核对 `--profile` 是否在六档位列表中、`--build-root` 是否指向包含 `<profile>/` 的目录、构建产物是否齐全、flash 容量是否与档位一致；身份块不符时按提示检查 profile 与 sdkconfig |
| 身份块校验失败（`EHOMEID1` 缺失/不一致） | `ehome_collector.bin`、`sdkconfig` 与档位必须来自同一次构建；下载的 `factory/<version>/<profile>/` 含 `sdkconfig`，不要混用不同构建的 sdkconfig/镜像，重新构建或重新下载 |
| 找不到带 esptool 的 Python 解释器，或监控提示 pyserial 不可用 | 先 source ESP-IDF 的 `export.sh` 或设置 `IDF_PYTHON_ENV_PATH` 指向 IDF 的 Python 环境；确认该环境已装 esptool 与 pyserial |
| 芯片型号或 Flash 容量不匹配 | 选错档位（C6/S3、8MB/16MB、是否 PSRAM）；按实物选择正确 profile 后重试，`s3p-*` 需要板上确有 PSRAM |
| `--monitor` 返回 `BOOT_FAIL`（退出码 3） | 没有启动横幅或疑似持续重启；确认端口、供电与波特率，必要时加 `--no-reset` 或检查启动日志 |
| `make fw-verify` 或 `sha256sum -c SHA256SUMS` 失败 | 包与清单不配套或下载/产物损坏：artifact 的 `dist/<version>/SHA256SUMS` 在 `dist/<version>/` 目录校验（覆盖完整 dist 树）；Release 的 `SHA256SUMS` 与六个 `.ehfw` 放在同一目录校验（只含六个基名）；重新下载 Release/artifact 或用同一版本重新构建，不复用校验失败的包 |
| 平台上传返回重复/冲突或错误 | 同档位同版本或同 ELF 摘要已存在（含已撤回版本仍占位）；提升固件版本重新构建上传。上传前可先 `make fw-verify` |
| 设备 OTA 失败或无法回滚 | 旧 bootloader 不具备自动回滚，用 USB 烧录 `factory` 产物整片重烧；平台 OTA 不升级 bootloader/分区表，BLE 本地升级仅适用于带 `hw_profile` 的新固件与 BLE 档位 |

## 9. 相关文档

- [发布目录规则](../发布/README.md)
- [ESP32固件架构](../设计/ESP32固件架构.md)
- [固件OTA](../设计/固件OTA.md)
- [节点](../设计/节点.md)
