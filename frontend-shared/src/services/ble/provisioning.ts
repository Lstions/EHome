/**
 * 蓝牙配网编排（§2.4.3 / §2.5 Flow 1 / Flow 5）：
 *   用户点击手势内 pickDevice（requestDevice）→ 页面调后端 claim/bundle →
 *   GET_INFO(caps) → 未配置态走 ECDH PROV_KEY_EXCHANGE + HKDF；已配置态走 HMAC 握手 + HMAC 会话密钥 →
 *   加密 PROVISION → 返回 applied/reboot_required。
 *
 * 关键约束：
 *   · requestDevice 必须在**点击手势内**先调用；网络请求在设备选好之后才做；
 *   · 未配置设备（caps bit1=1）免握手仅允许配网白名单命令（GET_INFO/WIFI_SCAN/PROV_KEY_EXCHANGE/PROVISION）；
 *   · 已配置设备（GET_INFO 返回 unauthorized 或 caps bit1=0）**不重连**，在同一 GATT 连接内用 ble_auth_key 做
 *     AUTH_HELLO/AUTH_PROOF 握手，再用握手 nonce 派生 HMAC 会话密钥（与固件 ble_auth_session.c 对齐）；
 *   · pick/scan/provision 在会话内串行化：scan/provision 排队执行；pick 需要用户手势，忙碌时直接拒绝而不是排队。
 */
import { BleClient, parseNodeIdFromDeviceName } from './bleClient'
import { BleError } from './errors'
import {
  deriveEcdhSharedSecret,
  deriveHmacProvisionSessionKey,
  deriveProvisionSessionKey,
  encodeProvisioningPayload,
  generateEcdhKeyPair,
} from './session'
import { BLE_CAPS, BLE_DEVICE_NAME_PREFIX, type DeviceInfo, type WifiScanResult } from './types'
import {
  WebBluetoothTransport,
  type BleDevicePickOptions,
  type BleTransport,
  type BleTransportConnection,
} from './webBluetooth'

/** 配网参数：后端 bundle 里的密钥（已由 API 校验并转成原始字节）+ 用户填写的 WiFi/服务器配置。 */
export interface ProvisioningParams {
  /** 设备真实 node_id（用于 ECDH 会话 info、HMAC 会话与 GET_INFO 校验） */
  nodeId: string
  wifiSsid: string
  /** 开放网络为空串 */
  wifiPassword: string
  linkHost: string
  linkPort: number
  /** 32 字节链路 PSK */
  linkPsk: Uint8Array
  /** 16 字节 BLE 鉴权密钥（未配置态用于写入 NVS；已配置态用于 HMAC 握手） */
  bleAuthKey: Uint8Array
}

export interface ProvisioningResult {
  applied: boolean
  rebootRequired: boolean
  /** 设备 GET_INFO 上报的 caps 位（便于排错/展示） */
  caps: number
}

export interface PickedProvisioningDevice {
  deviceId: string
  /** 广播名 EHome-<node_id>；可能为 null（名称不可读时由页面提示） */
  deviceName: string | null
}

/** 连接/首包（GET_INFO 等）超时时的自动重连重试次数（含首次）：Chrome/BlueZ 重连偶发丢通知。 */
export const PROVISION_PROBE_ATTEMPTS = 3

/** caps bit0：是否支持加密 PROVISION（缺失或 0 = 旧固件，提示升级）。 */
export function hasEncryptedProvisionCapability(caps: number | undefined): boolean {
  return caps !== undefined && (caps & BLE_CAPS.PROVISION_ENCRYPTED) !== 0
}

/** caps bit1：当前是否未配置/可配网（允许 ECDH 会话）。 */
export function isUnprovisionedCapability(caps: number | undefined): boolean {
  return caps !== undefined && (caps & BLE_CAPS.UNPROVISIONED) !== 0
}

export interface ProvisioningSessionOptions {
  /** 传输层；默认 WebBluetoothTransport（测试注入假实现） */
  transport?: BleTransport
  /** 普通命令超时（透传 BleClient） */
  requestTimeoutMs?: number
}

/** 配网会话：保存已选设备（用户手势内选定），后续连接/扫描/下发复用该设备；内部串行化操作。 */
export class ProvisioningSession {
  private readonly transport: BleTransport
  private readonly requestTimeoutMs?: number
  private selected: BleTransportConnection | null = null
  private activeClient: BleClient | null = null
  /** 排队中的操作数（不含已开始的 activeKind）：pick 需要手势，有排队/执行中时直接拒绝。 */
  private pendingOperations = 0
  private activeKind: 'pick' | 'scan' | 'provision' | null = null
  /** 操作串行尾：scan/provision 依次排队，避免共用同一 transport/GATT 连接互相断开。 */
  private operationTail: Promise<void> = Promise.resolve()

  constructor(options: ProvisioningSessionOptions = {}) {
    this.transport = options.transport ?? new WebBluetoothTransport()
    this.requestTimeoutMs = options.requestTimeoutMs
  }

  get hasSelectedDevice(): boolean {
    return this.selected !== null
  }

  get selectedDeviceName(): string | null {
    return this.selected?.deviceName ?? null
  }

  /** 已选设备是否对应指定 node_id（广播名 EHome-<node_id>）。 */
  isSelectedForNode(nodeId: string): boolean {
    if (!this.selected) return false
    return (
      parseNodeIdFromDeviceName(this.selected.deviceName) === nodeId ||
      this.selected.deviceName === `${BLE_DEVICE_NAME_PREFIX}${nodeId}`
    )
  }

  /**
   * 必须在用户点击手势内调用：弹出系统选择器并保存设备（不建立 GATT 连接，也不发网络请求）。
   * 发现设备用 namePrefix（EHome-）；重新配网用精确 name（EHome-<node_id>）。
   * 注意：requestDevice 在此**同步**发起（不排入微任务队列），否则浏览器会丢失用户激活；
   * 若有 scan/provision 正在进行（或排队），直接拒绝并提示等待，避免抢占 transport。
   */
  async pickDevice(filter?: BleDevicePickOptions): Promise<PickedProvisioningDevice> {
    if (this.pendingOperations > 0 || this.activeKind !== null) {
      throw new BleError('device-error', '当前有蓝牙操作进行中，请等待完成后再选择设备', {
        detail: 'operation-busy',
      })
    }
    const pick = this.transport.pickDevice
    if (typeof pick !== 'function') {
      throw new BleError('unsupported', '当前蓝牙传输层不支持设备选择（无法在点击手势内弹出选择器）')
    }
    this.activeKind = 'pick'
    let pendingPick: Promise<BleTransportConnection>
    try {
      pendingPick = pick.call(this.transport, filter ?? { namePrefix: BLE_DEVICE_NAME_PREFIX })
    } catch (error) {
      this.activeKind = null
      throw error
    }
    let release!: () => void
    const gate = new Promise<void>((resolve) => {
      release = resolve
    })
    const previous = this.operationTail
    this.operationTail = previous.then(() => gate)
    try {
      await previous
      const connection = await pendingPick
      this.selected = connection
      return { deviceId: connection.deviceId, deviceName: connection.deviceName }
    } finally {
      this.activeKind = null
      release()
    }
  }

  /**
   * 执行配网：先尝试未配置模式 pre-auth GET_INFO；
   *   · GET_INFO 成功且 caps bit1=1 → ECDH PROV_KEY_EXCHANGE + HKDF + PROVISION；
   *   · GET_INFO 成功且 caps bit1=0 → 切 HMAC 握手 + HMAC 会话密钥 + PROVISION；
   *   · GET_INFO 返回 unauthorized（已配置设备无握手）→ 切 HMAC 握手 + HMAC 会话密钥 + PROVISION；
   *   · caps 缺失/bit0=0 → 提示升级旧固件（不发送 PROVISION）。
   * 结束（成功或失败）都会断开 GATT；任何失败都会清空已选设备（Web Bluetooth 复用失败后的缓存
   * 设备句柄再次连 GATT 容易连续失败），下次重试必须重新 pickDevice；成功后保留。
   */
  async provision(params: ProvisioningParams): Promise<ProvisioningResult> {
    try {
      if (!params.nodeId) throw new BleError('invalid-argument', '缺少设备 node_id，无法开始配网')
      if (params.linkPsk.length !== 32) {
        throw new BleError('invalid-argument', '配网材料中的链路 PSK 必须为 32 字节')
      }
      if (params.bleAuthKey.length !== 16) {
        throw new BleError('invalid-argument', '配网材料中的 BLE 鉴权密钥必须为 16 字节')
      }
      this.requireSelectedDevice('尚未重新选择蓝牙设备：请点击「选择蓝牙设备」重新选择后再试')
      // 先做本地字段校验：非法配置不发上蓝牙链路。
      const plaintext = encodeProvisioningPayload(params)
      const result = await this.enqueue('provision', () => this.provisionInternal(params, plaintext))
      // applied=false 同样视为配网失败：设备未确认应用配置，不能继续复用旧设备句柄。
      if (!result.applied) this.selected = null
      return result
    } catch (error) {
      // 任意配网失败（校验/连接/握手/设备逐环节校验/应用失败）都清空缓存选择设备。
      this.selected = null
      throw error
    }
  }

 /** 未配置 / 已配置（重置后）都可用：GET_INFO 预检后按设备当前模式选择会话。 */
 private async provisionInternal(
   params: ProvisioningParams,
   plaintext: Uint8Array,
 ): Promise<ProvisioningResult> {
    // 排队等待期间可能因其它操作失败清空已选设备：开始执行前复核，绝不复用 transport 残留设备。
    this.requireSelectedDevice('尚未重新选择蓝牙设备：请点击「选择蓝牙设备」重新选择后再试')
    let lastError: unknown = null
    // 单连接编排：每次尝试只 connect 一次；连接/首包（GET_INFO）超时时清理旧 GATT、
    // 重连并重订阅后再试（Chrome/BlueZ 断开重连后偶发丢通知）。进入 PROVISION 下发后不重试。
    for (let attempt = 1; attempt <= PROVISION_PROBE_ATTEMPTS; attempt += 1) {
      const client = this.createProvisionClient(params.nodeId)
      this.activeClient = client
      let prepared: { mode: 'ecdh' | 'hmac'; caps: number }
      try {
        prepared = await this.prepareSession(client, params)
      } catch (error) {
        lastError = error
        await this.disconnectClientGracefully(client)
        if (this.activeClient === client) this.activeClient = null
        if (attempt < PROVISION_PROBE_ATTEMPTS && this.selected !== null && this.isRetryableProbeFailure(error)) {
          continue
        }
        throw error
      }
      try {
        if (prepared.mode === 'ecdh') {
          return await this.provisionUnprovisioned(client, params, plaintext, prepared.caps)
        }
        return await this.provisionAuthenticated(client, params, plaintext, prepared.caps)
      } finally {
        await this.disconnectClientGracefully(client)
        if (this.activeClient === client) this.activeClient = null
      }
    }
    throw lastError ?? new BleError('connect-failed', '配网连接失败，请重新选择设备后重试')
  }

  /** 连接并按设备状态准备会话（未配置 ECDH / 已配置同连接 HMAC 握手）；不发送 PROVISION。 */
  private async prepareSession(
    client: BleClient,
    params: ProvisioningParams,
  ): Promise<{ mode: 'ecdh' | 'hmac'; caps: number }> {
    try {
      await client.connect({ reuseDevice: true })
    } catch (error) {
      // 缓存设备无法连接：清除选择，让页面下次重试在点击手势内重新 requestDevice。
      if (this.isConnectFailure(error)) this.selected = null
      throw error
    }
    let info: DeviceInfo | null = null
    try {
      info = await client.getInfo()
    } catch (error) {
      // 已配置设备在未握手时 GET_INFO 返回 unauthorized：同连接升级 HMAC，不重连。
      if (!this.isAuthRequiredError(error)) throw error
    }
    if (info) {
      this.assertNodeIdMatches(info, params.nodeId)
      if (!hasEncryptedProvisionCapability(info.caps)) throw this.oldFirmwareError()
      if (isUnprovisionedCapability(info.caps)) {
        return { mode: 'ecdh', caps: info.caps ?? 0 }
      }
      // 已配置模式（caps bit1=0）但 GET_INFO 未拒绝：同样切 HMAC 会话。
    }
    if (!params.bleAuthKey || params.bleAuthKey.length !== 16) {
      throw new BleError(
        'unauthorized',
        '设备已配置且需要 BLE 鉴权才能重新配网：配网材料缺少 ble_auth_key，请重新获取配网材料后重试',
      )
    }
    // 同一 GATT 连接内升级/执行 HMAC 握手（使用 bundle ble_auth_key + nodeId），复用握手 nonce。
    try {
      await client.authenticate(params.bleAuthKey, params.nodeId)
    } catch (error) {
      if (this.isConnectFailure(error)) this.selected = null
      throw error
    }
    const info2 = await client.getInfo()
    this.assertNodeIdMatches(info2, params.nodeId)
    if (!hasEncryptedProvisionCapability(info2.caps)) throw this.oldFirmwareError()
    return { mode: 'hmac', caps: info2.caps ?? 0 }
  }

  /** 未配置模式：ECDH P-256 会话密钥 → 加密 PROVISION。 */
  private async provisionUnprovisioned(
    client: BleClient,
    params: ProvisioningParams,
    plaintext: Uint8Array,
    caps: number,
  ): Promise<ProvisioningResult> {
    const { privateKey, publicKey } = await generateEcdhKeyPair()
    const serverPublicKey = await client.provKeyExchange(publicKey)
    const sharedSecret = await deriveEcdhSharedSecret(privateKey, serverPublicKey)
    const sessionKey = await deriveProvisionSessionKey({
      sharedSecret,
      clientPublicKey: publicKey,
      serverPublicKey,
      nodeId: params.nodeId,
    })
    const result = await client.provisionEncrypted(plaintext, sessionKey)
    return { applied: result.applied, rebootRequired: result.rebootRequired, caps }
  }

 /** 已配置模式：ble_auth_key 走 HMAC 握手，握手 nonce 派生 HMAC 会话密钥 → 加密 PROVISION。 */
 private async provisionAuthenticated(
    client: BleClient,
    params: ProvisioningParams,
    plaintext: Uint8Array,
    caps: number,
  ): Promise<ProvisioningResult> {
    const nonces = client.handshakeNonces
    if (!nonces) {
      throw new BleError('auth-failed', '蓝牙握手已完成但缺少会话 nonce，无法派生配网会话密钥；请重新连接设备后重试')
    }
    const sessionKey = await deriveHmacProvisionSessionKey({
      bleAuthKey: params.bleAuthKey,
      nodeId: params.nodeId,
      clientNonce: nonces.clientNonce,
      serverNonce: nonces.deviceNonce,
    })
    const result = await client.provisionEncrypted(plaintext, sessionKey)
    return { applied: result.applied, rebootRequired: result.rebootRequired, caps }
  }

  /**
   * 未配置模式 pre-auth WiFi 扫描（GET_INFO/WIFI_SCAN 在未配置白名单内，无需握手）。
   * 复用已选设备连接；失败/完成都会断开 GATT。仅用于表单辅助选择，不替代完整配网。
   */
  async scanWifi(): Promise<WifiScanResult> {
    this.requireSelectedDevice('尚未选择蓝牙设备：请先点击「扫描并选择设备」')
    return this.enqueue('scan', async () => {
      // 排队等待期间可能被清空已选设备：开始执行前复核。
      this.requireSelectedDevice('尚未选择蓝牙设备：请先点击「扫描并选择设备」')
      const client = this.createProvisionClient(undefined)
      this.activeClient = client
      try {
        try {
          await client.connect({ reuseDevice: true })
        } catch (error) {
          if (this.isConnectFailure(error)) this.selected = null
          throw error
        }
        return await client.wifiScan()
      } finally {
        await this.disconnectClientGracefully(client)
        if (this.activeClient === client) this.activeClient = null
      }
    })
  }

  /** 仅首包/连接准备阶段的 timeout 允许自动重连重试；进入 PROVISION 下发后不重试。 */
  private isRetryableProbeFailure(error: unknown): boolean {
    return error instanceof BleError && error.code === 'timeout'
  }

  private async disconnectClientGracefully(client: BleClient): Promise<void> {
    try {
      await client.disconnectGracefully()
    } catch {
      client.disconnect()
    }
  }

  /** 断开当前活动连接（页面卸载时调用）；已选设备仍保留在传输层（下次点击可复用）。 */
  disconnect(): void {
    this.activeClient?.disconnect()
    this.activeClient = null
  }

  /** scan/provision 串行排队（避免共用 transport 时互相断开/抢占）。 */
  private enqueue<T>(kind: 'scan' | 'provision', task: () => Promise<T>): Promise<T> {
    const previous = this.operationTail
    this.pendingOperations += 1
    let release!: () => void
    const gate = new Promise<void>((resolve) => {
      release = resolve
    })
    this.operationTail = previous.then(() => gate)
    return (async () => {
      await previous
      this.pendingOperations = Math.max(0, this.pendingOperations - 1)
      this.activeKind = kind
      try {
        return await task()
      } finally {
        this.activeKind = null
        release()
      }
    })()
  }

  private assertNodeIdMatches(info: DeviceInfo, nodeId: string): void {
    if (info.nodeId && info.nodeId !== nodeId) {
      throw new BleError(
        'protocol-error',
        `设备 node_id 与预期设备不一致（设备=${info.nodeId}，预期=${nodeId}）`,
      )
    }
  }

  private oldFirmwareError(): BleError {
    return new BleError(
      'unsupported',
      '设备固件不支持加密蓝牙配网（GET_INFO 未上报 caps 或 bit0=0）；请先升级固件后再蓝牙配网',
      { detail: 'old-firmware' },
    )
  }

  /** 未握手 GET_INFO 被拒（已配置设备）：只认 unauthorized/auth_required，其它错误原样抛出。 */
  private isAuthRequiredError(error: unknown): boolean {
    if (!(error instanceof BleError)) return false
    if (error.code === 'unauthorized') return true
    if (error.code !== 'device-error') return false
    const reason = `${error.detail ?? ''} ${error.message}`.toLowerCase()
    return (
      reason.includes('unauthorized') ||
      reason.includes('auth_required') ||
      reason.includes('already_configured')
    )
  }

  /** 连接阶段失败（设备不可达/断开/无缓存设备）：清除已选设备，下次重试在点击手势内重新选设备。 */
  private isConnectFailure(error: unknown): boolean {
    if (!(error instanceof BleError)) return false
    if (error.detail === 'no-device') return true
    return (
      error.code === 'connect-failed' ||
      error.code === 'disconnected' ||
      error.code === 'timeout' ||
      error.code === 'device-not-found'
    )
  }

  /** 执行体开始前确认仍持有已选设备；没有则抛 connect-failed/no-device，避免复用 transport 残留设备。 */
  private requireSelectedDevice(message: string): void {
    if (!this.selected) {
      throw new BleError('connect-failed', message, { detail: 'no-device' })
    }
  }

  private createProvisionClient(nodeId: string | undefined): BleClient {
    return new BleClient({
      transport: this.transport,
      authMode: 'provision',
      nodeId,
      // 未配置模式不握手，不会调用 authKeyProvider；给出拒绝式兜底避免误用。
      authKeyProvider: async () => {
        throw new BleError('unauthorized', '未配置配网模式不使用 BLE 鉴权密钥')
      },
      ...(this.requestTimeoutMs !== undefined ? { requestTimeoutMs: this.requestTimeoutMs } : {}),
    })
  }

}

/** 创建设备配网会话（页面使用；测试可注入 transport）。 */
export function createProvisioningSession(
  options: ProvisioningSessionOptions = {},
): ProvisioningSession {
  return new ProvisioningSession(options)
}
