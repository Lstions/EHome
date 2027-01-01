# 蓝牙本地管理（Web Bluetooth）

方案依据：`docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md` v1.2 §6 / §9.3 / §10（BLE OTA 见 §6.6）。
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
RX（Write with response）`...0003`，TX（Notify）`...0004`，
BULK（Write Without Response，BLE OTA 数据通道）`e0a00005-7b5a-4c4e-9a00-000000000005`。

分片头 8 字节**小端**：`ver=1 | opcode | flags | seq | offset(u16) | total_len(u16)`，
flags bit0=FIRST、bit1=LAST；单条消息上限 2048 B；每片数据不超过 `ATT 载荷 - 8`；
Web Bluetooth 不暴露 MTU，默认按 20 B 分片（最小 MTU 23-3），配置更大而被拒时自动降到 20 B 整帧重发。
整条 TLV 帧首字节为 opcode，字段编码为 protobuf wire format（复用固件 frame_codec 风格）。

响应 opcode = 请求 opcode | 0x80；公共字段：1=request_id、2=status(0=OK/1=ERROR)；
error 字段：**普通命令在字段 3；AUTH_HELLO/AUTH_PROOF 在字段 4**（字段 3 留给 nonce/proof）。
payload 字段号（10 起）见 `src/services/ble/types.ts`。

管理命令（方案 §6.3）：0x01 AUTH_HELLO、0x02 AUTH_PROOF、0x10 GET_INFO、0x11 GET_STATUS、
0x12 WIFI_SCAN、0x13 WIFI_SET、0x14 GET_LINK_CFG、0x15 SET_LINK_CFG、0x20 CERT_BEGIN、0x21 CERT_DATA、
0x22 CERT_COMMIT、0x23 CERT_STATUS、0x30 REBOOT、0x31 FACTORY_RESET。除 0x01/0x02 外未握手一律拒绝。
BLE OTA 命令见下节。

未配置配网（节点页「添加节点」弹窗 `NodeProvisioningDialog`，方案 2026-12-31 §2/§5.4/§10）：新增 0x16 PROVISION（密文下发 WiFi/服务器/链路 PSK/ble_auth_key）、0x17 PROV_KEY_EXCHANGE（P-256 ECDH 公钥交换）。未配置模式（GET_INFO 字段 21 `caps` bit1=1）免 HMAC 握手，仅允许 GET_INFO / WIFI_SCAN / PROV_KEY_EXCHANGE / PROVISION；caps 缺失或 bit0=0 提示升级固件。会话密钥 `K_sess = HKDF-SHA256(salt=client_pub||server_pub, ikm=ECDH(priv,peer_pub), info="EHOME-BLE-PROVISION-V1"||node_id)`；PROVISION 请求 field1=request_id、field2=iv(12B)、field3=AES-256-GCM(cipher||tag)，AAD=`"EHOME-BLE-PROVISION-V1"||0x16||request_id_le32`；内层 TLV 10 ssid/11 password/12 host/13 port/14 psk(32B)/15 ble_auth_key(16B)。页面在点击手势内先 `navigator.bluetooth.requestDevice`（发现用 namePrefix=EHome-，重新配网用精确 name=EHome-<node_id>），再创建配网会话/获取配网材料并下发；配网材料只在内存使用、不缓存/不打印/不写 localStorage。

已配置设备重新配网（节点页「添加节点」弹窗（已是节点）或蓝牙本地管理页「重新配网」→ `NodeProvisioningDialog`）：单连接编排——若未握手 GET_INFO 返回 unauthorized 或 caps bit1=0，不重连，在同一 GATT 连接内用 `ble_auth_key` 走 AUTH_HELLO/AUTH_PROOF 双向握手，再用握手 nonce 派生 `K_sess = HMAC-SHA256(ble_auth_key, "EHOME-BLE-PROVISION-V1" || node_id || 0x00 || client_nonce || server_nonce)` 加密下发 PROVISION（与固件 `ble_auth_session_hmac_key` 对齐）；蓝牙本地管理页打开重新配网弹窗前会把数字 DB id 解析为真实 node_id，并静默断开、复位本页已有的 BLE 连接（避免与配网会话争用同一蓝牙适配器）。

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
- 固件升级（BLE OTA）：选择 `.bin` 裸镜像 → 显示文件名/大小/SHA-256/设备当前版本 → 二次确认 →
  进度/速度/耗时 → 取消 → 成功后提示重启（调用现有 REBOOT，不自动重连）；
- 重启；恢复出厂（`confirmDanger` 二次确认：清除 WiFi、服务器地址、链路 PSK 与 BLE 鉴权密钥，设备重启后需重新配网（在节点页「添加节点」或本页「重新配网」）；固件与 eFuse 密钥保留，旧证书固件的证书槽不清理）。
- 运维操作卡提供「重新配网」入口（页面其它 BLE 操作进行中或固件升级期间禁用）：点击后优先从已连接设备的握手身份/设备信息/广播名解析真实 `node_id`，否则用节点详情 API 解析数字 DB id；解析成功后先静默断开并复位本页已有 BLE 连接，再在本页打开 `NodeProvisioningDialog`（`src/components/node/NodeProvisioningDialog.vue`，传入真实 `node_id`）。已有节点调用 `POST /api/v1/nodes/:id/provisioning-bundle` 获取配网材料后按同一 BLE 逐环节校验流程下发，节点记录保持不变。

## 固件升级（BLE OTA，协议 0x40~0x43）

依据 `docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md` §6.6。前端实现位于
`src/services/ble/ota.ts`（编解码/分块/窗口状态机/SHA-256）、`bleClient.ts`（`otaBegin` /
`otaStatus` / `otaEnd` / `otaAbort` / `uploadFirmware`）与 `views/device-ble/components/FirmwareUpgrade.vue`。

### 控制命令（RX TLV，需已鉴权；响应 opcode = 请求 | 0x80，公共字段 1=request_id、2=status、3=error）

| opcode | 命令 | 请求字段 | 成功响应字段 |
|---|---|---|---|
| 0x40 | OTA_BEGIN | 2:total_size(varint)；3:sha256(ASCII hex64)；4:version(可选)；5:confirm(=1) | 10:chunk_max；11:window_bytes；12:max_image_size；13:partition_size |
| 0x41 | OTA_STATUS | — | 10:state；11:bytes_received；12:bytes_written；13:total_size；14:last_error |
| 0x42 | OTA_END | 2:sha256(可选；不传时沿用 BEGIN 的 sha256) | 10:verified(1=通过)；11:bytes；12:version |
| 0x43 | OTA_ABORT | — | 10:aborted(1=已终止) |

- `state`：0 空闲、1 接收中、2 收尾/校验中、3 校验成功、4 失败、5 已终止。
- BULK 数据包 = `offset(uint32 little-endian) + data`，`data ≤ chunk_max`；不经过 TLV/分片。
- 只在前端已连接且已完成握手时发送；未鉴定/参数非法由设备返回 error。
- 失败/取消必须调用 `OTA_ABORT`（幂等）；`OTA_END` 返回 verified=1 且 bytes=total_size 才算成功。

### 数据流与流控

- `uploadFirmware(file, callbacks)`：本地校验（仅非空 `.bin`，不解包 `.ehfw`）→ WebCrypto 计算
  SHA-256 → 探测 BULK 可写长度 → `OTA_BEGIN` → 按 chunk 发送 BULK → `OTA_STATUS` 刷新进度 →
  收齐后 `OTA_END`。
- **BULK 探测**：连接阶段发现 BULK 特征（旧固件缺少 BULK 时普通管理功能仍可用，仅 OTA 报错）；
  首次上传前从 253 递减到 20 的候选写包探测（写失败取更小候选并缓存；重连后重新探测）。
  实际数据分片 = `min(设备 chunk_max, 探测长度 - 4)`。浏览器必须支持
  `writeValueWithoutResponse`；不支持时明确报 `unsupported`，不会降级成 RX 控制命令逐字节发送。
- **窗口**：每包发送前要求 `已发送 - 设备已接收 + 本包数据长度 ≤ window_bytes`；放不下时先发
  `OTA_STATUS` 获取 `bytes_received`/`bytes_written`，设备未推进则按间隔轮询，超过 15s 判超时。
  每个 BULK 包与命令共用 `BleClient` 的串行队列（同一时刻只有一个 GATT 操作），逐包 await。
- **进度**：`onProgress({ bytesSent, bytesReceived, bytesWritten, totalBytes, percent, speedBps, elapsedMs })`；
  `percent`/`speedBps` 以设备 `bytes_written` 为准；`onPhase` 依次为
  `begin/transfer/verify/done`（失败 `error`、取消 `aborted`）。
- **取消/失败**：`callbacks.signal`（AbortSignal）触发取消；失败或取消时若连接仍在则调用 `OTA_ABORT`，
  旧固件继续运行，可重新选择文件开始。连接断开时已发起的任务以 `disconnected` 结束，重连后需整包重传。
- **与其它操作互斥**：升级期间 `BleClient` 拒绝非 OTA 管理命令（`device-error` + `detail=ota-busy`）；
  页面同步禁用连接/断开、WiFi、服务器地址、证书、重启、恢复出厂等操作，仅保留进度与取消。
- **重启**：成功后页面提示“校验通过，需要重启生效”，用户确认后调用现有 `REBOOT`；不自动重连，
  重启后需重新连接确认新版本，并稳定运行约 30 秒完成新固件确认。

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

- 浏览器解包 `.ehfw` 与清单校验、断点续传（首期只接受 `.bin` 裸镜像，断连后整包重传）。
- 网页端不发起系统配对（SMP）；鉴权是应用层 HMAC 双向握手。
- 证书文件在页面侧只做大小与十六进制密钥校验，PEM 合法性由设备 `cert_store` 校验并在出错时返回原因。
