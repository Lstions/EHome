/**
 * BLE 管理客户端：连接 → 自动双向握手 → 管理命令（请求/响应 + 超时 + 分片重组）。
 *
 * 协议依据（协调定稿）：响应 opcode = 请求 opcode | 0x80；请求公共字段 1 = request_id；
 * 响应 1 = request_id、2 = status、3 = error；除 AUTH_HELLO / AUTH_PROOF 外，
 * 未完成握手一律拒绝（本地先拒，不发上链路）。
 *
 * 关键设计取舍：
 *   · **并发上限 1**（方案 §6.2 资源约束）：设备端管理命令并发最多 1 个，
 *     因此本客户端串行发送，不为性能引入共享重组缓冲的竞态；
 *   · **重组/超时在客户端兜底**：设备不应答时浏览器不会报错，只有超时能救现场；
 *   · **MTU 自适应**：Web Bluetooth 不暴露 ATT MTU，默认按 20 字节（BLE 最小 MTU 23 - 3）
 *     保守分片；若显式配置了更大值而写入被拒，自动降级到 20 并整帧重发
 *     （设备侧收到 offset=0 的首片会丢弃半条消息，方案 §6.3 已约定）。
 */
import {
  decodeCertCommit,
  decodeCertStatus,
  decodeDeviceInfo,
  decodeDeviceStatus,
  decodeLinkConfig,
  decodeProvKeyExchange,
  decodeProvisionResult,
  decodeSetLinkConfig,
  decodeWifiScan,
  encodeAuthHello,
  encodeAuthProof,
  encodeCertBegin,
  encodeCertCommit,
  encodeCertData,
  encodeFactoryReset,
  encodeProvision,
  encodeProvKeyExchange,
  encodeRequest,
  encodeSetLinkConfig,
  encodeWifiSet,
  planCertChunks,
  responseOpcodeFor,
  validateLinkHost,
  validateLinkPort,
  validateWifiPassword,
  validateWifiSsid,
  type BleResponse,
  decodeResponse,
} from './commands'
import { BleError, isBleError } from './errors'
import { FragmentAssembler, encodeFragments } from './fragment'
import { computeAuthProofs, constantTimeEqual, fromHex, randomNonce, sha256Hex } from './hmac'
import { encryptProvisionPayload } from './session'
import type { TlvReader, TlvWriter } from './tlv'
import {
  BLE_AUTH_KEY_BYTES,
  BLE_AUTH_PROOF_BYTES,
  BLE_DEVICE_NAME_PREFIX,
  BLE_ECDH_PUBLIC_KEY_BYTES,
  BLE_FRAGMENT,
  BLE_OPCODES,
  BLE_PROVISION_KEY_BYTES,
  BLE_STATUS,
  CERT_DATA_CHUNK_BYTES,
  type BleDiagnostic,
  type BleDiagnosticStage,
  type BleConnectionState,
  type BleOpcode,
  type CertCommitResult,
  type CertPushProgress,
  type CertStatus,
  type DeviceInfo,
  type DeviceStatus,
  type LinkConfig,
  type OtaAbortResult,
  type OtaBeginResult,
  type OtaEndResult,
  type OtaPhase,
  type OtaStatus,
  type OtaUploadCallbacks,
  type OtaUploadResult,
  type ProvisionResult,
  type SetLinkConfigResult,
  type WifiScanResult,
} from './types'
import { WebBluetoothTransport, isMtuWriteError, type BleTransport } from './webBluetooth'
import {
  OTA_BULK_OFFSET_BYTES,
  OTA_BULK_WRITE_CANDIDATES,
  OTA_MAX_STALL_MS,
  OTA_STATUS_POLL_INTERVAL_MS,
  computeFirmwareSha256,
  decodeOtaAbort,
  decodeOtaBegin,
  decodeOtaEnd,
  decodeOtaStatus,
  encodeOtaAbort,
  encodeOtaBegin,
  encodeOtaEnd,
  isOtaOpcode,
  runOtaUpload,
  validateFirmwareFile,
} from './ota'

/** 单条管理命令的默认超时（设备无响应时唯一能给出结论的机制）。 */
export const DEFAULT_REQUEST_TIMEOUT_MS = 8000
/** 握手单次请求超时（AUTH_HELLO / AUTH_PROOF 各自）：方案 §5.2 从 20s 降到 5s。 */
export const DEFAULT_HANDSHAKE_TIMEOUT_MS = 5000
/** 证书分片（CERT_DATA）超时：单帧 ≤512 字节 + 分片写，允许比普通命令更宽松。 */
export const CERT_REQUEST_TIMEOUT_MS = 15000
/** CERT_COMMIT 要等设备校验 + 试连，给足时间（方案 §5.3 试连流程）。 */
export const CERT_COMMIT_TIMEOUT_MS = 30000
/** OTA_BEGIN：设备要检查分区/大小并初始化本地 OTA，给 15s。 */
export const OTA_BEGIN_TIMEOUT_MS = 15000
/** OTA_STATUS：普通查询，8s。 */
export const OTA_STATUS_TIMEOUT_MS = 8000
/** OTA_END：设备要落完剩余数据、校验 SHA-256 并切换启动分区，给 60s。 */
export const OTA_END_TIMEOUT_MS = 60000
/** OTA_ABORT：幂等终止请求，8s。 */
export const OTA_ABORT_TIMEOUT_MS = 8000
/** 连接最多尝试次数（含首次）：方案 §5.2 最多 3 次。 */
export const MAX_CONNECT_ATTEMPTS = 3
/** 连接重试退避：第 1 次失败后 500ms，第 2 次失败后 1000ms。 */
export const CONNECT_RETRY_DELAYS_MS = [500, 1000]
/** PROV_KEY_EXCHANGE 超时（8s，与普通管理命令一致）。 */
export const PROV_KEY_EXCHANGE_TIMEOUT_MS = 8000
/** PROVISION 总超时：设备顺序校验 WiFi(20s)+服务器 TLS-PSK(8s)+写入余量（§13.3: 45s）。 */
export const PROVISION_TIMEOUT_MS = 45000

/** 未配置配网模式（authMode='provision'）无需 HMAC 握手即可发送的命令白名单（§5.4）。 */
const PROVISION_PREAUTH_OPCODES = new Set<BleOpcode>([
  BLE_OPCODES.GET_INFO,
  BLE_OPCODES.WIFI_SCAN,
  BLE_OPCODES.PROV_KEY_EXCHANGE,
  BLE_OPCODES.PROVISION,
])

export interface BleClientOptions {
  /** 传输层；默认 WebBluetoothTransport（测试注入假实现） */
  transport?: BleTransport
  /**
   * 获取设备的 16 字节 ble_auth_key。
   * 生产实现走 `GET /api/v1/nodes/:nodeId/ble-auth-key`（JWT），
   * 返回 32 位 hex 字符串或 16 字节 Uint8Array 均可；推荐返回
   * `{ key, nodeId }`，其中 nodeId 取自响应 `data.node_id`（设备真实 node_id，
   * 用于握手 HMAC 身份）。入参只是 API 查询用的节点标识（路由参数/广播名）。
   */
  authKeyProvider: (nodeId: string) => Promise<BleAuthKeyProviderResult>
  /**
   * 鉴权模式：
   *   · 'hmac'（默认）：连接后自动 AUTH_HELLO/AUTH_PROOF 双向握手，仅管理命令可用；
   *   · 'provision'：未配置配网模式，不握手，仅允许 GET_INFO/WIFI_SCAN/PROV_KEY_EXCHANGE/PROVISION
   *     （见方案 §5.4 未配置白名单），其余管理命令本地拒绝。
   */
  authMode?: 'hmac' | 'provision'
  /** 已知节点 ID（路由参数/手填）；省略时从广播名 `EHome-<node_id>` 解析 */
  nodeId?: string
  /** 普通命令超时，默认 8s */
  requestTimeoutMs?: number
  /** 握手单次请求超时（AUTH_HELLO / AUTH_PROOF 各自），默认 5s */
  handshakeTimeoutMs?: number
  /** 每个 GATT 写入的数据字节数（不含 8 字节分片头），默认 20 */
  fragmentBytes?: number
  /** 连接重试退避（ms），默认 [500, 1000]（最多 3 次尝试） */
  connectRetryDelaysMs?: number[]
  /** 退避等待实现；默认 setTimeout（测试可注入） */
  sleep?: (ms: number) => Promise<void>
  /** 连接诊断事件回调（也可之后赋值 onDiagnostic） */
  onDiagnostic?: (diagnostic: BleDiagnostic) => void
  /** OTA 窗口阻塞时轮询 OTA_STATUS 的间隔（ms），默认 100 */
  otaStatusPollIntervalMs?: number
  /** OTA 传输中设备 bytes_received 长时间不推进的超时（ms），默认 15000 */
  otaMaxStallMs?: number
  /** 时钟实现（默认 Date.now；测试可注入以断言速度/耗时） */
  now?: () => number
}

/**
 * authKeyProvider 返回的鉴权材料。
 * `nodeId` 是后端响应里的 `data.node_id`，即设备计算握手 HMAC 时使用的身份；
 * 路由参数可能只是数字 DB id，不能作为 HMAC 身份。
 */
export interface BleAuthKeyMaterial {
  key: Uint8Array | string
  nodeId?: string
}

export type BleAuthKeyProviderResult = Uint8Array | string | BleAuthKeyMaterial

/** 同连接升级 HMAC 握手的参数（bundle 里的 ble_auth_key + 设备真实 node_id）。 */
export interface BleAuthenticateOptions {
  bleAuthKey: Uint8Array | string
  nodeId: string
}

export interface RequestOptions {
  timeoutMs?: number
  /** 是否要求已完成握手（AUTH_HELLO/AUTH_PROOF 传 false） */
  requireAuth?: boolean
}

interface PendingRequest {
  opcode: BleOpcode
  resolve: (reader: TlvReader) => void
  reject: (error: unknown) => void
  timer: ReturnType<typeof setTimeout>
}

/** 排队中的完整请求（写帧 → 等响应/超时）。同一时刻只允许一个在途。 */
interface QueuedRequest {
  kind: 'request'
  opcode: BleOpcode
  requestId: number
  frame: Uint8Array
  options: RequestOptions
  resolve: (reader: TlvReader) => void
  reject: (error: unknown) => void
}

/** 排队中的 BULK 写入（OTA 数据包）：与命令共用串行队列，逐包 await。 */
interface QueuedBulkWrite {
  kind: 'bulk'
  packet: Uint8Array
  resolve: () => void
  reject: (error: unknown) => void
}

type QueueEntry = QueuedRequest | QueuedBulkWrite

/** 从广播名解析 node_id（`EHome-<node_id>`）；不匹配返回 null。 */
export function parseNodeIdFromDeviceName(name: string | null | undefined): string | null {
  if (!name || !name.startsWith(BLE_DEVICE_NAME_PREFIX)) return null
  const nodeId = name.slice(BLE_DEVICE_NAME_PREFIX.length).trim()
  return nodeId.length > 0 ? nodeId : null
}

export class BleClient {
  private readonly transport: BleTransport
  private readonly authKeyProvider: (nodeId: string) => Promise<BleAuthKeyProviderResult>
  private readonly authMode: 'hmac' | 'provision'
  private readonly configuredNodeId: string | null
  private readonly requestTimeoutMs: number
  private readonly handshakeTimeoutMs: number
  private readonly connectRetryDelaysMs: number[]
  private readonly sleep: (ms: number) => Promise<void>
  private readonly otaStatusPollIntervalMs: number
  private readonly otaMaxStallMs: number
  private readonly now: () => number
  /** transport 是否实现 onStage 阶段上报（WebBluetoothTransport 会；旧假 transport 不会）。 */
  private readonly transportReportsStages: boolean

  private readonly assembler = new FragmentAssembler()
  private readonly pending = new Map<number, PendingRequest>()
  /** 等待发送的请求队列（连接后的所有命令与握手请求共用，按调用顺序执行）。 */
  private readonly queue: QueueEntry[] = []
  private draining = false
  private nextRequestId = 0
  private chunkBytes: number
  private currentAttempt = 1
  private connectStartedAt: number | null = null

  private currentState: BleConnectionState = 'idle'
  private deviceNameValue: string | null = null
  private deviceIdValue: string | null = null
  private nodeIdValue: string | null = null
  private authenticated = false
  /** 最近一次成功 HMAC 握手的双方 nonce（已配置模式配网会话密钥 K_sess 的派生输入）。 */
  private handshakeClientNonce: Uint8Array | null = null
  private handshakeDeviceNonce: Uint8Array | null = null
  /** 固件升级进行中：其它非 OTA 管理命令本地拒绝，避免与 OTA 数据/状态交错。 */
  private otaUploading = false
  /** 最近一次 OTA_BEGIN 的固件信息（OTA_END 未显式给 sha256 时沿用）。 */
  private otaSession: { totalSize: number; sha256: string } | null = null

  /** 状态变化回调（页面绑定到 ref 渲染状态标签）。 */
  onStateChange: ((state: BleConnectionState, detail?: string) => void) | null = null
  /** 证书推送进度回调。 */
  onCertProgress: ((progress: CertPushProgress) => void) | null = null
  /** 连接诊断事件回调（阶段/尝试次数/耗时）；同时输出到 console。 */
  onDiagnostic: ((diagnostic: BleDiagnostic) => void) | null = null

  constructor(options: BleClientOptions) {
    this.transport = options.transport ?? new WebBluetoothTransport()
    this.authKeyProvider = options.authKeyProvider
    this.authMode = options.authMode ?? 'hmac'
    this.configuredNodeId = options.nodeId?.trim() || null
    this.requestTimeoutMs = options.requestTimeoutMs ?? DEFAULT_REQUEST_TIMEOUT_MS
    this.handshakeTimeoutMs = options.handshakeTimeoutMs ?? DEFAULT_HANDSHAKE_TIMEOUT_MS
    this.connectRetryDelaysMs = [...(options.connectRetryDelaysMs ?? CONNECT_RETRY_DELAYS_MS)]
    this.sleep =
      options.sleep ??
      ((ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms)))
    this.otaStatusPollIntervalMs = options.otaStatusPollIntervalMs ?? OTA_STATUS_POLL_INTERVAL_MS
    this.otaMaxStallMs = options.otaMaxStallMs ?? OTA_MAX_STALL_MS
    this.now = options.now ?? (() => Date.now())
    this.chunkBytes = options.fragmentBytes ?? BLE_FRAGMENT.defaultChunkBytes
    if (!Number.isSafeInteger(this.chunkBytes) || this.chunkBytes <= 0) {
      throw new BleError('invalid-argument', `分片长度非法：${this.chunkBytes}`)
    }
    if (options.onDiagnostic) this.onDiagnostic = options.onDiagnostic
    this.transportReportsStages = this.transport.onStage !== undefined
    this.transport.onStage = (stage) => this.reportDiagnostic(stage)
  }

  get state(): BleConnectionState {
    return this.currentState
  }

  get isAuthenticated(): boolean {
    return this.authenticated
  }

  /** 是否处于未配置配网模式（免 HMAC 握手，仅配网命令）。 */
  get isProvisionMode(): boolean {
    return this.authMode === 'provision'
  }

  /**
   * 最近一次成功 HMAC 握手的 nonce（AUTH_HELLO 发出的 client_nonce 与设备返回的 device_nonce）。
   * 已配置模式配网：K_sess = HMAC-SHA256(ble_auth_key, 域 || node_id || 0x00 || client_nonce || server_nonce)。
   * 未握手 / 已断开时为 null。
   */
  get handshakeNonces(): { clientNonce: Uint8Array; deviceNonce: Uint8Array } | null {
    if (!this.handshakeClientNonce || !this.handshakeDeviceNonce) return null
    return {
      clientNonce: this.handshakeClientNonce.slice(),
      deviceNonce: this.handshakeDeviceNonce.slice(),
    }
  }

  /**
   * 在同一 GATT 连接内执行 HMAC 握手（§13.2：已配置设备先用 provision 模式预检 GET_INFO，
   * 若 unauthorized 或 caps bit1=0，不断开重连，直接在本连接内用 bundle 的 ble_auth_key 握手）。
   * 复用 AUTH_HELLO/AUTH_PROOF 与 handshakeNonces；已握手时幂等返回。
   */
  async authenticate(
    input: BleAuthenticateOptions | Uint8Array | string,
    nodeIdArg?: string,
  ): Promise<void> {
    if (!this.transport.connected) {
      throw new BleError('disconnected', '蓝牙未连接：无法执行握手鉴权')
    }
    let rawKey: Uint8Array | string
    let rawNodeId: string
    if (input && typeof input === 'object' && !(input instanceof Uint8Array)) {
      rawKey = input.bleAuthKey
      rawNodeId = input.nodeId
    } else {
      rawKey = input
      rawNodeId = nodeIdArg ?? ''
    }
    const nodeId = rawNodeId.trim()
    if (!nodeId) {
      throw new BleError('node-id-required', '蓝牙握手鉴权缺少 node_id')
    }
    let key: Uint8Array
    try {
      key = typeof rawKey === 'string' ? fromHex(rawKey) : rawKey
    } catch (error) {
      throw new BleError('invalid-argument', `BLE 鉴权密钥格式非法：${bleErrorMessage(error)}`, {
        cause: error,
      })
    }
    if (key.length !== BLE_AUTH_KEY_BYTES) {
      throw new BleError(
        'invalid-argument',
        `BLE 鉴权密钥长度非法：期望 ${BLE_AUTH_KEY_BYTES} 字节，实际 ${key.length} 字节`,
      )
    }
    if (this.authenticated) return
    const clientNonce = randomNonce()
    const deviceNonce = await this.requestDeviceNonce(clientNonce)
    await this.finishHandshake(key, nodeId, clientNonce, deviceNonce)
  }

  get deviceName(): string | null {
    return this.deviceNameValue
  }

  get deviceId(): string | null {
    return this.deviceIdValue
  }

  get nodeId(): string | null {
    return this.nodeIdValue
  }

  /** 当前每片数据字节数（MTU 降级后会变化）。 */
  get fragmentBytes(): number {
    return this.chunkBytes
  }

  /**
   * 连接设备并完成自动双向握手。
   * 必须在用户手势（按钮点击）中调用：requestDevice() 需要用户激活。
   */
  /**
   * 连接设备。hmac 模式自动完成双向握手；provision 模式只建连接（要由调用方先 pickDevice）。
   * reuseDevice=true 时复用已选设备，不重新弹 requestDevice（配网流程在点击手势里先选设备）。
   */
  async connect(options: { reuseDevice?: boolean } = {}): Promise<void> {
    if (
      this.currentState === 'connected' ||
      this.currentState === 'connecting' ||
      this.currentState === 'requesting'
    ) {
      throw new BleError('already-connected', '蓝牙已连接，请先断开')
    }
    const maxAttempts = MAX_CONNECT_ATTEMPTS
    this.connectStartedAt = Date.now()
    this.currentAttempt = 1
    this.setState('requesting')
    for (let attempt = 1; attempt <= maxAttempts; attempt += 1) {
      this.currentAttempt = attempt
      this.authenticated = false
      this.handshakeClientNonce = null
      this.handshakeDeviceNonce = null
      this.assembler.reset()
      const reuseDevice = options.reuseDevice === true || attempt > 1
      try {
        if (reuseDevice) {
          this.setState('connecting', `第 ${attempt}/${maxAttempts} 次尝试…`)
        }
        // 旧版/假 transport 不上报阶段事件时，至少由客户端给出请求设备或重连阶段。
        if (!this.transportReportsStages) {
          this.reportDiagnostic(reuseDevice ? 'gatt-connect' : 'request-device')
        }
        // 支持提前登记通知处理器的传输层会在 startNotifications() 前挂好监听，
        // 避免通知早于监听注册的竞态；旧/假传输层仍在 connect 后调用 subscribe。
        const packetHandler = (packet: Uint8Array) => this.handlePacket(packet)
        if (this.transport.setNotificationHandler) {
          this.transport.setNotificationHandler(packetHandler)
        }
        const connection = await this.transport.connect(
          reuseDevice ? { reuseDevice: true } : undefined,
        )
        this.deviceNameValue = connection.deviceName
        this.deviceIdValue = connection.deviceId || null
        this.transport.onDisconnect = () => this.handleTransportDisconnect()
        if (!this.transport.setNotificationHandler) {
          this.transport.subscribe(packetHandler)
        }
        this.setState('discovering')
        if (this.authMode === 'provision') {
          // 未配置模式不握手：设备无 ble_auth_key，仅开放配网命令白名单（§5.4）。
          this.setState('connected')
          return
        }
        this.setState('authenticating')
        this.reportDiagnostic('handshake')
        // 每次尝试都重新握手（新的 client_nonce，不复用上次握手状态）。
        await this.handshake()
        this.setState('connected')
        this.reportDiagnostic('handshake', '连接与握手完成')
        return
      } catch (error) {
        // 失败清理：pending/队列/通知订阅与 GATT 连接全部释放；重试前显式断开 GATT。
        this.teardown()
        const retryable = isRetryableConnectError(error)
        if (retryable && attempt < maxAttempts) {
          const delay = this.connectRetryDelaysMs[attempt - 1] ?? 1000
          const reason = bleErrorMessage(error)
          this.reportDiagnostic(
            'retry',
            `第 ${attempt}/${maxAttempts} 次尝试失败：${reason}；${delay}ms 后重试`,
            attempt,
          )
          this.setState(
            'connecting',
            `第 ${attempt}/${maxAttempts} 次尝试失败：${reason}；${delay}ms 后重试`,
          )
          if (delay > 0) await this.sleep(delay)
          continue
        }
        // 不可重试的错误保持原样（用户取消/不支持/非安全上下文/鉴权失败等）；
        // 重试耗尽时给出已尝试次数与最后原因（保留原错误码与 detail）。
        const finalError = retryable ? wrapConnectFailure(error, attempt) : error
        this.setState('error', bleErrorMessage(finalError))
        throw finalError
      }
    }
  }

  /** 主动断开（幂等）。 */
  disconnect(): void {
    const wasConnected = this.currentState !== 'idle'
    this.teardown()
    if (wasConnected) this.setState('disconnected')
  }

  /**
   * 先停止通知再断开（清理 Chrome/BlueZ 侧通知会话，避免重连后收不到通知）。
   * 失败清理阶段调用；即使 stopNotifications 失败也必须完成断开。
   */
  async disconnectGracefully(): Promise<void> {
    const wasConnected = this.currentState !== 'idle'
    try {
      await this.transport.stopNotifications?.()
    } catch {
      // 清理失败不影响断开。
    }
    this.teardown()
    if (wasConnected) this.setState('disconnected')
  }

  async getInfo(): Promise<DeviceInfo> {
    return decodeDeviceInfo(await this.request(BLE_OPCODES.GET_INFO))
  }

  /** 未配置配网：发送 PROV_KEY_EXCHANGE（0x17）并返回设备 65B 未压缩公钥。 */
  async provKeyExchange(clientPublicKey: Uint8Array): Promise<Uint8Array> {
    this.assertProvisionMode()
    if (
      clientPublicKey.length !== BLE_ECDH_PUBLIC_KEY_BYTES ||
      clientPublicKey[0] !== 0x04
    ) {
      throw new BleError('invalid-argument', 'ECDH 客户端公钥必须为 65 字节未压缩 P-256 公钥')
    }
    const reader = await this.requestEncoded(
      BLE_OPCODES.PROV_KEY_EXCHANGE,
      (requestId) => encodeProvKeyExchange(requestId, clientPublicKey),
      { timeoutMs: PROV_KEY_EXCHANGE_TIMEOUT_MS },
    )
    return decodeProvKeyExchange(reader)
  }

  /**
   * 未配置配网：加密并发送 PROVISION（0x16）。
   * request_id 由本方法分配并同时进入 AAD（§10），保证与帧里的 field 1 一致。
   * 未配置模式（authMode=provision）用 ECDH 会话密钥；已配置模式（HMAC 握手后）用 HMAC 会话密钥。
   */
  async provisionEncrypted(plaintext: Uint8Array, sessionKey: Uint8Array): Promise<ProvisionResult> {
    this.assertProvisionCommandAllowed()
    if (sessionKey.length !== BLE_PROVISION_KEY_BYTES) {
      throw new BleError('invalid-argument', `配网会话密钥必须为 ${BLE_PROVISION_KEY_BYTES} 字节`)
    }
    const requestId = this.allocateRequestId()
    const { iv, ciphertext } = await encryptProvisionPayload({ key: sessionKey, requestId, plaintext })
    const reader = await this.issue(
      BLE_OPCODES.PROVISION,
      requestId,
      encodeProvision(requestId, iv, ciphertext),
      { timeoutMs: PROVISION_TIMEOUT_MS },
    )
    return decodeProvisionResult(reader)
  }

  async getStatus(): Promise<DeviceStatus> {
    return decodeDeviceStatus(await this.request(BLE_OPCODES.GET_STATUS))
  }

  async wifiScan(): Promise<WifiScanResult> {
    return decodeWifiScan(await this.request(BLE_OPCODES.WIFI_SCAN, undefined, { timeoutMs: 20000 }))
  }

  async wifiSet(ssid: string, password: string): Promise<void> {
    const ssidError = validateWifiSsid(ssid)
    if (ssidError) throw new BleError('invalid-argument', ssidError)
    const passwordError = validateWifiPassword(password)
    if (passwordError) throw new BleError('invalid-argument', passwordError)
    await this.requestEncoded(BLE_OPCODES.WIFI_SET, (requestId) => encodeWifiSet(requestId, ssid, password))
  }

  async getLinkConfig(): Promise<LinkConfig> {
    return decodeLinkConfig(await this.request(BLE_OPCODES.GET_LINK_CFG))
  }

  async setLinkConfig(host: string, port: number | string): Promise<SetLinkConfigResult> {
    const hostError = validateLinkHost(host)
    if (hostError) throw new BleError('invalid-argument', hostError)
    const portError = validateLinkPort(port)
    if (portError) throw new BleError('invalid-argument', portError)
    const reader = await this.requestEncoded(BLE_OPCODES.SET_LINK_CFG, (requestId) =>
      encodeSetLinkConfig(requestId, host.trim(), Number(port)),
    )
    return decodeSetLinkConfig(reader)
  }

  /** 读取证书槽状态（仅旧证书固件；纯 PSK 固件返回 unsupported）。 */
  async certStatus(): Promise<CertStatus> {
    return decodeCertStatus(await this.request(BLE_OPCODES.CERT_STATUS))
  }

  /**
   * 推送证书包（little-endian 长度前缀字节流，见 commands.encodeCertBundle）。
   * 仅旧证书固件支持；纯 PSK 固件不处理 CERT_* 并返回 unsupported。
   * 设备先回 CERT_BEGIN，再逐片 CERT_DATA，最后 CERT_COMMIT（校验 + 试连 + 激活）。
   */
  async pushCertificate(
    bundle: Uint8Array,
    options: { slotHint?: number; chunkBytes?: number } = {},
  ): Promise<CertCommitResult> {
    if (bundle.length === 0) {
      throw new BleError('invalid-argument', '证书字节流为空')
    }
    const total = bundle.length
    const sha256 = await sha256Hex(bundle)
    await this.requestEncoded(
      BLE_OPCODES.CERT_BEGIN,
      (requestId) => encodeCertBegin(requestId, total, sha256, options.slotHint),
      { timeoutMs: CERT_REQUEST_TIMEOUT_MS },
    )
    this.emitCertProgress({ offset: 0, total, percent: 0 })

    const chunks = planCertChunks(total, options.chunkBytes ?? CERT_DATA_CHUNK_BYTES)
    for (const chunk of chunks) {
      const data = bundle.subarray(chunk.offset, chunk.offset + chunk.length)
      await this.requestEncoded(
        BLE_OPCODES.CERT_DATA,
        (requestId) => encodeCertData(requestId, chunk.offset, data),
        { timeoutMs: CERT_REQUEST_TIMEOUT_MS },
      )
      const sent = chunk.offset + chunk.length
      this.emitCertProgress({
        offset: sent,
        total,
        percent: Math.min(100, Math.round((sent / total) * 100)),
      })
    }

    const reader = await this.requestEncoded(BLE_OPCODES.CERT_COMMIT, (requestId) =>
      encodeCertCommit(requestId), { timeoutMs: CERT_COMMIT_TIMEOUT_MS })
    return decodeCertCommit(reader)
  }

  /* === 固件升级（BLE OTA，0x40~0x43 + BULK） === */

  /**
   * 开始一次本地固件升级（OTA_BEGIN）：本地校验文件并计算 SHA-256，
   * 发送 begin + confirm=1；响应返回设备协商的 chunk_max/window_bytes/容量。
   */
  async otaBegin(
    file: Blob & { name?: string },
    options: { sha256?: string; version?: string } = {},
  ): Promise<OtaBeginResult> {
    const fileError = validateFirmwareFile(file)
    if (fileError) throw new BleError('invalid-argument', fileError)
    this.assertOtaReady()
    const sha256 = options.sha256 !== undefined ? options.sha256 : await computeFirmwareSha256(file)
    return this.sendOtaBegin(file.size, sha256, options.version)
  }

  /** 查询设备 OTA 状态（OTA_STATUS，始终可用）。 */
  async otaStatus(): Promise<OtaStatus> {
    return decodeOtaStatus(
      await this.request(BLE_OPCODES.OTA_STATUS, undefined, { timeoutMs: OTA_STATUS_TIMEOUT_MS }),
    )
  }

  /** 结束升级（OTA_END）：校验并切换启动分区；不显式给 sha256 时沿用 BEGIN 的值。 */
  async otaEnd(sha256?: string): Promise<OtaEndResult> {
    const sha = sha256 ?? this.otaSession?.sha256
    const reader = await this.requestEncoded(
      BLE_OPCODES.OTA_END,
      (requestId) => encodeOtaEnd(requestId, sha),
      { timeoutMs: OTA_END_TIMEOUT_MS },
    )
    const result = decodeOtaEnd(reader)
    if (result.verified) this.otaSession = null
    return result
  }

  /** 终止升级（OTA_ABORT，幂等；失败/取消时必须调用）。 */
  async otaAbort(): Promise<OtaAbortResult> {
    const reader = await this.requestEncoded(
      BLE_OPCODES.OTA_ABORT,
      (requestId) => encodeOtaAbort(requestId),
      { timeoutMs: OTA_ABORT_TIMEOUT_MS },
    )
    const result = decodeOtaAbort(reader)
    this.otaSession = null
    return result
  }

  /**
   * 完整升级流程：文件校验 → SHA-256 → BULK 可写长度探测 → OTA_BEGIN →
   * 窗口流控逐包发 BULK（窗口边界 OTA_STATUS）→ OTA_END。
   * 失败/取消自动调用 OTA_ABORT；不自动重启/重连（页面提示后由用户确认调用 reboot()）。
   */
  async uploadFirmware(
    file: Blob & { name?: string },
    callbacks: OtaUploadCallbacks & { version?: string } = {},
  ): Promise<OtaUploadResult> {
    const fileError = validateFirmwareFile(file)
    if (fileError) throw new BleError('invalid-argument', fileError)
    this.assertOtaReady()
    if (this.otaUploading) {
      throw new BleError('device-error', '固件升级正在进行中，请等待当前升级结束', {
        detail: 'ota-busy',
      })
    }
    if (typeof this.transport.writeBulk !== 'function') {
      throw new BleError(
        'unsupported',
        '当前设备或浏览器不支持 BULK 写无响应通道，无法进行 BLE 固件升级',
      )
    }
    this.otaUploading = true
    let begun = false
    let flowStarted = false
    // 版本在 OTA_BEGIN 阶段随请求发送（可选）；runOtaUpload 的 OtaUploadOptions 不承载版本。
    const { version, ...uploadCallbacks } = callbacks
    const reportPhase = (phase: OtaPhase): void => {
      try {
        uploadCallbacks.onPhase?.(phase)
      } catch {
        // 页面回调异常不能中断协议流程。
      }
    }
    try {
      reportPhase('begin')
      const probedMax = this.transport.probeBulkChunk
        ? await this.transport.probeBulkChunk()
        : OTA_BULK_WRITE_CANDIDATES[0]
      if (!Number.isSafeInteger(probedMax) || probedMax <= OTA_BULK_OFFSET_BYTES) {
        throw new BleError('write-failed', `探测到的 BULK 可写长度非法：${probedMax}`)
      }
      const sha256 = await computeFirmwareSha256(file)
      const beginResult = await this.sendOtaBegin(file.size, sha256, version)
      begun = true
      const effectiveChunkMax = Math.min(beginResult.chunkMax, probedMax - OTA_BULK_OFFSET_BYTES)
      if (effectiveChunkMax <= 0) {
        throw new BleError(
          'protocol-error',
          `BULK 数据分片长度非法（chunk_max=${beginResult.chunkMax}，探测上限=${probedMax}）`,
        )
      }
      flowStarted = true
      return await runOtaUpload({
        totalSize: file.size,
        sha256,
        chunkMax: effectiveChunkMax,
        windowBytes: beginResult.windowBytes,
        readData: async (offset, length) =>
          new Uint8Array(await file.slice(offset, offset + length).arrayBuffer()),
        sendPacket: (packet) => this.enqueueBulkWrite(packet),
        status: () => this.otaStatus(),
        end: (value) => this.otaEnd(value),
        abort: () => this.abortOtaQuietly(),
        callbacks: uploadCallbacks,
        sleep: this.sleep,
        now: this.now,
        statusPollIntervalMs: this.otaStatusPollIntervalMs,
        maxStallMs: this.otaMaxStallMs,
      })
    } catch (error) {
      if (!flowStarted) {
        if (begun) await this.abortOtaQuietly()
        reportPhase(uploadCallbacks.signal?.aborted ? 'aborted' : 'error')
      }
      throw error
    } finally {
      this.otaUploading = false
    }
  }

  /** 重启设备（设备先回 0xB0 再重启）。 */
  async reboot(): Promise<void> {
    await this.request(BLE_OPCODES.REBOOT)
  }

  /** 恢复出厂（设备侧二次确认字段必须为 1；保留 BLE 鉴权密钥，旧证书固件还保留证书槽）。 */
  async factoryReset(): Promise<void> {
    await this.requestEncoded(BLE_OPCODES.FACTORY_RESET, (requestId) => encodeFactoryReset(requestId))
  }

  /* === 内部：握手 === */

  private assertProvisionMode(): void {
    if (this.authMode !== 'provision') {
      throw new BleError('invalid-argument', '配网命令只能在未配置配网模式（authMode=provision）下发送')
    }
  }

  /** PROVISION 可在未配置模式（ECDH 会话密钥）或 HMAC 已握手模式（HMAC 会话密钥）下发。 */
  private assertProvisionCommandAllowed(): void {
    if (this.authMode === 'provision') return
    if (!this.authenticated) {
      throw new BleError('unauthorized', '尚未完成蓝牙握手鉴权，无法下发配网配置')
    }
  }

  /** 当前连接是否允许发送该命令（hmac 模式要求已握手；provision 模式只放行白名单）。 */
  private isAuthorizedFor(opcode: BleOpcode, requireAuth: boolean): boolean {
    // 握手命令始终免认证（固件 0x01/0x02 无条件放行；provision 模式也可同连接升级 HMAC）。
    if (opcode === BLE_OPCODES.AUTH_HELLO || opcode === BLE_OPCODES.AUTH_PROOF) return true
    if (this.authenticated) return true
    if (this.authMode === 'provision') return PROVISION_PREAUTH_OPCODES.has(opcode)
    return !requireAuth
  }

  private unauthorizedError(opcode: BleOpcode): BleError {
    if (this.authMode === 'provision') {
      return new BleError(
        'unauthorized',
        `未配置配网模式只允许配网命令（GET_INFO/WIFI_SCAN/PROV_KEY_EXCHANGE/PROVISION），已拒绝 0x${opcode.toString(16)}`,
      )
    }
    return new BleError('unauthorized', '尚未完成蓝牙握手鉴权，无法执行管理命令')
  }

  private assertOtaReady(): void {
    if (!this.transport.connected) throw new BleError('disconnected', '蓝牙未连接')
    if (!this.authenticated) {
      throw new BleError('unauthorized', '尚未完成蓝牙握手鉴权，无法进行固件升级')
    }
  }

  private async sendOtaBegin(
    totalSize: number,
    sha256: string,
    version?: string,
  ): Promise<OtaBeginResult> {
    const reader = await this.requestEncoded(
      BLE_OPCODES.OTA_BEGIN,
      (requestId) => encodeOtaBegin(requestId, totalSize, sha256, version),
      { timeoutMs: OTA_BEGIN_TIMEOUT_MS },
    )
    let result: OtaBeginResult
    try {
      result = decodeOtaBegin(reader)
    } catch (error) {
      await this.abortOtaQuietly()
      throw error
    }
    if (result.maxImageSize > 0 && totalSize > result.maxImageSize) {
      await this.abortOtaQuietly()
      throw new BleError(
        'invalid-argument',
        `固件大小 ${totalSize} 字节超过设备允许上限 ${result.maxImageSize} 字节`,
      )
    }
    if (result.partitionSize > 0 && totalSize > result.partitionSize) {
      await this.abortOtaQuietly()
      throw new BleError(
        'invalid-argument',
        `固件大小 ${totalSize} 字节超过升级分区容量 ${result.partitionSize} 字节`,
      )
    }
    this.otaSession = { totalSize, sha256 }
    return result
  }

  /** 把一个 BULK 数据包压入与命令共享的串行队列（同一时刻只有一个 GATT 操作）。 */
  private enqueueBulkWrite(packet: Uint8Array): Promise<void> {
    if (!this.transport.connected) {
      return Promise.reject(new BleError('disconnected', '蓝牙未连接'))
    }
    if (!this.authenticated) {
      return Promise.reject(new BleError('unauthorized', '尚未完成蓝牙握手鉴权，无法发送固件数据'))
    }
    if (typeof this.transport.writeBulk !== 'function') {
      return Promise.reject(
        new BleError(
          'unsupported',
          '当前设备或浏览器不支持 BULK 写无响应通道，无法进行 BLE 固件升级',
        ),
      )
    }
    return new Promise<void>((resolve, reject) => {
      this.queue.push({ kind: 'bulk', packet, resolve, reject })
      void this.drainQueue()
    })
  }

  /** 失败/取消时尽力发送 OTA_ABORT（未连接/未鉴权时直接跳过）。 */
  private async abortOtaQuietly(): Promise<void> {
    if (!this.transport.connected || !this.authenticated) return
    try {
      await this.otaAbort()
    } catch {
      // 失败/取消时的终止尽力而为：原错误才是用户需要看到的。
    }
  }

  private async handshake(): Promise<void> {
    const clientNonce = randomNonce()
    const deviceNonce = await this.requestDeviceNonce(clientNonce)

    const advertisedNodeId = parseNodeIdFromDeviceName(this.deviceNameValue)
    // 路由参数/已知节点 ID 只用于请求后端 API：它可能是数字 DB id 或截断名，
    // 不能直接作为握手 HMAC 里的设备身份。
    const lookupNodeId = this.configuredNodeId ?? advertisedNodeId
    if (!lookupNodeId) {
      throw new BleError(
        'node-id-required',
        '无法确定节点 ID：设备广播名不是 EHome-<node_id> 形式，请在页面填写节点 ID 后重试',
      )
    }
    let rawResult: BleAuthKeyProviderResult
    try {
      rawResult = await this.authKeyProvider(lookupNodeId)
    } catch (error) {
      // 页面/API 层的错误已是 BleError（如 api-error）时原样透出；
      // 其它异常统一收敛为 api-error，避免“拿不到密钥”被报成未知错误。
      if (isBleError(error)) throw error
      throw new BleError('api-error', `获取 BLE 鉴权密钥失败：${bleErrorMessage(error)}`, {
        cause: error,
      })
    }
    let rawKey: Uint8Array | string
    let providedNodeId: string | undefined
    if (typeof rawResult === 'string' || rawResult instanceof Uint8Array) {
      rawKey = rawResult
    } else if (rawResult && typeof rawResult === 'object' && 'key' in rawResult) {
      rawKey = rawResult.key
      if (rawResult.nodeId !== undefined) {
        if (typeof rawResult.nodeId !== 'string' || !rawResult.nodeId.trim()) {
          throw new BleError('api-error', 'BLE 鉴权材料里的 node_id 格式非法')
        }
        providedNodeId = rawResult.nodeId.trim()
      }
    } else {
      throw new BleError('api-error', 'BLE 鉴权材料格式非法：缺少密钥')
    }
    if (typeof rawKey !== 'string' && !(rawKey instanceof Uint8Array)) {
      throw new BleError('api-error', 'BLE 鉴权材料格式非法：缺少密钥')
    }
    let key: Uint8Array
    try {
      key = typeof rawKey === 'string' ? fromHex(rawKey) : rawKey
    } catch (error) {
      throw new BleError('api-error', `BLE 鉴权密钥格式非法：${bleErrorMessage(error)}`, {
        cause: error,
      })
    }
    if (key.length !== BLE_AUTH_KEY_BYTES) {
      throw new BleError(
        'invalid-argument',
        `BLE 鉴权密钥长度非法：期望 ${BLE_AUTH_KEY_BYTES} 字节，实际 ${key.length} 字节`,
      )
    }

    // HMAC 身份：优先后端响应的 data.node_id，其次设备广播里的完整 node_id；
    // 路由参数（configuredNodeId）仅用于 API 查询，绝不作为 HMAC 身份。
    const nodeId = providedNodeId ?? advertisedNodeId
    if (!nodeId) {
      throw new BleError(
        'node-id-required',
        '无法确定设备 node_id：后端未返回 data.node_id，且设备广播名不是 EHome-<node_id> 形式，请确认设备广播名后重试',
      )
    }

    await this.finishHandshake(key, nodeId, clientNonce, deviceNonce)
  }

  /** 发送 AUTH_HELLO 并取设备 nonce（首连握手与同连接升级共用）。 */
  private async requestDeviceNonce(clientNonce: Uint8Array): Promise<Uint8Array> {
    const hello = await this.requestEncoded(
      BLE_OPCODES.AUTH_HELLO,
      (requestId) => encodeAuthHello(requestId, clientNonce),
      { requireAuth: false, timeoutMs: this.handshakeTimeoutMs },
    )
    const deviceNonce = hello.getBytes(3)
    if (deviceNonce.length !== 16) {
      throw new BleError('protocol-error', `AUTH_HELLO 的 device_nonce 长度非法：${deviceNonce.length}`)
    }
    return deviceNonce
  }

  /** 计算双向 proof、校验 server_proof 并保存握手 nonce/身份（首连握手与同连接升级共用）。 */
  private async finishHandshake(
    key: Uint8Array,
    nodeId: string,
    clientNonce: Uint8Array,
    deviceNonce: Uint8Array,
  ): Promise<void> {
    const { clientProof, serverProof } = await computeAuthProofs({
      key,
      nodeId,
      clientNonce,
      deviceNonce,
    })
    const proofResponse = await this.requestEncoded(
      BLE_OPCODES.AUTH_PROOF,
      (requestId) => encodeAuthProof(requestId, clientProof),
      { requireAuth: false, timeoutMs: this.handshakeTimeoutMs },
    )
    const receivedProof = proofResponse.getBytes(3)
    if (
      receivedProof.length !== BLE_AUTH_PROOF_BYTES ||
      !constantTimeEqual(receivedProof, serverProof)
    ) {
      throw new BleError(
        'auth-failed',
        '设备鉴权失败：BLE 鉴权密钥不匹配（请确认节点 ID 与平台下发的密钥一致）',
      )
    }
    this.nodeIdValue = nodeId
    this.handshakeClientNonce = clientNonce
    this.handshakeDeviceNonce = deviceNonce
    this.authenticated = true
  }

  /* === 内部：请求/响应 === */

  private request(
    opcode: BleOpcode,
    write?: (writer: TlvWriter) => void,
    options: RequestOptions = {},
  ): Promise<TlvReader> {
    const requestId = this.allocateRequestId()
    const frame = encodeRequest(opcode, requestId, write)
    return this.issue(opcode, requestId, frame, options)
  }

  private requestEncoded(
    opcode: BleOpcode,
    build: (requestId: number) => Uint8Array,
    options: RequestOptions = {},
  ): Promise<TlvReader> {
    const requestId = this.allocateRequestId()
    return this.issue(opcode, requestId, build(requestId), options)
  }

  private issue(
    opcode: BleOpcode,
    requestId: number,
    frame: Uint8Array,
    options: RequestOptions,
  ): Promise<TlvReader> {
    // 先判连接再判鉴权：从未连接时“尚未完成握手”会误导用户去重试握手。
    if (!this.transport.connected) {
      return Promise.reject(new BleError('disconnected', '蓝牙未连接'))
    }
    if (!this.isAuthorizedFor(opcode, options.requireAuth !== false)) {
      return Promise.reject(this.unauthorizedError(opcode))
    }
    if (this.otaUploading && !isOtaOpcode(opcode)) {
      return Promise.reject(
        new BleError('device-error', '固件升级进行中，请等待升级完成或取消后再操作', {
          detail: 'ota-busy',
        }),
      )
    }
    return new Promise<TlvReader>((resolve, reject) => {
      // Chrome Web Bluetooth 同一时刻只允许一个 GATT 操作：把完整请求（写帧 +
      // 等响应）串行化，Promise.all 的调用方仍可工作，但实际按调用顺序依次执行。
      // 超时从请求真正开始发送时计时，排队等待不计入。
      this.queue.push({ kind: 'request', opcode, requestId, frame, options, resolve, reject })
      void this.drainQueue()
    })
  }

  /** 串行排空队列：前一个请求结束（响应/错误/超时/断开）后才开始下一个。 */
  private async drainQueue(): Promise<void> {
    if (this.draining) return
    this.draining = true
    try {
      while (this.queue.length > 0) {
        const item = this.queue.shift() as QueueEntry
        // 入队后到真正发送前可能已断开或失去鉴权：直接失败，不写链路也不悬挂。
        if (!this.transport.connected) {
          item.reject(new BleError('disconnected', '蓝牙未连接'))
          continue
        }
        if (
          item.kind === 'request' &&
          !this.isAuthorizedFor(item.opcode, item.options.requireAuth !== false)
        ) {
          item.reject(this.unauthorizedError(item.opcode))
          continue
        }
        if (item.kind === 'bulk' && !this.authenticated) {
          item.reject(new BleError('unauthorized', '尚未完成蓝牙握手鉴权，无法发送固件数据'))
          continue
        }
        try {
          if (item.kind === 'bulk') {
            const writeBulk = this.transport.writeBulk
            if (typeof writeBulk !== 'function') {
              throw new BleError('unsupported', '当前设备或浏览器不支持 BULK 写无响应通道，无法进行 BLE 固件升级')
            }
            await writeBulk.call(this.transport, item.packet)
            item.resolve()
          } else {
            item.resolve(await this.sendRequest(item))
          }
        } catch (error) {
          item.reject(error)
          // 真断连（即便 transport 未触发 onDisconnect 事件）也要清理后续排队请求，
          // 既避免向已死链路继续写，也避免调用方 promise 悬挂。
          if (isBleError(error) && error.code === 'disconnected') {
            this.clearQueue(error)
          }
        }
      }
    } finally {
      this.draining = false
    }
  }

  /** 发送单个请求并等待其响应（写失败/超时/断开都在这里收口）。 */
  private sendRequest(item: QueuedRequest): Promise<TlvReader> {
    const { opcode, requestId, frame, options } = item
    const timeoutMs = options.timeoutMs ?? this.requestTimeoutMs
    return new Promise<TlvReader>((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(requestId)
        reject(
          new BleError(
            'timeout',
            `设备响应超时（命令 0x${opcode.toString(16)}，${timeoutMs}ms）`,
          ),
        )
      }, timeoutMs)
      this.pending.set(requestId, { opcode, resolve, reject, timer })
      void this.writeFrame(frame, opcode).catch((error) => {
        const pending = this.pending.get(requestId)
        if (!pending) return
        this.pending.delete(requestId)
        clearTimeout(pending.timer)
        pending.reject(error)
      })
    })
  }

  /** 按当前分片长度切包并逐包写入；MTU 被拒时降级到 20 字节整帧重发一次。 */
  private async writeFrame(frame: Uint8Array, opcode: BleOpcode): Promise<void> {
    try {
      const fragments = encodeFragments(frame, opcode, this.chunkBytes)
      for (const fragment of fragments) {
        await this.transport.write(fragment.packet)
      }
    } catch (error) {
      if (isMtuWriteError(error) && this.chunkBytes > BLE_FRAGMENT.defaultChunkBytes) {
        this.chunkBytes = BLE_FRAGMENT.defaultChunkBytes
        const fragments = encodeFragments(frame, opcode, this.chunkBytes)
        for (const fragment of fragments) {
          await this.transport.write(fragment.packet)
        }
        return
      }
      throw error
    }
  }

  private handlePacket(packet: Uint8Array): void {
    let frame: Uint8Array | null
    try {
      frame = this.assembler.push(packet)
    } catch (error) {
      // 分片不连续/超限：丢弃半条消息（方案 §6.3），本次请求以错误收口。
      this.failAllPending(error)
      return
    }
    if (!frame) return

    let response: BleResponse
    try {
      response = decodeResponse(frame)
    } catch (error) {
      this.failAllPending(error)
      return
    }

    const pending = this.pending.get(response.requestId)
    if (!pending) {
      // 未匹配请求的响应（例如设备主动事件）：首期协议无事件通道，忽略即可。
      return
    }
    this.pending.delete(response.requestId)
    clearTimeout(pending.timer)

    if (response.opcode !== responseOpcodeFor(pending.opcode)) {
      pending.reject(
        new BleError(
          'protocol-error',
          `响应 opcode 0x${response.opcode.toString(16)} 与请求 0x${pending.opcode.toString(16)} 不匹配`,
        ),
      )
      return
    }
    if (response.status !== BLE_STATUS.OK) {
      const reason = response.error?.trim()
      if (pending.opcode === BLE_OPCODES.AUTH_HELLO || pending.opcode === BLE_OPCODES.AUTH_PROOF) {
        pending.reject(authError(reason, response.status))
        return
      }
      pending.reject(
        new BleError(
          'device-error',
          reason || `设备返回错误（status=${response.status}）`,
          reason ? { detail: reason } : undefined,
        ),
      )
      return
    }
    pending.resolve(response.reader)
  }

  private handleTransportDisconnect(): void {
    this.teardown()
    this.setState('disconnected', '蓝牙连接已断开，设备已恢复广播')
  }

  private teardown(): void {
    const error = new BleError('disconnected', '蓝牙连接已断开')
    this.failAllPending(error)
    this.clearQueue(error)
    this.authenticated = false
    this.handshakeClientNonce = null
    this.handshakeDeviceNonce = null
    this.otaSession = null
    this.assembler.reset()
    this.transport.onDisconnect = null
    try {
      this.transport.disconnect()
    } catch {
      // 断开阶段的异常没有处置价值。
    }
  }

  private failAllPending(error: unknown): void {
    if (this.pending.size === 0) return
    const entries = [...this.pending.values()]
    this.pending.clear()
    for (const pending of entries) {
      clearTimeout(pending.timer)
      pending.reject(error)
    }
  }

  /** 清理尚未开始的请求（断开/握手失败时调用，避免调用方 promise 悬挂）。 */
  private clearQueue(error: unknown): void {
    if (this.queue.length === 0) return
    const entries = this.queue.splice(0)
    for (const item of entries) item.reject(error)
  }

  private allocateRequestId(): number {
    // request_id 为 varint；从 1 开始按 16 位回绕（>0 便于日志排查）。
    this.nextRequestId = (this.nextRequestId % 0xffff) + 1
    return this.nextRequestId
  }

  private emitCertProgress(progress: CertPushProgress): void {
    this.onCertProgress?.(progress)
  }

  /** 记录并转发连接诊断事件（同时输出到 console，带尝试次数与耗时）。 */
  private reportDiagnostic(
    stage: BleDiagnosticStage,
    message?: string,
    attempt: number = this.currentAttempt,
  ): void {
    const elapsedMs =
      this.connectStartedAt === null ? 0 : Math.max(0, Date.now() - this.connectStartedAt)
    const diagnostic: BleDiagnostic =
      message === undefined
        ? { stage, attempt, elapsedMs }
        : { stage, attempt, elapsedMs, message }
    try {
      const suffix = message ? ` ${message}` : ''
      console.info(
        `[BLE] ${new Date().toISOString()} attempt=${attempt} stage=${stage} elapsed=${elapsedMs}ms${suffix}`,
      )
    } catch {
      // console 不可用时不影响连接流程。
    }
    this.onDiagnostic?.(diagnostic)
  }

  private setState(state: BleConnectionState, detail?: string): void {
    this.currentState = state
    this.onStateChange?.(state, detail)
  }
}

function bleErrorMessage(error: unknown): string {
  if (isBleError(error)) return error.message
  if (error instanceof Error && error.message) return error.message
  return '蓝牙操作失败'
}

/** 连接重试耗尽时的最终错误：保留原错误码与 detail，补充已尝试次数与最后原因。 */
function wrapConnectFailure(error: unknown, attempts: number): BleError {
  const reason = bleErrorMessage(error)
  const message = `蓝牙连接失败（已尝试 ${attempts} 次，最后原因：${reason}）`
  if (isBleError(error)) {
    return new BleError(error.code, message, { cause: error, detail: error.detail })
  }
  return new BleError('connect-failed', message, { cause: error })
}

/**
 * 连接失败是否值得重试（方案 §5.2）：GATT 连接失败、握手超时、瞬时 busy、
 * 握手期间断开。用户取消/不支持/非安全上下文/鉴权失败/API 错误/无设备可复用均不重试。
 */
export function isRetryableConnectError(error: unknown): boolean {
  if (!isBleError(error)) return false
  if (error.detail === 'no-device') return false
  if (error.detail === 'busy') return true
  return (
    error.code === 'connect-failed' ||
    error.code === 'timeout' ||
    error.code === 'disconnected'
  )
}

/** 把固件 AUTH 错误短码映射成可执行的中文原因（保留短码在 detail 供排查）。 */
function authError(code: string | undefined, status: number): BleError {
  switch (code) {
    case 'auth_failed':
      return new BleError(
        'auth-failed',
        '设备鉴权失败：BLE 鉴权密钥不匹配（请确认节点 ID 与平台下发的密钥一致）',
        { detail: code },
      )
    case 'no_key':
      return new BleError(
        'auth-failed',
        '设备未保存 BLE 鉴权密钥（可能已恢复出厂或尚未配网）：请在节点页「重新配网」后重试',
        { detail: code },
      )
    case 'auth_timeout':
      return new BleError('auth-failed', '蓝牙握手超时，请重新连接', { detail: code })
    case 'auth_required':
      return new BleError('auth-failed', '蓝牙握手顺序错误，请重新连接设备', { detail: code })
    default:
      return new BleError('auth-failed', `设备鉴权失败：${code || `status=${status}`}`, {
        detail: code,
      })
  }
}
