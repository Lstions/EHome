/**
 * Web Bluetooth 适配层（浏览器 API 的最小类型面 + 安全上下文检测 + GATT 传输）。
 *
 * 为什么不直接依赖 @types/web-bluetooth：本仓前端依赖是锁定的（pnpm-lock），
 * 为 4 个接口引入类型包不值得；这里只声明**用到的**成员，既满足 strict 类型检查，
 * 又不会把整份规范类型偷偷带进构建。
 *
 * 能力边界（与方案 §6.4 一致，页面必须据此提示）：
 *   · Web Bluetooth 只在**安全上下文**（HTTPS / localhost）可用；
 *   · iOS 上所有浏览器（Safari/Chrome/微信）都不支持 Web Bluetooth，必须用原生 App；
 *   · 用户手势触发 requestDevice()，否则浏览器直接拒绝。
 */
import { BleError } from './errors'
import { BLE_DEVICE_NAME_PREFIX, BLE_GATT, type BleDiagnosticStage } from './types'
import { OTA_BULK_WRITE_CANDIDATES } from './ota'

/** GATT 特征（只声明本仓用到的成员）。 */
export interface BluetoothCharacteristicLike {
  readonly value?: DataView | null
  startNotifications?(): Promise<BluetoothCharacteristicLike>
  stopNotifications?(): Promise<BluetoothCharacteristicLike>
  writeValueWithResponse?(value: BufferSource): Promise<void>
  /** Write Without Response：BLE OTA BULK 数据通道使用（方案 §6.6） */
  writeValueWithoutResponse?(value: BufferSource): Promise<void>
  writeValue?(value: BufferSource): Promise<void>
  addEventListener?(type: string, listener: (event: Event) => void): void
  removeEventListener?(type: string, listener: (event: Event) => void): void
}

export interface BluetoothGattServiceLike {
  getCharacteristic(uuid: string): Promise<BluetoothCharacteristicLike>
}

export interface BluetoothServerLike {
  readonly connected: boolean
  connect(): Promise<BluetoothServerLike>
  disconnect(): void
  getPrimaryService(uuid: string): Promise<BluetoothGattServiceLike>
}

export interface BluetoothDeviceLike {
  readonly id?: string
  readonly name?: string | null
  readonly gatt?: BluetoothServerLike
  addEventListener(type: string, listener: () => void): void
  removeEventListener?(type: string, listener: () => void): void
}

export interface BluetoothRequestOptions {
  filters?: Array<{ services?: string[]; namePrefix?: string; name?: string }>
  optionalServices?: string[]
  acceptAllDevices?: boolean
}

export interface BluetoothLike {
  requestDevice(options: BluetoothRequestOptions): Promise<BluetoothDeviceLike>
  getAvailability?(): Promise<boolean>
}

/** 取 navigator.bluetooth（不存在时返回 null，不抛错 —— 由调用方决定提示文案）。 */
export function getBluetoothApi(): BluetoothLike | null {
  if (typeof navigator === 'undefined') return null
  const nav = navigator as unknown as { bluetooth?: BluetoothLike }
  return nav.bluetooth ?? null
}

/**
 * 是否安全上下文。
 * 只有**明确为 false** 才判为不安全：localhost 在多数实现里 isSecureContext 为 true，
 * 而部分测试环境（happy-dom）根本没有该属性 —— 那时不应误报“必须 HTTPS”。
 */
export function hasSecureContext(): boolean {
  if (typeof window === 'undefined') return true
  return window.isSecureContext !== false
}

export interface BleEnvironment {
  /** 是否可用（安全上下文 + 浏览器支持） */
  supported: boolean
  /** 是否安全上下文 */
  secureContext: boolean
  /** 不可用原因（中文，可直接展示）；可用时为 null */
  reason: string | null
  /** 是否 iOS/iPadOS（用于给出“请用 App”的定向提示） */
  ios: boolean
}

export const IOS_UNSUPPORTED_HINT =
  'iOS 上的浏览器（Safari / Chrome / 微信内置浏览器）均不支持 Web Bluetooth。'

export const SUPPORTED_BROWSER_HINT =
  '请使用 Chrome / Edge（Android、Windows、macOS、Linux、ChromeOS）等支持 Web Bluetooth 的浏览器；iOS 请使用 EHome App（原生蓝牙）。'

/** 检测当前环境是否可用 Web Bluetooth（页面首屏据此给出明确提示而非“未知错误”）。 */
export function detectBleEnvironment(): BleEnvironment {
  const userAgent = typeof navigator === 'undefined' ? '' : navigator.userAgent
  const ios = /iPad|iPhone|iPod/.test(userAgent)
  const secureContext = hasSecureContext()
  const bluetooth = getBluetoothApi()

  if (!secureContext) {
    return {
      supported: false,
      secureContext,
      ios,
      reason:
        'Web Bluetooth 只能在 HTTPS 安全上下文中使用（浏览器限制）。请通过 https:// 地址（或 localhost）打开本页。',
    }
  }
  if (!bluetooth) {
    return {
      supported: false,
      secureContext,
      ios,
      reason: ios ? `${IOS_UNSUPPORTED_HINT}${SUPPORTED_BROWSER_HINT}` : `当前浏览器不支持 Web Bluetooth。${SUPPORTED_BROWSER_HINT}`,
    }
  }
  return { supported: true, secureContext, ios, reason: null }
}

export interface BleTransportConnection {
  deviceId: string
  /** 设备广播名（`EHome-<node_id>`），可能为 null */
  deviceName: string | null
}

export interface BleTransportConnectOptions {
  /**
   * 复用上次已选择的设备重连（不再次 requestDevice，不要求用户手势）。
   * 没有已选设备时必须失败，不能绕过用户手势自动弹选择框。
   */
  reuseDevice?: boolean
}

/** 设备选择器过滤器：按广播名前缀（发现）或精确广播名（重新配网 EHome-<node_id>）。 */
export interface BleDevicePickOptions {
  /** 精确广播名（Web Bluetooth filters.name） */
  name?: string
  /** 广播名前缀（Web Bluetooth filters.namePrefix） */
  namePrefix?: string
}

/**
 * 传输层抽象：GATT 连接 + 单包写入 + 通知订阅。
 *
 * 为什么单独抽出接口：分片/握手/命令层必须能在 vitest 里用假传输**逐字节**验证
 * （真实 Web Bluetooth 无法在 CI 里跑）。生产实现只有 WebBluetoothTransport 一个。
 */
export interface BleTransport {
  readonly connected: boolean
  /** 设备断开（gattserverdisconnected）回调；由客户端设置 */
  onDisconnect: (() => void) | null
  /**
   * 可选：连接阶段回调（供 BleClient 生成诊断事件）。
   * 实现方在 requestDevice / GATT 连接 / 服务发现 / 订阅通知前调用。
   */
  onStage?: ((stage: BleDiagnosticStage) => void) | null
  connect(options?: BleTransportConnectOptions): Promise<BleTransportConnection>
  /**
   * 可选：在用户手势内弹出系统设备选择器并**保存**所选设备（不建立 GATT 连接）。
   * 未配置配网必须在点击事件里先调用它，再做任何网络请求；随后 connect({ reuseDevice: true })
   * 复用同一设备。实现必须只使用 name/namePrefix 过滤（配置页不按服务过滤）。
   */
  pickDevice?(options?: BleDevicePickOptions): Promise<BleTransportConnection>
  disconnect(): void
  write(packet: Uint8Array): Promise<void>
  subscribe(handler: (data: Uint8Array) => void): void
  /**
   * 可选：在 connect 之前登记通知处理器，使传输层能在 startNotifications() 之前挂好监听。
   * 未实现的传输层仍走 connect 后的 subscribe(handler) 兼容路径。
   */
  setNotificationHandler?(handler: (data: Uint8Array) => void): void
  /** 可选：清理当前连接的通知订阅（断开前调用，避免 Chrome/BlueZ 残留通知会话）。 */
  stopNotifications?(): Promise<void>
  /**
   * 可选：BULK 批量数据写入（Write Without Response，OTA 数据通道）。
   * 仅在已连接、已鉴权且 OTA 接收态由 BleClient 调用；失败必须抛出 BleError。
   */
  writeBulk?(packet: Uint8Array): Promise<void>
  /**
   * 可选：探测并缓存 BULK 单次可写最大字节数（含 4 字节 offset 头），
   * 候选从 253 递减到 20（ATT 载荷上限）。写失败时取更小候选并缓存。
   */
  probeBulkChunk?(): Promise<number>
  /** 可选：当前连接是否具备 BULK 写无响应能力 */
  readonly bulkSupported?: boolean
}

/** 把 DOMException/text 收敛成可执行的 BleError。 */
export function normalizeRequestDeviceError(error: unknown): BleError {
  const name = (error as { name?: string } | null)?.name
  const message = (error as { message?: string } | null)?.message
  if (name === 'NotFoundError') {
    return new BleError('user-cancelled', '已取消选择蓝牙设备', { cause: error })
  }
  if (name === 'SecurityError') {
    return new BleError(
      'insecure-context',
      '浏览器拒绝了蓝牙访问：请通过 HTTPS 打开本页，并允许页面使用蓝牙',
      { cause: error },
    )
  }
  if (name === 'NotSupportedError') {
    return new BleError('unsupported', '当前浏览器不支持所选蓝牙设备的必要能力', { cause: error })
  }
  return new BleError('connect-failed', `请求蓝牙设备失败：${message || name || '未知错误'}`, {
    cause: error,
  })
}

function normalizeGattError(error: unknown): BleError {
  if (error instanceof BleError) return error
  const name = (error as { name?: string } | null)?.name
  const message = (error as { message?: string } | null)?.message
  if (isGattBusyError(error)) {
    return new BleError('connect-failed', 'GATT 连接失败：蓝牙正在处理上一条操作，请稍后重试', {
      cause: error,
      detail: 'busy',
    })
  }
  if (name === 'NotFoundError') {
    return new BleError(
      'service-not-found',
      '设备未提供 EHome 管理服务（固件可能未开启 BLE，或设备不是 EHome 节点）',
      { cause: error },
    )
  }
  if (name === 'NetworkError') {
    return new BleError(
      'connect-failed',
      'GATT 连接失败：设备可能已离开范围、电量不足或已被其它手机连接',
      { cause: error },
    )
  }
  return new BleError('connect-failed', `GATT 连接失败：${message || name || '未知错误'}`, {
    cause: error,
  })
}

/** 特征/服务不存在的 DOMException（旧固件无 BULK 特征时用于降级为“不支持 OTA”）。 */
function isNotFoundError(error: unknown): boolean {
  if (error instanceof BleError) return error.code === 'service-not-found'
  const name = (error as { name?: string } | null)?.name
  return name === 'NotFoundError'
}

/** 写入被拒是否因为超过协商 MTU（需要降级到 20 字节分片重发）。 */
export function isMtuWriteError(error: unknown): boolean {
  if (error instanceof BleError) return error.detail === 'mtu'
  const name = (error as { name?: string } | null)?.name
  const message = (error as { message?: string } | null)?.message ?? ''
  // Chrome/BlueZ 对超过协商 MTU 的写入报错文案不同（Invalid Attribute Value Length /
  // GATT operation failed / NotSupportedError），统一按 MTU 问题处理。
  return /too long|invalid length|attribute value length|mtu/i.test(message) || name === 'NotSupportedError'
}

/**
 * GATT 瞬时忙的明确文案（Chromium/BlueZ 同一时刻只允许一个 GATT 操作；
 * 连接/服务发现/startNotifications 刚结束后的首次操作也可能短暂忙）。
 */
const GATT_BUSY_PATTERN = /already in progress|already has a pending command|gatt operation in progress/i

/** 瞬时忙的重试退避（最多 3 次重试，合计 4 次尝试）。 */
export const GATT_BUSY_RETRY_DELAYS_MS = [80, 160, 320]

/**
 * 判断错误是否为 GATT 瞬时忙。
 * busy 表示浏览器已拒绝该操作（未下发到设备），因此重试（含写入）是安全的；
 * 真实断开、NotFound、其它错误都不匹配。
 */
export function isGattBusyError(error: unknown): boolean {
  if (error instanceof BleError) return error.detail === 'busy'
  const message = (error as { message?: string } | null)?.message ?? ''
  return GATT_BUSY_PATTERN.test(message)
}

/** 错误文案是否明确表示 GATT 服务端已断开（Chrome: "GATT Server is disconnected..."）。 */
function isExplicitGattDisconnect(error: unknown): boolean {
  const message = (error as { message?: string } | null)?.message ?? ''
  return /gatt server (?:is )?disconnected|gatt server.*disconnect/i.test(message)
}

/**
 * 把 GATT 写入异常收敛成 BleError。
 * `connected` 是写入失败时 transport 是否仍连接：Chrome 在 GATT 操作重叠时抛
 * NetworkError("GATT operation already in progress")，此时连接并未断开，不能报成
 * disconnected；只有 transport 已断开，或错误明确表示 GATT Server disconnected，
 * 才是真正的断连。
 */
export function normalizeWriteError(error: unknown, connected = true): BleError {
  if (error instanceof BleError) return error
  const name = (error as { name?: string } | null)?.name
  const message = (error as { message?: string } | null)?.message ?? ''
  if (isMtuWriteError(error)) {
    return new BleError('write-failed', 'GATT 写入载荷超过协商 MTU，已自动降级重试', {
      cause: error,
      detail: 'mtu',
    })
  }
  if (!connected || isExplicitGattDisconnect(error)) {
    return new BleError('disconnected', 'GATT 写入失败：蓝牙连接已断开', { cause: error })
  }
  if (isGattBusyError(error)) {
    return new BleError('write-failed', 'GATT 写入失败：蓝牙正在处理上一条 GATT 操作，请稍后重试', {
      cause: error,
      detail: 'busy',
    })
  }
  return new BleError('write-failed', `GATT 写入失败：${message || name || '未知错误'}`, {
    cause: error,
  })
}

/** 生产实现：Web Bluetooth GATT 传输。 */
export class WebBluetoothTransport implements BleTransport {
  onDisconnect: (() => void) | null = null
  /** 连接阶段回调（可选）：供 BleClient 生成诊断事件。 */
  onStage: ((stage: BleDiagnosticStage) => void) | null = null

  private readonly bluetooth: BluetoothLike | null
  private readonly retryDelaysMs: number[]
  private readonly sleep: (ms: number) => Promise<void>
  /**
   * 用户通过 requestDevice 选中的设备。disconnect() 只断开 GATT/通知并保留它，
   * 以便自动重试/重连复用；新的 transport（页面新建 client）没有已选设备，
   * 仍必须重新 requestDevice，不能绕过用户手势。
   */
  private selectedDevice: BluetoothDeviceLike | null = null
  private rx: BluetoothCharacteristicLike | null = null
  private tx: BluetoothCharacteristicLike | null = null
  /** Write Without Response 批量数据特征（OTA）；设备未提供时为 null（其它管理功能仍可用） */
  private bulk: BluetoothCharacteristicLike | null = null
  /** 探测并缓存的 BULK 单次可写长度（含 4 字节 offset 头）；连接重建后失效 */
  private bulkChunkBytes: number | null = null
  private notificationHandler: ((event: Event) => void) | null = null
  private notificationTx: BluetoothCharacteristicLike | null = null
  private packetHandler: ((data: Uint8Array) => void) | null = null

  constructor(options: {
    bluetooth?: BluetoothLike | null
    /** busy 重试退避；默认 GATT_BUSY_RETRY_DELAYS_MS（测试可覆盖） */
    retryDelaysMs?: number[]
    /** 退避等待实现；默认 setTimeout（测试可注入以断言退避序列） */
    sleep?: (ms: number) => Promise<void>
  } = {}) {
    this.bluetooth = options.bluetooth === undefined ? getBluetoothApi() : options.bluetooth
    this.retryDelaysMs = [...(options.retryDelaysMs ?? GATT_BUSY_RETRY_DELAYS_MS)]
    this.sleep =
      options.sleep ??
      ((ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms)))
  }

  get connected(): boolean {
    return Boolean(this.selectedDevice?.gatt?.connected)
  }

  /**
   * 在用户手势内弹出设备选择器并保存所选设备（不建立连接）。
   * 依据方案 §5.4/§2.4.2：名称为 `EHome-<node_id>`，用 namePrefix（发现）或 name（重新配网精确选）。
   */
  async pickDevice(options: BleDevicePickOptions = {}): Promise<BleTransportConnection> {
    if (!hasSecureContext()) {
      throw new BleError(
        'insecure-context',
        'Web Bluetooth 只能在 HTTPS 安全上下文中使用，请通过 https:// 地址打开本页',
      )
    }
    const bluetooth = this.bluetooth
    if (!bluetooth) {
      throw new BleError('unsupported', '当前浏览器不支持 Web Bluetooth')
    }
    const filter = options.name
      ? { name: options.name }
      : { namePrefix: options.namePrefix ?? BLE_DEVICE_NAME_PREFIX }
    let device: BluetoothDeviceLike
    try {
      this.onStage?.('request-device')
      device = await bluetooth.requestDevice({
        filters: [filter],
        optionalServices: [BLE_GATT.service],
      })
    } catch (error) {
      throw normalizeRequestDeviceError(error)
    }
    this.selectedDevice = device
    return { deviceId: device.id ?? '', deviceName: device.name ?? null }
  }

  /** 当前连接是否具备 BULK 写无响应能力（特征存在且浏览器支持 writeValueWithoutResponse）。 */
  get bulkSupported(): boolean {
    return Boolean(this.bulk?.writeValueWithoutResponse)
  }

  async connect(options: BleTransportConnectOptions = {}): Promise<BleTransportConnection> {
    if (!hasSecureContext()) {
      throw new BleError(
        'insecure-context',
        'Web Bluetooth 只能在 HTTPS 安全上下文中使用，请通过 https:// 地址打开本页',
      )
    }
    const bluetooth = this.bluetooth
    if (!bluetooth) {
      throw new BleError('unsupported', '当前浏览器不支持 Web Bluetooth')
    }

    let device: BluetoothDeviceLike
    if (options.reuseDevice === true) {
      if (!this.selectedDevice) {
        // 没有已选设备时不能自动 requestDevice：浏览器要求它由用户手势触发。
        throw new BleError(
          'connect-failed',
          '没有可复用的蓝牙设备：请重新点击「扫描并连接」选择设备',
          { detail: 'no-device' },
        )
      }
      device = this.selectedDevice
    } else {
      try {
        this.onStage?.('request-device')
        // 必须由用户手势调用（页面按钮点击），否则浏览器直接拒绝。
        device = await bluetooth.requestDevice({
          filters: [{ services: [BLE_GATT.service] }],
          optionalServices: [BLE_GATT.service],
        })
      } catch (error) {
        throw normalizeRequestDeviceError(error)
      }
      this.selectedDevice = device
    }

    // 复用同一设备重连前先移掉旧监听，避免重复触发 gattserverdisconnected。
    device.removeEventListener?.('gattserverdisconnected', this.handleDisconnected)
    device.addEventListener('gattserverdisconnected', this.handleDisconnected)
    try {
      const gatt = device.gatt
      if (!gatt) throw new BleError('connect-failed', '设备没有可用的 GATT 服务端')
      // Chrome/BlueZ 同一时刻只允许一个 GATT 操作：连接、服务发现、两个特征发现、
      // 订阅通知必须严格顺序 await，绝不能并发（Promise.all 会让第二个操作立刻 busy）。
      this.onStage?.('gatt-connect')
      const server = await this.withGattRetry(() => gatt.connect())
      this.onStage?.('discover')
      const service = await this.withGattRetry(() => server.getPrimaryService(BLE_GATT.service))
      const rx = await this.withGattRetry(() => service.getCharacteristic(BLE_GATT.rx))
      const tx = await this.withGattRetry(() => service.getCharacteristic(BLE_GATT.tx))
      // BULK 可选：旧固件可能没有该特征，不应因此阻断普通管理功能；
      // 只有 OTA 才要求 BULK 可用（probeBulkChunk/writeBulk 会给出明确错误）。
      let bulk: BluetoothCharacteristicLike | null = null
      try {
        bulk = await this.withGattRetry(() => service.getCharacteristic(BLE_GATT.bulk))
      } catch (error) {
        if (!isNotFoundError(error)) throw error
      }
      this.rx = rx
      this.tx = tx
      this.bulk = bulk
      this.bulkChunkBytes = null
      this.bindNotificationListener(tx)
      if (tx.startNotifications) {
        this.onStage?.('subscribe')
        // Chrome/BlueZ 断开后再次连接可能残留旧通知会话：先清理再重新订阅。
        // （未订阅/已断开时 stopNotifications 可能 reject，忽略即可。）
        if (tx.stopNotifications) {
          try {
            await this.withGattRetry(() => tx.stopNotifications!())
          } catch {
            // 未处于通知态时无需处理。
          }
        }
        const startNotifications = tx.startNotifications.bind(tx)
        await this.withGattRetry(() => startNotifications())
      }
      return { deviceId: device.id ?? '', deviceName: device.name ?? null }
    } catch (error) {
      this.disconnect()
      throw normalizeGattError(error)
    }
  }

  disconnect(): void {
    this.unsubscribe()
    this.packetHandler = null
    const device = this.selectedDevice
    this.rx = null
    this.tx = null
    this.bulk = null
    this.bulkChunkBytes = null
    if (!device) return
    device.removeEventListener?.('gattserverdisconnected', this.handleDisconnected)
    try {
      if (device.gatt?.connected) device.gatt.disconnect()
    } catch {
      // 断开阶段的异常没有处置价值：GATT 连接已不再可用。
    }
    // 保留 selectedDevice：允许自动重试/重连复用同一设备（方案 §5.2）。
    // 新 transport/client 没有已选设备，仍必须重新 requestDevice（用户手势）。
  }

  subscribe(handler: (data: Uint8Array) => void): void {
    const tx = this.tx
    if (!tx) throw new BleError('disconnected', '蓝牙未连接：无法订阅通知')
    this.packetHandler = handler
    this.bindNotificationListener(tx)
  }

  setNotificationHandler(handler: (data: Uint8Array) => void): void {
    this.packetHandler = handler
    if (this.tx) this.bindNotificationListener(this.tx)
  }

  async stopNotifications(): Promise<void> {
    const tx = this.tx
    if (!tx?.stopNotifications) return
    try {
      await this.withGattRetry(() => tx.stopNotifications!())
    } catch {
      // 未订阅或连接已断开：清理失败不影响断开流程。
    }
  }

  async write(packet: Uint8Array): Promise<void> {
    const rx = this.rx
    if (!rx) throw new BleError('disconnected', '蓝牙未连接：无法写入命令')
    try {
      // 仅在明确 busy 时重试：此时浏览器已拒绝本次写入，不会重复执行命令。
      await this.withGattRetry(() => this.writeOnce(rx, packet))
    } catch (error) {
      throw normalizeWriteError(error, this.connected)
    }
  }

  /**
   * 探测 BULK 单次可写长度（含 4 字节 offset 头）：候选 253→…→20 递减；
   * 写失败（载荷超过协商 MTU / 浏览器拒绝）取更小候选，成功后缓存。
   * 探测包为对应长度的全 0 数据；OTA_BEGIN 前设备未进入接收态，会忽略 BULK 数据。
   */
  async probeBulkChunk(): Promise<number> {
    if (!this.connected) throw new BleError('disconnected', '蓝牙未连接')
    const bulk = this.bulk
    if (!bulk) {
      throw new BleError(
        'service-not-found',
        '设备未提供 BULK 数据特征（固件不支持 BLE OTA 或未开启 BULK 通道）',
      )
    }
    if (typeof bulk.writeValueWithoutResponse !== 'function') {
      throw new BleError(
        'unsupported',
        '当前浏览器不支持 Write Without Response（BULK 通道），无法进行 BLE 固件升级；请使用支持 Web Bluetooth 的 Chrome / Edge',
      )
    }
    if (this.bulkChunkBytes !== null) return this.bulkChunkBytes

    let lastError: unknown
    for (const candidate of OTA_BULK_WRITE_CANDIDATES) {
      const probe = new Uint8Array(candidate)
      try {
        await this.withGattRetry(() =>
          bulk.writeValueWithoutResponse!(probe as unknown as BufferSource),
        )
        this.bulkChunkBytes = candidate
        return candidate
      } catch (error) {
        const normalized = normalizeWriteError(error, this.connected)
        // 真实断开与耗尽重试的 busy 都不应继续换更小长度硬试。
        if (normalized.code === 'disconnected' || normalized.detail === 'busy') throw normalized
        // 其余写失败按“载荷过长被拒”处理：取下一个更小候选继续探测。
        lastError = error
      }
    }
    throw new BleError(
      'write-failed',
      `探测 BULK 可写长度失败：${OTA_BULK_WRITE_CANDIDATES[0]}~${OTA_BULK_WRITE_CANDIDATES[OTA_BULK_WRITE_CANDIDATES.length - 1]} 字节候选均被拒绝`,
      { cause: lastError },
    )
  }

  /** 通过 BULK 特征写无响应发送一个 OTA 数据包（offset + data，已由 BleClient 串行化）。 */
  async writeBulk(packet: Uint8Array): Promise<void> {
    if (!this.connected) throw new BleError('disconnected', '蓝牙未连接：无法发送固件数据')
    const bulk = this.bulk
    if (!bulk) {
      throw new BleError('service-not-found', '设备未提供 BULK 数据特征（固件不支持 BLE OTA）')
    }
    if (typeof bulk.writeValueWithoutResponse !== 'function') {
      throw new BleError(
        'unsupported',
        '当前浏览器不支持 Write Without Response（BULK 通道），无法进行 BLE 固件升级',
      )
    }
    if (this.bulkChunkBytes !== null && packet.length > this.bulkChunkBytes) {
      throw new BleError(
        'write-failed',
        `BULK 数据包 ${packet.length} 字节超过已探测可写长度 ${this.bulkChunkBytes} 字节`,
        { detail: 'mtu' },
      )
    }
    try {
      await this.withGattRetry(() =>
        bulk.writeValueWithoutResponse!(packet as unknown as BufferSource),
      )
    } catch (error) {
      throw normalizeWriteError(error, this.connected)
    }
  }

  private async writeOnce(rx: BluetoothCharacteristicLike, packet: Uint8Array): Promise<void> {
    if (rx.writeValueWithResponse) {
      await rx.writeValueWithResponse(packet as unknown as BufferSource)
    } else if (rx.writeValue) {
      await rx.writeValue(packet as unknown as BufferSource)
    } else {
      throw new BleError('write-failed', 'RX 特征不支持写入')
    }
  }

  /** 对明确的 GATT 瞬时忙做有限重试（退避 80/160/320ms）；其它错误立即抛出。 */
  private async withGattRetry<T>(operation: () => Promise<T>): Promise<T> {
    let attempt = 0
    for (;;) {
      try {
        return await operation()
      } catch (error) {
        const delay = this.retryDelaysMs[attempt]
        if (delay === undefined || !isGattBusyError(error)) throw error
        attempt += 1
        if (delay > 0) await this.sleep(delay)
      }
    }
  }

  private readonly handleDisconnected = (): void => {
    this.unbindNotificationListener()
    this.packetHandler = null
    this.rx = null
    this.tx = null
    this.bulk = null
    this.bulkChunkBytes = null
    this.onDisconnect?.()
  }

  private unsubscribe(): void {
    this.unbindNotificationListener()
  }

  /** 把 packetHandler 绑定到当前 tx 的 characteristicvaluechanged 事件（只保留一份监听）。 */
  private bindNotificationListener(tx: BluetoothCharacteristicLike): void {
    this.unbindNotificationListener()
    const handler = this.packetHandler
    if (!handler) return
    this.notificationHandler = (event: Event) => {
      const target = event.target as BluetoothCharacteristicLike | null
      const value = target?.value
      if (!value) return
      // 复制一份：浏览器可能复用底层 ArrayBuffer。
      handler(new Uint8Array(value.buffer, value.byteOffset, value.byteLength).slice())
    }
    this.notificationTx = tx
    tx.addEventListener?.('characteristicvaluechanged', this.notificationHandler)
  }

  private unbindNotificationListener(): void {
    const tx = this.notificationTx
    const handler = this.notificationHandler
    this.notificationHandler = null
    this.notificationTx = null
    if (tx && handler) {
      try {
        tx.removeEventListener?.('characteristicvaluechanged', handler)
        // 停止通知是异步 GATT 操作：不在这里发起（disconnect 时由 gatt.disconnect() 终止），
        // 避免和后续写入/断连重叠；需要清理通知态时走 stopNotifications()/disconnectGracefully()。
      } catch {
        // 停止通知失败不影响后续清理。
      }
    }
  }
}
