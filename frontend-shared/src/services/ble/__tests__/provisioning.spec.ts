import { describe, expect, it } from 'vitest'
import { createDecipheriv, createECDH, createHmac, hkdfSync } from 'node:crypto'
import { BleClient, PROVISION_TIMEOUT_MS } from '../bleClient'
import { BleError } from '../errors'
import { FragmentAssembler, encodeFragments } from '../fragment'
import { PROVISION_PROBE_ATTEMPTS, createProvisioningSession } from '../provisioning'
import { deriveHmacProvisionSessionKey, encodeProvisioningPayload } from '../session'
import { responseOpcodeFor } from '../commands'
import { TlvReader, TlvWriter } from '../tlv'
import { BLE_AUTH_PREFIX, BLE_OPCODES, BLE_PROVISION_DOMAIN } from '../types'
import type {
  BleDevicePickOptions,
  BleTransport,
  BleTransportConnection,
  BleTransportConnectOptions,
} from '../webBluetooth'

function bytes(length: number, fill: (index: number) => number): Uint8Array {
  const out = new Uint8Array(length)
  for (let i = 0; i < length; i += 1) out[i] = fill(i) & 0xff
  return out
}

function le32(value: number): Buffer {
  const out = Buffer.alloc(4)
  out.writeUInt32LE(value >>> 0, 0)
  return out
}

interface FakeDeviceOptions {
  nodeId?: string
  /** GET_INFO field 21：null 表示旧固件缺失字段 */
  caps?: number | null
  reportNodeId?: string
  applied?: boolean
  rebootRequired?: boolean
  /** 已配置设备（带 ble_auth_key）：未握手 GET_INFO 默认 unauthorized，需 HMAC 握手。 */
  configured?: boolean
  /** 兼容固件：已配置但未握手 GET_INFO 仍放行（返回 caps bit1=0）。 */
  allowGetInfoWithoutAuth?: boolean
  /** 设备侧 ble_auth_key（已配置 HMAC 握手与 HMAC 会话密钥）。 */
  bleAuthKey?: Uint8Array
  /** 模拟 PROVISION 逐环节校验失败的错误短码（如 wifi_auth_failed/server_tls_failed）。 */
  provisionError?: string
}

/**
 * 假「未配置设备」：设备端用 node:crypto 独立实现 ECDH/HKDF/AES-GCM 解密（与浏览器 WebCrypto 互为参考）。
 * 只有解密并校验内层 TLV 成功后才回 applied=1，因此能证明客户端加密字节与协议完全对齐。
 */
class FakeProvisioningTransport implements BleTransport {
  connected = false
  onDisconnect: (() => void) | null = null
  readonly pickCalls: Array<BleDevicePickOptions | undefined> = []
  readonly connectCalls: Array<BleTransportConnectOptions | undefined> = []
  readonly sentOpcodes: number[] = []
  disconnectCalls = 0
  /** 测试用：丢弃接下来 N 次 GET_INFO 响应（模拟 Chrome/BlueZ 重连后丢通知）。 */
  dropGetInfoResponses = 0
  /** 测试用：让 WIFI_SCAN 响应延迟到该 Promise resolve（验证操作串行化）。 */
  wifiScanGate: Promise<void> | null = null
  decoded: null | {
    wifiSsid: string
    wifiPassword: string
    linkHost: string
    linkPort: number
    linkPsk: Buffer
    bleAuthKey: Buffer
  } = null

  private notify: ((data: Uint8Array) => void) | null = null
  private readonly assembler = new FragmentAssembler()
  private readonly nodeId: string
  private readonly caps: number | null
  private readonly reportNodeId: string
  private readonly applied: boolean
  private readonly rebootRequired: boolean
  private readonly configured: boolean
  private readonly allowGetInfoWithoutAuth: boolean
  private readonly bleAuthKey: Buffer
  private readonly provisionError: string | null
  private readonly connectErrorQueue: unknown[] = []
  private readonly serverPrivateKey: Buffer
  private readonly serverPublicKey: Buffer
  private sessionKey: Buffer | null = null
  private authenticated = false
  private clientNonce: Buffer | null = null
  private serverNonce: Buffer | null = null
  private hmacSessionKey: Buffer | null = null
  private selectedName: string | null = null

  constructor(options: FakeDeviceOptions = {}) {
    this.nodeId = options.nodeId ?? 'node-test'
    this.configured = options.configured === true
    this.allowGetInfoWithoutAuth = options.allowGetInfoWithoutAuth === true
    this.bleAuthKey = Buffer.from(options.bleAuthKey ?? bytes(16, (i) => 0x80 + i))
    this.provisionError = options.provisionError ?? null
    this.caps = options.caps === undefined ? (this.configured ? 1 : 3) : options.caps
    this.reportNodeId = options.reportNodeId ?? this.nodeId
    this.applied = options.applied !== false
    this.rebootRequired = options.rebootRequired !== false
    const ecdh = createECDH('prime256v1')
    const privateKey = Buffer.alloc(32)
    privateKey[31] = 7
    ecdh.setPrivateKey(privateKey)
    this.serverPrivateKey = privateKey
    this.serverPublicKey = ecdh.getPublicKey()
  }

  async pickDevice(options?: BleDevicePickOptions): Promise<BleTransportConnection> {
    this.pickCalls.push(options)
    const name = options?.name ?? `EHome-${this.nodeId}`
    this.selectedName = name
    return { deviceId: 'dev-1', deviceName: name }
  }

  async connect(options?: BleTransportConnectOptions): Promise<BleTransportConnection> {
    this.connectCalls.push(options)
    const queuedError = this.connectErrorQueue.shift()
    if (queuedError !== undefined) throw queuedError
    this.connected = true
    // 每次建立新连接都要求重新握手（与固件连接级鉴权状态一致）。
    this.authenticated = false
    this.clientNonce = null
    this.serverNonce = null
    this.hmacSessionKey = null
    this.sessionKey = null
    return { deviceId: 'dev-1', deviceName: this.selectedName ?? `EHome-${this.nodeId}` }
  }

  disconnect(): void {
    this.disconnectCalls += 1
    this.connected = false
  }

  /** 测试用：让下一次 connect 失败（如缓存设备已离开范围/被其它手机占用）。 */
  failNextConnect(error: unknown): void {
    this.connectErrorQueue.push(error)
  }

  /** 测试用：丢弃接下来 count 次 GET_INFO 响应（不 Notify，触发客户端超时）。 */
  dropNextGetInfo(count = 1): void {
    this.dropGetInfoResponses += count
  }

  subscribe(handler: (data: Uint8Array) => void): void {
    this.notify = handler
  }

  async write(packet: Uint8Array): Promise<void> {
    let frame: Uint8Array | null
    try {
      frame = this.assembler.push(packet)
    } catch {
      return
    }
    if (!frame) return
    const opcode = frame[0]
    const reader = new TlvReader(frame.subarray(1))
    const requestId = reader.getVarint(1)
    this.sentOpcodes.push(opcode)
    const response = this.handle(opcode, requestId, reader)
    if (response) {
      if (opcode === BLE_OPCODES.WIFI_SCAN && this.wifiScanGate) await this.wifiScanGate
      if (opcode === BLE_OPCODES.GET_INFO && this.dropGetInfoResponses > 0) {
        this.dropGetInfoResponses -= 1
        return
      }
      this.deliver(response)
    }
  }

  private handle(opcode: number, requestId: number, reader: TlvReader): Uint8Array | null {
    if (!this.isAllowed(opcode)) return this.err(opcode, requestId, 'unauthorized')
    switch (opcode) {
      case BLE_OPCODES.AUTH_HELLO: {
        const clientNonce = Buffer.from(reader.getBytes(2))
        if (clientNonce.length !== 16) return this.err(opcode, requestId, 'auth_failed')
        this.clientNonce = clientNonce
        this.serverNonce = Buffer.from(bytes(16, (i) => 0x55 + i))
        return this.ok(opcode, requestId, (writer) =>
          writer.writeBytes(3, new Uint8Array(this.serverNonce as Buffer)),
        )
      }
      case BLE_OPCODES.AUTH_PROOF: {
        if (!this.clientNonce || !this.serverNonce) {
          return this.err(opcode, requestId, 'auth_required')
        }
        const proof = Buffer.from(reader.getBytes(2))
        const prefix = Buffer.from(BLE_AUTH_PREFIX + this.nodeId)
        const expected = createHmac('sha256', this.bleAuthKey)
          .update(prefix)
          .update(this.clientNonce)
          .update(this.serverNonce)
          .digest()
          .subarray(0, 16)
        if (!proof.equals(expected)) return this.err(opcode, requestId, 'auth_failed')
        const serverProof = createHmac('sha256', this.bleAuthKey)
          .update(prefix)
          .update(this.serverNonce)
          .update(this.clientNonce)
          .digest()
          .subarray(0, 16)
        // 与固件 ble_auth_session_hmac_key 对齐：HMAC(key, 域 || node_id || 0x00 || client_nonce || server_nonce)。
        this.hmacSessionKey = Buffer.from(
          createHmac('sha256', this.bleAuthKey)
            .update(
              Buffer.concat([
                Buffer.from(BLE_PROVISION_DOMAIN),
                Buffer.from(this.nodeId),
                Buffer.from([0x00]),
                this.clientNonce,
                this.serverNonce,
              ]),
            )
            .digest(),
        )
        this.authenticated = true
        return this.ok(opcode, requestId, (writer) =>
          writer.writeBytes(3, new Uint8Array(serverProof)),
        )
      }
      case BLE_OPCODES.GET_INFO:
        return this.ok(opcode, requestId, (writer) => {
          writer.writeString(10, this.reportNodeId)
          writer.writeString(11, 'c6-n8')
          writer.writeString(12, '2.9.0')
          if (this.caps !== null) writer.writeVarint(21, this.caps)
        })
      case BLE_OPCODES.PROV_KEY_EXCHANGE: {
        if (this.configured) return this.err(opcode, requestId, 'already_configured')
        const clientPublicKey = Buffer.from(reader.getBytes(2))
        const ecdh = createECDH('prime256v1')
        ecdh.setPrivateKey(this.serverPrivateKey)
        const shared = ecdh.computeSecret(clientPublicKey)
        const salt = Buffer.concat([clientPublicKey, this.serverPublicKey])
        const info = Buffer.concat([Buffer.from(BLE_PROVISION_DOMAIN), Buffer.from(this.nodeId)])
        this.sessionKey = Buffer.from(hkdfSync('sha256', shared, salt, info, 32))
        return this.ok(opcode, requestId, (writer) =>
          writer.writeBytes(3, new Uint8Array(this.serverPublicKey)),
        )
      }
      case BLE_OPCODES.PROVISION: {
        const sessionKey = this.authenticated ? this.hmacSessionKey : this.sessionKey
        if (!sessionKey) return this.err(opcode, requestId, 'no_session')
        try {
          const iv = Buffer.from(reader.getBytes(2))
          const ciphertext = Buffer.from(reader.getBytes(3))
          const tag = ciphertext.subarray(ciphertext.length - 16)
          const body = ciphertext.subarray(0, ciphertext.length - 16)
          const aad = Buffer.concat([
            Buffer.from(BLE_PROVISION_DOMAIN),
            Buffer.from([0x16]),
            le32(requestId),
          ])
          const decipher = createDecipheriv('aes-256-gcm', sessionKey, iv)
          decipher.setAAD(aad)
          decipher.setAuthTag(tag)
          const plaintext = Buffer.concat([decipher.update(body), decipher.final()])
          const tlv = new TlvReader(new Uint8Array(plaintext))
          this.decoded = {
            wifiSsid: tlv.getString(10),
            wifiPassword: tlv.getString(11, ''),
            linkHost: tlv.getString(12),
            linkPort: tlv.getVarint(13),
            linkPsk: Buffer.from(tlv.getBytes(14)),
            bleAuthKey: Buffer.from(tlv.getBytes(15)),
          }
        } catch {
          return this.err(opcode, requestId, 'bad_tag')
        }
        if (this.provisionError) return this.err(opcode, requestId, this.provisionError)
        return this.ok(opcode, requestId, (writer) => {
          writer.writeVarint(10, this.applied ? 1 : 0)
          writer.writeVarint(11, this.rebootRequired ? 1 : 0)
        })
      }
      case BLE_OPCODES.WIFI_SCAN:
        return this.ok(opcode, requestId, (writer) => {
          writer.writeVarint(10, 1)
          const ap = new TlvWriter()
          ap.writeString(1, 'ap-one')
          ap.writeVarint(2, -45 >>> 0)
          ap.writeVarint(3, 3)
          writer.writeBytes(11, ap.finish())
        })
      default:
        return this.err(opcode, requestId, 'UNSUPPORTED')
    }
  }

  /** 固件鉴权门控：未配置白名单；已配置需 HMAC 已认证（兼容 allowGetInfoWithoutAuth）。 */
  private isAllowed(opcode: number): boolean {
    if (opcode === BLE_OPCODES.AUTH_HELLO || opcode === BLE_OPCODES.AUTH_PROOF) return true
    if (!this.configured) {
      return (
        opcode === BLE_OPCODES.GET_INFO ||
        opcode === BLE_OPCODES.WIFI_SCAN ||
        opcode === BLE_OPCODES.PROVISION ||
        opcode === BLE_OPCODES.PROV_KEY_EXCHANGE
      )
    }
    if (this.authenticated) return true
    return this.allowGetInfoWithoutAuth && opcode === BLE_OPCODES.GET_INFO
  }

  private ok(
    opcode: number,
    requestId: number,
    build?: (writer: TlvWriter) => void,
  ): Uint8Array {
    return this.response(opcode, requestId, 0, undefined, build)
  }

  private err(opcode: number, requestId: number, error: string): Uint8Array {
    return this.response(opcode, requestId, 1, error)
  }

  private response(
    opcode: number,
    requestId: number,
    status: number,
    error: string | undefined,
    build?: (writer: TlvWriter) => void,
  ): Uint8Array {
    const writer = new TlvWriter()
    writer.writeVarint(1, requestId)
    writer.writeVarint(2, status)
    if (error !== undefined) {
      // AUTH 响应 error 在字段 4（字段 3 留给 nonce/proof），与固件一致。
      const isAuth =
        opcode === BLE_OPCODES.AUTH_HELLO || opcode === BLE_OPCODES.AUTH_PROOF
      writer.writeString(isAuth ? 4 : 3, error)
    }
    build?.(writer)
    const payload = writer.finish()
    const frame = new Uint8Array(payload.length + 1)
    frame[0] = responseOpcodeFor(opcode)
    frame.set(payload, 1)
    return frame
  }

  private deliver(frame: Uint8Array): void {
    for (const fragment of encodeFragments(frame, frame[0], 20)) {
      this.notify?.(fragment.packet)
    }
  }
}

const PSK = bytes(32, (i) => i + 1)
const BLE_AUTH_KEY = bytes(16, (i) => 0x80 + i)

function makeParams(nodeId = 'node-test') {
  return {
    nodeId,
    wifiSsid: 'home-wifi',
    wifiPassword: 'secret-wifi-pass',
    linkHost: 'ehome.example.com',
    linkPort: 8883,
    linkPsk: PSK,
    bleAuthKey: BLE_AUTH_KEY,
  }
}

describe('未配置配网编排（ProvisioningSession）', () => {
  it('pickDevice 在点击手势内用 namePrefix 发现；provision 复用设备做 GET_INFO → ECDH → PROVISION', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    const picked = await session.pickDevice({ namePrefix: 'EHome-' })
    expect(transport.pickCalls).toEqual([{ namePrefix: 'EHome-' }])
    expect(picked.deviceName).toBe('EHome-node-test')

    const result = await session.provision(makeParams())
    expect(result).toEqual({ applied: true, rebootRequired: true, caps: 3 })
    // provision 不再弹选择器（requestDevice 只在发现/继续配网点击时发生）
    expect(transport.pickCalls).toHaveLength(1)
    expect(transport.connectCalls[0]).toMatchObject({ reuseDevice: true })
    expect(transport.sentOpcodes).toEqual([0x10, 0x17, 0x16])
    expect(transport.disconnectCalls).toBeGreaterThanOrEqual(1)
    // 设备端（node:crypto 参考实现）成功解密并校验内层 TLV
    expect(transport.decoded).not.toBeNull()
    expect(transport.decoded!.wifiSsid).toBe('home-wifi')
    expect(transport.decoded!.wifiPassword).toBe('secret-wifi-pass')
    expect(transport.decoded!.linkHost).toBe('ehome.example.com')
    expect(transport.decoded!.linkPort).toBe(8883)
    expect(transport.decoded!.linkPsk.equals(Buffer.from(PSK))).toBe(true)
    expect(transport.decoded!.bleAuthKey.equals(Buffer.from(BLE_AUTH_KEY))).toBe(true)
    expect(session.selectedDeviceName).toBe('EHome-node-test')
    expect(session.isSelectedForNode('node-test')).toBe(true)
  })

  it('继续配网：pickDevice 使用精确 name=EHome-<node_id> 过滤', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    expect(transport.pickCalls[0]).toEqual({ name: 'EHome-node-test' })
    expect(session.isSelectedForNode('node-test')).toBe(true)
    expect(session.isSelectedForNode('other-node')).toBe(false)
  })

  it('旧固件（caps 缺失或 bit0=0）：提示升级固件，不发 ECDH/PROVISION', async () => {
    for (const caps of [null, 2]) {
      const transport = new FakeProvisioningTransport({ caps })
      const session = createProvisioningSession({ transport })
      await session.pickDevice({ namePrefix: 'EHome-' })
      await expect(session.provision(makeParams())).rejects.toMatchObject({
        code: 'unsupported',
        message: expect.stringContaining('升级固件'),
      })
      expect(transport.sentOpcodes).toEqual([0x10])
      expect(transport.decoded).toBeNull()
    }
  })


  it('GET_INFO 的 node_id 与待配网设备不一致时拒绝（防配错设备）', async () => {
    const transport = new FakeProvisioningTransport({ reportNodeId: 'other-node' })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ namePrefix: 'EHome-' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'protocol-error',
      message: expect.stringContaining('不一致'),
    })
    expect(transport.sentOpcodes).toEqual([0x10])
  })

  it('applied=0 视为配网失败：清空已选设备，必须重新 pickDevice 后才能再次 provision', async () => {
    const transport = new FakeProvisioningTransport({ applied: false, rebootRequired: false })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ namePrefix: 'EHome-' })
    const result = await session.provision(makeParams())
    expect(result).toEqual({ applied: false, rebootRequired: false, caps: 3 })
    expect(session.hasSelectedDevice).toBe(false)
    expect(session.isSelectedForNode('node-test')).toBe(false)
    const connectCallsAfterFailure = transport.connectCalls.length
    // 未重新选择设备：再次 provision 必须被拒绝，不复用旧设备句柄发起 GATT 连接
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'connect-failed',
      detail: 'no-device',
    })
    expect(transport.connectCalls).toHaveLength(connectCallsAfterFailure)
    await session.pickDevice({ namePrefix: 'EHome-' })
    expect(transport.pickCalls).toHaveLength(2)
    await expect(session.provision(makeParams())).resolves.toEqual({
      applied: false,
      rebootRequired: false,
      caps: 3,
    })
  })

  it('未配置模式 pre-auth WiFi 扫描：复用已选设备发 WIFI_SCAN，无需握手', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    const scan = await session.scanWifi()
    expect(scan.aps).toHaveLength(1)
    expect(scan.aps[0].ssid).toBe('ap-one')
    expect(transport.connectCalls[0]).toMatchObject({ reuseDevice: true })
    expect(transport.sentOpcodes).toEqual([0x12])
    expect(transport.disconnectCalls).toBeGreaterThanOrEqual(1)
  })
})

describe('ProvisioningSession 首包超时自动重连重试（Chrome/BlueZ 重连通知兼容）', () => {
  it('GET_INFO 首次超时：清理旧连接、重连并重新订阅，第二次成功且不重新 pickDevice', async () => {
    const transport = new FakeProvisioningTransport()
    transport.dropNextGetInfo(1)
    const session = createProvisioningSession({ transport, requestTimeoutMs: 20 })
    await session.pickDevice({ namePrefix: 'EHome-' })
    const result = await session.provision(makeParams())
    expect(result).toEqual({ applied: true, rebootRequired: true, caps: 3 })
    expect(transport.connectCalls).toHaveLength(2)
    expect(transport.pickCalls).toHaveLength(1)
    expect(transport.sentOpcodes.filter((op) => op === BLE_OPCODES.GET_INFO)).toHaveLength(2)
    expect(transport.sentOpcodes.filter((op) => op === BLE_OPCODES.PROVISION)).toHaveLength(1)
    expect(transport.disconnectCalls).toBeGreaterThanOrEqual(2)
  })

  it('GET_INFO 持续超时：最多尝试 3 次后抛 timeout 并清空已选设备', async () => {
    const transport = new FakeProvisioningTransport()
    transport.dropNextGetInfo(10)
    const session = createProvisioningSession({ transport, requestTimeoutMs: 15 })
    await session.pickDevice({ namePrefix: 'EHome-' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({ code: 'timeout' })
    expect(transport.connectCalls).toHaveLength(PROVISION_PROBE_ATTEMPTS)
    expect(transport.sentOpcodes.filter((op) => op === BLE_OPCODES.GET_INFO)).toHaveLength(PROVISION_PROBE_ATTEMPTS)
    expect(transport.sentOpcodes).not.toContain(BLE_OPCODES.PROVISION)
    expect(session.hasSelectedDevice).toBe(false)
  })

  it('设备明确拒绝 PROVISION（wifi_auth_failed）不自动重连重试', async () => {
    const transport = new FakeProvisioningTransport({ provisionError: 'wifi_auth_failed' })
    const session = createProvisioningSession({ transport, requestTimeoutMs: 50 })
    await session.pickDevice({ namePrefix: 'EHome-' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({ detail: 'wifi_auth_failed' })
    expect(transport.connectCalls).toHaveLength(1)
    expect(transport.sentOpcodes.filter((op) => op === BLE_OPCODES.PROVISION)).toHaveLength(1)
    expect(session.hasSelectedDevice).toBe(false)
  })
})

describe('已配置设备重新配网（HMAC 会话路径）', () => {
  it('未握手 GET_INFO -> unauthorized：自动 HMAC 握手并用 HMAC 会话密钥下发 PROVISION', async () => {
    const transport = new FakeProvisioningTransport({
      configured: true,
      bleAuthKey: BLE_AUTH_KEY,
    })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    const result = await session.provision(makeParams())
    expect(result).toEqual({ applied: true, rebootRequired: true, caps: 1 })
    // 预认证 GET_INFO 被拒（0x10），随后 HMAC 握手 + GET_INFO + PROVISION
    expect(transport.sentOpcodes).toEqual([0x10, 0x01, 0x02, 0x10, 0x16])
    expect(transport.pickCalls).toHaveLength(1)
    // §13.2 单连接：整个配网只 connect 一次（同连接升级 HMAC，不再断开重连）
    expect(transport.connectCalls).toHaveLength(1)
    for (const call of transport.connectCalls) expect(call).toMatchObject({ reuseDevice: true })
    // 设备端按固件公式派生 HMAC 会话密钥并成功解密，证明 nonce/公式与固件对齐
    expect(transport.decoded).not.toBeNull()
    expect(transport.decoded!.wifiSsid).toBe('home-wifi')
    expect(transport.decoded!.bleAuthKey.equals(Buffer.from(BLE_AUTH_KEY))).toBe(true)
  })

  it('未握手 GET_INFO 仍放行（caps bit1=0）：也切 HMAC 会话，不用 ECDH', async () => {
    const transport = new FakeProvisioningTransport({
      configured: true,
      allowGetInfoWithoutAuth: true,
      bleAuthKey: BLE_AUTH_KEY,
    })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ namePrefix: 'EHome-' })
    const result = await session.provision(makeParams())
    expect(result).toEqual({ applied: true, rebootRequired: true, caps: 1 })
    expect(transport.sentOpcodes).toEqual([0x10, 0x01, 0x02, 0x10, 0x16])
    expect(transport.connectCalls).toHaveLength(1)
    expect(transport.decoded).not.toBeNull()
  })

  it('HMAC 密钥不匹配：中文 auth-failed 提示且不发送 PROVISION（不暴露英文 unauthorized）', async () => {
    const transport = new FakeProvisioningTransport({
      configured: true,
      bleAuthKey: bytes(16, (i) => i + 1),
    })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'auth-failed',
      message: expect.stringContaining('鉴权失败'),
    })
    expect(transport.sentOpcodes).toEqual([0x10, 0x01, 0x02])
    expect(transport.connectCalls).toHaveLength(1)
    expect(transport.decoded).toBeNull()
  })

  it('已配置旧固件（握手后 GET_INFO 缺 caps）：提示升级固件，不发 PROVISION', async () => {
    const transport = new FakeProvisioningTransport({
      configured: true,
      caps: null,
      bleAuthKey: BLE_AUTH_KEY,
    })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ namePrefix: 'EHome-' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'unsupported',
      message: expect.stringContaining('升级固件'),
    })
    expect(transport.sentOpcodes).toEqual([0x10, 0x01, 0x02, 0x10])
    expect(transport.decoded).toBeNull()
  })

  it('已配置设备 HMAC 重配失败同样清空已选设备，重试必须重新 pickDevice', async () => {
    const transport = new FakeProvisioningTransport({
      configured: true,
      bleAuthKey: BLE_AUTH_KEY,
      provisionError: 'server_unreachable',
    })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'device-error',
      detail: 'server_unreachable',
    })
    expect(session.hasSelectedDevice).toBe(false)
    expect(session.isSelectedForNode('node-test')).toBe(false)
    const connectCallsAfterFailure = transport.connectCalls.length
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'connect-failed',
      detail: 'no-device',
    })
    expect(transport.connectCalls).toHaveLength(connectCallsAfterFailure)
    await session.pickDevice({ name: 'EHome-node-test' })
    expect(transport.pickCalls).toHaveLength(2)
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'device-error',
      detail: 'server_unreachable',
    })
  })

  it('设备逐环节校验失败（PROVISION 错误短码）：原样作为 device-error detail 抛出，设备配置不变', async () => {
    for (const code of [
      'wifi_auth_failed',
      'wifi_connect_timeout',
      'wifi_no_ip',
      'server_unreachable',
      'server_tls_failed',
      'apply_failed',
    ]) {
      const transport = new FakeProvisioningTransport({ provisionError: code })
      const session = createProvisioningSession({ transport })
      await session.pickDevice({ namePrefix: 'EHome-' })
      await expect(session.provision(makeParams()), code).rejects.toMatchObject({
        code: 'device-error',
        detail: code,
      })
      expect(transport.sentOpcodes, code).toEqual([0x10, 0x17, 0x16])
    }
  })

  it('缓存设备连接失败：清除已选设备，下次重试在点击手势内重新选择后继续配网', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    transport.failNextConnect(
      new BleError('connect-failed', 'GATT 连接失败：设备可能已离开范围', { detail: 'no-device' }),
    )
    await expect(session.provision(makeParams())).rejects.toMatchObject({ code: 'connect-failed' })
    expect(session.hasSelectedDevice).toBe(false)
    expect(session.isSelectedForNode('node-test')).toBe(false)
    await session.pickDevice({ name: 'EHome-node-test' })
    const result = await session.provision(makeParams())
    expect(result.applied).toBe(true)
  })

  it('设备逐环节校验失败（任意配网失败）也清空已选设备，重试必须重新 pickDevice', async () => {
    const transport = new FakeProvisioningTransport({ provisionError: 'server_tls_failed' })
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ namePrefix: 'EHome-' })
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'device-error',
      detail: 'server_tls_failed',
    })
    expect(session.hasSelectedDevice).toBe(false)
    expect(session.isSelectedForNode('node-test')).toBe(false)
    const connectCallsAfterFailure = transport.connectCalls.length
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'connect-failed',
      detail: 'no-device',
    })
    expect(transport.connectCalls).toHaveLength(connectCallsAfterFailure)
    await session.pickDevice({ name: 'EHome-node-test' })
    expect(transport.pickCalls).toHaveLength(2)
    await expect(session.provision(makeParams())).rejects.toMatchObject({
      code: 'device-error',
      detail: 'server_tls_failed',
    })
  })

  it('PROVISION 总超时 45s（WiFi 20s + 服务器 TLS 8s + 余量，§13.3）', () => {
    expect(PROVISION_TIMEOUT_MS).toBe(45000)
  })
})

describe('ProvisioningSession 操作串行化', () => {
  it('scan 在途时 pickDevice 拒绝（保留用户手势）；provision 排队到 scan 完成后才执行', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    let releaseScan: (() => void) | undefined
    transport.wifiScanGate = new Promise<void>((resolve) => {
      releaseScan = resolve
    })
    const scanPromise = session.scanWifi()
    await new Promise((resolve) => setTimeout(resolve, 0))
    await expect(session.pickDevice({ name: 'EHome-node-test' })).rejects.toMatchObject({
      detail: 'operation-busy',
    })
    const provisionPromise = session.provision(makeParams())
    await new Promise((resolve) => setTimeout(resolve, 0))
    // scan 尚未完成：provision 不能开始（不出现 GET_INFO）
    expect(transport.sentOpcodes).toEqual([0x12])
    releaseScan?.()
    await scanPromise
    const result = await provisionPromise
    expect(result.applied).toBe(true)
    expect(transport.sentOpcodes.slice(0, 1)).toEqual([0x12])
    expect(transport.sentOpcodes.slice(1)).toEqual([0x10, 0x17, 0x16])
  })

  it('排队等待期间已选设备被清空：provision 执行体复核并拒绝，不复用 transport 残留设备', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    // 第一个 provision 连接失败会清空 selected；第二个已排队的 provision 必须复核而不是复用残留设备。
    transport.failNextConnect(
      new BleError('connect-failed', 'GATT 连接失败：设备可能已离开范围', { detail: 'no-device' }),
    )
    const first = session.provision(makeParams())
    const second = session.provision(makeParams())
    await expect(first).rejects.toMatchObject({ code: 'connect-failed' })
    await expect(second).rejects.toMatchObject({ code: 'connect-failed', detail: 'no-device' })
    expect(transport.connectCalls).toHaveLength(1)
    expect(transport.sentOpcodes).toEqual([])
    expect(session.hasSelectedDevice).toBe(false)
  })

  it('排队等待期间已选设备被清空：scanWifi 执行体复核并拒绝，不复用 transport 残留设备', async () => {
    const transport = new FakeProvisioningTransport()
    const session = createProvisioningSession({ transport })
    await session.pickDevice({ name: 'EHome-node-test' })
    transport.failNextConnect(
      new BleError('connect-failed', 'GATT 连接失败：设备可能已离开范围', { detail: 'no-device' }),
    )
    const failedProvision = session.provision(makeParams())
    const queuedScan = session.scanWifi()
    await expect(failedProvision).rejects.toMatchObject({ code: 'connect-failed' })
    await expect(queuedScan).rejects.toMatchObject({ code: 'connect-failed', detail: 'no-device' })
    expect(transport.connectCalls).toHaveLength(1)
    expect(transport.sentOpcodes).toEqual([])
  })
})

describe('BleClient authMode=provision（pre-auth 白名单）', () => {
  it('免握手可发 GET_INFO；管理命令（WIFI_SET/FACTORY_RESET）本地拒绝且不写链路', async () => {
    const transport = new FakeProvisioningTransport()
    const client = new BleClient({
      transport,
      authMode: 'provision',
      nodeId: 'node-test',
      authKeyProvider: async () => {
        throw new Error('should not be called')
      },
    })
    await client.connect({ reuseDevice: true })
    expect(client.isProvisionMode).toBe(true)
    expect(client.isAuthenticated).toBe(false)
    const info = await client.getInfo()
    expect(info.nodeId).toBe('node-test')
    expect(info.caps).toBe(3)

    await expect(client.wifiSet('x', '12345678')).rejects.toMatchObject({ code: 'unauthorized' })
    await expect(client.factoryReset()).rejects.toMatchObject({ code: 'unauthorized' })
    expect(transport.sentOpcodes).toEqual([0x10])
  })

  it('hmac 模式下不允许 PROV_KEY_EXCHANGE；未握手不能下发 PROVISION', async () => {
    const client = new BleClient({
      transport: new FakeProvisioningTransport(),
      nodeId: 'node-test',
      authKeyProvider: async () => bytes(16, () => 1),
    })
    await expect(client.provKeyExchange(new Uint8Array(65))).rejects.toMatchObject({
      code: 'invalid-argument',
    })
    await expect(
      client.provisionEncrypted(new Uint8Array(8), bytes(32, () => 1)),
    ).rejects.toMatchObject({ code: 'unauthorized' })
  })

  it('HMAC 握手成功后暴露双方 nonce（用于 K_sess），断开后清空', async () => {
    const transport = new FakeProvisioningTransport({ configured: true, bleAuthKey: BLE_AUTH_KEY })
    const client = new BleClient({
      transport,
      nodeId: 'node-test',
      authKeyProvider: async () => ({ key: BLE_AUTH_KEY, nodeId: 'node-test' }),
    })
    await client.connect({ reuseDevice: true })
    expect(client.isAuthenticated).toBe(true)
    const nonces = client.handshakeNonces
    expect(nonces).not.toBeNull()
    expect(nonces!.clientNonce).toHaveLength(16)
    expect(nonces!.deviceNonce).toHaveLength(16)
    client.disconnect()
    expect(client.handshakeNonces).toBeNull()
  })

  it('provision 模式同连接升级 HMAC：不重新 connect，握手 nonce 派生 K_sess 后下发 PROVISION', async () => {
    const transport = new FakeProvisioningTransport({ configured: true, bleAuthKey: BLE_AUTH_KEY })
    const client = new BleClient({
      transport,
      authMode: 'provision',
      nodeId: 'node-test',
      authKeyProvider: async () => {
        throw new Error('should not be called')
      },
    })
    await client.connect({ reuseDevice: true })
    await expect(client.getInfo()).rejects.toMatchObject({
      code: 'device-error',
      detail: 'unauthorized',
    })
    await client.authenticate({ bleAuthKey: BLE_AUTH_KEY, nodeId: 'node-test' })
    expect(client.isAuthenticated).toBe(true)
    expect(transport.connectCalls).toHaveLength(1)
    const nonces = client.handshakeNonces
    expect(nonces).not.toBeNull()
    const info = await client.getInfo()
    expect(info.caps).toBe(1)
    expect(transport.sentOpcodes).toEqual([0x10, 0x01, 0x02, 0x10])
    const sessionKey = await deriveHmacProvisionSessionKey({
      bleAuthKey: BLE_AUTH_KEY,
      nodeId: 'node-test',
      clientNonce: nonces!.clientNonce,
      serverNonce: nonces!.deviceNonce,
    })
    const plaintext = encodeProvisioningPayload({
      wifiSsid: 'home-wifi',
      wifiPassword: 'secret-wifi-pass',
      linkHost: 'ehome.example.com',
      linkPort: 8883,
      linkPsk: PSK,
      bleAuthKey: BLE_AUTH_KEY,
    })
    await expect(client.provisionEncrypted(plaintext, sessionKey)).resolves.toEqual({
      applied: true,
      rebootRequired: true,
    })
  })
})
