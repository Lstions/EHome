# 逆变器 / BMS 统一设备页 · 可交互设计稿（2026-12-16）

打开 [index.html](index.html) 或 [bms.html](bms.html) 查看（纯静态，无构建、无外部依赖）。两个页面共用 [design.css](design.css)，页头有「电池 BMS / 逆变器」切换。

## 页面

### 逆变器（index.html）

- 逆变器详情页的「运行总览 / 参数设置」页签；参数设置页含输出设置、电池设置、开关控制、维护操作。
- 可交互：读取条（重新读取）、分组切换、参数联调、开关切换、未应用修改汇总、确认对话框、逐项写入进度与回读结果、维护操作确认。
- 要点：当前值来自设备回读（HEEP1）；修改先进入本地草稿，统一应用；电池类型不是「自定义」时电压字段禁用；恒压充电电压必须高于浮充充电电压；3 个无回读开关不展示操作入口。

### 电池 BMS（bms.html）

- 保留当前 BMS 详情页全部现有功能：页头操作（同步到 HA / 刷新 / 编辑设备 / 删除）、SOC/剩余容量/总电压/电流指标卡、电量预测、MOS 直控（切换前确认、回读 fet_status）、保护状态 12 位明细、保护触发历史、电芯电压分布、温度探头、页面级时间窗、温度趋势 / SOC 与电流 / 历史趋势、轮询指令配置、按用途分组的受控操作与操作历史。
- 新增第二个页签「参数设置」：原「受控操作」里的参数与标定（保护参数、系统参数、内阻表、自定义属性、SN）迁入此页，沿用同一套读取当前值 → 编辑草稿 → 确认 → 整块写入并回读的流程；受控操作页保留非参数操作，并给出「去参数设置」入口。
- 可交互：页签切换、MOS 开关确认、操作分组展开/收起、时间窗切换、参数分组切换、修改后应用条与确认框、重新读取。

## 截图

`shots/` 下为 Playwright 实拍：

- 逆变器：`desktop-output.png`、`desktop-battery-dirty.png`、`desktop-confirm.png`、`desktop-result.png`、`desktop-switch.png`、`desktop-maintenance.png`、`mobile-battery.png`、`mobile-battery-dirty.png`、`mobile-confirm.png`
- BMS：`bms-overview.png`、`bms-mos-confirm.png`、`bms-settings.png`、`bms-settings-dirty.png`、`mobile-bms-overview.png`、`mobile-bms-cards.png`

## 说明

- 这是**设计稿**，不是生产代码；数据为演示数据，接口均为本地模拟。
- 重拍截图：`node capture.mjs`（需要 Chromium 与 playwright-core）。
- 设计说明、协议清点、接口与目录结构见 [docs/设计/逆变器参数与开关控制-2026-12-16.md](../../docs/设计/逆变器参数与开关控制-2026-12-16.md)。
