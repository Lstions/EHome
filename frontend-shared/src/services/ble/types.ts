/**
 * Web Bluetooth 本地管理协议常量与类型。
 *
 * 依据：docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md §6.2 / §6.3，
 * 以及主控 2026-12-17 的协议协调定稿（字段号、响应 opcode = 请求 opcode | 0x80、
 * 8 字节分片头小端、HMAC-SHA256 双向握手、证书字节流 little-endian 长度前缀）。
 * 证书槽字段/证书命令仅旧证书固件兼容：纯 PSK 固件不返回 GET_INFO 字段 16/17，
 * 且 CERT_* 返回 unsupported。
 *
 * 本文件只放**协议常量与纯数据类型**：不引用浏览器 API、不发请求。
 * 这样协议编解码可以在 Node（vitest）里被完整单测覆盖。
 */

/** GATT 服务与特征 UUID（方案 §6.2，128 位自定义 UUID）。 */
export const BLE_GATT = {
  /** EHome 本地管理服务 */
  service: 'e0a00001-7b5a-4c4e-9a00-000000000001',
  /** Read：设备信息/状态静态描述（首期查询走 GET_INFO，本特征保留不读） */
  info: 'e0a00002-7b5a-4c4e-9a00-000000000002',
  /** Write with response：管理命令请求（分片） */
  rx: 'e0a00003-7b5a-4c4e-9a00-000000000003',
  /** Notify：响应/事件/进度 */
  tx: 'e0a00004-7b5a-4c4e-9a00-000000000004',
  /** Write Without Response：BLE OTA 批量数据通道（4 字节 offset + data；见 ota.ts） */
  bulk: 'e0a00005-7b5a-4c4e-9a00-000000000005',
} as const

/** 设备广播名前缀：`EHome-<node_id>`（方案 §6.4 交互流程）。 */
export const BLE_DEVICE_NAME_PREFIX = 'EHome-'

/** 管理命令 opcode（方案 §6.3 首期命令集）。 */
export const BLE_OPCODES = {
  AUTH_HELLO: 0x01,
  AUTH_PROOF: 0x02,
  GET_INFO: 0x10,
  GET_STATUS: 0x11,
  WIFI_SCAN: 0x12,
  WIFI_SET: 0x13,
  GET_LINK_CFG: 0x14,
  SET_LINK_CFG: 0x15,
  /** 未配置配网：加密下发 WiFi/服务器/PSK/ble_auth_key（§10）。 */
  PROVISION: 0x16,
  /** 未配置配网：ECDH P-256 公钥交换（仅未配置模式开放）。 */
  PROV_KEY_EXCHANGE: 0x17,
  CERT_BEGIN: 0x20,
  CERT_DATA: 0x21,
  CERT_COMMIT: 0x22,
  CERT_STATUS: 0x23,
  REBOOT: 0x30,
  FACTORY_RESET: 0x31,
  OTA_BEGIN: 0x40,
  OTA_STATUS: 0x41,
  OTA_END: 0x42,
  OTA_ABORT: 0x43,
} as const

export type BleOpcode = (typeof BLE_OPCODES)[keyof typeof BLE_OPCODES]

/** 响应 opcode 偏移：响应 opcode = 请求 opcode | 0x80。 */
export const BLE_RESPONSE_OPCODE_OFFSET = 0x80

/** 响应 status（字段 2）。 */
export const BLE_STATUS = {
  OK: 0,
  ERROR: 1,
} as const

export type BleStatus = (typeof BLE_STATUS)[keyof typeof BLE_STATUS]

/**
 * 响应公共字段号（协调定稿）：
 *   1 = request_id(varint)、2 = status(varint)、3 = error(str, 可选)。
 * 后续 payload 字段号从 10 开始（见下方各命令字段表）。
 */
export const BLE_RESPONSE_FIELDS = {
  requestId: 1,
  status: 2,
  error: 3,
  /**
   * AUTH_HELLO / AUTH_PROOF 响应把 error 放在字段 4（字段 3 留给 nonce/proof）。
   * 与固件 ble_proto.h 的 BLE_F_AUTH_ERROR 一致。
   */
  authError: 4,
} as const

/** 请求公共字段：1 = request_id(varint)。 */
export const BLE_REQUEST_FIELDS = {
  requestId: 1,
} as const

/** 分片头常量（8 字节小端：ver(1) opcode(1) flags(1) seq(1) offset(u16) total_len(u16)）。 */
export const BLE_FRAGMENT = {
  /** 分片头版本 */
  version: 1,
  /** 分片头长度（字节） */
  headerSize: 8,
  /** 首片标志 */
  flagFirst: 0x01,
  /** 尾片标志 */
  flagLast: 0x02,
  /** 单条消息重组上限（超过即丢弃并回 ERROR） */
  maxMessageBytes: 2048,
  /** 默认每个 GATT 写入的有效载荷（保守值 20 = BLE 最小 MTU 23 - 3） */
  defaultChunkBytes: 20,
} as const

/** 握手 HMAC 的域分隔前缀（方案 §6.2）。 */
export const BLE_AUTH_PREFIX = 'EHOME-BLE-AUTH-V1'

/** BLE 鉴权密钥长度（字节，16 字节 = 32 位 hex）。 */
export const BLE_AUTH_KEY_BYTES = 16

/** 握手 nonce 长度（字节）。 */
export const BLE_AUTH_NONCE_BYTES = 16

/** 握手 proof 长度（字节，取 HMAC-SHA256 前 16 字节）。 */
export const BLE_AUTH_PROOF_BYTES = 16

/** 配网会话域分隔串（未配置 ECDH 与已配置 HMAC 两种会话共用）。 */
export const BLE_PROVISION_DOMAIN = 'EHOME-BLE-PROVISION-V1'
/** 配网会话密钥长度（HKDF-SHA256 输出 32 字节，供 AES-256-GCM 使用）。 */
export const BLE_PROVISION_KEY_BYTES = 32
/** ECDH P-256 未压缩公钥长度（0x04 || X || Y）。 */
export const BLE_ECDH_PUBLIC_KEY_BYTES = 65
/** PROVISION 请求 IV 长度（AES-GCM 12 字节）。 */
export const BLE_PROVISION_IV_BYTES = 12
/** AES-GCM 认证标签长度（16 字节，附在密文末尾）。 */
export const BLE_PROVISION_TAG_BYTES = 16
/** 链路 PSK 长度（32 字节）。 */
export const BLE_LINK_PSK_BYTES = 32

/** AUTH_HELLO 请求字段：2 = client_nonce(bytes16)。 */
export const AUTH_HELLO_REQUEST_FIELDS = { clientNonce: 2 } as const
/** AUTH_HELLO 响应字段：3 = device_nonce(bytes16)。 */
export const AUTH_HELLO_RESPONSE_FIELDS = { deviceNonce: 3 } as const
/** AUTH_PROOF 请求字段：2 = client_proof(bytes16)。 */
export const AUTH_PROOF_REQUEST_FIELDS = { clientProof: 2 } as const
/** AUTH_PROOF 响应字段：3 = server_proof(bytes16)。 */
export const AUTH_PROOF_RESPONSE_FIELDS = { serverProof: 3 } as const

/** GET_INFO 响应字段（0x90）。字段 16/17 仅旧证书固件上报；纯 PSK 固件省略。 */
export const INFO_FIELDS = {
  nodeId: 10,
  hwModel: 11,
  fwVersion: 12,
  uptimeSec: 13,
  wifiState: 14,
  linkState: 15,
  /** 旧证书固件：证书槽状态；纯 PSK 固件缺失 */
  certActiveSlot: 16,
  /** 旧证书固件：证书 epoch；纯 PSK 固件缺失 */
  certEpoch: 17,
  nvsFreeEntries: 18,
  /** 编译期硬件档位（旧固件缺失；方案 §3.6） */
  hwProfile: 19,
  /** 当前运行固件 ELF SHA-256（64 位小写 hex，旧固件缺失） */
  fwElfSha256: 20,
  /** 能力位（bit0=支持加密 PROVISION，bit1=当前未配置/可配网；旧固件缺失） */
  caps: 21,
} as const

/** GET_INFO 字段 21 caps 位定义。 */
export const BLE_CAPS = {
  /** bit0：支持加密 PROVISION */
  PROVISION_ENCRYPTED: 1 << 0,
  /** bit1：当前未配置/可配网（允许 ECDH 会话） */
  UNPROVISIONED: 1 << 1,
} as const

/** PROV_KEY_EXCHANGE 请求字段：2 = client_pub(65B)。 */
export const PROV_KEY_EXCHANGE_REQUEST_FIELDS = { clientPublicKey: 2 } as const

/** PROV_KEY_EXCHANGE 响应字段：3 = server_pub(65B)。 */
export const PROV_KEY_EXCHANGE_RESPONSE_FIELDS = { serverPublicKey: 3 } as const

/** PROVISION 请求字段：2 = iv(12B)，3 = ciphertext（内层 TLV + 16B tag）。 */
export const PROVISION_REQUEST_FIELDS = {
  iv: 2,
  ciphertext: 3,
} as const

/** PROVISION 响应字段（0x96）：10 = applied，11 = reboot_required。 */
export const PROVISION_RESPONSE_FIELDS = {
  applied: 10,
  rebootRequired: 11,
} as const

/** PROVISION 内层明文 TLV 字段号（§10 字节约定）。 */
export const PROVISION_TLV_FIELDS = {
  wifiSsid: 10,
  wifiPassword: 11,
  linkHost: 12,
  linkPort: 13,
  linkPsk: 14,
  bleAuthKey: 15,
} as const

/** GET_STATUS 响应字段（0x91）。 */
export const STATUS_FIELDS = {
  freeHeap: 10,
  minHeap: 11,
  lastError: 12,
  wifiRssi: 13,
  linkConnected: 14,
} as const

/** WIFI_SCAN 响应字段（0x92）：10 = count，11 = 重复子消息。 */
export const WIFI_SCAN_FIELDS = {
  count: 10,
  ap: 11,
} as const

/** WIFI_SCAN 子消息字段：1 = ssid，2 = rssi，3 = authmode。 */
export const WIFI_AP_FIELDS = {
  ssid: 1,
  rssi: 2,
  authMode: 3,
} as const

/** WIFI_SET 请求字段：2 = ssid，3 = password。 */
export const WIFI_SET_REQUEST_FIELDS = {
  ssid: 2,
  password: 3,
} as const

/** GET_LINK_CFG 响应字段（0x94）。 */
export const LINK_CFG_FIELDS = {
  host: 10,
  port: 11,
  source: 12,
} as const

/** SET_LINK_CFG 请求字段：2 = host，3 = port。 */
export const SET_LINK_CFG_REQUEST_FIELDS = {
  host: 2,
  port: 3,
} as const

/** SET_LINK_CFG 响应字段（0x95）：4 = applied。 */
export const SET_LINK_CFG_RESPONSE_FIELDS = {
  applied: 4,
} as const

/** CERT_BEGIN 请求字段：2 = total_len，3 = sha256(hex64)，4 = slot_hint(可选)。 */
export const CERT_BEGIN_REQUEST_FIELDS = {
  totalLength: 2,
  sha256: 3,
  slotHint: 4,
} as const

/** CERT_DATA 请求字段：2 = offset，3 = data(bytes)。 */
export const CERT_DATA_REQUEST_FIELDS = {
  offset: 2,
  data: 3,
} as const

/** CERT_COMMIT 响应字段（0xA2）：4 = active_slot，5 = epoch。 */
export const CERT_COMMIT_RESPONSE_FIELDS = {
  activeSlot: 4,
  epoch: 5,
} as const

/** CERT_STATUS 响应字段（0xA3）。 */
export const CERT_STATUS_FIELDS = {
  slotAState: 10,
  slotBState: 11,
  activeSlot: 12,
  epoch: 13,
  legacyNvs: 14,
} as const

/** FACTORY_RESET 请求字段：2 = confirm(varint=1)。 */
export const FACTORY_RESET_REQUEST_FIELDS = {
  confirm: 2,
} as const

/** OTA_BEGIN 请求字段：2 = total_size，3 = sha256(ASCII hex64)，4 = version(可选)，5 = confirm(=1)。 */
export const OTA_BEGIN_REQUEST_FIELDS = {
  totalSize: 2,
  sha256: 3,
  version: 4,
  confirm: 5,
} as const

/** OTA_BEGIN 响应字段（0xC0）：10 = chunk_max，11 = window_bytes，12 = max_image_size，13 = partition_size。 */
export const OTA_BEGIN_RESPONSE_FIELDS = {
  chunkMax: 10,
  windowBytes: 11,
  maxImageSize: 12,
  partitionSize: 13,
} as const

/** OTA_STATUS 响应字段（0xC1）：10 = state，11 = bytes_received，12 = bytes_written，13 = total_size，14 = last_error。 */
export const OTA_STATUS_FIELDS = {
  state: 10,
  bytesReceived: 11,
  bytesWritten: 12,
  totalSize: 13,
  lastError: 14,
} as const

/** OTA_END 请求字段：2 = sha256(可选；若提供必须与 BEGIN 一致)。 */
export const OTA_END_REQUEST_FIELDS = {
  sha256: 2,
} as const

/** OTA_END 响应字段（0xC2）：10 = verified(1=通过)，11 = bytes，12 = version。 */
export const OTA_END_RESPONSE_FIELDS = {
  verified: 10,
  bytes: 11,
  version: 12,
} as const

/** OTA_ABORT 响应字段（0xC3）：10 = aborted(1=已终止)。 */
export const OTA_ABORT_RESPONSE_FIELDS = {
  aborted: 10,
} as const

/** 设备 OTA 状态（OTA_STATUS 字段 10）：0=空闲，1=接收中，2=收尾/校验中，3=校验成功，4=失败，5=已终止。 */
export const OTA_STATE = {
  IDLE: 0,
  RECEIVING: 1,
  VERIFYING: 2,
  DONE: 3,
  ERROR: 4,
  ABORTED: 5,
} as const

/** 链路配置来源（GET_LINK_CFG 字段 12）。 */
export const LINK_CFG_SOURCE = {
  /** 编译期默认（CONFIG_EHOME_DEVICE_LINK_HOST/PORT） */
  COMPILED_DEFAULT: 0,
  /** NVS `link_cfg` 覆盖值 */
  NVS: 1,
} as const

/** 证书槽状态（CERT_STATUS，仅旧证书固件）。 */
export const CERT_SLOT_STATE = {
  EMPTY: 0,
  PROVISIONAL: 1,
  ACTIVE: 2,
  STANDBY: 3,
} as const

/** 证书槽提示（CERT_BEGIN 字段 4，可选；仅旧证书固件）。 */
export const CERT_SLOT_HINT = {
  /** 缺省/自动：由设备自行选择非激活槽（固件默认值 0xFF） */
  AUTO: 0xff,
  /** 槽 A */
  A: 0,
  /** 槽 B */
  B: 1,
} as const

/** 旧证书固件 GET_INFO 的 cert_active_slot：无证书时 0xFF；纯 PSK 固件省略字段 16/17。 */
export const CERT_SLOT_NONE = 0xff

/** 单次 CERT_DATA 的建议负载上限（协调定稿：建议每片 ≤ 512 字节）。 */
export const CERT_DATA_CHUNK_BYTES = 512

/** 单份证书材料（CA / 设备证书 / 私钥）PEM 上限（固件 CERT_PEM_MAX_BYTES）。 */
export const CERT_PEM_MAX_BYTES = 4096

/** 整条证书字节流上限（固件 BLE_PROTO_MAX_CERT_LEN）。 */
export const CERT_STREAM_MAX_BYTES = 16384

/** 证书字节流里长度前缀的字节数（little-endian u16）。 */
export const CERT_STREAM_LENGTH_BYTES = 2

/** 连接状态机（页面据此渲染状态标签）。 */
export type BleConnectionState =
  | 'idle'
  | 'requesting'
  | 'connecting'
  | 'discovering'
  | 'authenticating'
  | 'connected'
  | 'disconnected'
  | 'error'

/** 连接诊断阶段（方案 §5.1）。 */
export type BleDiagnosticStage =
  | 'request-device'
  | 'gatt-connect'
  | 'discover'
  | 'subscribe'
  | 'handshake'
  | 'retry'

/**
 * 连接诊断事件（方案 §5.1）：页面状态栏与 console 据此显示当前阶段/重试，
 * 不靠大量 toast 刷屏。
 */
export interface BleDiagnostic {
  stage: BleDiagnosticStage
  /** 尝试序号（1 起）。retry 事件表示刚失败的那次尝试序号。 */
  attempt: number
  /** 自本次 connect() 开始经过的毫秒数 */
  elapsedMs: number
  message?: string
}

/** GET_INFO（0x90）解码结果。 */
export interface DeviceInfo {
  nodeId: string
  hwModel: string
  fwVersion: string
  uptimeSec: number
  wifiState: number
  linkState: number
  /** 字段 16/17：仅旧证书固件上报；纯 PSK 固件缺失时为 undefined（页面隐藏证书 UI） */
  certActiveSlot?: number
  certEpoch?: number
  nvsFreeEntries: number
  /** 字段 19：硬件档位；旧固件缺失时为 undefined（前端禁用 BLE 升级） */
  hwProfile?: string
  /** 字段 20：运行固件 ELF SHA-256；旧固件缺失时为 undefined */
  fwElfSha256?: string
  /** 字段 21：能力位（BLE_CAPS；旧固件缺失时为 undefined，页面据此提示升级） */
  caps?: number
}

/** PROVISION（0x96）解码结果。 */
export interface ProvisionResult {
  applied: boolean
  rebootRequired: boolean
}

/** GET_STATUS（0x91）解码结果。 */
export interface DeviceStatus {
  freeHeap: number
  minHeap: number
  lastError: number
  wifiRssi: number
  linkConnected: boolean
}

/** WIFI_SCAN 返回的单个 AP。 */
export interface WifiAp {
  ssid: string
  rssi: number
  authMode: number
}

/** WIFI_SCAN（0x92）解码结果。 */
export interface WifiScanResult {
  count: number
  aps: WifiAp[]
}

/** GET_LINK_CFG（0x94）解码结果。 */
export interface LinkConfig {
  host: string
  port: number
  /** 0 = 编译期默认，1 = NVS 覆盖；未知值原样透出。 */
  source: number
}

/** SET_LINK_CFG（0x95）解码结果：设备是否已应用并重连。 */
export interface SetLinkConfigResult {
  applied: boolean
}

/** CERT_STATUS（0xA3）解码结果。 */
export interface CertStatus {
  slotAState: number
  slotBState: number
  activeSlot: number
  epoch: number
  legacyNvs: boolean
}

/** CERT_COMMIT（0xA2）解码结果。 */
export interface CertCommitResult {
  activeSlot: number
  epoch: number
}

/** 证书推送进度。 */
export interface CertPushProgress {
  /** 已发送字节数 */
  offset: number
  /** 字节流总长度 */
  total: number
  /** 0~100 的整数百分比 */
  percent: number
}

/** 证书包文件（PEM 文本）。 */
export interface CertBundleFiles {
  caPem: string | Uint8Array
  certPem: string | Uint8Array
  keyPem: string | Uint8Array
}

/** OTA_BEGIN（0xC0）解码结果。 */
export interface OtaBeginResult {
  chunkMax: number
  windowBytes: number
  maxImageSize: number
  partitionSize: number
}

/** OTA_STATUS（0xC1）解码结果。 */
export interface OtaStatus {
  state: number
  bytesReceived: number
  bytesWritten: number
  totalSize: number
  lastError: number
}

/** OTA_END（0xC2）解码结果。 */
export interface OtaEndResult {
  verified: boolean
  bytes: number
  version: string
}

/** OTA_ABORT（0xC3）解码结果。 */
export interface OtaAbortResult {
  aborted: boolean
}

/** 固件升级阶段（页面据此显示当前动作）。 */
export type OtaPhase = 'begin' | 'transfer' | 'verify' | 'done' | 'aborted' | 'error'

/** 固件升级进度（onProgress 回调；percent/speed 以设备已写 Flash 的 bytesWritten 为准）。 */
export interface OtaProgress {
  /** 前端已通过 BULK 写入的固件字节数 */
  bytesSent: number
  /** 设备已接收进队列的字节数（OTA_STATUS bytes_received） */
  bytesReceived: number
  /** 设备已写入 Flash 的字节数（OTA_STATUS bytes_written） */
  bytesWritten: number
  totalBytes: number
  /** 0~100 的整数百分比（基于 bytesWritten） */
  percent: number
  /** 平均写入速度（字节/秒） */
  speedBps: number
  elapsedMs: number
}

/** uploadFirmware 回调与取消信号。 */
export interface OtaUploadCallbacks {
  onProgress?: (progress: OtaProgress) => void
  onPhase?: (phase: OtaPhase) => void
  /** 取消信号：中止后停止发送并调用 OTA_ABORT（设备保持旧固件） */
  signal?: AbortSignal
}

/** uploadFirmware 成功结果。 */
export interface OtaUploadResult {
  sha256: string
  totalSize: number
  bytesSent: number
  bytesWritten: number
  elapsedMs: number
  end: OtaEndResult
}
