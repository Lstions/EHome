# 蓝牙本地管理（Web Bluetooth）

方案依据：`docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md` v0.2 §6 / §9.3 / §10。
页面在**浏览器里直连设备**（不依赖设备到后端的 mTLS 链路），用于本地配网、修改服务器地址、证书恢复与紧急运维。

## 入口与路由

- 路由：`/node/:id/ble`（name `NodeBleManage`，`frontend-shared/src/router/index.ts`；不进侧栏）。
- 入口：节点总览页头「蓝牙本地管理」按钮（`views/node/NodeOverview.vue`，`data-test="node-ble-entry"`）。
- `:id` 传 `node.node_id`（或数字 id），**仅用于**请求后端 `GET .../ble-auth-key` 换取密钥；
  握手 HMAC 里的 `node_id` 使用响应 `data.node_id`（设备真实 node_id），响应未带时退回
  设备广播名 `EHome-<node_id>` 里的完整 node_id，不使用路由参数（可能是数字 DB id 或截断名）。

## 浏览器要求（方案 §6.4）

| 要求 | 说明 |
|---|---|
| HTTPS / localhost | Web Bluetooth 与 WebCrypto（`crypto.subtle`）都只在安全上下文可用。非 HTTPS 时页面顶部给出明确提示并禁用连接按钮。 |
| 浏览器 | Chrome / Edge（Android、Windows、macOS、Linux、ChromeOS）。Linux 桌面可能需要 BlueZ 且开启 `chrome://flags/#enable-experimental-web-platform-features`。 |
| iOS | **所有 iOS 浏览器都不支持 Web Bluetooth**（Safari/Chrome/微信），页面明确提示改用 EHome App（原生 CoreBluetooth），协议/GATT 保持一致。 |
| 用户手势 | `navigator.bluetooth.requestDevice()` 必须由按钮点击触发（页面「扫描并连接」即如此）。 |
| 设备广播名 | `EHome-<node_id>`；连接后需选择广播名为该形式的设备。 |

## 后端接口依赖（task-4 契约）

```
GET /api/v1/nodes/:nodeId/ble-auth-key         （JWT，已登录用户）
200 -> { "code":0, "message":"", "data": { "node_id":"...", "ble_auth_key":"<32位hex>" } }
```

- 前端封装在 `src/api/nodeBleAuthKey.ts`（`nodeBleAuthKeyApi.get`），响应经 axios 拦截器解包后取 `data`。
- 密钥在 **握手阶段（AUTH_HELLO 之后、AUTH_PROOF 之前）** 获取，避免用户取消选设备时也触发请求；
  接口未就绪/403/格式非法（不是 32 位 hex）会收敛为 `api-error` 并在页面显示可执行原因，不会拿坏密钥去握手。
- 后端 task-4 负责生成/保存/轮换每设备 16 字节密钥，并保证返回形态；前端不缓存密钥。
  `data.node_id` 是握手 HMAC 的身份来源；若缺失，客户端退回广播名里的完整 node_id，
  两者都不可用时拒绝握手（`node-id-required`），不会拿路由参数凑数。

## 协议契约（与固件 `ble_proto.h` / `ble_auth.h` 对齐）

GATT（128 位 UUID）：service `e0a00001-7b5a-4c4e-9a00-000000000001`，
RX（Write with response）`...0003`，TX（Notify）`...0004`。

分片头 8 字节**小端**：`ver=1 | opcode | flags | seq | offset(u16) | total_len(u16)`，
flags bit0=FIRST、bit1=LAST；单条消息上限 2048 B；每片数据不超过 `ATT 载荷 - 8`；
Web Bluetooth 不暴露 MTU，默认按 20 B 分片（最小 MTU 23-3），配置更大而被拒时自动降到 20 B 整帧重发。
整条 TLV 帧首字节为 opcode，字段编码为 protobuf wire format（复用固件 frame_codec 风格）。

响应 opcode = 请求 opcode | 0x80；公共字段：1=request_id、2=status(0=OK/1=ERROR)；
error 字段：**普通命令在字段 3；AUTH_HELLO/AUTH_PROOF 在字段 4**（字段 3 留给 nonce/proof）。
payload 字段号（10 起）见 `src/services/ble/types.ts`。

命令（方案 §6.3，首期不含 OTA）：0x01 AUTH_HELLO、0x02 AUTH_PROOF、0x10 GET_INFO、0x11 GET_STATUS、
0x12 WIFI_SCAN、0x13 WIFI_SET、0x14 GET_LINK_CFG、0x15 SET_LINK_CFG、0x20 CERT_BEGIN、0x21 CERT_DATA、
0x22 CERT_COMMIT、0x23 CERT_STATUS、0x30 REBOOT、0x31 FACTORY_RESET。除 0x01/0x02 外未握手一律拒绝。

握手（HMAC-SHA256，WebCrypto）：
`client_proof = trunc16(HMAC(key, "EHOME-BLE-AUTH-V1" || node_id || client_nonce || device_nonce))`；
`server_proof = trunc16(HMAC(key, "EHOME-BLE-AUTH-V1" || node_id || device_nonce || client_nonce))`；
两方向 nonce 顺序相反，客户端校验 server_proof。密钥 16 B，nonce 16 B，proof 各取前 16 B。
`node_id` 优先取后端响应的 `data.node_id`，其次取设备广播名 `EHome-<node_id>` 的完整值，
与路由参数无关（`authKeyProvider` 推荐返回 `{ key, nodeId }`；只返回密钥时用广播名）。

证书上传字节流（CERT_BEGIN 的 total_len/sha256 对整条流）：
`[u16 ca_len][ca_pem][u16 cert_len][cert_pem][u16 key_len][key_pem]`（全部 little-endian），
**不含** ble_auth_key（设备保留现有密钥）。单份 PEM 上限 4096 B、整条流上限 16384 B、
单次 CERT_DATA ≤ 512 B；`slot_hint`：A=0、B=1、AUTO=0xFF（缺省即自动选非激活槽）。
CERT_COMMIT 由设备校验→试连→激活，失败自动回滚 ACTIVE 槽。

## 页面能力

- 连接/断开（自动握手，无需 PIN/按键/配对码），状态标签与可执行错误提示；
- 设备信息（GET_INFO）、运行状态（GET_STATUS）、WiFi 扫描/保存（重连）、服务器 host/port 读取/保存（重连）；
- 证书推送：选择 CA/设备证书/私钥文件 → 字节流 → 分片上传 → 进度条 → 结果；
- 重启；恢复出厂（`confirmDanger` 二次确认，默认保留证书槽与 BLE 鉴权密钥）。

## 连接可靠性（自动重试与诊断）

依据 `docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md` §6.7：

- **复用已选设备**：`BleTransport.connect({ reuseDevice?: true })`；首次连接由「扫描并连接」点击触发
  `requestDevice()`（用户手势），失败重试/重连复用同一个 `BluetoothDevice`，不再弹出选择框。
  `disconnect()` 清理 GATT 连接、断开监听与通知订阅但保留已选设备；页面每次点击「扫描并连接」都会新建
  client/transport，没有已选设备，仍必须重新 `requestDevice()`（不能绕过用户手势）。
- **重试状态机（最多 3 次尝试）**：仅对 GATT 连接失败、握手超时、瞬时 busy、握手期间断开重试；
  每次失败都会失败清理（pending/队列/通知订阅）并显式断开 GATT，按 500ms/1000ms 退避后复用设备重连，
  每次尝试重新握手（新的 client_nonce）。用户取消选择、不支持 Web Bluetooth、非安全上下文、
  鉴权密钥错误、API 错误等不重试。重试耗尽时错误文案给出「已尝试 N 次，最后原因：…」。
- **超时**：AUTH_HELLO / AUTH_PROOF 单次请求超时 5s（原 20s）；普通管理请求 8s；
  WiFi 扫描 20s、CERT_DATA 15s、CERT_COMMIT 30s 保持不变。
- **诊断事件**：`BleClient.onDiagnostic`（或构造选项）回调 `{ stage, attempt, elapsedMs, message }`，
  `stage` 为 `request-device | gatt-connect | discover | subscribe | handshake | retry`，
  `attempt` 为 1 起的尝试序号（retry 事件表示刚失败的那次尝试），`elapsedMs` 自本次 `connect()` 起算；
  同时输出到浏览器 console（`[BLE] <时间> attempt=… stage=… elapsed=…ms`）。页面连接状态栏显示当前阶段 /
  重试进度（`data-test="ble-diagnostic"`），不再为每次重试弹 toast。
- 原有的请求串行队列（同一时刻一个完整请求）、GATT busy 有限重试（80/160/320ms）与错误映射保持不变。

## 测试与构建

```bash
cd frontend-shared
pnpm vitest run src/services/ble src/views/device-ble src/views/node/__tests__/NodeBleEntry.spec.ts \
  src/api/__tests__/nodeBleAuthKey.spec.ts src/router/__tests__/uiuxRouteCoverage.spec.ts
pnpm typecheck
pnpm build
```

服务层（`src/services/ble/`）与页面测试均在 Node/happy-dom 下运行；真实 BLE 只能在支持 Web Bluetooth 的
浏览器 + 真机验证（真机验收见方案 §9.3）。

## 未包含 / 后续

- BLE OTA（0x40/0x41/0x42）首期不实现（方案 §6.6）。
- 网页端不发起系统配对（SMP）；鉴权是应用层 HMAC 双向握手。
- 证书文件在页面侧只做大小与十六进制密钥校验，PEM 合法性由设备 `cert_store` 校验并在出错时返回原因。
