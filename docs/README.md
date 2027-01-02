# EHomeSystem 文档中心

> **版本**: v3.4（v3.3 已交付 + v3.4 已落地：时序化 5/5 / 告警引擎 3/4 / Redis 退役 4/4）
> **更新**: 2027-01-01（蓝牙配网评审问题修复：删除后重新添加闭环、配网中断/会话释放、WiFi 重连定时器、错误映射与前端共享化；删除节点同步恢复出厂、配网失败重试修复、蓝牙配网流程修正与添加节点交互同步；S3 无 PSRAM 蓝牙与组件内存优化已提交 `96de47d2..e35a3e39`；R4.1–R4.4 组件与内存优化已提交 `0f88bbb8..767a5dec`）
> **规范**: [规范/文档规范.md](规范/文档规范.md) — 所有文档的命名/目录/状态强制约束
> **术语基准**: [设计/术语表.md](设计/术语表.md)

---

## 目录结构

| 目录 | 用途 | 权威级别 |
|------|------|---------|
| [规范/](规范/) | 文档治理规范 + 前端开发规范 | ★ 强制 |
| [设计/](设计/) | 权威设计（模块三合一文档 + 跨模块方案） | ★ 权威 |
| [协议/](协议/) | 二进制帧协议及厂商协议与门禁 | ★ 权威 |
| [实现/](实现/) | 代码地图 + 技术栈构建索引（模块实现已并入设计） | 参考 |
| [操作/](操作/) | 运维操作指南（刷机/认证运维） | 操作 |
| [测试/](测试/) | 性能压测与容量验证记录 | 历史 |
| [验证/](验证/) | 实机验证留档 | 历史 |
| [评审/](评审/) | 评审报告（设计/架构/UI 审计） | 历史 |
| [发布/](发布/) | 版本发布报告 | 历史 |
| [分析/](分析/) | 分析报告、功能基线与技术债台账 | 参考 |
| [计划/](计划/) | 跨模块设计与实施方案（可排期：WBS / 验收 / 回滚 / 风险） | 待实施 |
| [analysis/](analysis/) | 专项全景分析（按需求单独立目录；入口见下方变更清单） | 参考 |
| [archive/](archive/) | 历史归档（已取代/已实施，不再更新） | 已过时 |

## 变更清单

### 2027-01-02（**Techfine 只读协议补全与工作模式安全修复** —— 已实现，已提交 `7f7979fd`）

- **文档**：[分析/EHome-Techfine-只读协议补全与安全修复-2027-01-02.md](分析/EHome-Techfine-只读协议补全与安全修复-2027-01-02.md)；[分析/动作门禁台账.md](分析/动作门禁台账.md) 增补 §2.1.2（29 条只读动作）与 `set_work_mode` 冻结行。
- **实现**：H 系列末尾追加 `read_protocol_type`（QPRTL）、`read_power_info`（HIMSG2）、`read_eeprom2`（HEEP2）、`read_bms2`（HBMS2）；新增 14 条 PI30 只读命令（CRC16/XMODEM 收发校验）；HOP/HGRID/HBAT/HGEN/HSTS/HEEP1 字段补全；QPRTL 机型识别（A/B/C/D/F）；`set_work_mode` 因缺按设备机型上下文显式 gated，HEEP1 工作模式/充电优先只输出原始码。
- **前端**：`frontend-shared` 增加 161 个 Techfine 传感器中文标签/单位；逆变器页新增「扩展读数」卡（HEEP2/BMS2/PI30/HIMSG2 等）与 HSTS 扩展状态胶囊；29 条只读动作归入「读取信息」；历史图「电网」「输出」接入 HGRID/HOP 扩展字段；补登记 `machine_type_context_required` 与 `observation_pending` 可用性指引。字符串类读数（协议/机型名、版本、设备 ID 等）受既有 latest-values 仅数值契约限制不入库，详见实施文档 §3.2。
- **验证**：后端 `go test ./internal/drivers ./internal/ingest -count=1`、定向 `deviceaction` 测试、`go build ./cmd/server ./cmd/ehomectl`、`go vet` 通过；前端 `vue-tsc --noEmit` 与 Vite 生产构建通过，定向 71 个用例通过，完整单测 3313 passed / 13 failed（均为既有无关失败，详见实施文档 §7）；仅本地测试，未向生产逆变器发送任何设置/控制/复位/写帧。新命令 `DefaultIntervalMs=0`，不自动进入现有设备轮询。

### 2027-01-01（**ESP32 组件与内存优化 R4.1–R4.4** —— 已实现并验证，已提交 `0f88bbb8..767a5dec`）

- **文档**：[计划/ESP32组件与内存优化R4方案-2027-01-01.md](计划/ESP32组件与内存优化R4方案-2027-01-01.md) 升级 v1.2（新增 §10 R4.1 实施记录、§11 R4.2–R4.4 细化设计、§12 验证补齐细化、§13 R4.2–R4.4 与完整验证结果）；[验证/ESP32组件与内存优化R4-验证记录-2027-01-01.md](验证/ESP32组件与内存优化R4-验证记录-2027-01-01.md) 升级 v1.1（追加 §8）。
- **实现**：R4.1 `scheduler` 纯策略化并入 `bus_engine` tick、`factory_reset`/`rgb_led` 合并入 `periph_worker` 管家任务、`log_stream` 工作缓冲懒分配、`ota_confirm` 仅 PENDING_VERIFY 创建；R4.2 删除 BLE OTA 独立 writer，复用静态 4 KB `ota_task`，新增 source-aware abort；R4.3 合并 `ble_mgr`/`ble_proto`/`ble_auth`/`device_provisioning` 为 `components/ble_service`（组件 46→34），BLE TX 改 3 槽固定池（约 3.14 KB 内部堆，替代每响应 malloc/free）；R4.4 合并链路组件为 `components/device_link`，删除 `transport`/`session_transport`/`ehome_tcp`/DEBUG_TCP，`msg_handler` 注入上行回调，Hello/普通上行共用 `tx_lock`/scratch 并修复 PARTIAL 续写，SNTP 归 main、`on_ready` 恢复 `crash_diag_report_pending()`；修复评审阻断项与 v1 `interval_ms=0` 兼容（归一化 10 ms）。
- **验证**：最终构建 s3p-n16 DIRAM 144,980（≤157,000）/s3-n16&s3-n8 162,180（≤176,000）/c6-n16 210,359（≤224,500）/s3-n16 BLE off 142,980，全部门禁 PASS；宿主 114/114（旧 transport/ehome_tcp 等 8 个失效 target 删除，新增 `device_link_tx_tests`）；s3p-n16 实机启动/配网/稳态 free 96,391/largest 31,744（较 R3 85,483 +10.9 KB）；OTA 共享 worker 栈余量 HTTP commit 856 B / HTTP fail 1,432 B / BLE done 2,616 B；HTTP OTA 真机 success/fail-retry/mutex 全 ok；5×100 Hz 实际事务负载 60 s（5 edge_device+10ms 命令）通过，命令池高水位 14/15、skipped≈6,000/通道、rejected=0、report_drops=0、无 panic/WDT；BLE OTA 成功 134.99 s（切 ota_1、30 s 确认、post-BLE free 95,575/min 61,528），失败脚本四组全 PASS；1 h 内存采样 3600/3600 行有效（free 99,155–99,323、largest 31,744、min_ever 61,528、无下降）；后端环境已回滚、上传固件已删、节点 9 软删、claims=0，设备恢复原 s3p-n16 固件（ELF 82666f10…、caps=3）。
- **未验证/后续**：真实无 PSRAM s3 硬件；最终 R4 的 s3-n16 代理配网/BLE OTA 因主机 WiFi AP 漫游导致网段变化（`192.168.20.114`→`10.205.12.187`，设备 `192.168.20.68`）未复跑（R4.1 s3-n16 已验证 146.79 s）；BOOT 按键物理长按/LED 视觉未人工实测；PARTIAL 续写仅宿主覆盖、弱网大帧未专项压测；`device_link` 胶水层旧 rebind 并发测试随 session_transport 删除、粘合层并发覆盖有限；largest 31,744 未达 ≥32,768 目标；`gate_selftest` 已在提交后干净工作树补跑通过。**R4.1–R4.4 代码与文档已按审核粒度提交：`0f88bbb8`（scheduler）、`396058df`（periph/管家/log_stream/ota_confirm）、`3265454d`（OTA 单 worker）、`e5d3bccf`（ble_service）、`767a5dec`（device_link）。**
- **ESP32-C6 追加验证（2027-01-01）**：c6-n8 档位（8 MB Flash，节点 `F0F5BD02F35C`）构建 DIRAM 210,359 ≤224,500 PASS；启动稳态 166,296/131,072（BLE 启动后 200,620/184,320）；ECDH 配网成功（IP 10.205.12.243，HelloAck/READY）；BLE OTA 成功（1,872,128 B，切 C6 `ota_1` 偏移 0x390000、30 s 确认、post-BLE free 137,360/min 132,468、ota_task 栈余量 3,172 B）；HTTP OTA success ok=true（ota_task 栈余量 1,256 B、30 s 确认）；60 s 采样 free 137,792–139,348、largest 120,832 恒定、drops=0；节点 18 软删/claims=0/固件行文件删除/后端回滚，设备保留 R4 最终 c6-n8 固件（caps=3 未配置；干净验证执行 erase_flash，原 2.10.0 固件/NVS/certs 已擦除未恢复）。

### 2027-01-01（**ESP32-S3 默认蓝牙与组件内存优化** —— 已实施，已提交 `96de47d2..e35a3e39`）

- **文档**：[计划/ESP32-S3无PSRAM蓝牙与组件内存优化方案-2027-01-01.md](计划/ESP32-S3无PSRAM蓝牙与组件内存优化方案-2027-01-01.md) 状态改为已实现并新增 §15 细化设计/团队分工、§16 实施记录；新增 [验证/ESP32-S3蓝牙与组件内存优化-验证记录-2027-01-01.md](验证/ESP32-S3蓝牙与组件内存优化-验证记录-2027-01-01.md)；[验证/内存与吞吐基线-2026-10-05.md](验证/内存与吞吐基线-2026-10-05.md) 更新 s3 阈值/实测与 2027-01-01 运行期数据；[操作/ESP32刷机指南.md](操作/ESP32刷机指南.md)、[操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md](操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md)、[设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md](设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md)、[计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md](计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md) 同步 s3 默认蓝牙结论；代码/配置内过期文案同步清理。
- **实现**：新增 `config/ble/esp32s3.defaults`（方案 A：NimBLE INTERNAL、controller 留 IRAM、关闭 auto suspend；早期 flash-only + auto suspend 因 BLE OTA 失败已回退），`build_firmware.sh` 支持 s3 BLE 片段、`profiles.json` s3-n8/s3-n16 `ble_default=true`、`mem_budget.json` s3 阈值 176,000；OTA 共享 4KB staging（HTTP 去掉 malloc、BLE OTA 队列复用 staging、writer 任务懒创建）、`handler_periph` 单任务收敛（去 periph_rsp）、总线核心命令池 + 单 `bus_engine`（去 5 个 cmd 任务和 app_state 每总线队列）；新增 `bus_core_pool_tests`/`bus_core_engine_tests`/`ota_staging_tests`。
- **验证**：构建 s3p-n16 DIRAM 153,652（≤157,000）/s3-n16&s3-n8 DIRAM 170,852（≤176,000）/s3-n16 BLE off 151,700，全部门禁 PASS；宿主 120/120 通过（gate_selftest skipped）；后端 deviceprofile 5/5；ESP32 实机 s3p-n16 启动/ECDH 配网/Hello/ConfigManifest/READY、稳态 free 85,483/largest 31,744、BLE OTA 成功 143.04s（切 ota_1、30s 确认、post-BLE free_heap 85,795/min_heap 51,968）、恢复出厂成功；非 PSRAM s3-n16 直刷最终构建启动/蓝牙配网/上线成功（BLE 启动后 136,896/94,208、Init done 84,560/43,008、配网期稳态 free 99,772/largest 43,008），BLE OTA 成功 145.06s（镜像 1,486,896 B、切 ota_1、30s 确认、post-BLE free_heap 78,428/min_heap 71,976）。设备已恢复原 s3p-n16 固件（ELF 82666f10…、caps=3），沙箱节点软删、claims 0。
- **未验证/后续**：真实无 PSRAM s3-n8/n16 硬件、HTTP OTA 真机、5×100Hz/SPI-I2C 满配时序未测；BLE OTA 失败脚本部分期望错误码/缺省路径需对齐（已确认拒绝/不切分区/不崩溃/在线）；scheduler 任务合并、ble_service/device_link 合并、BLE TX 固定池、log_stream 懒初始化、factory/reset+rgb 管家任务合并列为后续 R4，见 [计划/ESP32组件与内存优化R4方案-2027-01-01.md](计划/ESP32组件与内存优化R4方案-2027-01-01.md)。已提交 5 个 commit：`96de47d2`、`65f3d449`、`12450c9f`、`fa00aec6`、`e35a3e39`。

### 2027-01-01（**ESP32-S3 无 PSRAM 蓝牙与组件内存优化方案** —— 历史提案记录，已实现并提交）

- **新增文档**：[计划/ESP32-S3无PSRAM蓝牙与组件内存优化方案-2027-01-01.md](计划/ESP32-S3无PSRAM蓝牙与组件内存优化方案-2027-01-01.md)：针对无 PSRAM 的 s3-n8/s3-n16 给出蓝牙启用配置（方案 A：NimBLE INTERNAL、controller 留 IRAM、关闭 auto suspend；静态 DIRAM 170,852 B、阈值 176,000）、实测内存数据、BLE/HTTP OTA 资源共享、任务/队列/日志/外设与组件统筹、碎片治理、分阶段 WBS、验收标准与待裁决项；§13 已补首轮诊断基线；§14 已补大头组件破坏性重构设计；§15 已补本轮实施细化与团队分工；§16 已补实施与实机验证记录（含非 PSRAM BLE OTA 问题与方案 A 闭环）。已实现并提交；R4 后续见 [计划/ESP32组件与内存优化R4方案-2027-01-01.md](计划/ESP32组件与内存优化R4方案-2027-01-01.md)。

### 2027-01-01（**蓝牙配网评审问题修复** —— 已实施，未提交）

- **文档**：[设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md](设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md) 新增 §16（评审问题修复：软删重加语义、配网中断/会话释放、WiFi 重连定时器、启动窗口热生效、超时预算、op3 ACK 失败重启、错误映射、前端共享化与接口清理）；[验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md](验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md) 新增 §11；接口与部署配置未变。
- **修复**：删除节点（软删除+op3 恢复出厂）后可再次通过「添加节点」配网同一设备（配网存在性只认活跃节点，Hello 复活采用本次会话名称）；配网下发中禁止关闭弹窗并以操作代际隔离旧续体，会话仅在确认未生效时自动释放（disconnected/timeout 结果不确定不释放）；WiFi 自动重连移入 esp_timer 不再阻塞事件循环，候选校验/存储 RAM 失败 fail-closed，关联状态修复 ignore-leave；链路 init 前热生效视为 no-op（init 读取新 NVS）；探针等待 9s（总预算 41s<45s）并在任务内清零 PSK；op3 ACK 失败仍重启；回滚快照逐步校验；EnsureBLEKey 单进程互斥；factory_reset 非法值 400；复用会话保留名称；遗留 claim 接口清理；前端错误映射按 error.code 分流并补 bad_tag 等短码，NodeProvisioningDialog/useNodeProvisioning 迁至 components/node 与 composables，BluetoothManage 开弹窗前静默断开。
- **验证**：后端定向 `go test`（含 -race）全过、vet 与 CGO=0 构建通过；前端 typecheck、定向 14 文件 448 测试、全量 3396 passed / 1 skipped（仅 2 个既有无关失败）；固件宿主 116/116、s3p-n16 构建/内存门禁/包自检 PASS（artifact sha256 `e11a0506…`），`pack_firmware.py --verify` OK。**沙箱部署与真实操作复验**（`.dsbx-evidence/fix-verify/REPORT.md`）：最新后端/前端部署到 user-verify 沙箱，后端真实 API/DB/TLS1.3-PSK Hello 74/74、前端部署/静态/HTTPS 40/40、USB S3 刷入新固件并联动修复后会话接口的真机失败路径 31/31 PASS（新 ELF `82666f10…`、错误 WiFi 13.0s `wifi_connect_timeout`、不落盘/不重启/caps=3、NVS 差异 33B 仅启动计数、明文 0）；用户提供 WiFi 后完成真机成功配网闭环 28/28 PASS（11.0s 热生效不重启、Hello 上线复活软删节点并采用新名称、HMAC caps=1、在线删除 0.1s `performed` 并重启回 caps=3）。**Chrome/BlueZ 重连通知兼容修复**（验证记录 §14）：前端每次连接先 `stopNotifications` 再 `startNotifications`、监听提前到订阅前、断开优雅清理、GET_INFO 首包超时自动重连重试最多 3 次；typecheck、定向 164 测试、全量 3402 passed / 1 skipped（仅 2 个既有无关失败）与构建部署通过。未验证：Chrome 实机复验（刷新新构建后尚未触发配网）、离线已配置设备上的 WiFi 重连定时器真机行为、op3 ACK 发送失败仍重启的真机路径。

### 2027-01-01（**删除节点同步恢复出厂与配网失败重试修复** —— 已实施，未提交）

- **文档**：[设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md](设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md) 新增 §15；[验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md](验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md) 新增 §10；[设计/节点.md](设计/节点.md) 补删除节点/恢复出厂与 0x22/0x23 协议要点；[设计/节点页面-功能需求与业务逻辑-2026-11-19.md](设计/节点页面-功能需求与业务逻辑-2026-11-19.md) §3.6/§3.7/G7、[操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md](操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md) §3.3 与沙箱 RUNBOOK 同步。
- **配网重试修复**：前端 `ProvisioningSession.provision` 任意失败（含校验/设备逐环节校验/`applied=false`）都清空缓存的已选蓝牙设备，弹窗同步清空已选并提示重新点击「选择蓝牙设备」再试（保留表单输入），不再复用失效 Web Bluetooth 句柄导致 GATT 连接失败；固件 `on_wifi_state_cb` 增加 `WIFI_MGR_DISCONNECTED → LED_STATE_WIFI_NO_CREDS` 并在未配置首启补一次回调，修复失败后 LED 红/青残留。
- **删除节点恢复出厂**：固件新增 `DEVICE_OP_FACTORY_RESET_FULL = 3`（复用 6 项出厂白名单 `wifi_cfg/config/ota/link_cfg/link_psk/ble_auth`，擦除→ACK→重启；op2 保留连通性语义不变）；后端 `pkg/frame` 增加 op3 编解码，`DELETE /api/v1/nodes/:id?factory_reset=true` 在线先下发 op3 等 ACK（OK 才软删除并返回 `performed`）、离线允许删除返回 `skipped_offline`、设备拒绝/在途/未确认返回错误且不删除，旧无参数 DELETE 兼容；前端删除确认/成功/离线警告/错误映射同步（超时 20s）。
- **验证**：后端 `go test ./pkg/frame ./internal/nodemgr ./internal/api ./cmd/server` 全过、CGO=1 构建通过；固件宿主 `ctest` 116/116 PASS（排除既有 bus_dma_tests），s3p-n16 构建/包自检 PASS（app `929cb1ba…`、ehfw `bc3fee04…`）；前端 `pnpm typecheck`、定向 645 测试、全量 3375 passed / 1 skipped（仅既有 2 个无关失败）、`pnpm build` 通过；沙箱 API/静态 35/35 PASS（离线删除 `skipped_offline`、旧 DELETE 兼容、旧 device-claims 404、构建无“手动注册”）；新固件已刷 USB S3（ELF `457820af…`，未配置 `caps=3`），后端已替换并重启就绪，DB/PSK 清零。未验证：真实浏览器“失败→重选设备→重试成功”交互与在线删除恢复出厂真机闭环（本机无 WiFi AP；由后端/固件单测覆盖分支），需用户实机复验。后续实机删除暴露 504：固件 ACK 后立即复位导致 0x23 未发出、后端未按离线状态降级；已修正（固件复位前等待 1000ms；后端离线状态直接删除 `skipped_offline`、未确认后重查离线也降级）并重建刷机（app `3a5a4e49…`、ELF `44093115…`），后端新增 2 个回归测试、沙箱 API/静态 35/35。未提交。

### 2027-01-01（**节点页“添加节点”弹窗与认领概念移除** —— 已实施，未提交）

- **文档**：[设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md](设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md) 新增 §14（添加节点交互、设备接入页/待配网管理移除、内部短时添加会话）；[验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md](验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md) 新增 §9；[操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md](操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md)、[操作/ESP32刷机指南.md](操作/ESP32刷机指南.md)、[操作/部署-容器与非容器-2026-12-31.md](操作/部署-容器与非容器-2026-12-31.md)、[设计/数据库表清单与数据字典.md](设计/数据库表清单与数据字典.md)、[设计/节点.md](设计/节点.md) 与沙箱 RUNBOOK 同步。
- **实现**：节点列表页主按钮改为「添加节点」，点击打开弹窗（不再有“设备接入”页/菜单/路由与待配网列表、角标、取消操作）；弹窗打开即调用 `GET /api/v1/device-provisioning/defaults` 预填当前 `device.public_host/public_port` 作为服务器地址/端口，可修改。添加成功等待 Hello 节点出现并刷新列表；失败显示步骤与错误短码、保留输入与 WiFi 密码可直接重试。后端新增 `GET /api/v1/device-provisioning/lookup`、`POST /api/v1/device-provisioning/sessions`、`DELETE /api/v1/device-provisioning/sessions/:id`，移除全部对外 `/api/v1/device-claims*` 路由；`device_claims` 表仅作短时内部添加会话（Hello 消费名称、失败自动释放、TTL 清理）；已有节点改从蓝牙本地管理页「重新配网」打开同一弹窗（`/nodes/:id/provisioning-bundle`）。随后按需求移除节点页“手动注册”入口/弹窗、`useNodeList` 手动提交逻辑与前端 `nodeApi.create`（节点仅通过「添加节点」蓝牙配网后由 Hello 创建；后端 `POST /api/v1/nodes` 保留为兼容/仿真用途，无产品入口）。
- **验证**：后端 `go test` 相关包全过；前端 typecheck/build 通过，全量 3362 passed / 1 skipped（仅 2 个既有无关失败；并行负载下 3 个 bleClient 超时用例 flake，单文件复跑 43/43 通过；移除手动注册后定向 NodeList 等 39/39 通过，构建 chunk 无“手动注册”/`node-manual-add`）；沙箱 API 34/34、前端构建静态 27/27（70 个 chunk 扫描无旧文案/旧路由/device-claims；白名单保留）、真机新会话失败路径 38/38（错误 WiFi 返回 `wifi_connect_timeout`、不重启、caps=3、NVS 差异 33B 仅启动计数、候选明文 0、无 Node 创建）；最终清理 PSK/BLE key/DB 为空、后端重启就绪、设备未配置 `caps=3`。用户实机 UI 复验（09:52–09:57）：两次尝试失败自动释放会话（无取消认领界面），第三次成功添加 → 设备 Hello → Node 上线 → 随后用户删除节点（证据 `evidence/user-ui-success-20270101.json`）；10:03 已重置为干净未配置 `caps=3`。未验证：真机 409 与 `wifi_auth_failed`/`wifi_no_ip`/`server_*`。未提交。

### 2027-01-01（**设备凭据加密存储与仅蓝牙一键配网（流程修正）** —— 已实施，未提交）

- **文档**：新增 [设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md](设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md)（§13 流程修正：逐环节校验、失败不落盘、热生效不重启）与 [验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md](验证/设备凭据加密存储与蓝牙配网-验证记录-2026-12-31.md)（§8 流程修正真机验证）；[操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md](操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md)、[操作/ESP32刷机指南.md](操作/ESP32刷机指南.md)、[操作/部署-容器与非容器-2026-12-31.md](操作/部署-容器与非容器-2026-12-31.md)、[设计/数据库表清单与数据字典.md](设计/数据库表清单与数据字典.md) 同步。
- **实现**：首次配网复用单条 `0x16` 加密帧，设备按“参数格式→候选 WiFi（关联并等待 IP，上限 20s）→服务器 host/port + TLS 1.3 PSK 握手探针（8s，不发 Hello、不建 Node）→全部通过才写加密 NVS 并热生效”顺序校验；失败不写配置 NVS、不重启、保持原配置/原 WiFi/旧链路且保留 BLE 连接可重试（未配置仍 `caps=3`，已配置仍 `caps=1`），成功 `applied=1,reboot_required=0` 不重启；错误短码 `wifi_auth_failed`/`wifi_connect_timeout`/`wifi_no_ip`/`server_unreachable`/`server_tls_failed`/`apply_failed`/`invalid_param`；已配置设备同一 GATT 连接升级 HMAC 后重配；前端步骤条/错误映射、失败保留输入与 WiFi 密码、成功不显示重启。候选 WiFi 校验切 `WIFI_STORAGE_RAM`，避免 ESP-IDF 默认 FLASH 存储把候选写入 `nvs.net80211`。
- **验证**：固件宿主 116/116、s3p-n16 构建/内存门禁/包自检 PASS；前端 typecheck/build 与全量 3390 passed（2 个既有无关失败）；真机 USB S3（30EDA0A9A808）未配置/已配置失败路径均通过（唯一严格 NVS 字节相等检查因 `boot_guard` 每启动写计数不适用，实际差异 66/64B 单页、候选明文 0、旧 key/旧链路保持、不重启、可重试）；TLS-PSK 探针主机侧 18/18。未验证：真机 `wifi_auth_failed`/`wifi_no_ip`/`server_unreachable`/`server_tls_failed` 及成功热生效+Hello（无 WiFi AP/设备到 100.64.0.9 不可达）。未提交。

### 2026-12-31（**鉴权增强与公网安全方案** —— 已实施，待验收）

- **实施能力**：服务端会话 `auth_sessions` + JWT `sid`（standard 24h / keep_login 30d 绝对 / trusted 永不过期 + 400d Cookie 自动续签）；HttpOnly Cookie（`ehome_session`，Secure 基于可信代理判定）+ Bearer 兼容 + CSRF；`logout` 仅当前 / `logout-all` / 改密全量撤销；登录设备列表与单设备撤销；TOTP 2FA（RFC 6238、防重放）+ 10 个一次性恢复码（仅 HMAC 哈希）+ 挑战/限流 + HKDF/AES-256-GCM 密钥派生（`EHOME_JWT_SECRET` 轮换需 `ehomectl auth reset-2fa`）；密码策略 12–72 字节且≠用户名；公网加固（`EHOME_TRUSTED_PROXIES`、`EHOME_METRICS_TOKEN`、安全头/CSP/HSTS、CSRF、1 MiB body 上限、HTTP Server 超时、非开发模式 CORS 禁 `*`）；审计扩展；前端 Cookie 会话、2FA 登录与账户安全页；WS 去 query token、会话复核与断连。
- **文档同步**：[计划/鉴权增强与公网安全方案-2026-12-31.md](计划/鉴权增强与公网安全方案-2026-12-31.md) 状态改为「已实施（待验收）」并追加 §12 实施记录与差异；[设计/认证授权.md](设计/认证授权.md) 升级 v3.5（数据模型/流程/端点/错误码/限流/审计/WS/CSRF/密码策略/验收）；[操作/认证与账户运维指南.md](操作/认证与账户运维指南.md) 升级 v2.0（2FA/恢复码/reset-2fa/会话/JWT 轮换/排障/两种部署命令）；新增 [操作/部署-容器与非容器-2026-12-31.md](操作/部署-容器与非容器-2026-12-31.md)（容器 compose 与非容器二进制/systemd/nginx 双部署、HTTPS 反代头/HSTS、可信代理对照、8443 PSK/mTLS 禁 tls、证书与恢复手段一致）；[操作/部署3.0到生产服务器-2026-10-18.md](操作/部署3.0到生产服务器-2026-10-18.md) 追加 2026-12-31 安全基线更新；[设计/系统监控.md](设计/系统监控.md)、[操作/环境变量收敛-2026-11-14.md](操作/环境变量收敛-2026-11-14.md)、[设计/数据库表清单与数据字典.md](设计/数据库表清单与数据字典.md)、[操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md](操作/设备链路TLS-PSK认证-运维说明-2026-12-27.md) 同步；部署资产：`.env.example`、`docker-compose.yml`、`docker-compose.example.yml`、`deploy/prod/docker-compose.30.yml`（Web 端口绑定 127.0.0.1、新增两变量）、`deploy/monitoring/prometheus.yml` + `README.md`（Bearer `credentials_file` 可选挂载）、`deploy/blackbox/probes/04-health.sh`（按 `EHOME_METRICS_TOKEN` 分支：无令牌 401 对照 + 带 Bearer 200）；`Dockerfile` 未改非 root（列为部署建议，条件/步骤见部署指南 §11）。
- **部署变更**：Web 端口仅绑定 `127.0.0.1`（根/镜像 compose `${HOME_PORT:-18090}`、生产 compose `${EHOME_HTTP_PORT:-18090}`）；公网仅暴露 nginx 443；容器经 docker bridge 网关/子网配置可信代理、非容器配 `127.0.0.1,::1`；设备 8443 保持可配置并须防火墙限源且 `auth_mode` 仅 psk/mtls；`.env.example` 更新 JWT/Origin/初始管理员/新增变量注释。
- **验收**：后端 `go vet` + 全量 Go 测试（含新增 49 个测试函数）、PostgreSQL 模式 auth/websocket 测试、SIM-AUTH 仿真（8 场景）、前端 `pnpm typecheck`/`pnpm build`/vitest（253 文件 3240 passed；2 个既有无关失败）通过；**沙箱部署验证通过**：[验证/鉴权增强-沙箱部署验证-2026-12-31.md](验证/鉴权增强-沙箱部署验证-2026-12-31.md)（容器部署 90/90、非容器部署 44/44：保持登录/2FA/恢复码/可信设备/CSRF/安全头/可信代理/metrics/WS/重启持久化/审计落库；同时修复 `.dockerignore` 未排除本机缓存导致 build 上下文 >8GB 的问题）。未执行：真实浏览器 E2E、正常网络下的完整 Dockerfile 多阶段构建、生产公网演练；已知差异与未纳入项见方案 §12.3/§12.4。

### 2026-12-22（**ESP32 固件编译与 CI/CD 产出规范 + 三端版本管理** —— 已实现）

- **文档**：[操作/ESP32刷机指南.md](操作/ESP32刷机指南.md) 重写为当前操作指南，覆盖 ESP-IDF v6.1.1、六档位与 ccache 默认、固件版本与 `fw-v*` tag、GitHub Actions 构建/Release、平台上传、USB 烧录与身份块校验、现场验证与常见故障；[发布/README.md](发布/README.md) 补充三端版本源与 tag 规则、平台 `vX.Y.Z` 与固件 `fw-vX.Y.Z` 发布步骤、回滚与排障。原计划稿已并入上述文档并删除。
- **最终能力**：`build_firmware.sh` 默认导出 `IDF_CCACHE_ENABLE=1`（显式 `0` 可关，ccache 缺失时警告并本次回退）；新增 `.github/workflows/firmware-release.yml`：`fw-vX.Y.Z` tag 构建六档位并创建 GitHub Release（附件六个 `.ehfw` 与只含六个 `.ehfw` 基名的 `SHA256SUMS`，同名 Release 已存在则拒绝覆盖；artifact 的 `dist/<version>/SHA256SUMS` 仍覆盖完整 dist 树），`workflow_dispatch` 仅试构建并上传 artifact（含 `dist/<version>/` 与 `factory/<version>/<profile>/`，factory 含 `flash_args`、`bootloader/bootloader.bin`、`partition_table/partition-table.bin`、`ota_data_initial.bin`、`ehome_collector.bin`、`sdkconfig`），构建固定 ESP-IDF v6.1.1、启用 ccache、强制校验仓库变量 `EHOME_DEVICE_LINK_HOST/PORT`（host 仅接受 IPv4 或域名、≤63 字节、无端口/IPv6/内部空白、仅裁剪首尾空白，拒绝 `0.0.0.0`/`127.0.0.0/8`/`localhost`/TEST-NET-1/2/3；端口默认 8443、范围 1–65535），tag 构建要求与根 `VERSION` 一致（版本号各段无前导零），不自动上传 EHome 后端；`flash_firmware.py` 从 `profiles.json` 读取六档位并在烧录前（含 `--dry-run`）复用 `gate_bin` 校验最终 `.bin` 身份块，新增 `test_flash_firmware.py`；`docker-publish.yml` 校验 `vX.Y.Z` tag 与 `deploy/release.json` 的 `version` 一致，注入 `GIT_COMMIT` 与该 commit UTC 时间的 `BUILD_TIME`，镜像 tag 同时产出 `vX.Y.Z`、`X.Y.Z`、`X.Y`、`X` 与 `sha-xxxxxxx`；根 `VERSION` 校准为 `2.9.0`（已发布基线）；平台（`deploy/release.json` + `vX.Y.Z`）与固件（根 `VERSION` + `fw-vX.Y.Z`）为独立不可变版本线、tag 前缀隔离，前端版本显示取自后端 `/api/v1/system/version`、`frontend-shared/package.json` 的 `0.0.0` 不参与发布；本地构建必须自行提供真实 `EXTRA_SDKCONFIG_DEFAULTS`（占位 `192.0.2.1` 固件不可用，发布工作流强制校验 host/port）。

### 2026-12-22（**节点固件与型号管理规范** —— 已实现并验收）

- **文档**：[设计/固件OTA.md](设计/固件OTA.md) 并入硬件档位目录与兼容闸门、固件包身份块与上传/唯一性校验、HTTP/BLE 统一流式校验、升级成功判定（Hello 对账、`OtaProg status=2` 非终态、任务快照）、BLE 接口与错误码 12–18、前端术语与交互；[设计/节点.md](设计/节点.md) 并入 `hw_profile/hw_source/hw_reported_at/fw_elf_sha256`、Hello 字段 10–13 上报与人工设置/迁移、节点筛选与页面术语；[设计/ESP32固件架构.md](设计/ESP32固件架构.md) 并入 `board_profile`、`fw_identity`、身份块格式与构建门禁、统一流式校验与 BLE 升级字段；[协议/二进制帧协议.md](协议/二进制帧协议.md) 已更新 Hello 可选字段 10–13。原计划稿已并入上述主文档并删除。
- **最终能力**：档位目录 `GET /api/v1/device-profiles` 作为节点/固件兼容唯一来源（6 档位，10 条闸门分支机器码不变，仅版本方向可 force）；固件镜像内嵌 72 字节 `EHOMEID1` 身份块，上传按 18 步校验并拒绝缺块/坏块/冲突/目录外档位，`elf_sha256` 与 `(profile, version)` 唯一（已撤回仍占版本号）；设备通过 Hello 字段 10–13 自动上报编译档位、实际 Flash/PSRAM 与 ELF 摘要，节点 `hw_source` 区分 `reported/manual/backfill/mismatch/unknown`，`mismatch` 需现场重刷且设备与平台 OTA 均拒绝；HTTP 与 BLE 共用设备侧 `fw_validate_image()` 流式校验（`esp_ota_end` → 校验 → 中止检查 → 设置启动分区，确定性失败不重试）；BLE GET_INFO 字段 19/20、`OTA_END` 真实版本、错误码 12–18；任务成功以 Hello 对账（版本 + 非空 `elf_sha256`/`to_profile`），`OtaProg status=2` 不再置成功；前端统一「芯片平台/硬件档位/档位来源」术语，节点/固件按档位筛选，OTA 推荐项与 BLE 预检/旧固件禁用，取消仅停止平台跟踪。

### 2026-12-18（**固件任务生命周期与 UART 悬空输入修复** —— 已实现并验收）

- **文档**：[设计/配置事务确定性设计-2026-10-05.md](设计/配置事务确定性设计-2026-10-05.md) 并入静态 TCB 任务常驻生命周期、事务顺序与 `tx_prepare` 规则；[设计/固件OTA.md](设计/固件OTA.md) 并入 OTA 常驻任务/单槽邮箱/重启流程；[设计/多总线事件驱动架构.md](设计/多总线事件驱动架构.md) 并入 UART RX 内部上拉、全局登记表、所有权清理与 BOOT 保护；[验证/内存与吞吐基线-2026-10-05.md](验证/内存与吞吐基线-2026-10-05.md) 更新静态内存与 C6 运行期基线；原计划稿已并入上述主文档并删除。
- **最终能力**：scheduler/log_stream/ota 三处静态 TCB 任务改为常驻，停止以请求—确认握手收敛，配置事务不再销毁/重建任务；scheduler `stop` 即使已 parked 也清除 prepared/通道，`tx_prepare` 始终 stop，每次进入 RUNNING 重置 wake；log_stream 以 `LOG_TASK_IDLE_BIT` + `s_capture_users==0` 收敛，stop 先清 IDLE 再通知；OTA 单槽邮箱取件清槽、失败先释放命令最后清 `s_upgrading`、成功保持重启；UART RX 启用内部上拉（先关下拉再开上拉，关闭只关上拉），preinstall 不启用，首次安装/同 pin-baud 热路径/preferred 复用/reconfigure 均启用；全局 RX 上拉登记表按 staged manifest 在 apply_peripherals 前清旧非目标上拉、apply_buses 后/回滚后 reconcile、安全状态为空集合 reconcile，BOOT 保护脚（C6 GPIO9/S3 GPIO0）不关闭；新 UART RX 会关闭内部下拉；保留 DataReport/日志限流未改。
- **验收**：C6 修复后固件（2.10.0）启动/BLE/证书 epoch1 正常；32.48 min 配置事务压测 27 阶段/308 客户端事务/336 次提交/337 次 ConfigResult 全成功/27 次 BLE WIFI_SCAN/108 条 SCHEDULER tick，无 panic/WDT/assert/重启，pending_crashes 保持 4；UART1 RX=GPIO21 悬空（UART1-only 与满配）`events=0`、`event=1 size=0` 0 条、`report_drop=0`（修复前 events≈700–820/10s、每 5 s 4 条、扫描后 report_drop→70）；满配 6m35s 1 s 采样 free 基态 78,580/largest 61,440/min_ever 65,080、report_drops=0；失败回滚（LEDC 资源失败、并发 DELETE+POST 合并失败）恢复旧配置无 panic；log_stream 11 次启停全收敛；HTTP OTA 失败重试/成功任务与 BLE OTA 全流程回归通过；host tests 111/111（gate_selftest skipped）；C6 DIRAM 218,699≤224,500、S3P-n16 DIRAM 153,376≤157,000、IRAM remain 271,104≥4,096；S3P 修复后固件（2.10.0）2026-12-21 真机验收：32.28 min 配置事务压测 27 周期（14 满配 + 13 空）/322 次提交/322 次 ConfigResult 全成功/27 次 BLE WIFI_SCAN，无 panic/WDT/assert/重启，`pending_crashes` 基线 0；UART2 RX2/UART1 RX5 空闲 `events=0`/`report_drop=0`；log_stream 11 次启停收敛；BLE OTA 全流程通过；满配 7m02s 采样 free 34,823/largest 26,624/min_ever 32,064。
- **已知限制**：同通道 PUT 原地更换自定义 UART 引脚会因 preinstall 与 apply 控制器选择不一致失败并回滚/后端重发（既有缺陷，需单独立项）；同通道改 baud、删除+新建新脚通道、旧 RX 重分配通过；C6 GPIO21 直流电平/波形未实测（无仪器）；无 loopback 线/外设，未做正常 TX/RX 回环；S3P 未做 UART 环回；log_stream publish 阻塞超时未强制注入；HTTP OTA 成功路径的 30 s 本地确认日志因采集空窗未捕获，已用重启后从 `ota_0` 启动且无 `PENDING_VERIFY` 复核。

### 2026-12-17（**节点存储可靠性与蓝牙本地管理** —— 已实现）

- **文档**：[计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md](计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md)（v1.2，已实现，含连接可靠性优化与 BLE OTA 本地固件升级的设计、实现与验证）；[设计/证书轮换方案-2026-10-18.md](设计/证书轮换方案-2026-10-18.md) 对齐 0x24/0x25 实现与 `certs` 分区双槽；[验证/内存与吞吐基线-2026-10-05.md](验证/内存与吞吐基线-2026-10-05.md) 更新 BLE 集成、连接可靠性优化与 BLE OTA 后的门禁基线和 S3P 真机数据。
- **最终能力**：固件 NVS 启动不再自动整片擦除（统计/告警），OTA replay 单 blob、写失败不阻塞、拒绝回执、内存门禁拒绝撤销身份；证书改为独立 `certs` 分区 A/B 双槽（旧 NVS `eh_tls` 兼容），mTLS `CERT_PUSH`/`ACK` 与 BLE 本地证书上传共用 `cert_store` 与事务锁；BLE 本地管理（NimBLE 单连接、HMAC 双向握手、WiFi 配网、服务器 host/port 读写、证书上传、重启/恢复出厂）；连接可靠性优化（固件 `ble_worker` 队列/任务、GATT 回调只入队、响应经 TX 队列与 NimBLE host 事件在写响应后按 MTU 分片 Notify、ENOMEM/EBUSY callout 重试、generation 隔离、100~150 ms 快速广播、GATT client 发起 MTU 256 交换；前端连接重试状态机复用已选设备、最多 3 次尝试、500/1000 ms 退避、AUTH 单次超时 5 s、诊断事件）；BLE OTA 本地固件升级（协议 0x40~0x43、BULK `4B offset + data`、4 KB 窗口流控、`ota_local` 与 HTTP OTA 双向互斥、`ble_ota` 8 KB 内部 RAM 环形队列 + 4 KB 栈写入任务、15 s 无数据超时、仅已鉴权连接、断连/中止/失败不切换启动分区、前端 `.bin` 升级页与取消/重启提示）；后端 certmgr（库存/推送/ACK/双 CA/私钥可选 AES-GCM 加密/BLE 密钥懒生成/证书 API）与 Web Bluetooth 管理页。
- **真机验证**：ESP32-S3 n16r8（s3p-n16）完整 e2e 通过（CERT_PUSH、SET_LINK_CFG 双向切换后 StatusReport 持续、BLE 全流程、REBOOT/FACTORY_RESET、OTA 同版本 force、host tests 111/111）；最终回归固件覆盖 EC 叶证书在线签发与推送、同 epoch 幂等/材料不一致拒绝、显式 epoch、RSA 载荷 422、EC 叶 + 双 RSA CA 通过、BLE 回归，后端 `go test ./...` 全绿；连接可靠性优化新固件干净烧录启动在线，20/20 连接+握手成功、connect+handshake P95 5125 ms / max 6024 ms，MTU 交换 43/43 到 256，单次 WiFi 扫描 3.4 s、连续 6 次约 21 s 期间并发 GATT 读 35/35 成功且连接不断，CERT_PUSH（EC、epoch13）ACK/激活/在线、SET_LINK_CFG 双向重连后 StatusReport 持续；BLE OTA 真机成功路径（镜像 1,451,344 B，BULK 传输 76.047 s 约 18.64 KB/s，5,829 包/342 次 OTA_STATUS，总耗时 122.39 s，`OTA_END` 后切换 `ota_1`、bootloader 加载 `ota_1`、30 s 本地确认 PASSED、无断连/崩溃）与失败/安全场景 4/4 通过（未鉴权拒绝、`OTA_ABORT`/忙门控、传输中断开保留旧固件、错误 SHA/非法镜像/偏移/`confirm=0` 拒绝且启动分区不切换）；运行期 heap：BLE OTA 前稳态 free≈52.7 KB / largest 31.7 KB，BLE OTA 最终固件稳态 free≈37.4 KB / largest≈27.6 KB（37,363/27,648）；前端 BLE 相关 13 files / 213 tests、typecheck、build 通过，全量 3034 passed / 1 skipped / 2 既有无关失败；C6-n8 仅静态构建（DIRAM 218,635 ≤ 224,500，S3P-n16 153,328 ≤ 157,000），运行期未验证（C6 运行期已于 2026-12-18 修复后固件验证，见上）。
- **已知限制/后续**：Chrome 真机手测待用户（含已记录的第二次连接 AUTH_HELLO 超时问题，见主方案 §12 第 15 项；自动验证使用本机 BlueZ+bleak，未自动完成 Chrome 设备选择）；C6 运行期 BLE/内存/OTA 未真机验证（C6 运行期已于 2026-12-18 修复后固件验证，见上）；BLE OTA 首期仅接收裸 `.bin`、不解包 `.ehfw`、无断点续传、不升级 bootloader/分区表、不写后端审计；S3P 运行期因 OTA 队列/任务预分配 free≈37.4 KB / largest≈27.6 KB，低于 48 KB 旧目标但满足现有门禁，可后续评估懒分配优化；吞吐为 bleak/BlueZ 实测（Chrome 侧未测）；非法镜像 magic 可能在写入阶段报 `FLASH_ERROR`；真机 NVS 满/写失败仅 host tests 覆盖；iOS Safari 不支持 Web Bluetooth，原生 App/SoftAP 兜底后续；Notify 重试/队列满异常分支未做故障注入；WIFI_SCAN 与周期配置同步重叠时的 120 s sync 看门狗为观察项（非 BLE 连接故障，不计入本次范围）；BLE 链路无 SMP/链路加密，仅应用层 HMAC 握手；BLE 本地换证需用显式 epoch Issue/Import 收敛后端库存；CERT_PUSH 单帧 4096 B（双 RSA CA 场景需 EC 叶证书）；会话重建约 2~4 s StatusReport 空窗；NVS 清理不再自动擦 `ota`/`crashdiag`；前端全量测试有 2 个与本次无关的既有失败。

### 2026-12-16（**BMS 与逆变器统一设备页设计** —— 已实施）

- **新增文档**：[设计/逆变器参数与开关控制-2026-12-16.md](设计/逆变器参数与开关控制-2026-12-16.md)：清点 GB3024 V05 未接入的参数设置、PE/PD 开关与控制指令；以现有 BMS 详情页为基础统一设备页框架（页头 + 运行总览 / 参数设置页签），保留 BMS 全部现有功能，将 BMS 参数与标定迁入统一参数设置页；给出共享组件、读取/草稿/确认/写后回读流程、前后端目录结构、设置元数据与动作/编译器/校验器接口设计、分阶段实施与 9 项待审核决策。
- **可交互设计稿**：[逆变器页](../designs/inverter-settings-2026-12-16/index.html) 与 [BMS 页](../designs/inverter-settings-2026-12-16/bms.html)：同风格、共用样式，页头可切换设备类型；BMS 页覆盖指标、预测、MOS 直控、保护、电芯电压、温度、趋势、轮询、受控操作与操作历史，并新增参数设置页签。
- **关键约束**：写入所需的 CRC-16/XMODEM 线上编码、ACK/NAK 帧格式与 HEEP1 全字段布局已按协议文本实现并在模拟器沙箱验证；真机抓包黄金向量仍待补齐。k/y/z 三个无回读开关暂不开放；BMS MOS 直控保留在运行总览。

### 2026-12-03（**BMS 电量预测** —— 「还能用多久 / 还要充多久」）

- **新增文档**：[设计/电量预测.md](设计/电量预测.md)：数据源（rollup 分钟桶，current 取均值 / remaining_capacity 取末值）、算法（放电 180 分钟中位数 / 充电 15 分钟均值 / 工况切换回退 24 小时）、七道护栏、置信度与不确定度模型、API 契约、前端渲染口径、回放验证与已知限制。
- **新增端点**：`GET /api/v1/edge-devices/:id/energy-forecast`（只读，JWT）；不可预测时返回 `available=false + reason`，不拿 0 顶替。
- **前端**：BMS 详情页指标卡下方新增预测卡（60 s 轮询、离线停表、四态 + 「已达目标」独立分支、按可信度做取整降级）。
- **验证**：算法回放（24.8 天生产数据）、SQLite 端点集成测试、卡片/轮询/格式化单测，以及 Docker 沙箱内构建 + Playwright 截图视觉验证（[证据](验证/证据/电量预测-2026-12-03/README.md)：5 状态 × 2 视口共 10 张，期间发现并修复"卡片缺基座样式"）。

### 2026-11-20（**节点页七类外设/总线真机功能验证**）

- **新增文档**：[验证/节点页七类外设功能验证-2026-11-20.md](验证/节点页七类外设功能验证-2026-11-20.md)：GPIO/PWM/ADC/UART/I2C/SPI/DMA 逐项给出配置、控制、设备回执、数据面与 UI 证据。
- **结论**：GPIO PASS；PWM 控制 PASS（READ 返回 error_code=5）；UART TX PASS（无回环）；I2C 通道 PASS、扫描仍是后端桩；DMA 控制面 PASS（设备 ResourceReport 不回显 bound_to）；ADC/SPI 设备拒绝 ConfigManifest，标记 FAIL。
- **本轮修复**：PWM 状态未知时仍可启动；DMA GET 合并 enabled/bound_to 配置意图；GPIO/PWM 命令响应统一 envelope。
- **证据**：`验证/证据/节点页七类功能-2026-11-20/`（总线、PWM、GPIO+终端、DMA 实拍）。
- **失败项修复与复验**：[验证/节点页失败项修复-2026-11-20.md](验证/节点页失败项修复-2026-11-20.md)：ADC/SPI 配置、I2C 真实扫描、PWM READ、事务日志、UI 配置失败文案已修复；UART RX、DMA 数据面、ADC 实时读取仍受硬件/产品入口限制，报告逐项标注。
- **PWM 拖动异常修复**：[验证/PWM多次拖动异常修复-2026-11-20.md](验证/PWM多次拖动异常修复-2026-11-20.md)：根因是运行时 duty/freq 写入持久配置，触发整份 ConfigManifest 重建并停止 PWM；改为只下发运行态命令；连续拖动 12 次全部成功。
- **DMA 数据面 + ADC 实时读数**：[验证/DMA数据面与ADC实时读数-2026-11-20.md](验证/DMA数据面与ADC实时读数-2026-11-20.md)：ADC 真实 raw 读取 API/UI 已接通；DMA 原始 ResourceReport 回显 `state=1/bound_to=uart/UART0`；新增 GDMA 2KB 内存自检，10/10 通过。报告明确区分 CH1→UART0 逻辑预留与真实 GDMA 数据面，未把 UART 中断路径冒充 DMA。

### 2026-11-19（**节点页面内容页签交互重设计** —— 可交互设计稿）

- **新增文档**：[设计/节点页面-交互重设计-2026-11-19.md](设计/节点页面-交互重设计-2026-11-19.md)：按「建通道 / 改通道 / 配 DMA / 现场接线 / 排障」五条真实路径复盘，重设计总线、外设、DMA 三个重点页签，并顺带优化设备/升级/日志/终端。
- **可交互原型**：[designs/node-page-redesign-2026-11-19/index.html](designs/node-page-redesign-2026-11-19/index.html)：8 个页签、桌面与移动两档、含 15 张实拍、10 秒交互录屏（`shots/demo.gif`）与改造前对照图。
- **核心改动**：总线页改为「资源主从工作台」，通道进入资源详情、GPIO/PWM 移出总线页；DMA 从只读卡片改为可筛选/可解绑/可跳转的分配清单；外设按 GPIO/PWM 分域、读写与启停在行内完成；日志拆实时/历史；终端改为「通道列表 + 终端 + 发送区」。
- **细节打磨**：页签统一 500 字重 + 下划线展开，切换零宽度漂移；重绘 8 个页签与 4 个页头动作图标；字号收敛为 11/12/13/14/16/22 六级；补页签/抽屉/表格/终端过渡；按裁决移除「批量改波特率」入口（仅保留单条通道配置内修改）。
- **未实施**：设计稿阶段，不改后端接口与生产页面；分阶段落地建议见文档 §7。

### 2026-11-19（**节点页面功能需求与业务逻辑** —— 页面级 PRD）

- **新增文档**：[设计/节点页面-功能需求与业务逻辑-2026-11-19.md](设计/节点页面-功能需求与业务逻辑-2026-11-19.md)：把 `/node` 列表页与 `/node/:id` 详情页（8 个页签）的真实行为抽成与代码无关的需求基线。
- **内容**：183 条编号需求（`ND-L/ND-DH/ND-DS/ND-DT/ND-DB/ND-DU/ND-DP/ND-DM/ND-DE/ND-DO/ND-DG/ND-DC/ND-DX`）＋ 17 条业务规则（`BR-01..17`）＋ 32 条验收场景（`AC-01..32`）＋ 字段口径矩阵、状态词典、权限与非功能约束。
- **口径校正**：旧总览 FR-B1「离线检测 90s」→ 现网 3 秒阈值/1 秒探测（页面最坏约 5 秒）；FR-B5 的 7 个页签 → 实际 8 个（新增「外设控制」）；旧归档页面描述中的「保存配置」「占位跳转」「本地筛选」均已过时。
- **现状缺口**：单列 15 项（`G1..G15`），供产品裁决——通道状态无写入方导致健康卡恒正常、列表延迟列无数据源、I2C 地址扫描仍为占位实现、配置同步无实时推送、删除节点不级联、通道名称不持久化等。
- **不写什么**：不含代码/接口/字段/组件名，仅定义页面必须呈现的事实、判定规则与交互约束（实现见节点/通道/边缘设备/固件 OTA 等模块文档）。

### 2026-11-19（**固件上传改单文件包 + 构建打包规范** —— 已实现）

- **新增文档**：[计划/固件单文件包与构建打包规范-2026-11-19.md](计划/固件单文件包与构建打包规范-2026-11-19.md)：把「构建期才知道的事实」从操作者记忆挪进固件包本身。
- **问题**：上传被割裂为 `.bin` + 同名 `.meta.json` 两个文件（`FirmwareUploadDialog.vue:20`）。根因是原方案判断 1（PSRAM 不能从镜像头导出）被实现成「第二个上传文件」而不是「产物的一部分」，由此长出三层兜底找 sidecar、`meta-gen` 补录命令、前端复刻服务端规则等 5 处补丁；构建侧同样不成形（`PROJECT_VER` 手写常量、无打包步骤、无 CI）。
- **方案（v2.0，评审后）**：自定义 `.ehfw` 容器（ZIP + `fw-manifest.json` + 裸 app image），包内**恰好 2 条目**；清单只保留镜像无法自证的 `psram` + `profile` 两项，其余由服务端从镜像现读；6 条不变量、6 个新错误码；**硬切换**，不留双路径。独立评审判「有条件可落地」，5 条 must-fix 全部吸收、9 项过度设计删除（详见方案 §14 评审闭环），−2.0/+0.6 人日。
- **构建规范**：版本单一真源（`FW_VERSION` > git tag > `VERSION` 文件）；`make fw-package` 产出 `dist/<version>/<profile>/*.ehfw` + `SHA256SUMS`；`emit_meta.py` 拆为 `fwimage.py` + `pack_firmware.py`；包格式用 `protocol/firmware-package/vectors/` 由 Go/Python 双向消费防漂移。
- **工作量**：5.7 人日（评审前 6.9，评审删减后）；AC-P1~P11 + §9.4 上线检查单。
- **待裁决**：5 项（扩展名 `.ehfw` vs `.xpk`、是否归档原始容器、CI 是否本期、stable 是否要求 clean 构建、`FW_META_*` 是否直接删）。
- **实现与验收**：[验证/固件单文件包-集成验证-2026-11-19.md](验证/固件单文件包-集成验证-2026-11-19.md)：4 条并行支线（构建/服务端/前端/仿真）完成；后端 51 包全绿、21 条打包器用例、前端 2772 用例、**6 档位 6/6 出包且 30 行 SHA256SUMS 校验通过**、确定性三方字节一致（AC-P1~P11）。
- **真机验收**：[验证/沙箱部署与真机OTA-验证-2026-11-19.md](验证/沙箱部署与真机OTA-验证-2026-11-19.md)：一次性沙箱栈 + **ESP32-C6 真机经单文件包 `.ehfw` 从 2.8.0 升级到 2.9.0（26 秒，下载 16s / 安装 4s / Hello 自动完成）**，Playwright 全流程 36 张截图；发现 4 个可修问题（OTA 需先补录节点硬件档案、`EHOME_ADMIN_*` 死配置、`.dockerignore` 漏排致 5.7GB context、server 证书 SAN 绑定单机 IP）。

### 2026-11-19（**边缘设备列表 1Hz 实时刷新** —— 状态快照通道）

- **新增文档**：[设计/边缘设备列表-1Hz实时刷新-2026-11-19.md](设计/边缘设备列表-1Hz实时刷新-2026-11-19.md)：HTTP 快照（成员/配置）与 WS 状态快照（1Hz）分层，列表页不再只在挂载时取一次；逐帧事件流留给详情/图表，列表只吃状态快照。
- **后端**：新增 `internal/livedevices` 发布器，每秒广播 `edge_devices_live`（无 WS 客户端时不查库、不广播）；`websocket` 增加 `ClientCount` 门控；数据源为内存最新值缓存，不写库、不阻塞数据面。
- **前端**：新增 `stores/edgeDeviceLive`（唯一订阅点、1Hz 合帧、`pending` 每设备只留最后一条）；`EdgeDeviceList` 用 computed 合成 HTTP 快照与实时层，统计随状态变化；状态映射收敛到 `edgeDevice/status.ts` 单一入口。
- **顺带修复**：`scripts/check_ws_event_names.sh` 在 UTF-8 locale 下 `comm` 报“not in sorted order”的假红（固定 `LC_ALL=C`）。
- **验证**：后端 49 包全绿；typecheck 通过；前端 215 文件 / 2754 用例通过。

### 2026-11-18（**更新机制 v1.5 落地：实现 + 沙箱验证**）

- **新增文档**：[验证/固件与平台更新机制-沙箱验证-2026-11-18.md](验证/固件与平台更新机制-沙箱验证-2026-11-18.md)：A 全新部署 / B 旧库升级 / C 浏览器真实操作三轨，前后四轮复跑；D1–D6 全部关闭，两栈各连续 3 次整跑 = **6/6 次 10/10**（未 skip、未加长超时）。
- **实现范围**：M-1 票据发送时现签；M0 固件身份（镜像解析 + sidecar 必填 + 8 步启动迁移 + 死列删除 + legacy 就地补齐）；M1a 十分支闸门与 force 收敛；M1b 列表逐行兼容 / 撤回 / 删除保护；M2 buildinfo + /system/version（notes）+ X-EHome-Build + 发布对账；M3a 固件侧本地自检确认（代码与构建通过，实机未验）。
- **过程中修掉的真实缺陷**：回填行 psram 空被闸门放行（改 legacy + 补齐上传）、下发失败留幽灵 pending（503 + task_id）、未知 /api 回落 SPA 200（404 JSON）、缺失 chunk 200 HTML 导致 chunk 通道失效（404 + no-store）、5s 节流丢弃触发（尾沿补跑）。
- **门禁**：后端 48 包 / 前端 2733 用例 / 两栈 e2e 6 次 10/10；镜像 E2E 验证 build id 与 notes 注入。
- **实机验证**：ESP32-C6 8MB 上 FW-RB-01..04 四场景全 PASS（坏镜像回退 / 断网仍确认 / 安全模式不确认 / 主动 invalid），确认时刻 30.54s（断网）/ 30.71s（联网）；设备整片还原并逐字节校验。过程中修掉「确认点被 WiFi 同步连接阻塞」的产品缺陷——确认时刻原本可被网络超时推迟。
- **未完成**：M3b 现场重烧（逐台作业）、`ESP_ERR_OTA_ROLLBACK_FAILED` 分支未在硬件覆盖、CI 的 `BUILD_TIME` build-arg。

### 2026-11-18（**方案 v1.5 · A 档** —— 更新内容可见）

- **修订文档**：[计划/固件与平台更新机制-设计与实施方案-2026-11-18.md](计划/固件与平台更新机制-设计与实施方案-2026-11-18.md) 升级为 v1.5；[评审报告](评审/固件与平台更新机制-方案评审报告-2026-11-18.md) 追加 §16。
- **新增契约**：`/system/version` 增 `notes`（恒为数组，无内容为 `[]`；≤10 条 / 每条 120 字；`Cache-Control: no-store`），数据源是构建期 `go:embed` 的 `release.json`。
- **发布侧**：`deploy/release.json` 降为模板（人只写 `version`/`notes`，CI 填 `commit`/`build_time`）；对账只看 `commit`，`notes` 走 schema 校验，超限在构建期失败。
- **前端**：横幅「查看更新内容」与版本号「关于」共用 `ReleaseNotesDialog`；`notes` 为空时两处都不渲染入口。
- **工期**：M2 4.2–5.8 → **5.3–6.9 人日**（新增 T2.11–T2.13），app 侧合计 **21.7–26.1 人日**（中值约 23.9）。
- **明确不做**：前后端分开部署（B，要求 API 向后兼容，与「不写兼容代码」冲突）与平台自更新（C，单实例省不了停机，却引入 docker socket 权限与自动回滚判错风险）。

### 2026-11-18（**方案修订 v1.4** —— 对齐开发原则：可破坏性更新、启动迁移、不写兼容代码）

- **修订文档**：[计划/固件与平台更新机制-设计与实施方案-2026-11-18.md](计划/固件与平台更新机制-设计与实施方案-2026-11-18.md) 升级为 v1.4；[评审报告](评审/固件与平台更新机制-方案评审报告-2026-11-18.md) 追加 §15。
- **新增 §2.4 破坏性变更与迁移原则**：平台侧（DB / HTTP / 前端）一次性切换，不做双写双读；涉库变更只在启动迁移里适配（单事务、幂等、失败即拒绝启动）；过渡开关必须带删除条件；**边界**：在网设备的固件帧结构零变更（fail-closed 解码 + 设备无法回滚升级），属硬件约束而非技术债。
- **删掉三处兼容代码**：① 无 sidecar 的固件不再「入库但 `psram=unknown`」——上传必填 sidecar（`FW_META_REQUIRED`），存量用 `ehomectl firmware meta-gen` 补后重传，补不齐标 `identity_state='legacy'` 且不可选；② `stable`/`target_model` 死列在迁移中 DROP COLUMN；③ 删除 `gateMode` warn/enforce 双模式，改为 `ehomectl ota gate-check` 只读预检。
- **闸门 11 → 10 分支**：三条 unknown 合并为 `OTA_GATE_HARDWARE_UNKNOWN`；新增 `OTA_GATE_FIRMWARE_UNVERIFIED`；`force` 收敛到版本方向两条（硬件类一律不可 force，改为更正节点硬件档案）。
- **迁移编排 5 → 8 步**：新增「镜像为准覆盖版本」「DROP 死列」「输出 legacy/duplicate 报告」；明确单事务与不可逆（删列后不能退镜像，回滚靠 `pg_dump` + 前滚修复，新增 RK-13）。
- **新增 §2.5 预期收益**：H1–H4 口径、直接收益 7 项、工程侧负债差额 6 项（−1 分支 / −2 列 / −1 模式 / force 面 10→2）、一次性成本与回本点（拦截 1 台误刷）。
- **工期**：app 侧 20.6–25.0 人日（中值约 22.8，较 v1.3 +0.5）；待裁决 3 → 2 项（D-2 随 `gateMode` 删除）。

### 2026-11-18（**日出日落跨午夜、停机补发、预览与多副本去重**）

- **新增文档**：[分析/日出日落跨午夜与启动补发-2026-11-18.md](分析/日出日落跨午夜与启动补发-2026-11-18.md)：修复时间边界并补齐表单预览/精度/跨进程去重。
- **P0 跨午夜漏触发**：偏移把 fireAt 推过本地午夜时旧实现**一次都不触发**（实测北京日出 -600min / 日落 +300min 均 0 次）；求值器与 `next_run` 改为 D-1/D/D+1 三日候选，`sunStates` 按**事件日期**记账，缓存淘汰窗口 3 日 → 5 日。
- **P1 停机补发**：进程启动跨过事件时，10 分钟窗口内补发一次（库侧按 `event_at` 去重、查询失败 fail-safe）；超窗落新结果码 `missed_solar_event`（models / 仿真白名单 / 前端 union 三处同步）；配置晚于事件仍不补发。
- **P3 表单预览**：新增只读 `GET /automation-rules/sun-times`；规则表单显示今天日出/日落与「偏移跨午夜 → 次日 00:46 触发」；极昼/极夜不显示假时刻。
- **P2 精确唤醒**：`StartWindowTicker` 改为 `min(1min, 最近 sun fireAt)` 单 goroutine 循环，日出日落到点 ≤1 秒触发；`time_window` 仍 1 分钟。
- **P2 跨进程认领**：新增 `automation_sun_fires` 唯一键 `(rule_id,event_date,kind)`，滚动发布/多副本下同一场事件只执行一次；`time_window`/`sensor_threshold` 仍要求单副本（TOPOLOGY §7）。
- **验证**：Go 四包（automation/models/api/database）全绿 + `go vet ./...`；前端 `vue-tsc` 无错、automation 186 条用例通过；新增 15 条回归用例（Go 10 / 前端 5）。

### 2026-11-18（**方案修订 v1.1** —— 按评审 12 项 P0 重写，待定点复评）

- **修订文档**：[计划/固件与平台更新机制-设计与实施方案-2026-11-18.md](计划/固件与平台更新机制-设计与实施方案-2026-11-18.md) 升级为 v1.1：P0 12/12、P1 12/12、过度设计 16/16 全部落地，逐条对照见其附录 E。
- **三项设计级修订**：① 唯一键从 `(model_key,version,channel)` 改为 `elf_sha256`，PSRAM 改三态并存于构建 sidecar（解决 s3/s3p 同键与启动 abort）；② 回滚拆为 M3a（app 判据，可 OTA）与 M3b（bootloader 现场重烧，作业项）；③ 闸门带 `Source`/`Force`，系统回滚跳过版本方向判定。
- **其他修订**：迁移下沉 `dbschema` 并被 `database` 与 `testutil` 双调用；上传改「临时文件→校验→唯一命名」；票据签名下沉 `internal/firmwareticket`；公开版本端点注册在根路由 + 统一 envelope；删除 `0x1A`/`/ota/compat`/`firmware_changed`；`nodes` 只加两列（复用既有 `platform`/`hardware_info`）；M1 拆两期；待裁决收敛为 3 项。
- **工期**：app 侧 20.1–24.5 人日（WBS 明细之和 22.4），另加 M3b 现场作业窗口。
- **复评建议**：只需复评 §4.1/§4.2/§5/§6.3/§6.6/§8；评审报告已追加「修订确认」与「v1.2 技术更正」两节。
- **v1.2 更正**：设备回滚的 mark-valid 判据由「首条 StatusReport 成功」改为**本地自检**（依据 ESP-IDF 文档与 bootloader 源码：未确认即复位会自动回退），并补「设备自动回滚的服务端记账」。
- **v1.3 强化**：旧前端提醒刷新升级为一等需求——新增**响应头 `X-EHome-Build` 秒级检测**（活跃用户下一次 API 响应即提示）、**chunk 加载失败强提示**（不可推迟），状态机由 3 态扩为 4 态（`same/stale/blocked/dismissed`）。

### 2026-11-18（**固件与平台更新机制方案评审** —— 方向对、现稿不可开工）

- **新增文档**：[评审/固件与平台更新机制-方案评审报告-2026-11-18.md](评审/固件与平台更新机制-方案评审报告-2026-11-18.md)：三名评审员分域独立审核（固件/协议/数据、后端/契约/运维、前端/产品/经济性）+ 主评审交叉复核。三问均分：合理性 **3**、可落地 **2**、过度设计 **2**。
- **三项设计级硬伤**：① 镜像头无 PSRAM 位，`s3-n16` 与 `s3p-n16` 推导同 `model_key`（已用真实产物证明）⇒ 唯一索引必冲突、启动 abort；② `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` 编译进 bootloader，OTA 下发不了，存量机需现场重烧；③ 闸门 `NOT_AN_UPGRADE` 会掐断 AutoRollback，且迁移只挂生产路径导致测试库假绿。
- **修订要求**：12 项 P0 + 12 项 P1；过度设计裁定 16 项（删 `/ota/compat`、`0x1A`、`model` 扩宽、多处重复字段；release 清单降级；M1 拆两期）。
- **工期重估**：app 侧 18.5–22.5 人日（原 21.4），但 M3 从「编码」拆出「现场 bootloader 重烧」作业窗口。
- **处置**：方案降级为送审稿并在头部加评审横幅；先独立修复两条 100% 失败路径（M-1 票据过期 / 浏览器下载 401）；修订 v1.1 后只复评受影响的 §4.1/§5/§6.3/§8。

### 2026-11-18（**新增 `计划/` 目录 + 固件与平台更新机制设计方案**）

- **新增目录**：[计划/](计划/)：存放**尚未实施**的跨模块设计与实施方案（可排期、含 WBS / 验收判据 / 回滚剧本 / 风险登记）。与 [设计/](设计/) 的边界：`设计/` 是已定稿或已实现的权威设计，`计划/` 是待实施方案；实施完成后方案结论并入 `设计/`，本文归档。
- **新增文档**：[计划/固件与平台更新机制-设计与实施方案-2026-11-18.md](计划/固件与平台更新机制-设计与实施方案-2026-11-18.md)：把前两篇分析（可复用性 + 误刷审计）收敛为可执行方案 —— 12 条缺陷台账（DEF-1..12）、四层目标架构、固件身份解析契约、三道闸门与 8 个机器码、数据模型与迁移编排、状态机、12 条总体验收、M0–M3 的 WBS（约 21.4 人日 + 实机窗口）、上线顺序与回滚剧本、10 条风险、12 项待裁决。
- **关键设计取舍**：兼容性判定全部放服务端（因 `OtaCmd` 与 `HelloAck` 均为 fail-closed 解码，老消息不能加字段）；固件版本以镜像内为准；硬件信息先用型号字符串承载（P3 再考虑新增 0x1A 消息）；闸门模式用**代码常量**而非环境变量（遵循环境变量收敛裁决）。

### 2026-11-18（**固件型号与节点匹配审计** —— 误刷在哪些组合下会被设备端放过）

- **新增文档**：[分析/固件型号与节点匹配-误刷风险审计-2026-11-18.md](分析/固件型号与节点匹配-误刷风险审计-2026-11-18.md)：用户指出「型号不规范、固件与节点关联有问题、可能误刷」。审计结论是**结构性可达**，不是偶发操作失误。
- **型号真实语义**：设备上报的是 `CONFIG_IDF_TARGET`（`esp32c6`/`esp32s3`，PSRAM 探测成功才加 `p`），6 个构建档位只产生 3 个型号值，**Flash 容量在型号里不可见**；服务端每次 Hello 直接覆盖 `nodes.model`，全仓**零消费**；前端 `MODEL_NAMES` 只覆盖 S3/S2/C3，`collectorModel` 是死参数。
- **关联层缺失**：建任务只收 `node_id` 与 `firmware_id`；`CreateTask` 连节点都不查；`OtaCmd` 仅 6 字段、无任何硬件身份，且设备端对未知字段 fail-closed ⇒ **不能加字段**。
- **误刷后果分级**：跨芯片（C6↔S3）会被 `esp_ota_end` 的 chip_id 校验干净拒绝；**s3 与 s3p 互刷镜像头无法区分**（同 0x0009、同 flash），会刷入成功，叠加「回滚未武装」后**不可自愈** —— 这是唯一 P0 组合。
- **可立即修复的抓手**：镜像头自带身份（0x00 magic、0x03 高 4 位 flash、0x0C chip_id、0x20 起 app descriptor 含 version/project_name/elf_sha256），四份真实产物实测全部可离线解析；上传时解析即可消除「人手填版本与型号」。
- **分期**：P0 上传解析 + 唯一约束（1–2 人日）；P1 建任务闸门 + 前端置灰 + 成功判定加固；P2 固件上报硬件 profile 后开放自动升级。

### 2026-11-18（**版本与更新机制分析** —— 三条更新链路的可复用性判定，仅分析不实现）

- **新增文档**：[分析/版本与更新机制-自更新设计可复用性分析-2026-11-18.md](分析/版本与更新机制-自更新设计可复用性分析-2026-11-18.md)：以外部样例（Windows 桌面自更新）为参照，判定哪些机制可迁移到本仓库的**三条替换链路**（设备固件 / 服务端镜像 / Web 前端）。
- **核心结论**：L3「执行」层本仓库已强于样例（ack 重试 / 超时扫描 / Hello 对账 / supersede），真正缺的是 **L2「决策」层** ——「谁该升级到哪个版本」全靠人手点选，`ota.go:113` 的 `compareVersion` **全仓零调用**；L1「身份」层四处版本互不相等（`/ping` 硬编码 `2.0.0`、前端 `.env` 常量 `2.0.0`、固件 `2.8.0`、后端只有 commit）。
- **三个已定位缺口**（均给出文件行号）：① 固件下载票据 30 分钟短于任务寿命（`handler_ota.go:193` 写入 `Firmware.URL`，`ota.go:529` 原样下发）；② 前端「下载固件」拼 `?token=`，后端只认 `expires+signature`，恒 401；③ 设备回滚链路未武装（`sdkconfig.defaults:220` 关闭 bootloader 回滚 ⇒ `PENDING_VERIFY` 不出现 ⇒ `ota_confirm_valid` 不被调用、`ota_mark_invalid_rollback` 零调用点），与 [设计/固件OTA.md](设计/固件OTA.md) §1/§7 的「已验证」表述矛盾。
- **建议分期**：P0 构建身份 + 前端更新横幅（0.5–1 人日）；P1 两处凭据修复 / 平台发布清单 / 固件台账收紧；P2 回滚实机验证后才允许开启自动升级（默认关）。

### 2026-11-14（**环境变量收敛** —— 只保留部署身份，删除 28 个行为开关）

- **触发**：BMS 页「温度趋势加载失败：查询窗口 24h0m0s 超过帧表单次解码上限 1h0m0s」。数据完全正常（帧表 86,400 帧/天、rollup 1,436 桶/24h、coverage complete/1440）；根因是当天重部署时 `/srv/ehomesystem/docker-compose.yml` 被仓库模板覆盖，丢了 `EHOME_TELEMETRY_ROLLUP_READ=true` 与 `EHOME_TELEMETRY_FRAME_DECODE_MAX_WINDOW=6h`，而代码默认值分别是 **false / 1h**。
- **规则**：环境变量只回答「连哪里、用什么身份」（数据库/JWT/证书/监听地址/静态目录/对外 host/保留期/初始管理员）；行为与调参写死为代码常量。新增 env 必须登记白名单，`internal/config/env_surface_gate_test.go` 扫源码守。
- **删除 28 个**：遥测 8 个（帧表读/rollup 读/短窗分界/rollup 分界/回填+2 参数/心跳/双写队列）、设备与控制 3 个（DEVICE_ENABLED / CONTROL_V2 / RAW_DIAGNOSTICS）、字段解析层 10 个、启动与调参 6 个（维护页/看门狗/预热窗口/tick/命令 Deadline/解析分片）。
- **行为变化**：帧表读路径常开；rollup 长窗读常开（`RollupWindowCovered` 仍是唯一闸门）；短窗分界 = 常量 **6h** 且与 rollup 分界**同源**（`(1h,6h]` 死区消失）；设备监听由「证书三件套齐全」推导；命令分发恒开；raw 诊断策略收敛为代码字面量。
- **门禁**：`TestProductionEnvSurfaceIsWhitelisted`（白名单外 env 即红）、`TestTelemetryHasNoEnvSurface`（遥测零 env）、`TestFrameDecodeMaxWindowIsSixHours`（6h 与帧数上限）、`TestRollupAndFrameAreComplementary`（任意窗口恰好一个源，死区即红）。
- **文档**：[操作/环境变量收敛-2026-11-14.md](操作/环境变量收敛-2026-11-14.md)

### 2026-11-14（**创建规则四问题修复** —— 步骤状态 / 动作目录 / 风险 / MOS）

- **步骤状态**：跳过未完成步骤显示黄色 !，补齐即转绿；保存前标记全部错误步骤并跳回第一个。修掉"位置在前 = 已完成"的错误。
- **动作目录**：新增 Exposure（automation/diagnostic/configuration）、RiskReason、Presets；自动化只保留 10 个方法动作（0x0C 产测命令也归入 diagnostic），BMS 的 read_*/write_* 不再出现；风险选项显示具体风险原因。
- **可用性拆分**：Catalog 增加 Configurable / RuntimeReason；设备离线时动作仍可选、可保存，页面显示一条"设备当前离线"横幅，不再逐项重复"当前不可用"。
- **MOS 简化**：set_mos_policy 提供 4 个一键预设（充电/放电 × 开/关），选中后不再自动弹参数表单，priority 不出现在默认路径；高级入口保留。
- **验证**：前端 2567 passed | 1 skipped、typecheck 绿；后端 go test ./... 通过；Playwright 截图见 [证据-2026-11-14-规则目录修复](验证/证据-2026-11-14-规则目录修复/)，详见 [验证记录 §16](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)。
- **设计与实施记录**：[创建规则-四问题根因与解决方案](分析/创建规则-四问题根因与解决方案-2026-11-14.md)。

### 2026-11-14（**边缘设备管理页 UI 优化** + 通用 UI 优化技能）

- **技能**：新增 `ui-optimization`（`/home/sun/workspace/dsh-plugins/skills/frontend/ui-optimization/`）：
  盘点 → 双端测量 → 重设计 → 行为不变实现 → 单测/类型 → **完整流程验收**（创建到落库/清理）；
  附 EHome 规则/设备向导案例与列表页模式。
- **页面**（`EdgeDeviceList.vue`）：PC 工具栏 98→66px 单行；移动端 330→120px（搜索 + 筛选抽屉
  + 更多 + 新建），筛选收进底部抽屉；卡片操作 24/36→32/44px，移动端图标化；空态主 CTA 改为
  「创建边缘设备」；批量条桌面吸顶、移动端 fixed 底部 + 页面留白；移动端隐藏长范围说明。
- **验证**：边缘设备域 508 passed；全量 2562 passed | 1 skipped；typecheck 全绿；
  Playwright 页面内**完整流程**（创建 SN-3000 → 搜索 → 删除 → DB deleted_at → 彻底删除清理），
  截图与核验数据见 [证据-2026-11-14-设备管理页](验证/证据-2026-11-14-设备管理页/)，
  详见 [验证记录 §15](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)。
- **设计文档**：[设计/边缘设备管理页-UI优化-2026-11-14.md](设计/边缘设备管理页-UI优化-2026-11-14.md)。

### 2026-11-14（**完整流程验收补记** —— 创建不再只走到确认页）

- **背景**：此前两个创建向导的 Playwright 验证只走到「检查/确认页」，未真正提交。按「验证必须走完整流程」补验。
- **边缘设备**：PC 与移动端各真实创建一台（LK-TH01 / SN-3001，节点 sim-bms-01 + uart0），
  对话框关闭 + 「创建成功」toast + 列表卡片 + DB 行（id=2/3）；证据 [证据-2026-11-14-完整流程](验证/证据-2026-11-14-完整流程/)。
- **自动化规则**：4 步向导完整保存「日落 + 上海 + 通知」规则，列表出现新行，DB 落库
  （sun_event / city / 31.2222,121.4581 / Asia/Shanghai / notification）。
- **清理**：证据落盘后删除测试数据（规则软删、设备软删后彻底删除），当前演示库无 UI验收-* 残留。
- 详见 [验证记录 §14](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)。

### 2026-11-14（**边缘设备创建 UI 优化** —— 与规则向导统一的响应式 3 步）

- **新增文档**：[设计/边缘设备创建-交互流程与重设计-2026-11-14.md](设计/边缘设备创建-交互流程与重设计-2026-11-14.md)：原 3 步流程、控件职责、canGoNext 门禁、移动端问题清单与改造方案。
- **改动**：760px + `el-steps simple` → 900px + 左侧步骤栏（只允许回看已完成步骤）；移动端全屏 + 顶部「步骤 n/3」+ 进度条 + 单列；删除三步重复提示；新通道表单窄屏堆叠；逐指令轮询行窄屏两行（数字框/开关不再被裁切）；footer 44px；全屏对话框解除全局 `max-width:92vw`。
- **验证**：边缘设备域 508 条测试、全量前端 2562 passed；Playwright 1440×900 与 390×844 实走三步（无横向溢出）；截图见 [证据-2026-11-14-边缘设备创建向导](验证/证据-2026-11-14-边缘设备创建向导/)，详见 [验证记录 §13](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)。

### 2026-11-14（**创建规则 UI 重设计** —— 4 步向导，PC / 移动端双布局）

- **新增文档**：[设计/自动化规则创建-交互流程与重设计-2026-11-14.md](设计/自动化规则创建-交互流程与重设计-2026-11-14.md)：原交互流程、控件职责与约束、问题清单、新 4 步流程、双端布局、校验与错误定位。
- **改动**：创建/编辑规则对话框由 640px 单页改为 980px 向导（基本信息 → 触发条件 → 动作与策略 → 检查与保存）；PC 左侧步骤栏 + 固定 footer；移动端全屏 + 顶部步骤条 + 单列 + 44px 按钮；保存失败自动跳到第一个出错步骤；保存校验通过后先进入检查页再执行 precheck / warnings / 风险确认。
- **兼容**：字段、校验、提交体、warnings 二次确认、风险清单、诊断区行为不变；旧规则编辑仍按原值回填。
- **验证**：自动化域 138 条测试；Playwright 在 1440×900 与 390×844 实走 4 步（无横向溢出）；截图见 [证据-2026-11-14-创建规则向导](验证/证据-2026-11-14-创建规则向导/)，详见 [验证记录 §12](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)。

### 2026-11-14（**日出日落坐标来源改为「外网 IP / 手动城市」，时区禁止手填**）

- **用户裁决**：纬度/经度/时区只有两个来源 —— ①外网 IP 查询；②用户手动选择设备城市；时区统一按地理位置自动填充，**不允许用户设置**。
- **后端**：新增 `internal/geo`（内置 2,678 条城市目录 + 三提供方 IP 定位降级/缓存）与 `GET /api/v1/system/geo/ip`、`/system/geo/cities`；`automation_rules` 新增 `location_source` / `location_label`，创建/更新拒绝非法来源。
- **前端**：规则表单删除经纬度/时区输入框，改为「自动定位（外网 IP）/ 手动选择城市」；选择结果回填坐标 + IANA 时区并只读展示；未选位置保存被拦下。
- **验证**：Playwright 实测城市选择→「上海（中国）31.2222, 121.4581 Asia/Shanghai」、IP 定位→「San Jose（United States）America/Los_Angeles」；前端全量 2513 passed、后端相关包全绿。详见 [验证记录 §11](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)、[设计文档 2026-11-14 修订](设计/自动化策略引擎-日出日落与多动作-方案.md)。

### 2026-11-13（**日出日落自动开关 BMS 充电 MOS —— 端到端验证与复盘**）

- **新增文档**：[验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md](验证/日出日落BMS-MOS-自动化验证记录-2026-11-13.md)（部署 → 模拟节点 → 前端建规则 → 两次真实天文事件触发 → 视觉+DB+设备日志三方取证）与 [分析/复盘-日出日落BMS-MOS验证-2026-11-13.md](分析/复盘-日出日落BMS-MOS验证-2026-11-13.md)（缺陷清单与改进判据）；截图证据在 [验证/证据-2026-11-13-BMS-MOS-日出日落](验证/证据-2026-11-13-BMS-MOS-日出日落/)。
- **结果**：模拟节点 `sim-bms-01`（mTLS + 真实帧协议）上报嘉佰达 BMS；日落规则在 `23:08:13.809` 触发（天文时刻 23:08:12），命令回读 `fet_status 0x03→0x02`，BMS 页「充电 MOS 关断」；日出规则在 `23:12:13.808` 触发，`0x02→0x03`，UI「充电 MOS 导通」。两命令均 `SUCCEEDED`，6 分钟后事件/命令仍各 2 条（同日不重复）。
- **P0 缺陷（已做最小修复，未提交）**：规则级坐标三项填满仍被判「部分填写」——`validate()` 用 `form.latitude` 判定，而 `form.latitude` 只在 `buildPayload()` 内由文本层同步（判据先于写入），保存请求根本不会发出；叠加「节点级坐标无任何写入路径」，`sun_event` 规则**在修复前无法通过界面创建**。修复 = 对经纬度文本层加 `watch` 持续同步，前端自动化单测 130 项全绿。
- **其他发现**：新库每帧写已退役 `unified_data` 失败（`42P01` ERROR 噪声，L2 帧表 `telemetry_frame` 正常，实测 505 行）；成功触发无 INFO 日志；sun_event 事件 `trigger_value` 为空（触发历史显示 `-`）；新库 BMS 页 24h/30d 图表因 rollup 未回填而报错；README/compose 仍描述 MQTT/8080 与 3.0 实际不符。
- **当晚已处置（用户裁决「节点位置不要 / unified_data 直接 false / 事件时刻按推荐」）**：① `unified_data` 默认**停写** —— 重启复核 `42P01=0`（原为每帧一条），`telemetry_frame` 持续增长，事件/命令仍各 2 条；② P0 坐标同步缺陷补页面级回归用例，注释掉 `watch` 时该用例红（变异自证）。
- **同日完成（用户追加「完成 unified_data 废除」）**：`unified_data` **整表退役** —— 删除 L1 写入门禁/INSERT、`internal/backfill`（约 3.1k 行）、`/api/v1/system/backfill` 与前端进度卡、两处读回落；新增 `ehomectl retire-unified-data`（默认只读，`--yes` 才 DROP）。运行期复核：表不存在、`telemetry_frame` 持续增长、节点 online、42P01=0。实施记录：[分析/unified_data整表退役-实施记录-2026-11-13.md](分析/unified_data整表退役-实施记录-2026-11-13.md)。
- **同日完成（节点位置废除 + 事件时刻 + 触发日志）**：① 日出/日落坐标改为**规则必填**（`O-3` 的「节点级权威 + 规则级覆盖」作废），后端 `ResolveRuleSunLocation` 只读规则、前端三项必填并删「继承节点」文案；② `automation_events.event_at`（sun_event 记 fireAt）+ UI 触发历史「事件时刻」列；③ `Planner.recordRet` 补结构化 INFO/WARN（成功/失败触发此前只有 DB 行）。

### 2026-11-13（**自动化策略全景分析** —— 功能定义 / 实现现状 / 用户交互 / 数据依赖）

- **新增文档**：[analysis/自动化策略-功能定义与现状全景-2026-11-13.md](analysis/自动化策略-功能定义与现状全景-2026-11-13.md)。代码基线 `2fbdecce`（已推送），生产镜像 `main-86d253f2`（落后 29 个提交，本轮创建体验改造尚未上线）。
- **核心结论**：① 三类触发器（`sensor_threshold` / `time_window` / `sun_event`）全链路可用，`event` 仍为占位（仅常量 + 禁用 UI + 创建 400）；② 生产零使用（`automation_rules` / `automation_events` / `automation_rule_actions` / `alert_rules` 全 0 行，`sensor_field_obs` 71 行）；③ 三张表撑起语义：`automation_rules` + `automation_rule_actions`（子表权威、单动作列降级为只读镜像）+ `automation_events`（17 个结果码）。
- **语义缺口（P0，文档 §2.3 / §4.8）**：`literal` 选择器绕过 `value_type` 门禁（与 family 路径口径分裂）；动作级 `enabled` 只存不用（禁用动作仍执行）；保存期不校验 `conditions_json`；`time_window` / `sun_event` 的附加条件不在触发期求值，仅执行前复核。
- **交互现状**：26 个表单项中 6 项「系统内有权威候选却要手打」全部接上（字段目录 / 词表 / 试算 / 动作目录 / 参数 schema / 时区）；保存链路 = 前端校验 → precheck → `blocking_errors` 全量 + `warnings` 内容指纹二次确认 + 风险清单；事件历史仍缺 3 个 `source_*` 筛选项。
- **数据链路**：帧驱动（`databus/consumers_heavy.go:508-515` → `automationSink` → `Evaluate` → `Planner` → `commandexec` / `notify` → `automation_events`），时钟规则由 1 分钟 ticker 驱动；12 条链路断点按影响列在文档 §4.8（含保留白名单外诊断码永不清理、`resolve_count` 等统计列无写入）。
- **建议**：P0 先修语义（类型门禁下沉 / 动作开关生效 / 条件校验 / 时钟条件口径），P1 修运维可见性（保留白名单 / 事件时间筛选 / 结果码单一事实源 / 保存错误透传），P2 事件驱动 v1（前置 1 页语义冻结稿，估 3–4 人日）。

### 2026-11-11（**长窗图表全坏事故修复** —— rollup 回填帧预算选错常量）

- **新增文档**：[分析/长窗图表全坏事故分析-2026-11-11.md](分析/长窗图表全坏事故分析-2026-11-11.md)
- **现象**：BMS 详情页 3 条图表报错（24h SOC/电流、24h 温度趋势、30d 保护历史），影响所有设备所有 >6h 窗口 —— 用户**完全看不到历史趋势**。
- **根因**：`cmd/server/main.go` 的 rollup 回填把 `DecodeRangeAnchoredBounded` 第 8 个参数（**扫描预算**）传成了 `MaxDecodeFrames`（32,768，语义是「一次性解码单批上限」），而不是 `MaxScanFrames`（262,144）。生产 dev14 在 2026-11-08 15:57 ~ 11-10 05:21 之间**没有关键帧**，回填 11-10 每段都要从 32 小时前的锚点预热 ≈ 118,922 帧 ⇒ 超预算 ⇒ `FramesTruncated>0` ⇒ 该单元标 `partial` ⇒ 读路径判定「覆盖未验证」⇒ 图表报错。**而底层 rollup 数据是齐的**（1439 个分钟桶）。
- **为什么难发现**：报错文案是「超过帧表单次解码上限」，指向「数据太多」，实际是「预算太小」。且 `partial` 是**粘性**状态 —— 只有回填能改写它，而回填每次都被同一原因打断，**自愈不可能**。
- **修复**：导出 `telemetry.MaxScanFrames` 并改用它；**修正原注释**（原文断言「段宽 1h × 1fps = 3,600 帧，远低于上限，这个分支在生产不会触发」—— 错，漏算了锚点预热段）。生产只读验证：同一段旧预算 `points=0 truncated=86154`，新预算 `points=104400 truncated=0`。
- **上线结果**：常规滚动升级（无数据迁移），停机约 40 秒。回填只重跑 1 个单元（dev14/2026-11-10，其余 439 个已 complete），写 1440 个分钟桶，`errors=[]`。coverage `partial`→`complete/1440`，全局 `partial=0`。
- **验证**：dev14 图表 1h/6h/**24h**/**168h**/**720h** 全部 200（24h 497 点、7d 500 点、30d 403 点）；change 模式长窗 30d 1199 点；BMS 页失败提示 **0 条**（修复前 3 条），9 个 canvas 全部渲染，保护历史显示「86 次触发」。
- **防复发**：新增 `internal/telemetry/scan_budget_gate_test.go`（3 条用例）—— ① `MaxScanFrames` 必须覆盖最坏锚点跨度（37h+6h @1Hz = 154,800 帧）；② 反向断言 `MaxDecodeFrames` **覆盖不了**该跨度（把「为什么不能合并这两个常量」写进测试）；③ 锁住 8 倍关系。

### 2026-11-11（**原始数据退役改造方案** —— 落实「原始数据不入库」裁决）

- **新增文档**：[设计/原始数据退役-改造方案-2026-11-11.md](设计/原始数据退役-改造方案-2026-11-11.md)（v2.0，含 §11 实施记录）+ [设计/原始数据退役-部署执行手册-2026-11-11.md](设计/原始数据退役-部署执行手册-2026-11-11.md)（生产执行单）。落实产品裁决「原始数据不需要记录到数据库，展示也只要实时数据；只有解析后的数据才要入库；解析失败打印日志就好了」。
- **核心结论**：`device_data` 占生产库 **3,488 MB / 84%**，存的是**原始总线帧 hex + 帧元数据**，解析值一个字节都不在里面（全表 8,675,932 行，含 `sensors` 的 **0 行**）。它唯一的两个写点（`db_persist` + `sensor_parser`）在停写后无读路径依赖 —— 5 个读路径可全部迁移或删除。
- **方案形态（2026-11-11 二次裁决后改为破坏性更新）**：不加开关、不做兼容层、允许改前端。S1 可观测性补齐 → S2 删写侧 → S3 删读侧（3 个端点 + 4 个文件）→ S4 前端改造 → S5 测试清理（53 个引用文件）→ S6 迁移校验工具 → S7 部署演练，总工作量约 7.5 天。
- **数据迁移结论**：**不需要搬运任何数据**。生产实测三项证据全绿 —— ① 两表设备集合完全一致（12,13,14,15,2）；② 只在 `device_data` 里出现的设备 0 个；③ 11-07 老数据迁移任务 `telemetry_backfill_progress` 6 分区全 `done`（3,454,432 帧）。`device_data` 独有的 47 小时 / 93,255 行**全部是 `device_id=0` 的原始字节，解析值 0 行**。迁移作业因此只是「校验 + 备份 + DROP + 冒烟」，停机窗口约 6 分钟。
- **日志能力缺口（实测）**：`ErrorCode != 0` 的事件**完全无日志**（只计数）；解析失败用 INFO 级且**不带原始字节**；docker `json-file` 日志**无 max-size/max-file**（单容器 24h 已 67 MB）。这些必须先在 P0 补齐，否则删掉取证源后无法排查。
- **必须承认的损失**：「事后回放任意一帧原始字节」与「对比原始字节排查解析正确但数值错误」两项能力会失去。缓解方案推荐：**只在关键帧填充 `telemetry_frame.raw` 列**（关键帧实测 10,270 帧/24h = 7.1%，+0.13 MB/天，可 SQL 查询），优于打日志（+1.6 MB/天且不可查）。
- **界面降级**：数据面板「原始数据」列与「错误码」列删除（后者本是恒 `undefined` 的既有 bug —— `/data` 响应从来没有 `error_code` 字段）。其余全部不变（趋势图走 `historical-batch`，详情页走 `latest-values` + WebSocket）。
- **实施状态（2026-11-11 18:30）**：代码改造与**生产部署均已全部完成**。生产库 4,180 MB → **663 MB（−84.1%）**，宿主机磁盘 17 GB → 14 GB，冒烟 20 项全通过（42P01/panic/FATAL 全 0）。回滚点：容器 `ehome-prod-web-rollback-20261111-101334` + 备份 352 MB。改造前：后端 `go build`/`go vet` 通过、43 包测试 ok（唯一红是 `internal/database` 两个基线既有红，已用 clean worktree 在 HEAD 复现）；前端 `typecheck` 0 error、`test` 2520 passed、`build` 成功；`ehomectl retire-device-data --dry-run` 已对生产只读验证通过（四条校验全绿、schema 指纹前后逐字节一致）。**生产尚未执行 DROP**，执行手册见 [设计/原始数据退役-部署执行手册-2026-11-11.md](设计/原始数据退役-部署执行手册-2026-11-11.md)。
- **附带收益（独立排期）**：帧表丢弃零变化帧（−6.9%，实测 9,770 帧/24h）、rollup payload v2 去字段名（−42%）。

### 2026-11-11（**新增：数据库表清单与数据字典** —— 生产只读实测）

- **新增文档**：[设计/数据库表清单与数据字典.md](设计/数据库表清单与数据字典.md)。基于生产库 `192.168.20.6`（PG 18，容器 `ehome-prod-postgres`）**只读**实测：53 张逻辑表 + 16 个分区子表 = 69 个物理关系、4,142 MB、236 索引、0 外键，逐表 `count(*)` + 逐表列定义 + 代码位置核对。
- **核心结论**：① 全部历史数据只在 3 张月分区时序表（`telemetry_frame` 508 MB / `telemetry_rollup_1m` 103 MB / `device_data` 3,486 MB，合计 98.9% 体积）；② **解析值只存在于前两张**，`device_data` 自 2026-11-07 起只剩 `raw_hex`（全表 0 行含 `sensors`），无法反向解码；③ 帧表 payload 不带字段名/单位 —— 字段名与量化规格靠 `telemetry_slot`（18,139 行，其中 18,131 行是 11-07 批量派生的未使用 slot，12 MB 待治理），单位靠 `sensor_field_obs`（71 行）；④ 长窗图表能否出数取决于 `telemetry_rollup_coverage`，dev14 `2026-11-10` 为粘性 `partial` 行（实际有 1,439 分钟桶）—— 这正是「SOC/电流加载失败：超过帧表单次解码上限 6h」的直接成因（**已于 2026-11-11 修复**，见上方「长窗图表全坏事故修复」）。
- **附带发现**：`node_logs` 0 行却占 17 MB（历史 bloat 可 VACUUM）；53 张逻辑表中 26 张当前空表。


### 2026-10-25（**二审：恢复已删除设备 / 合并历史数据的功能逻辑修复** —— 三路独立审计 + 全量回归）

- **触发**：产品负责人反馈「合并历史数据、恢复已删除设备目前功能逻辑还有大问题！」。本轮组织**三路并行独立审计**：后端代码审计（12 条）、前端交互审计（15 条）、scratch PG + 真实 HTTP 运行时矩阵（13 条），报告在 [.analysis/rr2/](../.analysis/rr2/)（backend / frontend / runtime 三份 findings）。
- **两个 P0（均已修 + 回归守卫）**：
  1. **purge 与 restore 竞态（不可恢复数据丢失）**：DevicePurger 只在扫描时判断一次 `deleted_at`，之后按内存快照删到底 —— purge 运行期间恢复的设备会返回 200、DB 已清标记，但 purge 仍把历史与设备行硬删。修法：新增 `data_purge_started_at` 认领列（原子认领 + restore 行锁互斥 + 条件删除 + 每轮只清 >1h 陈旧认领），并连带清理 `sensor_field_obs`/`data_sources`/`calibration_cache`。
  2. **前端「合并历史」三处独立断路**：手输源 id 是 string（Go `[]uint` 绑定 400）；候选只列存活设备（新语义下全部 409）；data-summary 形状变更未同步（预览恒「—」+ 空表）。三处全修后「合并已删设备历史」才第一次真正可用。
- **主要 P1 修复**：restore 与 create/update 对齐（传输通道/驱动总线/命令容量/地址门禁、状态与 init 复位、enabled/last_data_at、hardware_id 可在恢复请求中修正）；配置模板改为**幂等 ensure**（按 `(node_id, write_data, read_length)` 复用，修掉「删→恢复」每次净增模板、16 次后整节点 config sync 被拒）；merge 语义收紧（存活源默认 409、源不存在 400、源=目标 400、孤儿救援保留、与 purge 互斥、退役失败回滚）；merge 台账**按源逐个迁移**（修多源同名复合键冲突导致的永久半迁移）；data_sources manual 行冲突保留 + warning；data-summary 拆 `target/sources/target_rows/source_rows`（「预计迁移」不再把目标自己算进去）；离线判定对「从未上报」设备改用 `max(created_at, updated_at)`（恢复后不再立刻被判离线）；模板容量类错误 500→400。
- **前端**（首轮；晚间的产品重做已取代其中"存活源风险确认 / retired"部分）：合并弹窗接入已删设备候选、手输 id number 收敛、新 summary 口径、warnings 展示；恢复弹窗按通道可服务性过滤、每节点本地缓存通道、purge 状态禁用恢复、分页；删除文案与恢复能力对齐（「保留数据的删除可在恢复入口找回」）。
- **契约与文档**：[.contract/logical-device-removal.md](../.contract/logical-device-removal.md) §14（当前权威语义）、[设计/边缘设备数据生命周期.md](设计/边缘设备数据生命周期.md) §3/§5.2 重写、[设计/边缘设备历史归属-产品规格-2026-10-24.md](设计/边缘设备历史归属-产品规格-2026-10-24.md) §八（G-1..G-5 裁决与落地）。同时更正上一轮审核结论：基线 `rowsKnown` 是「任一项成功即为真」，不是「全部成功」。
- **门禁**：`go build ./...` / `go vet ./...` / `go test ./...`（SQLite）全绿；`pnpm test:run` / `pnpm typecheck` / `pnpm build` 全绿；scratch PG + 真实 HTTP 矩阵复验（restore 16 场景 / merge 12 场景 / purge 竞态）通过。
- **残余（明确未做）**：创建向导「同址已删设备提示/一键转恢复」（G-4 前半）；merge 后台任务化 + 进度接口（当前同步长请求、可取消、幂等可重试）；DevicePurger 多实例租约（当前单实例部署）；恢复弹窗节点下拉 remote 搜索（>200 节点）；本轮未上生产。
- **升级注意（上生产前必读）**：新增列 `edge_devices.data_purge_started_at`（AutoMigrate，毫秒级）；新增 `unified_data/device_data (device_id, timestamp)` 索引会在**已分区母表首次启动时** CREATE INDEX（SHARE 锁，34M 行级可能数十秒–分钟写阻塞）——建议维护窗口升级，或提前用 `CREATE INDEX CONCURRENTLY`（PG18 支持分区表）建好，补齐逻辑按列清单命中即跳过。DevicePurger 必须**单实例**运行。
- **2026-10-25（批量管理 + 历史设备）**：需求「边缘设备要支持批量管理、显示历史边缘设备，能够批量删除」已落地——列表页双 Tab（在役/历史）；在役批量启用/停用/设置采集间隔/删除/导出（表格多选 + 卡片"批量管理"模式，逐条结果与失败明细）；历史设备列表（数据量/最后采集/删除时间/清理状态，行操作 恢复/彻底删除，批量彻底删除）；`GET /edge-devices/deleted` 增加 `search`；新增 `POST /edge-devices/batch-update` 与 `POST /edge-devices/deleted/batch-delete`；DevicePurger 增加 `Wake()`，历史设备彻底删除入队后立即清理（不必等 24h）。设计：[分析/边缘设备批量管理与历史设备-2026-10-25.md](分析/边缘设备批量管理与历史设备-2026-10-25.md)，契约 §15。
- **2026-10-25 晚（产品重做）**：产品负责人实测指出合并历史的**功能设计根本错误**——目标 bms，源候选却列出逆变器/雨量计（跨型号），且列的是现役设备而不是历史设备。已重做：**合并只允许「已删除 + 与目标同型号」的设备**（跨型号 400、在役源 409、无设备行孤儿 400；删除 `allow_live_source`/自动退役路径）；合并弹窗改为「目标设备 → 同型号已删除历史设备」列表（服务端 `device_type` 过滤 + 手输 ID 类型校验 + 空态三路径引导）；`data-summary` item 与 `GET /edge-devices/deleted` 增加 `device_type`。设计文档：[分析/合并历史-产品设计重做-2026-10-25.md](分析/合并历史-产品设计重做-2026-10-25.md)。

### 2026-10-24（**生产已完成部署**：逻辑设备层从生产库彻底消失）

- **执行**：按 runbook 在 2026-10-24 10:32–10:37 UTC 完成生产迁移。**数据零丢失**：`unified_data` 34,946,938→34,948,541、`device_data` 3,317,068→3,317,250（增量为停写前在途写入）、`edge_devices` 10、`data_sources` 71 全部保留。
- **结果**：逻辑列/表/索引 **0/0/0**；`uniq_ds_source` 已变为 `(edge_device_id, category)` 2 列；`ux_ds_one_active` 按新组键重建；数据库 11 GB → **7.8 GB**，磁盘可用 4.4 GB → **9.5 GB**。
- **服务验证**：`/health` 200（`commit=c76744d3+uncommitted-2026-10-24`）、`/login` 200、`GET /data-sources` 200、4 个已删端点 404、设备 60 秒内 122 次 `StatusReport`（设备 16 在线）、无 panic/error。
- **上线前演练**：先把生产备份（374 MB / 677 TOC / 59 表 / 10 分区，`pg_restore -l` 校验通过）恢复到本地 `ehome_dry2` 跑完整迁移 + 起新镜像验证，**确认无误后**才动生产。演练纠正了一个误判：`rows touched=0` 是统计口径（迁移不删行），不是「没执行」。
- **执行记录与回滚路径**：[操作/生产迁移-逻辑设备层移除-v3.5.md](操作/生产迁移-逻辑设备层移除-v3.5.md) §六（含踩坑：网络名是 `ehomesystem_ehome-internal` 且需 `--network-alias ehome`；回滚必须整库恢复，旧镜像会因列已删而报错）。
- **镜像 tag 已对齐**：首次部署是 dirty 构建（如实标注 `+uncommitted-2026-10-24`，未伪造 commit）。随后改动分 4 个 commit 提交（HEAD `fe8af2b0`），按该 commit 重建 `ehome-new:sg-fe8af2b0`（image label / 二进制内嵌 / `/health` 三处一致），生产替换后 `/health` 返回完整 commit。旧镜像与 `ehome-prod-web-prev` 保留作回滚。
- **顺带修掉一个 UI 缺陷**（用户实机截图发现）：设备卡片在网格里不等高、且加第 4 个操作按钮后溢出被裁切。根因两条——`.device-card` 不是 flex 列容器所以 `margin-top:auto` 从未生效；`overflow:hidden` 把溢出按钮裁掉一半。另修 `.el-card__body` 选择器缺 `:deep()`。playwright 几何验证：等高 244/244、无溢出、0 个被裁按钮。

### 2026-10-24（独立审核 + 遗留问题处置：修 1 个 P0 数据丢失、删 4 个死端点）

- **审核组织**：三名独立审核员（后端移除 / 前端移除+新入口 / 遗留问题深度分析），报告在 [.analysis/review-removal/](../.analysis/review-removal/)。审核员被明确要求「发现 Lead 说错就指出来」，实际修正了 Lead 4 处描述。
- **[P0 已修] 恢复设备后历史仍被静默硬删**：`data_purge_requested` 是**单向闩锁** —— `DELETE?delete_data=true` 只写 `true`，restore 不清它，于是「删(勾选删数据) → 恢复(后悔了) → 再删(明确不删数据)」会让 purge 任务硬删用户要求保留的历史，而 API 应答还谎报 `false`（回显入参而非读库）。**三处修复**：restore 清标记、单删/批删双向显式写、应答改回读库值。回归守卫 `TestEdgeDevice_PurgeLatch_*`（初版曾假绿，变异自证发现后改为直接读库断言）。
- **[P1 已修] 性能修复只做了一半**：旧复合索引 `idx_devdata_logical_created` / `idx_unified_logical_sensor_ts` 随逻辑列删除但**无 device 维度替代** ⇒ 生产 `/latest-data` 0.39 ms → 400~2000 ms、30 天图表 0.46 s → 5.3 s。补两条复合索引（PG 版加 `INCLUDE (value)`）。**A/B 实测（250 万行、90% 偏斜、目标设备陈旧）**：latest-data 399.6 ms → **0.098 ms**；30 天图表 96.4 ms → 39.0 ms（recheck 归零）。
- **[P1 已修] `merge-history` 只搬 2 张时序表**：合并后 `GET /unified-data/categories`（读 `unified_data`）与 `GET /sensor-fields`（读 `sensor_field_obs`）对同一设备给出矛盾答案。已补 `sensor_field_obs`（含冲突行统计量合并）与 `data_sources`；PG 实测 `rsoc` 100+80→180、源设备行清零、重跑幂等。
- **[P0 已修] 前端读后端从不返回的字段**：`data-summary` 后端只发 `items`，前端读 `total_rows` 并兜底成 0 ⇒ 合并历史弹窗显示「预计迁移 0 行」而同弹窗明细显示 352,579；删除确认显示「约 0 条」。**测试全绿是因为 mock 自造了该字段**。已后端补 `total_rows`（任一源估算失败时整体省略，不报偏小合计）+ 前端可空类型 + 「—」降级 + **API 封装层**回归守卫（组件测试 mock 掉 API，抓不到该缺陷）。
- **遗留问题按方案 A 处置完毕**：删除 `data_sources` 四个手工运维端点（`DELETE`/`activate`/`deactivate`/`reset`）及其 Service 方法与整条通知链。依据：组键二元化后 Deactivate **恒 409**（候选集恒空，数学必然）、Reset **恒 400**（`status='error'` 无写入者，熔断链路已死）、Delete 会被投影器以新 id 重建、手工改 status 被覆盖（25–37s）、无数据面消费者，而能力已在来源组完整具备且真接入 UI。新增 `TestDataSourceWriteEndpointsRemoved` 门禁；接线门禁 needle 从 `datasourceSvc` 迁到 `sourceGroupSvc`（数据源域唯一通知生产者）。
- **顺带修掉 `is_primary` 漂移死列**：它可与 status 并存为 `active + false`（两处记载谁是主来源）。已改为 status 的派生量，Create/Update 不接收入参；`TestIsPrimaryIsDerivedFromStatus` + 变异自证。
- **环境事故（披露）**：审核期间本机 `ehome-postgres` 容器被销毁（数据卷仍是 PG 16 格式、与原 PG 18 不符）。已用 2026-10-23 01:34 的 `pg_dump` 完整恢复 dev 库（179,532 / 568,617 / 2 设备 / 2 逻辑设备 / `sv=7`，逐项与备份前一致），dev 库逻辑设备层未被动过。
- **门禁**：`go build` / `go vet`（含 `-tags=simulation`）/ `go test ./...` / `pnpm test:run`（2294 passed）/ `pnpm typecheck` / `pnpm build` 全绿；改动文件 gofmt 干净。
- **契约**：[.contract/logical-device-removal.md](../.contract/logical-device-removal.md) §11（审核结果与返工）+ §12（方案 A 处置清单、门禁、变异自证）。

### 2026-10-23（逻辑设备层**整体移除**：从抽象回到设备维度）

- **裁决**：产品负责人明确「根本不需要什么逻辑设备概念」，原始需求只有一条 —— 换节点后历史不丢（可合并旧数据或直接复用）。逻辑身份层（identity_key / merged_into / merge_status / purge_requested / retention_days / 保形去重 / 合并搬迁 worker）全部是**过度设计**。本轮**一步到位干净移除**，并实现真正需求。
- **移除范围**：DB 3 张表（`logical_devices` / `merge_jobs` / `backfill_jobs`）+ 4 处逻辑身份列（`edge_devices` / `unified_data` / `device_data` / `data_sources`）+ 全部相关索引；后端 10 个 `datalifecycle` 文件 + 3 个 `api` 文件；前端 1 个页面 + 1 个 api + 1 个组件 + 1 个死代码页；`alert` / `automation` / `ingest` / `databus` / `source` / `datasource` / `dbschema` / `config` / `simulation` 全部改 edge_device 维度。
- **实现真正需求（三条设备维度路径）**：① **原地换节点** `PUT /edge-devices/:id {node_id, channel_id}`（同一个 id，历史天然连续，前端已开放编辑）；② **恢复已删除设备** `GET /edge-devices/deleted` + `POST /edge-devices/:id/restore`；③ **合并历史数据** `GET /edge-devices/:id/data-summary?source_ids=` + `POST /edge-devices/:id/merge-history`（`UPDATE device_id` 分批 + 幂等）。删除语义回到设备自身：`edge_devices.data_purge_requested` + 后台 `DevicePurger`。
- **顺带修掉的性能根因**：旧 `Scope.Cond()` 的 `OR (logical_device_id IS NULL AND device_id IN …)` 让 PG 放弃前导列索引（生产实测 26.9–32.3 s，等价两分支 UNION ALL 0.644–5.6 ms）。移除后数据读取一律 `device_id = ?` 直查，无 scope 解析、无 OR 兜底、无保形去重。
- **契约与验收**：[.contract/logical-device-removal.md](../.contract/logical-device-removal.md)（含实际执行结果 §10：迁移幂等实测、全仓门禁、10 项真实 HTTP E2E）
- **生产迁移 Runbook**：[操作/生产迁移-逻辑设备层移除-v3.5.md](操作/生产迁移-逻辑设备层移除-v3.5.md)（含备份要求、预计 <2 分钟、效果层验证清单、**唯一回滚路径 = 恢复整库**）
- **设计文档同步（12 份）**：[设计/边缘设备数据生命周期.md](设计/边缘设备数据生命周期.md) 整篇重写（113→434 行，三条历史连续路径 + 系统级保留期 + §6「为什么没有逻辑设备层」）；[概念模型.md](设计/概念模型.md) 删 §3.4 身份层、[术语表.md](设计/术语表.md) 删 §2.5（保留编号不重排）、[边缘设备.md](设计/边缘设备.md) API 表删 2 增 4 + 创建流程去继承；[场景仿真验证框架.md](设计/场景仿真验证框架.md) 三域按 `simulation/catalog/*.go` 实际代码重写；其余 7 份历史方案/接口文档一律「只标不改」（头部加现状说明 + 就地标注，避免历史方案被误读为现行）
- **门禁**：`go build` / `go vet`（含 `-tags=simulation` / `-tags=e2e`）/ `go test ./...`（SQLite + PostgreSQL 双跑）/ `pnpm test:run`（2298 passed）/ `pnpm build` 全绿；构建产物中「逻辑设备」0 次
- **边界澄清（`data_sources` 不受本变更影响）**：它本来就是**自动管理**的 —— 投影器按「设备 × 观测字段」自动派生，启动一次 + 每 60s 对账（生产 71/71 行 `managed_by=auto`）；**用户手动创建的只有来源组**（SourceGroup）。本次移除只把它的组键维度从 `(逻辑设备, 类别)` 换成 `(edge_device_id, 类别)`，自动管理本身不变（实测：移除后灌 3 条观测 → `created=3`，三行均 `managed_by=auto`）。见[操作/数据源自动管理-落地说明-2026-10-23.md](操作/数据源自动管理-落地说明-2026-10-23.md)

### 2026-10-23（逻辑设备：需求回溯与设计合理性评估）

- **评估报告（本轮主产出）**：[分析/逻辑设备-业务逻辑与需求偏差评估-2026-10-23.md](分析/逻辑设备-业务逻辑与需求偏差评估-2026-10-23.md)（产品负责人澄清原始需求只有一条「换节点后历史不丢、可合并或直接复用」，并明确否认需要逻辑身份层；本次按 L0 用户需求 / L1 方案自述需求 / L2 实现三层重判，得出**需求被重新定义 + 过度设计**的结论；含生产实测证据链与三档建议）
- **证据全文（4 份，均带可复跑命令）**：[.analysis/logical-device/](../.analysis/logical-device/)（req-trace 需求→实现矩阵 / backend-audit 后端不变量审计 / frontend-cross 前端信息架构 / runtime-evidence 生产运行时证据）
- **关键实测（生产只读）**：`GET /logical-devices`（16 行）默认参数 **92.5–131 s**；根因 `Scope.Cond()` 的 OR 使索引降级为 Filter（`Rows Removed by Filter` 2936 万行，26.9–32.3 s vs 等价 UNION ALL 0.644–5.6 ms）；成本与「该设备停更时长」正相关、与数据量反相关（2,782 万行 1 ms / 1.4 万行 45 s）；13/16 逻辑设备无存活实例，其中 314 万行历史**无任何 API 可读**而 retention 仍会按保留期硬删
- **未改动生产代码**；本轮全部为只读采集 + 本机 dev 库一次写验证（已复原）

### 2026-10-21（三域架构审计 + 数据源自动纳入需求分析 + 逆变器解析器与锯齿续查）

- **GB3024 协议原件核对（本轮新增）**：[协议/GB3024协议核对-2026-10-21.md](协议/GB3024协议核对-2026-10-21.md)（拿到 docx 原件（64,255 B / `beee61e5…`）逐字段核对 12 条只读命令；**发现并修正 4 处**：HTEMP 完整形状是 **10 字段**而非 11（`HI` 连写、`KKK` 与 `O` 无空格）、**HBMS1 数值位整体错开一位**（把标志串当平均温度，真机接上 BMS 会全字段假数据）、补 `c7 = BMS 温度过高`、HSTS 未知模式字符 fail-closed；另确认归档摘录两处错误（原件**明确写了 `CRC-16/XMODEM`**；摘录缺字段级布局且记录的字节数/SHA 与现文件不符）。验证：单测 164 全绿、生产 70,115 帧回放仍 100%）
- **逆变器解析器质量评估 + 修复（本轮）**：[分析/逆变器数据解析器质量评估-2026-10-21.md](分析/逆变器数据解析器质量评估-2026-10-21.md)（评估：接口 7 / 逻辑 4 / 实现 5 / 契约 4；11 条缺陷。**修复 §七：9 条已修并验证** —— 命令表单一真相源、`ParseData` fail-closed、HTEMP 第 5/6 位改风扇转速、删 `parseFloat` 静默 0、HBMS1 fail-open、`read_eeprom` 不可达、幽灵传感器；**验证**：驱动 160 用例 + 全仓单测全绿、生产 **70,115 帧回放 100% 一致**、历史污染窗口 2,569 帧全部修正、热路径 1,074ns→501ns。唯一未修项（入库时间戳）根因在固件 `esp_timer_get_time()`，已给出修法。**第二轮（独立复核后）**：修掉复核发现的系统性交叉命令 fail-open（`read_energy` 曾接受全部 70,115 帧）—— 给 `parseHGEN/parseHOP/parsePV/parseHIMSG1` 补形状绑定，语料实测越权接受 70,115→**0**；新增 11×11 交叉命令矩阵、HBMS1/HTEMP 短状态守卫用例，malformed 用例扩到 43 个数值位。**协议文档核对**：确认 `HPVB` 是可选独立命令、本机为 PV1-only（pv2_* 7,708 条曾全为 0 后关闭轮询属硬件事实而非缺陷）；HTEMP 摘要亦无 `pv2_temp`/`dc_rectifier_temp` 两个名字，为风扇语义修正再添旁证；顺带按协议把 `eeprom_model_source` 正名为 `eeprom_work_mode`（A 位=工作模式 0 UTI/1 SUB/2 SBU））
- **逆变器温度锯齿续查（本轮更新）**：[分析/逆变器温度曲线锯齿排查-2026-10-21.md](分析/逆变器温度曲线锯齿排查-2026-10-21.md) §八（生产 **5545 帧带 raw_hex 的 HTEMP 真机应答**关闭原文 P0——raw_hex 早已落库；逐字段对账 38815/38815 保真；修订 §一「快速回落」→对称三角波、§三「5 路同步」→4 路、§2.3 降采样机制错标且 avg 上线后会反转；**§8.10 机制裁决修正**：锯齿是**真实的风扇恒温器极限环**（开扇 ≥41℃ / 停扇 ≤35℃、回差 ~6℃；40 次开扇后 10min 温度 −4.83℃ 且 39/40 下降，40 次停扇后 +5.90℃ 且 40/40 上升），并记录「把转速档位误当启停信号」的自我否证过程）
- **缺陷与改进台账（本轮主产出）**：[分析/架构审计-数据源与自动化与边缘设备-缺陷与改进台账-2026-10-21.md](分析/架构审计-数据源与自动化与边缘设备-缺陷与改进台账-2026-10-21.md)（数据源 14 条 / 自动化 15 条 / 边缘设备 13 条 / 跨域 12 条 / **数据语义治理 8 条** = **62 条**，每条带证据、可证伪判据、状态；含 P0×6 / P1×12 改进路线与未验证清单）
- **证据（域报告全文）**：[分析/证据/三域架构审计-2026-10-21/](分析/证据/三域架构审计-2026-10-21/)（01-数据源域 / 02-自动化域 / 03-边缘设备域 / 04-跨域与汇总 / 05-独立复核，合计 1,396 行）
- **需求分析**：[分析/需求分析-数据源自动纳入-2026-10-21.md](分析/需求分析-数据源自动纳入-2026-10-21.md)（边缘设备上线有数据后自动纳入数据源的可行性：S0 只读清单 → S1 一键纳入 → S2 可选全自动，4 批实施 + 9 条风险 + 7 项待裁决；含新发现缺陷 DS-14「unified_data.edge_device_id 全表为空」）
- **只读可行性验证**：[分析/证据/数据源自动纳入-只读可行性验证-2026-10-21.md](分析/证据/数据源自动纳入-只读可行性验证-2026-10-21.md)（生产库只读：会创建 13 行 / 提供者列必须用 `device_id`（`edge_device_id` 全表空）/ 数据停更 20 天 ⇒ 窗口须可配；含可直接复用的 catalog SQL）
- **自动化引擎直连设备数据（真实需求）**：[分析/需求分析-自动化引擎使用设备数据-2026-10-21.md](分析/需求分析-自动化引擎使用设备数据-2026-10-21.md)（BMS 电量 + 日出日落 → MOS 控制：链路已通，但三处阻断/静默失效——**AU-12 F4 复核对多字段设备必然拒绝执行**、**AU-13 附加条件字段名前后端不一致**、传感器不可发现；4 项待裁决 + 6 条可证伪验收判据）
- **数据语义治理评估（"边缘设备数据 / 规则引擎 / 数据源 有无统一规范"）**：[分析/数据语义治理评估-2026-10-21.md](分析/数据语义治理评估-2026-10-21.md)（结论：**实体层有术语表治理，数据语义层零治理** —— 169 个内联字段名字面量无共享常量；4 个"词表候选"全空/孤儿（`GetSensorDefinitions` 生产零调用、`device_models`/`device_configs` 0 行、categories 只是 DISTINCT 观测）；前端标签覆盖率 46%（88/163 无标签）；`unit` 语义重载（ack/raw/state/bitmask 当单位）且无白名单；列宽 32/64 混用；CI 零门禁。给出 `sensor_catalog` 五层治理方案与 G0–G4 批次；**§11 专门回答"是否导致边缘设备数据强耦合"** —— 结论：现状已是隐式强耦合（5 份无主副本），按"投影而非权威"实现后耦合变为单向/控制面/可降级，并给出 6 条反耦合红线与 5 种应否决的反模式；**§12 给出更灵活动态的方案 D「字段解析层」** —— 内存 registry（驱动声明 ∪ 观测自动发现）+ 通配选择器 `temperature_*`（解决 cell_voltage_N 无法穷举）+ 别名归一（`soc←rsoc/battery_capacity`，换厂商不改规则）+ 派生字段 `virtual:power`，配 4 个反静默机制（软校验 / 规则试算 / never-matched 指标 / 执行期 unresolved 审计），D1–D5 共 6–8 人日）
- **方案（设计层，已过三方评审）**：[设计/数据字段解析层-方案-2026-10-21.md](设计/数据字段解析层-方案-2026-10-21.md)（v0.2，848 行：selector 契约 + 内存解析层 + 别名归一 + 派生字段；四类 selector 文法与 15 条边界、聚合的 4 条前置定义（有效值/缺员/空集/非数值）+ 216 格真值表、`/precheck` 统一、五元组编译缓存、M0 存量分类、10 条门禁、15–20 人日批次）
- **评审报告**：[评审/数据字段解析层-评审报告-2026-10-21.md](评审/数据字段解析层-评审报告-2026-10-21.md)（**三方独立评审**（架构/契约/实现）结论：**有条件通过**；合并 **10 项阻断 + 9 项高优 + 8 处事实纠正**（如「169 字段」实为 170 且混入参数名/ack 伪量、声明并集仅 91、`unified_data.edge_device_id` 全 NULL、门禁与自身设计互斥），逐条给出 v0.2 处置与放行前 6 项窄复核）
- **方案（设计层，v0.3 已过三方独立评审与两轮复评）**：[设计/规则数据来源与复合来源-方案-2026-10-22.md](设计/规则数据来源与复合来源-方案-2026-10-22.md)（789 行：**来源组 SourceGroup** 独立对象（跨逻辑设备绑定，不动 data_sources 与 v3.3 单存活实例约束）+ 规则 source_kind/source_group_id 双指针绑定 + internal/sourceref 唯一解析器 + 按 kind 分流的帧过滤与窗口身份 + 逐分量求值再合并（禁合并帧）+ 快照 atomic.Pointer 由状态机事务后发布（钩子只在清窗路径）+ 权威真值表 + 26 条失败语义 + SG-01…SG-21 门禁 + E1–E11 e2e + M0–M3 四批 26–30 人日）
- **评审与复评**：[评审/规则数据来源与复合来源-评审-架构-2026-10-22.md](评审/规则数据来源与复合来源-评审-架构-2026-10-22.md) / [契约](评审/规则数据来源与复合来源-评审-契约-2026-10-22.md) / [实现](评审/规则数据来源与复合来源-评审-实现-2026-10-22.md)（首轮：架构=不通过 5 阻断、契约=有条件通过 6 阻断、实现=不通过 3 阻断；共 14 阻断 + 19 高优，§12.1–§12.8 逐条处置）；[复评-架构](评审/规则数据来源与复合来源-复评-架构-2026-10-22.md) / [复评-契约](评审/规则数据来源与复合来源-复评-契约-2026-10-22.md) / [复评-实现](评审/规则数据来源与复合来源-复评-实现-2026-10-22.md)（二轮：收敛 10 项缺口，§12.9 收口，附 10 条放行条件 R-1…R-10）
- **口径**：基线 `cecbab0d`；独立复核抽查 21 条断言 → 19 成立 / 2 部分成立 / 0 证伪；未改生产代码

### 2026-10-14（日出日落 BMS 自动化 + 多动作 + 风险二级确认：设计与交互稿，**未实施**）

- **任务书（需求唯一事实源）**：[分析/任务书-日出日落与多动作改造-2026-10-14.md](分析/任务书-日出日落与多动作改造-2026-10-14.md)（需求边界 + 现状实测证据 + 硬红线；子代理不得改写需求，冲突记 O-x）
- **架构方案（提案，待拍板）**：[设计/自动化策略引擎-日出日落与多动作-方案.md](设计/自动化策略引擎-日出日落与多动作-方案.md)（日出日落后端纯函数计算 + 节点级坐标权威；多动作推荐 M1 独立子表；风险 4→2 级收敛到 deviceaction 唯一枚举 + R1-R4 防漂移门禁；C5「自动路径静默 failed_dispatch」四步消除；含 9 项待裁决 O-x 与三段可失败验收）
- **选型（提案）**：[分析/日出日落天文计算选型-2026-10-14.md](分析/日出日落天文计算选型-2026-10-14.md)（NOAA/Meeus 简化式自实现，零新增依赖，分钟级精度；极昼/极夜显式状态且禁止 clamp）
- **交互设计稿 + 可运行 demo（提案）**：[../designs/automation-sunrise-mos/README.md](../designs/automation-sunrise-mos/README.md)（含单文件离线 demo 与 10 张 chromium 实拍截图）
- ⚠️ **本批只产出设计与原型，生产代码零改动**；所有依赖编译/跑测的验收项标注为「实施阶段门禁」，未运行验证（本机 go 1.26.0 < go.mod 要求的 1.26.5，且 GOMODCACHE 不可写）

### 2026-09-24（移动端触控目标实测审计）

- **移动端触控**：[分析/移动端触控目标实测审计-2026-09-24.md](分析/移动端触控目标实测审计-2026-09-24.md)（23 路由 / 423 可点控件实测：不等 44px 计 180，其中真缺陷 50〔自研页头图标 16×16 等〕/ 规范例外 24 / 待定 106；含 dev-prod CSS 级联分歧根因）

### 2026-09-23（功能 UI/UX 合并精简优化审计）

- **功能盘点**：[分析/功能模块与业务功能实测盘点-2026-09-23.md](分析/功能模块与业务功能实测盘点-2026-09-23.md)（178 端点 / 159 API 导出 / 51 无前端消费端点 / 9 条 FR 偏差 / 孤儿与不可达三张表）
- **UI 与信息架构**：[分析/前端功能UI分类与信息架构实测审计-2026-09-23.md](分析/前端功能UI分类与信息架构实测审计-2026-09-23.md)（41 view / 40 组件复用矩阵 / 9 文件 4629 行不可达子树 / 13 条合并精简候选）
- **操作流程**：[分析/核心操作流程合理性审计-2026-09-23.md](分析/核心操作流程合理性审计-2026-09-23.md)（12 条核心任务逐步走查：合理 0 / 可优化 7 / 不合理 5，C1-C12 候选）
- **语义一致性**：[分析/前端语义与命名一致性审计-2026-09-23.md](分析/前端语义与命名一致性审计-2026-09-23.md)（11 组术语冲突 / 6 组状态冲突 / 10 项前后端字段不一致）
- **独立复核**：[分析/功能与UIUX优化方案独立复核-2026-09-23.md](分析/功能与UIUX优化方案独立复核-2026-09-23.md)（24 条抽样复算 83.3% 成立；撤回 1 条、降级 4 条、8 条高风险误判）
- **总报告与计划**：[分析/功能UIUX合并精简优化总报告与分阶段计划-2026-09-23.md](分析/功能UIUX合并精简优化总报告与分阶段计划-2026-09-23.md)（6 问题族 / Phase 0-4 分阶段计划 / 12 条任务地图 / 风险登记与回滚）
- **契约评审（Phase 0.4，待裁决）**：[设计/契约评审-同名异物与双值状态-2026-09-23.md](设计/契约评审-同名异物与双值状态-2026-09-23.md)（`hardware_id` 三处同名异物〔复测由 2 处升为 3 处〕/ `active|online` 双值状态；含候选方案、执行前置条件与复跑判据）

### 2026-09-23 后续执行批次（Phase 0-2 闭环）

- **菜单 IA**：14 项平铺 → **5 组**（总览 / 设备与通道 / 数据 / 自动化与通知 / 运维，默认展开以保键盘可达）
- **门禁改造**：菜单门禁改为 submenu-aware（规模从模型派生、不变量从 DOM 判定），解锁后续分组类改动
- **死代码清理**：已删 **826 行**（GaugeChart / GPIOPinRow / PWMChannelRow / ParserBrowser）；剩余 NodeDetail + ChannelPanel 需先迁移 5 个 spec 的语义
- **修复项**：4 处死入口清零、告警「全部标记已读」必 400、GPIO/PWM 直控接线、A5/G2/G5/G7 接线、G10 破坏性确认补齐、F3 三态收敛

### 2026-09-13（负债盘点 + UI/UX 全站审计）

- **负债盘点**：[分析/未发布产品负债盘点-2026-09-13.md](分析/未发布产品负债盘点-2026-09-13.md)（逐条实测；已闭环 4 条，新发现设计债 D-1..D-6、实现债 I-1..I-10、契约债 T-0..T-5）
- **UI/UX 全站审计**：契约 [分析/UIUX审计契约-2026-09-13.md](分析/UIUX审计契约-2026-09-13.md)（三合一取证：截图 + DOM 度量 + 代码锚点）+ 四域报告共 3882 行 / 474 张截图，合并结论 [分析/UIUX审计合并结论与优化方案-2026-09-13.md](分析/UIUX审计合并结论与优化方案-2026-09-13.md)
- **审计发现**：76 条（阻断 3 / 高 25 / 中 33 / 低 15），去重后 18 个问题族。3 个阻断项均由主控独立复现
- **外发通知通道设计**：[设计/外发通知通道.md](设计/外发通知通道.md)（通用 webhook + 出站基础设施 + 可观测性；QQ/企微作预设模板）
- **方法论产出**：审计探针 `frontend-shared/tools/uiux-audit.mjs`（可复用）；契约 §2 记录四个探针盲区与三条反直觉教训

### 2026-09-12（场景仿真验证层）

- **新增跨模块方案**：[设计/场景仿真验证框架.md](设计/场景仿真验证框架.md)（v1.9，harness 契约/命名空间/哨兵窗口/变异表 M1–M7）、[设计/自动化引擎场景仿真验证.md](设计/自动化引擎场景仿真验证.md)（v2.1，自动化专项 66 场景/变异表 A1–A8/产品缺陷记录）
- **实现**：`backend/simulation/{harness,catalog}`（真实 `cmd/server` 子进程 + 真实 PG `ehome_sim_*` + 真实 EMQX + `pkg/frame` 真实帧），入口 `simulation_test.go`，`make test-scenarios`
- **覆盖**：133 场景 / 24 域全绿，其中自动化引擎专项 66 场景；变异验收 A1–A7 全部 RED 并还原
- **产出**：本轮在真实组合根上暴露并修复 10 项产品缺陷（含 P0「全新部署后自动 device_action 静默失效」、P1「节点删除后无法重新注册」、P1「/metrics gzip 畸形体致告警失明」）

### 2026-08-22（文档体系重建 v2.0）

- **重建全部文档**：101 份旧文档逐份阅读（判定：归档 37 / 并入 47 / 重写 17 / 删除 2）→ 收敛为 33 份每主题唯一的新体系
- **规范升级**：[规范/文档规范.md](规范/文档规范.md) v2.0——模块文档三合一（设计+实现+验收）、新增测试/目录定义、删除重构/目录
- **新模块文档**：认证授权（单主体基线）、节点（proto 2.6）、通道（GPIO 剥离）、设备配置、边缘设备（v3.3 对齐）、边缘设备控制（ChannelCmdV2）、数据生命周期、数据采集与数据链路、固件OTA、通知中心、系统监控、同步机制
- **新方案/协议**：[二进制帧协议](协议/二进制帧协议.md)（LogStream 字段补全 + 三 topic）、嘉佰达BMS协议与门禁、设备厂商协议集、边缘设备控制、多总线事件驱动、GPIO/PWM 外设直控、DMA 资源管理、ESP32 固件架构、ESP32 日志流
- **v3.4 已落地**【架构评估与优化路线图 + 架构优化实施计划](设计/架构评估与优化路线图.md)：（任务 A 时序化 5/5、B Redis 退役 4/4、C 告警引擎 3/4）、D 文档一致性随本体系重建收敛
- **归档**：37 份历史文档 → [archive/](archive/)（评审/计划/被取代设计/报告）

### v3.3（2026-08-05 之前）

- 边缘设备数据生命周期（逻辑设备身份 / 合并追溯 / retention）— [设计/边缘设备数据生命周期.md](设计/边缘设备数据生命周期.md)
- Driver 注册单一化 — 并入 [设计/边缘设备控制.md](设计/边缘设备控制.md)

### v3.0

- GPIO/PWM 外设控制重构（从通道剥离，PeriphCmd/PeriphRsp）— [设计/GPIO与PWM外设控制.md](设计/GPIO与PWM外设控制.md)

### v2.7

- 多总线事件驱动与动态接口分配 — [设计/多总线事件驱动架构.md](设计/多总线事件驱动架构.md)

## 术语速查

| 概念 | 正确术语 | 禁用旧名 |
|------|---------|---------|
| ESP32 物理设备 | **节点 (Node)** | 采集器、Collector |
| 总线通信端口 | **通道 (Channel)** | —（GPIO/PWM 不是通道） |
| 设备型号定义 | **设备配置 (DeviceConfig)** | 设备模板、DeviceTemplate |
| 物理传感器/执行器实例 | **边缘设备 (EdgeDevice)** | 设备、Device |
| 数据归属身份 | **逻辑设备 (LogicalDevice)** | — |
| 低层命令序列 | **模板 (Template)** | — |
| 受控操作协议 | **ChannelCmdV2** | WriteCommand 业务控制 |
| 配置下发清单 | **配置清单 (ConfigManifest)** | — |

> 完整术语表: [设计/术语表.md](设计/术语表.md)

## 按角色阅读路径

### 新成员入门

1. [设计/术语表.md](设计/术语表.md) — 术语
2. [设计/概念模型.md](设计/概念模型.md) — 核心概念与不变量
3. [设计/功能需求总览.md](设计/功能需求总览.md) — 功能全景（FR-A~O）
4. [设计/总体设计.md](设计/总体设计.md) — 系统全貌
5. [协议/二进制帧协议.md](协议/二进制帧协议.md) — 通信协议
6. [规范/文档规范.md](规范/文档规范.md) — 文档规范

### 后端开发

1. [设计/总体设计.md](设计/总体设计.md) → 你负责域的模块文档（[设计/README.md](设计/README.md) 清单）
2. [实现/README.md](实现/README.md) — 代码地图 + 构建命令
3. backend/internal/{drivers,deviceaction,commandexec,datalifecycle,databus,nodemgr}/

### ESP32 嵌入式开发

1. [操作/ESP32刷机指南.md](操作/ESP32刷机指南.md) — 固件构建、发布与烧录
2. [设计/ESP32固件架构.md](设计/ESP32固件架构.md) — 固件架构
3. [设计/多总线事件驱动架构.md](设计/多总线事件驱动架构.md) + [设计/DMA资源管理设计.md](设计/DMA资源管理设计.md)
4. [协议/二进制帧协议.md](协议/二进制帧协议.md) — 帧协议与 frame_codec
5. [设计/固件OTA.md](设计/固件OTA.md) + [设计/ESP32日志流设计.md](设计/ESP32日志流设计.md)

### 前端开发

1. [规范/前端开发与UIUX设计规范.md](规范/前端开发与UIUX设计规范.md) — 前端强制规范
2. [实现/README.md](实现/README.md) — 代码地图
3. [分析/前端设计风格基线.md](分析/前端设计风格基线.md) — 风格 DNA
4. [分析/前端页面功能基线-节点页.md](分析/前端页面功能基线-节点页.md) — 节点页重设计基线
5. frontend-shared/src/{views,components,stores,api}/

### 部署运维

1. 项目根 [README.md](../README.md) — 快速开始 + 端口
2. [操作/认证与账户运维指南.md](操作/认证与账户运维指南.md) — 初始化/重置/排障
3. [操作/ESP32刷机指南.md](操作/ESP32刷机指南.md) — 固件构建、发布与烧录
4. [发布/README.md](发布/README.md) — 三端版本规则与平台/固件发布流程
5. 项目根 Dockerfile + docker-compose.yml + Makefile

## 归档说明

`archive/` 下为历史产出（已实施方案的原始设计、被取代方案、分支级验证记录、历史评审），仅供参考，**不作为当前开发依据**。当前开发以 `设计/` 和 `协议/` 为权威来源。

归档清单与理由见 archive/ 各子目录 + [规范/文档规范.md §7](规范/文档规范.md)。
