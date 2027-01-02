# EHome Techfine 只读协议补全与安全修复（2027-01-02）

> 状态：**已实现、已提交并推送**：功能提交 `7f7979fd` 已推送至 `origin/main`（基线 `54a7463c`，后端 9 个修改 + 6 个新增 Go 文件；前端 9 个修改 + 3 个新增文件；文档同步更新）。
> 范围：第一阶段只读能力补全 + 工作模式写入安全修复 + 前端显示同步。**未向真实逆变器发送任何写/设置/控制/复位帧**；测试仅运行本地单元测试与构建。
> 方案与协议依据：`analysis/EHome_补全方案.md`、`analysis/GB3024_全量只读协议参考.md`、`analysis/GB3024_协议补充_实测.md`、`analysis/EHome_machine_type_design.md`（工作区分析目录）。

## 1. 变更概览

| 类别 | 内容 |
|------|------|
| H 系列只读扩展 | 末尾追加 4 条命令：`QPRTL`、`HIMSG2`、`HEEP2`、`HBMS2`（`read_protocol_type` / `read_power_info` / `read_eeprom2` / `read_bms2`），原有 11 条顺序不变 |
| PI30 只读协议 | 新增 14 条带 CRC16/XMODEM 校验的只读查询（`read_pi30_*`），发送与应答 CRC 均校验，CRC 错/截断即拒绝 |
| 已有命令字段补全 | HOP / HGRID / HBAT / HGEN / HSTS / HEEP1 新增字段与传感器；旧字段名、单位、顺序保持兼容 |
| 机型安全 | QPRTL 解析出 `machine_type`（A/B/C/D/F/Unknown）；HEEP1 的工作模式/充电优先只输出原始码；`set_work_mode` 显式 gated，禁止发送 |
| 下游集成 | `ControlActions` / `GetCommandTemplates` / `ParseDataWithCommand` / `VerifyControlAction` / `GetSensorDefinitions` / 形状规则 / `deviceaction` 断言同步 |
| 新增文件 | `inverter_techfine_extra.go`（+test）、`inverter_techfine_pi30.go`（+test）、`inverter_techfine_machine.go`（+test） |
| 前端显示 | 新增 161 个 Techfine 传感器中文标签/单位；逆变器页新增「扩展读数」卡与 HSTS 扩展状态胶囊；29 条只读动作全部归入「读取信息」；历史图表接入 HGRID/HOP 扩展字段；`machine_type_context_required` 可用性指引 |

## 2. H 系列新增命令（追加在旧 11 条之后）

| 动作 ID | 查询帧 | 应答样本 | 说明 |
|---------|--------|----------|------|
| `read_protocol_type` | `QPRTL\r` | `(HPVINV02` | 产出 `protocol_type`（字符串）与 `machine_type`（B） |
| `read_power_info` | `HIMSG2\r` | `(06200 07500 06200 06200 000000000000000000000000` | `rated_inverter_power`、`rated_mppt_power`、`ac_power_capability`、`fourth_power_value`（第四值含义待确认） |
| `read_eeprom2` | `HEEP2\r` | 15/17 字段兼容 | `eeprom2_*`：双输出/并机、电池均衡、返回电压与恢复延时等；15 字段为本机格式，17 字段厂商额外输出 `eeprom2_second_output_recovery_voltage` 与 `_ss` |
| `read_bms2` | `HBMS2\r` | 3 字段本机 / ≥7 字段厂商 | `bms2_remaining_capacity`、`bms2_nominal_capacity`、`bms2_display_mode`；厂商格式额外输出最高/最低单体电压与位置 |

### 2.1 已有命令字段补全（只新增，不改变旧语义）

- **HGRID**：`grid_loss_voltage_high` / `grid_loss_voltage_low` / `grid_loss_frequency_high` / `grid_loss_frequency_low`。
- **HOP**：`output_dc_component`、`output_internal_power`（厂商读作额定功率，标注待确认）、`output_inductor_current`。
- **HBAT**：`battery_string_count`、`battery_flags`（原始串）。
- **HGEN**：`system_date`（YYMMDD 字符串）、`system_time`（HH:MM 字符串）。
- **HSTS**：扩展状态串前 11 位输出 `status_parallel_count`、`status_grid_tie_flag`、`status_parallel_role`、`status_main_relay`、`status_second_output`、`status_bms_comm_fault`、`status_temp_sensor_fault`、`status_led_ac`、`status_led_inverter`、`status_led_charge`、`status_led_alarm`。
- **HEEP1 packed（21 字段）**：`fields[18]` → `eeprom_grid_tie_current`（010，单位/编码待确认）；`fields[19]` → `eeprom_grid_tie_function`（0/1 布尔）；`fields[20]` 未知尾部忽略。
- 新增传感器的中文标签、单位、ValueType 已加入 `GetSensorDefinitions()`。

## 3. PI30 只读协议（14 条）

| 动作 ID | 查询 | | 动作 ID | 查询 |
|---------|------|---|---------|------|
| `read_pi30_protocol_id` | `QPI` | | `read_pi30_ratings` | `QPIRI` |
| `read_pi30_model` | `QMN` | | `read_pi30_flags` | `QFLAG` |
| `read_pi30_firmware` | `QVFW` | | `read_pi30_beqi` | `QBEQI` |
| `read_pi30_firmware2` | `QVFW2` | | `read_pi30_charge_currents` | `QMCHGCR` |
| `read_pi30_mode` | `QMOD` | | `read_pi30_utility_charge_currents` | `QMUCHGCR` |
| `read_pi30_warnings` | `QPIWS` | | `read_pi30_device_id` | `QID` |
| `read_pi30_status` | `QPIGS` | | `read_pi30_serial_number` | `QSID` |

- 发送帧：命令 ASCII + CRC16/XMODEM（**高字节在前**，CRC 字节为 `0x28` / `0x0D` / `0x0A` 时 +1）+ `\r`；不发送 `(`。
- 应答帧：以 `(` 开头，去掉末尾 2 字节 CRC + CR 后校验 CRC；CRC 不匹配、截断、字段数/格式不符一律返回错误，不静默采信。
- `QPI` 真实帧示例：`28504933309a0b0d`；测试样本来自 2027-01-02 只读抓包（`analysis/real_inverter_pi30.json`），`QID`/`QSID` 用等长全零脱敏。
- `QID`/`QSID` 这类设备标识按字符串输出，不做数值化；不写入日志。

### 3.1 机型识别与工作模式安全（Phase 1）

- `TechfineMachineType`：`A/B/C/D/F/Unknown`；QPRTL 映射：`HPVINV01→A`、`HPVINV02/05→B`、`HPVINV03→C`、`HPVINV04→D`、`HPVINV08→F`，其他未知。
- **HEEP1 的 `eeprom_work_mode`、`eeprom_charge_priority` 只输出原始数值码（0..3）**，不再写死 UTI/SUB/SBU 或 CUT/CSO/SNU/OSO 标签：同一数字在不同机型上含义不同（本机 HPVINV02 的 HEEP1[0]=1 应为 SBU，旧代码显示 SUB）。
- **`set_work_mode` 已 gated**：`AvailabilityCode = machine_type_context_required`，Reason 写明需要每设备 QPRTL 机型上下文；`Encode` 无条件返回 `ErrTechfineMachineUnknown` 包装错误；`deviceaction` 中 `Enabled=false`，`CompileControlActionPlan`、`VerifyControlAction`、回读测试均要求失败。
- 遵守单例约束：**没有在 driver 中保存全局可变机型状态**（否则多台逆变器会串台）。机型仅作为每次 QPRTL 应答的 `machine_type` 传感器输出；写入侧的按设备机型上下文留待 Phase 2。
- 其他原有设置/维护动作（`power_on`、`set_output_voltage` 等）行为不变；`reset_system` 维持原有 gated 状态。

### 3.2 前端显示同步（2027-01-02）

此前只做了后端驱动，本轮补齐 `frontend-shared` 的显示与交互：

- **传感器标签/单位**：`src/utils/sensor.ts` 的 `sensorNameMap` / `sensorUnitMap` 增加 161 个 Techfine 传感器（全部新增 H 扩展、PI30、HEEP2/BMS2/状态位，以及此前未映射的旧 HEEP1/HBMS 字段）；DataPanel、仪表盘、历史图表、节点卡片可直接显示中文标签与单位。PI30 标签去掉了冗余的「（PI30）」后缀（卡片内已有分组标题）。
- **逆变器详情页**：新增组件 `InverterExtraReadings.vue`（只有对应字段有值时才渲染），按组显示 HIMSG2 额定能力、HOP/HGRID 扩展、HEEP1 并网、HEEP2 第二组设置、HBMS2 第二组 BMS、PI30 实时状态与 QBEQI。
- **状态与告警卡**：`InverterStatusGrid.vue` 增加可选扩展状态行（QPRTL 机型、并机台数/角色、并网、主继电器、第二输出、BMS 通讯故障、温度传感器故障）；`InverterDetailPage.vue` 的告警计数同时计入这两个故障位。由于后端只输出原始枚举码，并机角色显示为「码 N」不猜中文含义。
- **只读动作入口**：`inverterOperationGroups.ts` 的「读取信息」从 11 条扩展到 29 条，新增 H 4 条 + PI30 14 条；未列入的动作原本会落入「其他操作」，现在全部正确归类。
- **可用性指引**：`src/utils/actionAvailability.ts` 增加 `machine_type_context_required`（`set_work_mode` gating 的用户可行动说明）与既有的 `observation_pending`（`reset_system`，顺带修复此前已存在的覆盖门禁失败）。
- **历史图表**：`historyChartGroups.ts` 的「电网」「输出」组加入 HGRID 丢失保护点与 HOP 输出扩展字段（它们来自默认启用的老命令，不增加空查询负担）。**PI30 不静态加入 history batch 列表**：PI30 新命令默认 `interval=0`，静态加 20+ 个 category 会让每次打开历史图都为未启用的传感器各发一次空查询；PI30 历史数据仍可在「数据」页（按实际 category 动态查询）查看，当前值在「扩展读数」卡显示。
- **前端测试**：新增 `InverterExtraReadings.spec.ts`、`inverterOperationGroups.spec.ts`，扩展 `InverterStatusGrid.spec.ts`、`sensor.spec.ts` 与 `HistoryChartSectionTabbed.spec.ts`（7 组，含新增 H 扩展 category）。

**已知限制（字符串类新传感器）**：`/latest-values` 契约只返回数值，现有存储没有 `StringValue` 列；`protocol_type`、`pi30_model/firmware/device_id/serial_number`、`system_date/time`、`battery_flags`、`eeprom2_*_window` 等字符串读数**不会出现在 latest-values / 扩展读数卡**。现有链路只把非空 `StringValue` 记入 INFO 日志（既有「原始数据退役」方案的已记录限制）；如需长期保存/前端展示需单独设计字符串存储，不在本次范围。

## 4. 独立审查与兼容性修正

独立只读审查（review 子代理）结论：可合并，无 P0；提出 3 项中低风险问题，均已在工作区修正并补回归测试：

| 编号 | 问题 | 处理 |
|------|------|------|
| M1 | 无命令上下文时，PI30 单字段应答（含二进制 CRC）会被 QPRTL 旧“任意单字段”形状规则误接，绕过 CRC 产出垃圾 `protocol_type` | QPRTL 无上下文兜底改为严格自证：单字段且必须是合法机型码格式且为已知 QPRTL 机型；`parseQPRTL` 自身也校验。新增 `TestTechfinePi30RepliesNotMisclassifiedAsQPRTLWithoutContext` |
| M2 | HEEP1 packed `fields[18]/[19]` 强校验会让其他固件的整帧失败，连带设置回读丢失 | 这两项改为**可选**：格式异常只跳过对应并网传感器，基础设置传感器仍返回；核心字段仍严格拒绝。新增 `TestTechfineMalformedExtendedFieldsDegradeGracefully` |
| M3 | HSTS 扩展状态串强校验可能误拒其他固件 | 扩展串不足 11 位/非数字时只跳过 `status_*` 扩展字段，核心故障/模式/告警仍返回；核心字段非法仍整帧拒绝 |

已知未处理低风险项（记录在案）：
- **L1**：HIMSG2 / HEEP2 / HBMS2 的形状判定主要基于本机唯一真机样本，其他固件格式可能被误拒；已尽量兼容已知的 15/17、3/≥7 字段变体。
- **L2**：`CountManifestCandidates` 与编码器候选在空 intervals + fallback 分支存在既有不一致，当前调用路径无影响。
- **L3**：旧文档（部分分析/协议文档）仍描述 11 条命令、旧的枚举标签与 POP00/01/02 映射；本文为最新实施记录，阅读旧文时以本文和源码为准。

## 5. 命令模板与兼容性

- 原有 11 条命令顺序、ID、默认轮询周期不变；新增 H 4 条与 PI30 14 条**全部追加在末尾**，`command_index` 不漂移。
- 新增命令 `DefaultIntervalMs = 0`，不会自动加入模板/清单；现有生产设备的 ConfigManifest 与模板数量不受影响。用户经 `PUT /api/v1/edge-devices/:id/commands` 显式启用后，配置同步的模板对账路径会创建对应模板。**注意**：节点固件 `MAX_TEMPLATES=16` 是既有容量上限，满额时启用新命令会被容量校验拒绝，需先停用/清理旧模板。
- 新命令的 `ControlActions` 均为 `Semantics: read`、`Risk: low`、`Enabled: true`；`reset_system` 和 `set_work_mode` 为显式 gated。

## 6. 修改文件清单

修改（9）：
- `backend/internal/drivers/inverter_techfine.go`
- `backend/internal/drivers/inverter_techfine_registry.go`
- `backend/internal/drivers/inverter_techfine_settings.go`
- `backend/internal/drivers/inverter_techfine_test.go`
- `backend/internal/drivers/inverter_techfine_invariants_test.go`
- `backend/internal/drivers/inverter_techfine_settings_test.go`
- `backend/internal/drivers/inverter_techfine_coordinated_test.go`
- `backend/internal/drivers/inverter_techfine_production_replay_test.go`
- `backend/internal/deviceaction/definition_test.go`

新增（6）：
- `backend/internal/drivers/inverter_techfine_extra.go` / `_test.go`
- `backend/internal/drivers/inverter_techfine_pi30.go` / `_test.go`
- `backend/internal/drivers/inverter_techfine_machine.go` / `_test.go`

前端修改（9）：
- `frontend-shared/src/utils/sensor.ts`
- `frontend-shared/src/utils/actionAvailability.ts`
- `frontend-shared/src/utils/__tests__/sensor.spec.ts`
- `frontend-shared/src/views/edge-device/inverter/InverterDetailPage.vue`
- `frontend-shared/src/views/edge-device/inverter/InverterStatusGrid.vue`
- `frontend-shared/src/views/edge-device/inverter/inverterOperationGroups.ts`
- `frontend-shared/src/views/edge-device/inverter/__tests__/InverterStatusGrid.spec.ts`
- `frontend-shared/src/views/edge-device/shared/historyChartGroups.ts`
- `frontend-shared/src/views/edge-device/shared/__tests__/HistoryChartSectionTabbed.spec.ts`

文档修改（2）：`docs/README.md`、`docs/分析/动作门禁台账.md`；新增本文档。

前端新增（3）：
- `frontend-shared/src/views/edge-device/inverter/InverterExtraReadings.vue`
- `frontend-shared/src/views/edge-device/inverter/__tests__/InverterExtraReadings.spec.ts`
- `frontend-shared/src/views/edge-device/inverter/__tests__/inverterOperationGroups.spec.ts`

## 7. 验证结果（2027-01-02，Lead 最终运行）

在 `F:\WorkSpace\EHome\backend` 下：

| 命令 | 结果 |
|------|------|
| `go test ./internal/drivers -count=1` | **ok**（全部 Techfine 及驱动测试通过） |
| `go test ./internal/ingest -count=1` | **ok** |
| `go test ./internal/deviceaction -run 'TestTechfineReadActionsExcludeUnverifiedWrites|TestSetActionRequiresTrustedVerifier' -count=1` | **ok** |
| `go build ./cmd/server ./cmd/ehomectl` | **ok** |
| `go vet ./internal/drivers ./internal/deviceaction ./internal/ingest` | **ok** |
| `git diff --check` | **ok** |

在 `F:\WorkSpace\EHome\frontend-shared` 下（安装依赖后）：

| 命令 | 结果 |
|------|------|
| `pnpm run typecheck`（`vue-tsc --noEmit`） | **ok**（exit 0） |
| `vite build`（直接调用 `node_modules/vite/bin/vite.js build`） | **ok**（✓ built in 1.67s；`pnpm run build` 包装脚本因本机会话 PATH 中没有 `pnpm` 命令而无法串起 typecheck，非代码问题） |
| 定向用例（7 个文件，含 ActionAvailabilityCoverage / sensor / InverterStatusGrid / InverterExtraReadings / inverterOperationGroups / InverterDetailPage / HistoryChartSectionTabbed） | **71 passed** |
| 完整 `vitest run` | **3313 passed / 13 failed / 1 skipped**（总计 3327）；13 个失败均为既有无关项：router hooks 超时与 `favicon` URL 环境问题（8）、FillContrastContract、placeholderDashGate、IconActionAccessibilityGate、LogHistoryPanel 源码换行匹配、MainLayoutSidebarScrollStability。已修复此前既有的 ActionAvailabilityCoverage 失败（补登记 `observation_pending`） |

已知环境限制（与本次改动无关，未修改）：
- Windows 下依赖 `testutil` 的包（如 `internal/commandexec`、`internal/api` 等）测试编译失败：`testutil/db.go:553:17: undefined: syscall.Kill`。
- `go test ./internal/deviceaction -count=1` 中 `TestRiskLevelFromDriverHasNoDefaultFallback` 因源码扫描器要求 LF 结尾 `\n}\n`，在 CRLF 工作区失败；定向 Techfine 用例通过。
- `internal/databus` 受 CGO sqlite stub 限制，未纳入本次验证。

## 8. 后续（Phase 2，需单独授权）

1. **按设备保存 QPRTL 机型上下文**（设备表/扩展配置），并把机型传入解析与写入编码路径；在此之前 `set_work_mode` 保持禁用。
2. 在机型上下文基础上重新实现 `set_work_mode` 的 POP 编码、回读校验与 UI 测试，再评审是否启用（B 型 SBU 与 A/C 型编码不同，不能用全局默认码表）。
3. HEEP2 相关设置动作（双输出/并机、电池均衡、返回电压/延时）与 BMS SOC 阈值、并网功能/电流等只读字段的写入动作；所有写动作仍需真实设备只读/回读证据和显式授权。
4. 对新增只读命令在真实生产设备上逐条回读核对（只读）；当前验证仅基于 2027-01-02 抓包样本与本地单测，**不是实机写验证**。
5. 按设备/固件差异补充 HIMSG2/HEEP2/HBMS2/QPRTL 未知格式的兼容样本。

## 9. 安全声明

- 本次未对生产逆变器发送任何设置、控制、复位或写 EEPROM 指令；仅基于既有只读抓包做本地测试与代码集成。
- 新增的 29 条只读动作均无副作用；所有写动作保持原有门禁或新增 gating，不因本次补全而绕过。
- 功能改动已提交（`7f7979fd`）并推送至 `origin/main`；本文档的提交状态更新单独提交。
