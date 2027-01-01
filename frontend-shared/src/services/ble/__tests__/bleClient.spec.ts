import { describe, expect, it, vi } from 'vitest'
import { createHash, createHmac } from 'node:crypto'
import {
  BleClient,
  CERT_COMMIT_TIMEOUT_MS,
  CERT_REQUEST_TIMEOUT_MS,
  CONNECT_RETRY_DELAYS_MS,
  DEFAULT_HANDSHAKE_TIMEOUT_MS,
  DEFAULT_REQUEST_TIMEOUT_MS,
  MAX_CONNECT_ATTEMPTS,
  isRetryableConnectError,
  parseNodeIdFromDeviceName,
} from '../bleClient'
import { normalizeWriteError, type BleTransport, type BleTransportConnection } from '../webBluetooth'
import { FragmentAssembler } from '../fragment'
import { responseOpcodeFor } from '../commands'
import { TlvReader, TlvWriter } from '../tlv'
import { BLE_AUTH_PREFIX, BLE_OPCODES, type BleDiagnostic } from '../types'
import { BleError } from '../errors'

type Responder = (opcode: number, requestId: number, reader: TlvReader) => Uint8Array | null

interface FakeDeviceOptions {
  /** 假设备自己的 device_nonce */
  deviceNonce?: Uint8Array
  /** 假设备广播名（默认 EHome-<nodeId>） */
  deviceName?: string
  /** 设备返回错误的统一开关：设置后除握手外都回 status=1 */
  forceError?: { opcode?: number; message: string }
  /** 模拟 Chrome Web Bluetooth：GATT 写异步完成，重叠写抛 NetworkError */
  strictGatt?: boolean
  /** 响应延迟多久 Notify 回传（模拟慢设备） */
  respondDelayMs?: number
}

/**
 * 假设备：实现 BLE 管理协议的最小设备端（握手 HMAC 用 Node crypto 独立计算）。
 * 它消费 GATT 写入分片 → 重组成整帧 → 生成响应帧 → 按 12 字节数据/包 Notify 回传。
 */
class FakeDevice {
  connected = false
  onDisconnect: (() => void) | null = null
  readonly written: Uint8Array[] = []
  readonly connectCalls: Array<{ reuseDevice?: boolean }> = []
  disconnectCalls = 0
  private notify: ((data: Uint8Array) => void) | null = null
  private readonly assembler = new FragmentAssembler()
  private clientNonce: Uint8Array | null = null
  private autoRespond = true
  private rejectWriteOver: number | null = null
  private connectError: BleError | null = null
  private readonly connectErrorQueue: unknown[] = []
  private readonly dropResponseCounts = new Map<number, number>()
  private readonly writeErrorQueue: unknown[] = []
  private readonly strictGatt: boolean
  private readonly respondDelayMs: number
  private gattWriteDepth = 0
  /** 测试观测：整个过程中同时进行的 GATT 写操作峰值（Chrome 限制为 1）。 */
  maxConcurrentWrites = 0
  requestHandler: Responder | null = null

  private readonly deviceNonce: Uint8Array
  private readonly deviceName: string

  constructor(
    private readonly key: Uint8Array,
    private readonly nodeId: string,
    options: FakeDeviceOptions = {},
  ) {
    this.deviceNonce =
      options.deviceNonce ?? Uint8Array.from({ length: 16 }, (_, i) => 0x40 + i)
    this.deviceName = options.deviceName ?? `EHome-${nodeId}`
    this.strictGatt = options.strictGatt ?? false
    this.respondDelayMs = options.respondDelayMs ?? 0
  }

  asTransport(): BleTransport {
    const device = this
    return {
      get connected() {
        return device.connected
      },
      get onDisconnect() {
        return device.onDisconnect
      },
      set onDisconnect(value) {
        device.onDisconnect = value
      },
      connect: (options?: { reuseDevice?: boolean }) => this.connect(options),
      disconnect: () => this.disconnect(),
      write: (packet: Uint8Array) => this.write(packet),
      subscribe: (handler: (data: Uint8Array) => void) => {
        this.notify = handler
      },
    } as BleTransport
  }

  async connect(options: { reuseDevice?: boolean } = {}): Promise<BleTransportConnection> {
    this.connectCalls.push({ ...options })
    const queuedError = this.connectErrorQueue.shift()
    if (queuedError !== undefined) throw queuedError
    if (this.connectError) throw this.connectError
    this.connected = true
    return { deviceId: 'dev-1', deviceName: this.deviceName }
  }

  disconnect(): void {
    this.disconnectCalls += 1
    this.connected = false
  }

  failConnectWith(error: BleError): void {
    this.connectError = error
  }

  /** 让下一次 connect 失败（用完后恢复为成功/持久错误）。 */
  failNextConnect(error: unknown): void {
    this.connectErrorQueue.push(error)
  }

  /** 让下一次 write 失败（模拟握手写入瞬时 busy 等）。 */
  failNextWrite(error: unknown): void {
    this.writeErrorQueue.push(error)
  }

  /** 丢弃接下来 count 次某 opcode 的响应（模拟设备不应答/握手超时）。 */
  dropNextResponse(opcode: number, count = 1): void {
    this.dropResponseCounts.set(opcode, (this.dropResponseCounts.get(opcode) ?? 0) + count)
  }

  rejectWritesLargerThan(size: number): void {
    this.rejectWriteOver = size
  }

  setAutoRespond(value: boolean): void {
    this.autoRespond = value
  }

  /** 模拟设备主动断开（gattserverdisconnected）。 */
  dropConnection(): void {
    this.connected = false
    this.onDisconnect?.()
  }

  async write(packet: Uint8Array): Promise<void> {
    const queuedWriteError = this.writeErrorQueue.shift()
    if (queuedWriteError !== undefined) throw queuedWriteError
    this.gattWriteDepth += 1
    if (this.gattWriteDepth > this.maxConcurrentWrites) {
      this.maxConcurrentWrites = this.gattWriteDepth
    }
    try {
      if (this.strictGatt && this.gattWriteDepth > 1) {
        const error = new Error('GATT operation already in progress')
        ;(error as { name?: string }).name = 'NetworkError'
        throw error
      }
      if (this.strictGatt) {
        // 让出事件循环，模拟真实 GATT 写异步完成；未串行化时并发请求会在此重叠。
        await new Promise((resolve) => setTimeout(resolve, 1))
      }
      if (this.rejectWriteOver !== null && packet.length > this.rejectWriteOver) {
        const error = new Error('GATT operation failed for unknown reason: Invalid Attribute Value Length')
        ;(error as { name?: string }).name = 'NotSupportedError'
        throw error
      }
      this.written.push(packet.slice())
      let frame: Uint8Array | null
      try {
        frame = this.assembler.push(packet)
      } catch {
        return
      }
      if (!frame || !this.autoRespond) return
      const opcode = frame[0]
      const reader = new TlvReader(frame.subarray(1))
      const requestId = reader.getVarint(1)
      const dropLeft = this.dropResponseCounts.get(opcode) ?? 0
      if (dropLeft > 0) {
        this.dropResponseCounts.set(opcode, dropLeft - 1)
        return
      }
      const response =
        (this.requestHandler ? this.requestHandler(opcode, requestId, reader) : null) ??
        this.defaultResponse(opcode, requestId, reader)
      if (response) {
        if (this.respondDelayMs > 0) {
          setTimeout(() => this.deliver(response), this.respondDelayMs)
        } else {
          this.deliver(response)
        }
      }
    } finally {
      this.gattWriteDepth -= 1
    }
  }

  deliver(frame: Uint8Array): void {
    // 响应按每包 12 字节数据分片 Notify 回来（模拟多分片响应）
    const chunk = 12
    const total = frame.length
    let seq = 0
    for (let offset = 0; offset < total; offset += chunk) {
      const length = Math.min(chunk, total - offset)
      const packet = new Uint8Array(8 + length)
      packet[0] = 1
      packet[1] = frame[0]
      packet[2] = (offset === 0 ? 1 : 0) | (offset + length === total ? 2 : 0)
      packet[3] = seq++
      new DataView(packet.buffer).setUint16(4, offset, true)
      new DataView(packet.buffer).setUint16(6, total, true)
      packet.set(frame.subarray(offset, offset + length), 8)
      this.notify?.(packet)
    }
  }

  ok(opcode: number, requestId: number, build?: (w: TlvWriter) => void): Uint8Array {
    return this.response(opcode, requestId, 0, undefined, build)
  }

  err(opcode: number, requestId: number, message: string): Uint8Array {
    return this.response(opcode, requestId, 1, message)
  }

  response(
    opcode: number,
    requestId: number,
    status: number,
    error: string | undefined,
    build?: (w: TlvWriter) => void,
  ): Uint8Array {
    const writer = new TlvWriter()
    writer.writeVarint(1, requestId)
    writer.writeVarint(2, status)
    if (error !== undefined) {
      // AUTH 响应的 error 在字段 4（字段 3 留给 nonce/proof），与固件 ble_proto 一致。
      const errorField =
        opcode === BLE_OPCODES.AUTH_HELLO || opcode === BLE_OPCODES.AUTH_PROOF ? 4 : 3
      writer.writeString(errorField, error)
    }
    build?.(writer)
    const payload = writer.finish()
    const frame = new Uint8Array(payload.length + 1)
    frame[0] = responseOpcodeFor(opcode)
    frame.set(payload, 1)
    return frame
  }

  private defaultResponse(opcode: number, requestId: number, reader: TlvReader): Uint8Array {
    switch (opcode) {
      case BLE_OPCODES.AUTH_HELLO: {
        this.clientNonce = reader.getBytes(2)
        return this.ok(opcode, requestId, (w) => w.writeBytes(3, this.deviceNonce))
      }
      case BLE_OPCODES.AUTH_PROOF: {
        const clientProof = reader.getBytes(2)
        const prefix = Buffer.from(BLE_AUTH_PREFIX + this.nodeId)
        const nonce = this.clientNonce ?? new Uint8Array(0)
        const expectedClient = createHmac('sha256', this.key)
          .update(prefix)
          .update(nonce)
          .update(this.deviceNonce)
          .digest()
          .subarray(0, 16)
        if (!Buffer.from(clientProof).equals(expectedClient)) {
          // 固件 ble_proto 对 AUTH_PROOF 校验失败回 error="auth_failed"（字段 4）
          return this.err(opcode, requestId, 'auth_failed')
        }
        const serverProof = createHmac('sha256', this.key)
          .update(prefix)
          .update(this.deviceNonce)
          .update(nonce)
          .digest()
          .subarray(0, 16)
        return this.ok(opcode, requestId, (w) => w.writeBytes(3, serverProof))
      }
      case BLE_OPCODES.GET_INFO:
        return this.ok(opcode, requestId, (w) => {
          w.writeString(10, this.nodeId)
          w.writeString(11, 'c6-n8')
          w.writeString(12, '2.9.0')
          w.writeVarint(13, 100)
          w.writeVarint(14, 2)
          w.writeVarint(15, 1)
          w.writeVarint(16, 1)
          w.writeVarint(17, 3)
          w.writeVarint(18, 20)
        })
      case BLE_OPCODES.GET_STATUS:
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(10, 100000)
          w.writeVarint(11, 80000)
          w.writeVarint(12, 0)
          w.writeVarint(13, -55 >>> 0)
          w.writeVarint(14, 1)
        })
      case BLE_OPCODES.WIFI_SCAN:
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(10, 1)
          const ap = new TlvWriter()
          ap.writeString(1, 'ap-one')
          ap.writeVarint(2, -45 >>> 0)
          ap.writeVarint(3, 3)
          w.writeBytes(11, ap.finish())
        })
      case BLE_OPCODES.WIFI_SET:
        return this.ok(opcode, requestId)
      case BLE_OPCODES.GET_LINK_CFG:
        return this.ok(opcode, requestId, (w) => {
          w.writeString(10, 'ehome.example.com')
          w.writeVarint(11, 8883)
          w.writeVarint(12, 1)
        })
      case BLE_OPCODES.SET_LINK_CFG:
        return this.ok(opcode, requestId, (w) => w.writeVarint(4, 1))
      case BLE_OPCODES.CERT_BEGIN:
      case BLE_OPCODES.CERT_DATA:
        return this.ok(opcode, requestId)
      case BLE_OPCODES.CERT_COMMIT:
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(4, 1)
          w.writeVarint(5, 4)
        })
      case BLE_OPCODES.CERT_STATUS:
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(10, 2)
          w.writeVarint(11, 3)
          w.writeVarint(12, 0)
          w.writeVarint(13, 3)
          w.writeVarint(14, 0)
        })
      case BLE_OPCODES.REBOOT:
      case BLE_OPCODES.FACTORY_RESET:
        return this.ok(opcode, requestId)
      default:
        return this.err(opcode, requestId, 'UNKNOWN_OPCODE')
    }
  }

  /** 重组所有已写入分片为整帧（供测试检查请求内容）。 */
  framesByOpcode(opcode: number): Uint8Array[] {
    return this.allFrames().filter((frame) => frame[0] === opcode)
  }

  /** 按发送顺序重组所有已写入分片为整帧。 */
  allFrames(): Uint8Array[] {
    const asm = new FragmentAssembler()
    const out: Uint8Array[] = []
    for (const packet of this.written) {
      let frame: Uint8Array | null = null
      try {
        frame = asm.push(packet)
      } catch {
        continue
      }
      if (frame) out.push(frame)
    }
    return out
  }
}

const key = Uint8Array.from({ length: 16 }, (_, i) => i + 1)
const nodeId = 'node-test'

function makeClient(device: FakeDevice, overrides: Partial<ConstructorParameters<typeof BleClient>[0]> = {}): BleClient {
  return new BleClient({
    transport: device.asTransport(),
    nodeId,
    authKeyProvider: async () => key,
    ...overrides,
  })
}

describe('节点 ID 解析（EHome-<node_id>）', () => {
  it('仅匹配前缀', () => {
    expect(parseNodeIdFromDeviceName('EHome-node-1')).toBe('node-1')
    expect(parseNodeIdFromDeviceName('Other-node-1')).toBeNull()
    expect(parseNodeIdFromDeviceName('EHome-')).toBeNull()
    expect(parseNodeIdFromDeviceName(null)).toBeNull()
  })
})

describe('BleClient 握手与命令', () => {
  it('连接后自动完成 AUTH_HELLO / AUTH_PROOF 双向握手', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    expect(client.state).toBe('connected')
    expect(client.isAuthenticated).toBe(true)
    expect(client.nodeId).toBe(nodeId)
    expect(client.deviceName).toBe('EHome-node-test')
    const hello = device.framesByOpcode(BLE_OPCODES.AUTH_HELLO)
    const proof = device.framesByOpcode(BLE_OPCODES.AUTH_PROOF)
    expect(hello).toHaveLength(1)
    expect(proof).toHaveLength(1)
    expect(new TlvReader(hello[0].subarray(1)).getBytes(2)).toHaveLength(16)
    expect(new TlvReader(proof[0].subarray(1)).getBytes(2)).toHaveLength(16)
  })

  it('密钥错误时收到 AUTH error(field4) → auth-failed；server_proof 不匹配 → auth-failed', async () => {
    // 设备密钥不同 → client proof 校验失败，设备回 status=1
    const device = new FakeDevice(Uint8Array.from({ length: 16 }, () => 0xee), nodeId)
    const client = makeClient(device)
    await expect(client.connect()).rejects.toMatchObject({ code: 'auth-failed' })
    expect(client.state).toBe('error')
    expect(client.isAuthenticated).toBe(false)

    // server_proof 被篡改 → auth-failed
    const device2 = new FakeDevice(key, nodeId)
    const client2 = makeClient(device2)
    device2.requestHandler = (opcode, requestId) => {
      if (opcode === BLE_OPCODES.AUTH_PROOF) {
        return device2.ok(opcode, requestId, (w) => w.writeBytes(3, new Uint8Array(16)))
      }
      return null
    }
    await expect(client2.connect()).rejects.toMatchObject({ code: 'auth-failed' })
  })

  it('设备未保存 BLE 鉴权密钥（no_key）：提示在节点页「重新配网」后重试，不再提构建期注入密钥', async () => {
    const device = new FakeDevice(key, nodeId)
    device.requestHandler = (opcode, requestId) => {
      if (opcode === BLE_OPCODES.AUTH_HELLO) return device.err(opcode, requestId, 'no_key')
      return null
    }
    const client = makeClient(device)
    let caught: unknown
    try {
      await client.connect()
    } catch (error) {
      caught = error
    }
    expect(caught).toMatchObject({ code: 'auth-failed', detail: 'no_key' })
    const message = (caught as Error).message
    expect(message).toContain('设备未保存 BLE 鉴权密钥')
    expect(message).toMatch(/恢复出厂|尚未配网/)
    expect(message).toContain('重新配网')
    expect(message).not.toContain('构建期注入')
  })

  it('未连接时拒绝管理命令', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await expect(client.getInfo()).rejects.toMatchObject({ code: 'disconnected' })
    await expect(client.getStatus()).rejects.toMatchObject({ code: 'disconnected' })
  })

  it('广播名不是 EHome- 前缀且未提供节点 ID → node-id-required', async () => {
    const device = new FakeDevice(key, nodeId, { deviceName: 'Unknown-Device' })
    const client = new BleClient({
      transport: device.asTransport(),
      authKeyProvider: async () => key,
    })
    await expect(client.connect()).rejects.toMatchObject({ code: 'node-id-required' })
  })

  it('握手 HMAC 使用后端返回的 node_id；路由参数只用于请求 API', async () => {
    // 路由参数可能是数字 DB id；设备真实 node_id 以后端 data.node_id 为准。
    const device = new FakeDevice(key, 'node-real-abc')
    const providerCalls: string[] = []
    const client = new BleClient({
      transport: device.asTransport(),
      nodeId: '12',
      authKeyProvider: async (id) => {
        providerCalls.push(id)
        return { key, nodeId: 'node-real-abc' }
      },
    })
    await client.connect()
    expect(providerCalls).toEqual(['12'])
    expect(client.nodeId).toBe('node-real-abc')
  })

  it('路由参数不参与握手 HMAC：API node_id 与设备不一致时 auth-failed', async () => {
    // 设备与路由参数都是 node-test，但后端返回的是另一个 node_id。
    // 若实现仍用路由参数当 HMAC 身份，这里会错误地握手成功。
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device, {
      nodeId,
      authKeyProvider: async () => ({ key, nodeId: 'node-from-api' }),
    })
    await expect(client.connect()).rejects.toMatchObject({ code: 'auth-failed' })
  })

  it('后端未返回 node_id 时退回设备广播完整 node_id（而非路由参数）', async () => {
    const device = new FakeDevice(key, 'node-broadcast')
    const client = new BleClient({
      transport: device.asTransport(),
      nodeId: '12',
      authKeyProvider: async () => key,
    })
    await client.connect()
    expect(client.nodeId).toBe('node-broadcast')
  })

  it('后端未返回 node_id 且广播名不可解析时，即使有路由参数也 node-id-required', async () => {
    const device = new FakeDevice(key, nodeId, { deviceName: 'Unknown-Device' })
    const client = new BleClient({
      transport: device.asTransport(),
      nodeId: '12',
      authKeyProvider: async () => key,
    })
    await expect(client.connect()).rejects.toMatchObject({ code: 'node-id-required' })
  })

  it('鉴权材料里的 node_id 为空/非字符串时收敛为 api-error', async () => {
    const device = new FakeDevice(key, nodeId)
    const blank = makeClient(device, {
      authKeyProvider: async () => ({ key, nodeId: '   ' }),
    })
    await expect(blank.connect()).rejects.toMatchObject({ code: 'api-error' })

    const device2 = new FakeDevice(key, nodeId)
    const wrongType = makeClient(device2, {
      authKeyProvider: async () => ({ key, nodeId: 123 as unknown as string }),
    })
    await expect(wrongType.connect()).rejects.toMatchObject({ code: 'api-error' })
  })

  it('GET_INFO / GET_STATUS / GET_LINK_CFG / WIFI_SCAN 解码', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    expect(await client.getInfo()).toMatchObject({
      nodeId,
      hwModel: 'c6-n8',
      fwVersion: '2.9.0',
      uptimeSec: 100,
      wifiState: 2,
      linkState: 1,
      certActiveSlot: 1,
      certEpoch: 3,
      nvsFreeEntries: 20,
    })
    expect(await client.getStatus()).toEqual({
      freeHeap: 100000,
      minHeap: 80000,
      lastError: 0,
      wifiRssi: -55,
      linkConnected: true,
    })
    expect(await client.getLinkConfig()).toEqual({
      host: 'ehome.example.com',
      port: 8883,
      source: 1,
    })
    expect(await client.wifiScan()).toEqual({
      count: 1,
      aps: [{ ssid: 'ap-one', rssi: -45, authMode: 3 }],
    })
    expect(await client.certStatus()).toEqual({
      slotAState: 2,
      slotBState: 3,
      activeSlot: 0,
      epoch: 3,
      legacyNvs: false,
    })
  })

  it('SET_LINK_CFG / WIFI_SET / REBOOT / FACTORY_RESET 编码发送', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    expect(await client.setLinkConfig('ehome2.example.com', '8884')).toEqual({ applied: true })
    await client.wifiSet('MyWiFi', 'secret123')
    await client.reboot()
    await client.factoryReset()

    const setLink = device.framesByOpcode(BLE_OPCODES.SET_LINK_CFG)[0]
    const setLinkReader = new TlvReader(setLink.subarray(1))
    expect(setLinkReader.getString(2)).toBe('ehome2.example.com')
    expect(setLinkReader.getVarint(3)).toBe(8884)

    const wifi = device.framesByOpcode(BLE_OPCODES.WIFI_SET)[0]
    const wifiReader = new TlvReader(wifi.subarray(1))
    expect(wifiReader.getString(2)).toBe('MyWiFi')
    expect(wifiReader.getString(3)).toBe('secret123')

    const factory = device.framesByOpcode(BLE_OPCODES.FACTORY_RESET)[0]
    expect(new TlvReader(factory.subarray(1)).getVarint(2)).toBe(1)
  })

  it('设备返回 status=ERROR 时抛 device-error 并带原因', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    device.requestHandler = (opcode, requestId) => device.err(opcode, requestId, 'UNAUTHORIZED')
    await expect(client.getInfo()).rejects.toMatchObject({
      code: 'device-error',
      message: 'UNAUTHORIZED',
    })
  })

  it('设备不应答时按超时失败', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device, { requestTimeoutMs: 30 })
    await client.connect()
    device.setAutoRespond(false)
    await expect(client.getInfo()).rejects.toMatchObject({ code: 'timeout' })
  })

  it('响应 opcode 不匹配时抛 protocol-error', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    device.requestHandler = (_opcode, requestId) =>
      // 请求 0x10 期望响应 0x90，这里故意回 0x91
      device.ok(0x11, requestId)
    await expect(client.getInfo()).rejects.toMatchObject({ code: 'protocol-error' })
  })

  it('每条 GATT 写入不超过 分片头8 + fragmentBytes(20)', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    await client.getInfo()
    for (const packet of device.written) {
      expect(packet.length).toBeLessThanOrEqual(8 + 20)
      expect(packet[0]).toBe(1)
    }
    // 长请求（32 字节 SSID + 63 字节密码）确实被拆成多片
    await client.wifiSet('x'.repeat(32), 'p'.repeat(63))
    const wifiPackets = device.written.filter((p) => p[1] === BLE_OPCODES.WIFI_SET)
    expect(wifiPackets.length).toBeGreaterThan(1)
  })

  it('推送证书：CERT_BEGIN → CERT_DATA(≤512) → CERT_COMMIT，并上报进度', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    const progress: number[] = []
    client.onCertProgress = (p) => progress.push(p.percent)

    const bundle = new Uint8Array(2000).fill(0x41)
    bundle[0] = 0x42
    expect(await client.pushCertificate(bundle)).toEqual({ activeSlot: 1, epoch: 4 })
    // 2000 字节 → 4 片（512*3 + 464）→ 26/51/77/100（四舍五入）
    expect(progress).toEqual([0, 26, 51, 77, 100])

    const begin = device.framesByOpcode(BLE_OPCODES.CERT_BEGIN)
    expect(begin).toHaveLength(1)
    const reader = new TlvReader(begin[0].subarray(1))
    expect(reader.getVarint(2)).toBe(2000)
    expect(reader.getString(3)).toBe(createHash('sha256').update(bundle).digest('hex'))

    const dataFrames = device.framesByOpcode(BLE_OPCODES.CERT_DATA)
    expect(dataFrames).toHaveLength(4)
    // 每片 data 字段 ≤ 512 字节，首片 offset=0
    const firstData = new TlvReader(dataFrames[0].subarray(1))
    expect(firstData.getVarint(2)).toBe(0)
    expect(firstData.getBytes(3).length).toBe(512)
  })

  it('MTU 降级：写入被拒后自动降到 20 字节/片并整帧重发', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device, { fragmentBytes: 100 })
    device.rejectWritesLargerThan(8 + 20)
    await client.connect()
    expect(client.fragmentBytes).toBe(20)
    expect((await client.getInfo()).nodeId).toBe(nodeId)
  })

  it('断开后 pending 命令立即失败，状态回到 disconnected', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    device.setAutoRespond(false)
    const pending = client.getInfo()
    const states: string[] = []
    client.onStateChange = (state) => states.push(state)
    device.dropConnection()
    await expect(pending).rejects.toMatchObject({ code: 'disconnected' })
    expect(client.state).toBe('disconnected')
    expect(states).toContain('disconnected')
    expect(client.isAuthenticated).toBe(false)
  })

  it('Promise.all 并发请求按队列串行执行，不触发 Chrome GATT 并发限制', async () => {
    const device = new FakeDevice(key, nodeId, { strictGatt: true })
    const client = makeClient(device)
    await client.connect()

    const [info, status, link] = await Promise.all([
      client.getInfo(),
      client.getStatus(),
      client.getLinkConfig(),
    ])

    expect(info.nodeId).toBe(nodeId)
    expect(status).toEqual({
      freeHeap: 100000,
      minHeap: 80000,
      lastError: 0,
      wifiRssi: -55,
      linkConnected: true,
    })
    expect(link).toEqual({ host: 'ehome.example.com', port: 8883, source: 1 })
    // 同一时刻只有一个 GATT 写操作在途，且请求按调用顺序发出
    expect(device.maxConcurrentWrites).toBe(1)
    expect(device.allFrames().map((frame) => frame[0])).toEqual([
      BLE_OPCODES.AUTH_HELLO,
      BLE_OPCODES.AUTH_PROOF,
      BLE_OPCODES.GET_INFO,
      BLE_OPCODES.GET_STATUS,
      BLE_OPCODES.GET_LINK_CFG,
    ])
  })

  it('断开时队列中尚未开始的命令立即失败（不悬挂 promise）', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    device.setAutoRespond(false)
    const first = client.getInfo()
    const queued = [client.getStatus(), client.getLinkConfig()]
    device.dropConnection()
    await expect(first).rejects.toMatchObject({ code: 'disconnected' })
    for (const pending of queued) {
      await expect(pending).rejects.toMatchObject({ code: 'disconnected' })
    }
    expect(client.state).toBe('disconnected')
  })

  it('请求超时从真正开始发送时计时，排队等待不计入', async () => {
    vi.useFakeTimers()
    try {
      const device = new FakeDevice(key, nodeId, { respondDelayMs: 80 })
      const client = makeClient(device, { requestTimeoutMs: 120 })
      const connecting = client.connect()
      // 握手两条请求各 80ms
      await vi.advanceTimersByTimeAsync(80)
      await vi.advanceTimersByTimeAsync(80)
      await connecting

      const both = Promise.all([client.getStatus(), client.getLinkConfig()])
      // 第一条 80ms 响应后第二条才真正发送；若超时从入队计时，120ms 会在
      // 第二条响应（约 160ms）前触发，这里两条都应成功。
      await vi.advanceTimersByTimeAsync(80)
      await vi.advanceTimersByTimeAsync(80)
      const [status, link] = await both
      expect(status.freeHeap).toBe(100000)
      expect(link.host).toBe('ehome.example.com')
    } finally {
      vi.useRealTimers()
    }
  })

  it('重复连接被拒绝', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    await expect(client.connect()).rejects.toMatchObject({ code: 'already-connected' })
  })

  it('authKeyProvider 异常收敛为 api-error', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device, {
      authKeyProvider: async () => {
        throw new Error('网络错误')
      },
    })
    await expect(client.connect()).rejects.toMatchObject({ code: 'api-error' })
  })

  it('本地参数非法时发请求前就拒绝（不写链路）', async () => {
    const device = new FakeDevice(key, nodeId)
    const client = makeClient(device)
    await client.connect()
    const before = device.written.length
    await expect(client.setLinkConfig('bad host', 8883)).rejects.toMatchObject({
      code: 'invalid-argument',
    })
    await expect(client.setLinkConfig('ehome.example.com', 70000)).rejects.toMatchObject({
      code: 'invalid-argument',
    })
    await expect(client.wifiSet('', 'secret123')).rejects.toMatchObject({ code: 'invalid-argument' })
    expect(device.written.length).toBe(before)
  })

  it('连接失败时状态为 error', async () => {
    const device = new FakeDevice(key, nodeId)
    device.failConnectWith(new BleError('user-cancelled', '已取消选择蓝牙设备'))
    const client = makeClient(device)
    await expect(client.connect()).rejects.toMatchObject({ code: 'user-cancelled' })
    expect(client.state).toBe('error')
  })
})

describe('GATT 写入错误映射', () => {
  function networkError(message: string): Error {
    const error = new Error(message)
    ;(error as { name?: string }).name = 'NetworkError'
    return error
  }

  it('并发写重叠（GATT operation already in progress）保留为 write-failed/busy，不报断开', () => {
    const error = normalizeWriteError(networkError('GATT operation already in progress'), true)
    expect(error.code).toBe('write-failed')
    expect(error.detail).toBe('busy')
    expect(error.message).not.toContain('断开')
  })

  it('只有 transport 已断开或错误明确 GATT Server disconnected 才报 disconnected', () => {
    const explicit = normalizeWriteError(
      networkError('GATT Server is disconnected. Cannot perform GATT operations.'),
      true,
    )
    expect(explicit.code).toBe('disconnected')
    const gone = normalizeWriteError(networkError('GATT operation already in progress'), false)
    expect(gone.code).toBe('disconnected')
  })

  it('其它 NetworkError 保留原始文案为 write-failed', () => {
    const error = normalizeWriteError(
      networkError('GATT operation failed for unknown reason'),
      true,
    )
    expect(error.code).toBe('write-failed')
    expect(error.message).toContain('GATT operation failed for unknown reason')
  })

  it('MTU 载荷超长的既有降级映射保持不变', () => {
    const error = normalizeWriteError(
      networkError('GATT operation failed for unknown reason: Invalid Attribute Value Length'),
      true,
    )
    expect(error.code).toBe('write-failed')
    expect(error.detail).toBe('mtu')
  })
})

const NON_RETRYABLE_CONNECT_CASES: Array<[string, BleError]> = [
  ['user-cancelled', new BleError('user-cancelled', '已取消选择蓝牙设备')],
  ['unsupported', new BleError('unsupported', '当前浏览器不支持 Web Bluetooth')],
  ['insecure-context', new BleError('insecure-context', 'Web Bluetooth 只能在 HTTPS 安全上下文中使用')],
]

describe('BleClient 连接重试状态机与诊断', () => {
  it('默认超时常量：握手单次降到 5s，普通请求/长超时不变，重试最多 3 次且 500/1000ms 退避', () => {
    expect(DEFAULT_HANDSHAKE_TIMEOUT_MS).toBe(5000)
    expect(DEFAULT_REQUEST_TIMEOUT_MS).toBe(8000)
    expect(CERT_REQUEST_TIMEOUT_MS).toBe(15000)
    expect(CERT_COMMIT_TIMEOUT_MS).toBe(30000)
    expect(MAX_CONNECT_ATTEMPTS).toBe(3)
    expect(CONNECT_RETRY_DELAYS_MS).toEqual([500, 1000])
  })

  it('isRetryableConnectError 只把 GATT 连接/超时/瞬时 busy/断开放入重试', () => {
    expect(isRetryableConnectError(new BleError('connect-failed', 'x'))).toBe(true)
    expect(isRetryableConnectError(new BleError('timeout', 'x'))).toBe(true)
    expect(isRetryableConnectError(new BleError('disconnected', 'x'))).toBe(true)
    expect(isRetryableConnectError(new BleError('write-failed', 'x', { detail: 'busy' }))).toBe(true)
    expect(isRetryableConnectError(new BleError('connect-failed', 'x', { detail: 'no-device' }))).toBe(false)
    for (const code of ['user-cancelled', 'unsupported', 'insecure-context', 'auth-failed', 'api-error', 'node-id-required'] as const) {
      expect(isRetryableConnectError(new BleError(code, 'x'))).toBe(false)
    }
  })

  it('GATT connect 失败后显式断开并复用设备重试成功', async () => {
    const device = new FakeDevice(key, nodeId)
    device.failNextConnect(new BleError('connect-failed', 'GATT 连接失败：设备暂时不可达'))
    const sleep = vi.fn(async (_ms: number) => {})
    const client = makeClient(device, { sleep })
    await client.connect()
    expect(client.state).toBe('connected')
    expect(client.isAuthenticated).toBe(true)
    expect(device.connectCalls).toHaveLength(2)
    expect(device.connectCalls[0]).toEqual({})
    expect(device.connectCalls[1]).toEqual({ reuseDevice: true })
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([500])
    // 失败尝试显式断开 GATT；首次未进入握手，重试后只握手一次
    expect(device.disconnectCalls).toBe(1)
    expect(device.framesByOpcode(BLE_OPCODES.AUTH_HELLO)).toHaveLength(1)
    expect(device.framesByOpcode(BLE_OPCODES.AUTH_PROOF)).toHaveLength(1)
  })

  it('握手超时后重试成功，且每次尝试重新握手（新 client nonce）', async () => {
    const device = new FakeDevice(key, nodeId)
    device.dropNextResponse(BLE_OPCODES.AUTH_PROOF, 1)
    const sleep = vi.fn(async (_ms: number) => {})
    const diagnostics: BleDiagnostic[] = []
    const client = makeClient(device, { sleep, handshakeTimeoutMs: 20 })
    client.onDiagnostic = (diagnostic) => diagnostics.push(diagnostic)
    await client.connect()
    expect(client.state).toBe('connected')
    expect(client.isAuthenticated).toBe(true)
    expect(device.connectCalls).toHaveLength(2)
    expect(device.connectCalls[1]).toEqual({ reuseDevice: true })
    expect(device.disconnectCalls).toBe(1)
    const hello = device.framesByOpcode(BLE_OPCODES.AUTH_HELLO)
    const proof = device.framesByOpcode(BLE_OPCODES.AUTH_PROOF)
    expect(hello).toHaveLength(2)
    expect(proof).toHaveLength(2)
    const nonces = hello.map((frame) =>
      Buffer.from(new TlvReader(frame.subarray(1)).getBytes(2)).toString('hex'),
    )
    expect(new Set(nonces).size).toBe(2)
    expect(sleep).toHaveBeenCalledWith(500)
    expect(diagnostics.some((d) => d.stage === 'retry' && d.attempt === 1)).toBe(true)
  })

  it('握手写入瞬时 busy 失败后断开重试成功', async () => {
    const device = new FakeDevice(key, nodeId)
    device.failNextWrite(
      new BleError('write-failed', 'GATT 写入失败：蓝牙正在处理上一条 GATT 操作，请稍后重试', {
        detail: 'busy',
      }),
    )
    const sleep = vi.fn(async (_ms: number) => {})
    const client = makeClient(device, { sleep })
    await client.connect()
    expect(client.state).toBe('connected')
    expect(device.connectCalls).toHaveLength(2)
    expect(device.connectCalls[1]).toEqual({ reuseDevice: true })
    expect(sleep).toHaveBeenCalledWith(500)
  })

  it.each(NON_RETRYABLE_CONNECT_CASES)(
    '不可重试的 %s 失败只尝试一次、不等待退避',
    async (_label, error) => {
    const device = new FakeDevice(key, nodeId)
    device.failConnectWith(error)
    const sleep = vi.fn(async (_ms: number) => {})
    const client = makeClient(device, { sleep })
    await expect(client.connect()).rejects.toMatchObject({ code: error.code, message: error.message })
    expect(device.connectCalls).toHaveLength(1)
    expect(sleep).not.toHaveBeenCalled()
      expect(client.state).toBe('error')
    },
  )

  it('鉴权密钥不匹配与 api-error 不重试', async () => {
    const wrongDevice = new FakeDevice(Uint8Array.from({ length: 16 }, () => 0xee), nodeId)
    const sleep = vi.fn(async (_ms: number) => {})
    const wrong = makeClient(wrongDevice, { sleep })
    await expect(wrong.connect()).rejects.toMatchObject({ code: 'auth-failed' })
    expect(wrongDevice.connectCalls).toHaveLength(1)
    expect(sleep).not.toHaveBeenCalled()

    const apiDevice = new FakeDevice(key, nodeId)
    const apiSleep = vi.fn(async (_ms: number) => {})
    const api = makeClient(apiDevice, {
      sleep: apiSleep,
      authKeyProvider: async () => {
        throw new Error('403 Forbidden')
      },
    })
    await expect(api.connect()).rejects.toMatchObject({ code: 'api-error' })
    expect(apiDevice.connectCalls).toHaveLength(1)
    expect(apiSleep).not.toHaveBeenCalled()
  })

  it('重试耗尽：每次失败显式断开、报告已尝试 3 次与最后原因、失败后链路/队列不残留', async () => {
    const device = new FakeDevice(key, nodeId)
    device.failConnectWith(new BleError('connect-failed', 'GATT 连接失败：设备可能已离开范围'))
    const sleep = vi.fn(async (_ms: number) => {})
    const client = makeClient(device, { sleep })
    await expect(client.connect()).rejects.toMatchObject({
      code: 'connect-failed',
      message: expect.stringContaining(
        '已尝试 3 次，最后原因：GATT 连接失败：设备可能已离开范围',
      ),
    })
    expect(client.state).toBe('error')
    expect(client.isAuthenticated).toBe(false)
    expect(device.connectCalls).toHaveLength(3)
    expect(device.connectCalls.map((call) => Boolean(call.reuseDevice))).toEqual([false, true, true])
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([500, 1000])
    expect(device.disconnectCalls).toBe(3)
    const writtenBefore = device.written.length
    await expect(client.getInfo()).rejects.toMatchObject({ code: 'disconnected' })
    await expect(client.getStatus()).rejects.toMatchObject({ code: 'disconnected' })
    expect(device.written.length).toBe(writtenBefore)
  })

  it('握手超时耗尽：清理挂起的握手请求与队列，不悬挂 promise、可再次发起连接', async () => {
    const device = new FakeDevice(key, nodeId)
    device.dropNextResponse(BLE_OPCODES.AUTH_HELLO, 3)
    const sleep = vi.fn(async (_ms: number) => {})
    const client = makeClient(device, { sleep, handshakeTimeoutMs: 15 })
    await expect(client.connect()).rejects.toMatchObject({
      code: 'timeout',
      message: expect.stringContaining('已尝试 3 次'),
    })
    expect(device.connectCalls).toHaveLength(3)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([500, 1000])
    expect(device.disconnectCalls).toBe(3)
    expect(client.state).toBe('error')
    expect(client.isAuthenticated).toBe(false)
    expect(device.framesByOpcode(BLE_OPCODES.AUTH_HELLO)).toHaveLength(3)
    const writtenBefore = device.written.length
    await expect(client.getInfo()).rejects.toMatchObject({ code: 'disconnected' })
    expect(device.written.length).toBe(writtenBefore)
    // 失败后可重新发起连接（清理后没有残留状态）
    const retryClient = makeClient(device, { sleep })
    await retryClient.connect()
    expect(retryClient.state).toBe('connected')
  })

  it('onDiagnostic 输出阶段/尝试/耗时到回调并写 console', async () => {
    const device = new FakeDevice(key, nodeId)
    device.failNextConnect(new BleError('connect-failed', 'GATT 连接失败：设备暂时不可达'))
    const sleep = vi.fn(async (_ms: number) => {})
    const infoSpy = vi.spyOn(console, 'info').mockImplementation(() => {})
    try {
      const client = makeClient(device, { sleep })
      const diagnostics: BleDiagnostic[] = []
      client.onDiagnostic = (diagnostic) => diagnostics.push(diagnostic)
      await client.connect()
      const stages = diagnostics.map((d) => d.stage)
      expect(stages).toContain('request-device')
      expect(stages).toContain('retry')
      expect(stages).toContain('gatt-connect')
      expect(stages).toContain('handshake')
      for (const diagnostic of diagnostics) {
        expect(diagnostic.attempt).toBeGreaterThanOrEqual(1)
        expect(diagnostic.elapsedMs).toBeGreaterThanOrEqual(0)
      }
      const retry = diagnostics.find((d) => d.stage === 'retry')
      expect(retry).toMatchObject({ stage: 'retry', attempt: 1 })
      expect(retry?.message).toContain('500ms 后重试')
      expect(infoSpy).toHaveBeenCalled()
      const logged = infoSpy.mock.calls.map(([line]) => String(line))
      expect(logged.some((line) => line.includes('stage=retry'))).toBe(true)
      expect(logged.some((line) => line.includes('elapsed='))).toBe(true)
    } finally {
      infoSpy.mockRestore()
    }
  })

  it('transport onStage 阶段回调被转成带 attempt/elapsedMs 的诊断事件', async () => {
    const device = new FakeDevice(key, nodeId)
    const base = device.asTransport()
    const transport: BleTransport = {
      get connected() {
        return base.connected
      },
      get onDisconnect() {
        return base.onDisconnect
      },
      set onDisconnect(value) {
        base.onDisconnect = value
      },
      onStage: null,
      async connect(options) {
        transport.onStage?.('request-device')
        transport.onStage?.('gatt-connect')
        transport.onStage?.('discover')
        transport.onStage?.('subscribe')
        return base.connect(options)
      },
      disconnect: () => base.disconnect(),
      write: (packet) => base.write(packet),
      subscribe: (handler) => base.subscribe(handler),
    }
    const client = new BleClient({ transport, nodeId, authKeyProvider: async () => key })
    const events: BleDiagnostic[] = []
    client.onDiagnostic = (diagnostic) => events.push(diagnostic)
    await client.connect()
    expect(events.slice(0, 4).map((e) => e.stage)).toEqual([
      'request-device',
      'gatt-connect',
      'discover',
      'subscribe',
    ])
    expect(events[0]).toMatchObject({ stage: 'request-device', attempt: 1 })
    expect(events[0].elapsedMs).toBeGreaterThanOrEqual(0)
    expect(events.some((e) => e.stage === 'handshake')).toBe(true)
  })
})

describe('BleClient 通知处理器登记与优雅断开（Chrome/BlueZ 重连兼容）', () => {
  it('支持 setNotificationHandler 的传输层在 connect 前登记处理器且不再重复 subscribe；disconnectGracefully 先 stopNotifications 再 disconnect', async () => {
    const device = new FakeDevice(key, nodeId)
    const base = device.asTransport()
    const calls: string[] = []
    const subscribeSpy = vi.fn()
    const transport: BleTransport = {
      get connected() {
        return base.connected
      },
      get onDisconnect() {
        return base.onDisconnect
      },
      set onDisconnect(value) {
        base.onDisconnect = value
      },
      onStage: null,
      setNotificationHandler: vi.fn((handler) => {
        calls.push('set-handler')
        base.subscribe?.(handler)
      }),
      stopNotifications: vi.fn(async () => {
        calls.push('stop')
      }),
      async connect(options) {
        calls.push('connect')
        return base.connect(options)
      },
      disconnect: () => {
        calls.push('disconnect')
        base.disconnect()
      },
      write: (packet) => base.write(packet),
      subscribe: subscribeSpy,
    }
    const client = new BleClient({
      transport,
      nodeId,
      authMode: 'provision',
      authKeyProvider: async () => key,
    })
    await client.connect()
    expect(calls.slice(0, 2)).toEqual(['set-handler', 'connect'])
    expect(subscribeSpy).not.toHaveBeenCalled()
    calls.length = 0
    await client.disconnectGracefully()
    expect(calls).toEqual(['stop', 'disconnect'])
    expect(client.state).toBe('disconnected')
  })
})
