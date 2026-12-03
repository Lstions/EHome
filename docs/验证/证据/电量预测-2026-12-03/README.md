# 电量预测卡 · Docker 沙箱视觉验证（2026-12-03）

## 验证目标

不是"单元测试能不能过"，而是把**构建产物**放进真实页面，用浏览器确认：

1. 预测卡作为 BMS 详情页的一等卡片渲染（卡片基座 / 卡头 / 间距与 MOS、保护卡一致）；
2. 五种状态文案与预期一致：高可信 / 低可信（仅供参考）/ 已达目标 / 不可用 / 请求失败；
3. 防误导约束在真实 DOM 上成立："已达目标"与"不可用"绝不出现「不足 1 分钟」；
4. 桌面 1440×900 与移动 390×844 两档布局都不溢出、不挤压。

## 环境（一次性容器）

| 项 | 值 |
|---|---|
| 沙箱工具 | `skills/devops/docker-sandbox-verify/scripts/sandbox.sh` |
| 镜像 | 临时本地镜像 `dsbx-ehome-chrome:local`（node:24-bookworm-slim + Chromium 运行库 + Noto CJK 字体），验证后已删除 |
| 源码 | 只读挂载并复制进容器；构建在容器内 `/tmp/work` 的副本里进行 |
| 浏览器 | 只读挂载宿主 Playwright Chromium 1228（Chrome for Testing 149） |
| 网络 | bridge（浏览器需 `navigator.onLine=true`，否则页面顶部会出现与业务无关的"网络已断开"横幅） |
| 权限 | root（安装运行库需要），`--cap-drop ALL`、无宿主 docker socket |
| 依赖 | 宿主 `frontend-shared/node_modules` 只读挂载；Vite 用 `--configLoader native` 避免写入只读目录 |

## 命令

```bash
bash skills/devops/docker-sandbox-verify/scripts/sandbox.sh \
  --image dsbx-ehome-chrome:local --no-pull \
  --src .dsbx-evidence/visual-stage --root \
  --network bridge --memory 2g --cpus 2 --pids 2048 --timeout 900 \
  --mount $PWD/frontend-shared/node_modules:/node_modules:ro \
  --mount ~/.cache/ms-playwright:/ms-playwright:ro \
  --mount $PWD/.dsbx-evidence/visual-sandbox-run/shots:/out:rw \
  --evidence-dir $PWD/.dsbx-evidence/visual-sandbox-run \
  -- sh /tmp/work/run.sh
```

容器内 `run.sh`：构建前端 → 启动静态服务器 → Playwright 注入 JWT 与 API mock →
打开 `/edge-device/14` → 按状态等待卡片文案 → 截图 + 断言。

## 结果

```
RESULT: pass
EXIT: 0
CLEAN: yes
DURATION_S: 14
```

- 10 张截图（5 状态 × 2 视口）全部通过断言；
- 容器、卷、网络已复核清空（`CLEAN: yes`）；
- 每张截图对应的卡片文本见 `.dsbx-evidence/visual-sandbox-run/shots/results.json`。

## 本轮视觉验证发现并修复的问题

首次运行时卡片**没有卡片基座**：predicted 内容直接散落在页面背景上（无边框、无内距、
卡头与数值挤在一起）。根因是 BMS 详情页的卡片基座收在 `components/bmsDetail.shared.css`，
按约定由每个卡片子组件以 `<style scoped src>` 各自引入；新卡片漏了这一步。
已在 `BmsForecastCard.vue` 末尾补上，复跑后与 MOS/保护卡视觉一致。

> 这也是"模板/单测都过、界面仍然错"的典型：单测不加载 CSS，只有真实浏览器能发现。

## 局限

- API 为 Playwright 拦截的固定夹具（字段形状逐字对齐 handler），**不是**真实后端；
  后端取数与算法由 `internal/api/energy_forecast_sqlite_test.go` 等测试覆盖。
- WebSocket 未连接（静态托管无 WS 服务），页头显示「离线」标签；与预测卡无关。
- 截图中的设备名带「（沙箱假数据）」后缀，避免被误当成生产截图。

## 截图

| 文件 | 状态 |
|---|---|
| [01-desktop-data-high.png](01-desktop-data-high.png) | 桌面整页 · 放电高可信（1 小时 30 分） |
| [02-desktop-data-low.png](02-desktop-data-low.png) | 低可信 · 仅供参考 + 波动区间 |
| [03-desktop-at-target.png](03-desktop-at-target.png) | 已达目标 · 不再显示「不足 1 分钟」 |
| [04-desktop-unavailable.png](04-desktop-unavailable.png) | 不可用 · 展示服务端原因 |
| [05-desktop-error.png](05-desktop-error.png) | 请求失败 · 错误条 + 重试 |
| [06-mobile-data-high.png](06-mobile-data-high.png) | 移动整页 · 390×844 |
| [07-mobile-at-target.png](07-mobile-at-target.png) | 移动 · 已达目标 |
