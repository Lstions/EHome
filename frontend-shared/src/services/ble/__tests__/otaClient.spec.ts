import { describe, expect, it } from 'vitest'
import { createHash, createHmac } from 'node:crypto'
import {
  BleClient,
  OTA_ABORT_TIMEOUT_MS,
  OTA_BEGIN_TIMEOUT_MS,
  OTA_END_TIMEOUT_MS,
  OTA_STATUS_TIMEOUT_MS,
} from '../bleClient'
import type { BleTransport, BleTransportConnection } from '../webBluetooth'
import { FragmentAssembler } from '../fragment'
import { TlvReader, TlvWriter } from '../tlv'
import { BLE_AUTH_PREFIX, BLE_OPCODES, OTA_STATE, type OtaPhase, type OtaProgress } from '../types'
import { BleError } from '../errors'
import { decodeBulkPacket } from '../ota'

/**
 * BleClient BLE OTA 的假传输测试（无需真实浏览器/硬件）。
 *
 * 假设备实现 AUTH 握手 + 0x40~0x43 控制命令 + BULK 写无响应数据通道，
 * 用于锁定客户端必须保证的契约：串行、鉴权、窗口流控、进度、失败/取消 OTA_ABORT、
 * 上传期间其它命令被拒、断连后需重新连接再整包重传。
 */

function networkError(message: string): Error {
  const error = new Error(message)
  ;(error as { name?: string }).name = 'NetworkError'
  return error
}

interface BeginCapture {
  totalSize: number
  sha256: string
  version?: string
  confirm: number
}

interface FakeOtaOptions {
  chunkMax?: number
  windowBytes?: number
  maxImageSize?: number
  partitionSize?: number
  probeResult?: number
  probeError?: Error
  skipEndSizeCheck?: boolean
}

class FakeOtaDevice {
  connected = false
  onDisconnect: (() => void) | null = null

  readonly key = Uint8Array.from({ length: 16 }, (_, i) => i + 1)
  readonly nodeId = 'node-ota-test'
  readonly deviceNonce = Uint8Array.from({ length: 16 }, (_, i) => 0x40 + i)

  // 可配置的设备能力/故障注入
  chunkMax: number
  windowBytes: number
  maxImageSize: number
  partitionSize: number
  probeResult: number
  probeError: Error | null
  requireEndData = true
  /** 第 N 次 BULK 写入时设备判失败（state=4,last_error=9），不接收该包 */
  failOnBulkCall: number | null = null
  /** 第 N 次 BULK 写入时断开连接 */
  dropOnBulkCall: number | null = null
  /** 挂起 BULK 写入（验证上传期间其它命令被拒/队列串行） */
  bulkGate: Promise<void> | null = null
  onBulkCall: ((call: number) => void) | null = null

  // 观测
  probeCalls = 0
  bulkCalls = 0
  beginCount = 0
  statusCount = 0
  endCount = 0
  abortCount = 0
  rebootCount = 0
  infoCount = 0
  beginRequests: BeginCapture[] = []
  endRequests: Array<string | undefined> = []
  bulkPackets: Uint8Array[] = []
  operations: string[] = []
  maxConcurrentOps = 0

  // OTA 会话状态
  authenticated = false
  otaActive = false
  state: number = OTA_STATE.IDLE
  totalSize = 0
  expectedSha = ''
  received = 0
  written = 0
  lastError = 0

  private clientNonce: Uint8Array | null = null
  private notify: ((data: Uint8Array) => void) | null = null
  private readonly assembler = new FragmentAssembler()
  private activeOps = 0

  constructor(options: FakeOtaOptions = {}) {
    this.chunkMax = options.chunkMax ?? 249
    this.windowBytes = options.windowBytes ?? 512
    this.maxImageSize = options.maxImageSize ?? 2 * 1024 * 1024
    this.partitionSize = options.partitionSize ?? 3.5 * 1024 * 1024
    this.probeResult = options.probeResult ?? 253
    this.probeError = options.probeError ?? null
    this.requireEndData = !options.skipEndSizeCheck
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
      set onDisconnect(value: (() => void) | null) {
        device.onDisconnect = value
      },
      get bulkSupported() {
        return true
      },
      connect: (options?: { reuseDevice?: boolean }) => this.connect(options),
      disconnect: () => this.disconnect(),
      write: (packet: Uint8Array) => this.write(packet),
      subscribe: (handler: (data: Uint8Array) => void) => {
        this.notify = handler
      },
      probeBulkChunk: async () => {
        this.probeCalls += 1
        await Promise.resolve()
        if (this.probeError) throw this.probeError
        return this.probeResult
      },
      writeBulk: (packet: Uint8Array) => this.writeBulk(packet),
    }
  }

  async connect(_options?: { reuseDevice?: boolean }): Promise<BleTransportConnection> {
    this.connected = true
    this.authenticated = false
    this.assembler.reset()
    this.otaActive = false
    this.state = OTA_STATE.IDLE
    this.totalSize = 0
    this.received = 0
    this.written = 0
    this.lastError = 0
    this.clientNonce = null
    return { deviceId: 'ota-dev-1', deviceName: `EHome-${this.nodeId}` }
  }

  disconnect(): void {
    this.connected = false
    this.authenticated = false
    this.otaActive = false
    this.state = OTA_STATE.IDLE
  }

  dropConnection(): void {
    this.connected = false
    this.authenticated = false
    this.otaActive = false
    this.state = OTA_STATE.IDLE
    this.onDisconnect?.()
  }

  private async runOp<T>(label: string, fn: () => T | Promise<T>): Promise<T> {
    this.activeOps += 1
    this.maxConcurrentOps = Math.max(this.maxConcurrentOps, this.activeOps)
    this.operations.push(label)
    try {
      await Promise.resolve()
      if (this.activeOps > 1) throw networkError('GATT operation already in progress')
      return await fn()
    } finally {
      this.activeOps -= 1
    }
  }

  async write(packet: Uint8Array): Promise<void> {
    return this.runOp('write', () => {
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
      const response = this.handleRequest(opcode, requestId, reader)
      if (response) this.deliver(response)
    })
  }

  async writeBulk(packet: Uint8Array): Promise<void> {
    return this.runOp('bulk', async () => {
      this.bulkCalls += 1
      const call = this.bulkCalls
      if (this.bulkGate) await this.bulkGate
      if (!this.connected) throw new BleError('disconnected', '蓝牙连接已断开')
      this.bulkPackets.push(packet.slice())
      this.onBulkCall?.(call)
      if (this.dropOnBulkCall === call) {
        this.dropConnection()
        throw new BleError('disconnected', '蓝牙连接已断开')
      }
      if (!this.otaActive) return
      if (this.failOnBulkCall === call) {
        this.state = OTA_STATE.ERROR
        this.lastError = 9
        return
      }
      const { offset, data } = decodeBulkPacket(packet)
      if (offset !== this.received) {
        this.state = OTA_STATE.ERROR
        this.lastError = 5
        return
      }
      if (data.length > this.chunkMax) {
        this.state = OTA_STATE.ERROR
        this.lastError = 4
        return
      }
      this.received += data.length
      this.written = this.received
    })
  }

  private handleRequest(opcode: number, requestId: number, reader: TlvReader): Uint8Array | null {
    switch (opcode) {
      case BLE_OPCODES.AUTH_HELLO: {
        this.clientNonce = reader.getBytes(2)
        return this.ok(opcode, requestId, (w) => w.writeBytes(3, this.deviceNonce))
      }
      case BLE_OPCODES.AUTH_PROOF: {
        const clientProof = reader.getBytes(2)
        const prefix = Buffer.from(BLE_AUTH_PREFIX + this.nodeId)
        const nonce = this.clientNonce ?? new Uint8Array(0)
        const expected = createHmac('sha256', this.key)
          .update(prefix)
          .update(nonce)
          .update(this.deviceNonce)
          .digest()
          .subarray(0, 16)
        if (!Buffer.from(clientProof).equals(expected)) {
          return this.err(opcode, requestId, 'auth_failed')
        }
        this.authenticated = true
        const serverProof = createHmac('sha256', this.key)
          .update(prefix)
          .update(this.deviceNonce)
          .update(nonce)
          .digest()
          .subarray(0, 16)
        return this.ok(opcode, requestId, (w) => w.writeBytes(3, serverProof))
      }
      case BLE_OPCODES.GET_INFO: {
        this.infoCount += 1
        if (!this.authenticated) return this.err(opcode, requestId, 'not_authenticated')
        return this.ok(opcode, requestId, (w) => {
          w.writeString(10, this.nodeId)
          w.writeString(11, 's3p-n16')
          w.writeString(12, '2.10.0')
          w.writeVarint(13, 10)
          w.writeVarint(14, 2)
          w.writeVarint(15, 1)
          w.writeVarint(16, 1)
          w.writeVarint(17, 3)
          w.writeVarint(18, 20)
          w.writeString(19, 's3p-n16')
          w.writeString(20, 'a'.repeat(64))
        })
      }
      case BLE_OPCODES.OTA_BEGIN: {
        this.beginCount += 1
        const capture: BeginCapture = {
          totalSize: reader.getVarint(2, 0),
          sha256: reader.getString(3, ''),
          version: reader.has(4) ? reader.getString(4) : undefined,
          confirm: reader.getVarint(5, 0),
        }
        this.beginRequests.push(capture)
        if (!this.authenticated) return this.err(opcode, requestId, 'not_authenticated')
        if (capture.confirm !== 1) return this.err(opcode, requestId, 'confirm_required')
        if (this.otaActive) return this.err(opcode, requestId, 'busy')
        if (capture.totalSize <= 0) return this.err(opcode, requestId, 'invalid_param')
        this.otaActive = true
        this.state = OTA_STATE.RECEIVING
        this.totalSize = capture.totalSize
        this.expectedSha = capture.sha256
        this.received = 0
        this.written = 0
        this.lastError = 0
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(10, this.chunkMax)
          w.writeVarint(11, this.windowBytes)
          w.writeVarint(12, this.maxImageSize)
          w.writeVarint(13, this.partitionSize)
        })
      }
      case BLE_OPCODES.OTA_STATUS: {
        this.statusCount += 1
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(10, this.state)
          w.writeVarint(11, this.received)
          w.writeVarint(12, this.written)
          w.writeVarint(13, this.totalSize)
          w.writeVarint(14, this.lastError)
        })
      }
      case BLE_OPCODES.OTA_END: {
        this.endCount += 1
        const shaGiven = reader.has(2) ? reader.getString(2) : undefined
        this.endRequests.push(shaGiven)
        const shaOk = shaGiven === undefined || shaGiven === this.expectedSha
        const sizeOk = !this.requireEndData || this.received === this.totalSize
        const verified = this.otaActive && shaOk && sizeOk
        if (verified) {
          this.state = OTA_STATE.DONE
          this.otaActive = false
          return this.ok(opcode, requestId, (w) => {
            w.writeVarint(10, 1)
            w.writeVarint(11, this.received)
            w.writeString(12, '2.10.0')
          })
        }
        this.state = OTA_STATE.ERROR
        this.lastError = shaOk ? 2 : 1
        return this.ok(opcode, requestId, (w) => {
          w.writeVarint(10, 0)
          w.writeVarint(11, this.received)
          w.writeString(12, '')
        })
      }
      case BLE_OPCODES.OTA_ABORT: {
        this.abortCount += 1
        this.otaActive = false
        this.state = OTA_STATE.ABORTED
        return this.ok(opcode, requestId, (w) => w.writeVarint(10, 1))
      }
      case BLE_OPCODES.REBOOT: {
        this.rebootCount += 1
        return this.ok(opcode, requestId)
      }
      default:
        return this.err(opcode, requestId, 'UNKNOWN_OPCODE')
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
      const errorField =
        opcode === BLE_OPCODES.AUTH_HELLO || opcode === BLE_OPCODES.AUTH_PROOF ? 4 : 3
      writer.writeString(errorField, error)
    }
    build?.(writer)
    const payload = writer.finish()
    const frame = new Uint8Array(payload.length + 1)
    frame[0] = (opcode | 0x80) & 0xff
    frame.set(payload, 1)
    return frame
  }

  deliver(frame: Uint8Array): void {
    const chunk = 64
    let seq = 0
    for (let offset = 0; offset < frame.length; offset += chunk) {
      const length = Math.min(chunk, frame.length - offset)
      const packet = new Uint8Array(8 + length)
      packet[0] = 1
      packet[1] = frame[0]
      packet[2] = (offset === 0 ? 1 : 0) | (offset + length === frame.length ? 2 : 0)
      packet[3] = seq++
      new DataView(packet.buffer).setUint16(4, offset, true)
      new DataView(packet.buffer).setUint16(6, frame.length, true)
      packet.set(frame.subarray(offset, offset + length), 8)
      this.notify?.(packet)
    }
  }
}

function makeFile(size = 1300, name = 'app.bin'): File {
  const bytes = Uint8Array.from({ length: size }, (_, i) => (i * 13 + 7) & 0xff)
  return new File([bytes as unknown as BlobPart], name)
}

async function fileBytes(file: File): Promise<Uint8Array> {
  return new Uint8Array(await file.arrayBuffer())
}

function makeClient(device: FakeOtaDevice, overrides: Record<string, unknown> = {}): BleClient {
  return new BleClient({
    transport: device.asTransport(),
    nodeId: device.nodeId,
    authKeyProvider: async () => device.key,
    ...overrides,
  })
}

async function waitUntil(condition: () => boolean, timeoutMs = 1000): Promise<void> {
  const start = Date.now()
  while (!condition()) {
    if (Date.now() - start > timeoutMs) throw new Error('waitUntil timeout')
    await new Promise((resolve) => setTimeout(resolve, 1))
  }
}

describe('BleClient OTA 常量', () => {
  it('OTA 命令超时：BEGIN 15s / STATUS 8s / END 60s / ABORT 8s', () => {
    expect(OTA_BEGIN_TIMEOUT_MS).toBe(15000)
    expect(OTA_STATUS_TIMEOUT_MS).toBe(8000)
    expect(OTA_END_TIMEOUT_MS).toBe(60000)
    expect(OTA_ABORT_TIMEOUT_MS).toBe(8000)
  })
})

describe('BleClient.uploadFirmware（假传输）', () => {
  it('完整升级：OTA_BEGIN → 窗口流控 BULK → OTA_STATUS → OTA_END，进度/阶段正确', async () => {
    const device = new FakeOtaDevice({ chunkMax: 249, windowBytes: 400, probeResult: 253 })
    const client = makeClient(device)
    await client.connect()
    const file = makeFile(1300)
    const bytes = await fileBytes(file)
    const expectedSha = createHash('sha256').update(bytes).digest('hex')

    const phases: OtaPhase[] = []
    const progress: OtaProgress[] = []
    const result = await client.uploadFirmware(file, {
      onPhase: (phase) => phases.push(phase),
      onProgress: (p) => progress.push({ ...p }),
    })

    expect(device.probeCalls).toBe(1)
    expect(device.beginCount).toBe(1)
    expect(device.beginRequests[0]).toEqual({
      totalSize: 1300,
      sha256: expectedSha,
      version: undefined,
      confirm: 1,
    })
    expect(device.endCount).toBe(1)
    expect(device.endRequests).toEqual([expectedSha])
    expect(device.abortCount).toBe(0)
    expect(device.rebootCount).toBe(0)

    // 分块：每片 ≤ chunkMax(249)，偏移连续，数据与源文件一致
    const expectedChunks = [249, 249, 249, 249, 249, 55]
    expect(device.bulkCalls).toBe(6)
    const packets = device.bulkPackets.map(decodeBulkPacket)
    expect(packets.map((p) => p.offset)).toEqual([0, 249, 498, 747, 996, 1245])
    expect(packets.map((p) => p.data.length)).toEqual(expectedChunks)
    const reassembled = new Uint8Array(1300)
    for (const p of packets) reassembled.set(p.data, p.offset)
    expect([...reassembled]).toEqual([...bytes])

    // 窗口用尽时穿插 OTA_STATUS；BULK 与命令串行（同一时刻只有一个 GATT 操作）
    expect(device.statusCount).toBeGreaterThanOrEqual(3)
    expect(device.maxConcurrentOps).toBe(1)
    expect(device.operations[0]).toBe('write')
    const bulkLabels = device.operations.filter((op) => op === 'bulk')
    expect(bulkLabels).toHaveLength(6)
    expect(device.operations.filter((op) => op === 'write').length).toBeGreaterThan(10)

    expect(result).toMatchObject({
      sha256: expectedSha,
      totalSize: 1300,
      bytesSent: 1300,
      bytesWritten: 1300,
      end: { verified: true, bytes: 1300, version: '2.10.0' },
    })
    expect(phases).toEqual(['begin', 'transfer', 'verify', 'done'])
    expect(progress.length).toBeGreaterThan(0)
    for (let i = 1; i < progress.length; i += 1) {
      expect(progress[i].bytesWritten).toBeGreaterThanOrEqual(progress[i - 1].bytesWritten)
      expect(progress[i].percent).toBeGreaterThanOrEqual(progress[i - 1].percent)
    }
    expect(progress[progress.length - 1]).toMatchObject({
      bytesSent: 1300,
      bytesReceived: 1300,
      bytesWritten: 1300,
      totalBytes: 1300,
      percent: 100,
    })
    expect(typeof progress[progress.length - 1].speedBps).toBe('number')
    expect(progress[progress.length - 1].elapsedMs).toBeGreaterThanOrEqual(0)
  })

  it('uploadFirmware 第二参 version 传入 OTA_BEGIN（身份块版本），不进入 runOtaUpload 选项', async () => {
    const device = new FakeOtaDevice()
    const client = makeClient(device)
    await client.connect()
    const file = makeFile(300)
    await client.uploadFirmware(file, { version: '3.1.0' })
    expect(device.beginRequests[0].version).toBe('3.1.0')
    // 不传 version 时 OTA_BEGIN 字段 4 缺省
    device.otaActive = false
    await client.uploadFirmware(makeFile(300))
    expect(device.beginRequests[1].version).toBeUndefined()
  })

  it('GET_INFO 字段 19/20 解码为 hwProfile/fwElfSha256（旧固件缺失为 undefined）', async () => {
    const device = new FakeOtaDevice()
    const client = makeClient(device)
    await client.connect()
    const info = await client.getInfo()
    expect(info.hwProfile).toBe('s3p-n16')
    expect(info.fwElfSha256).toBe('a'.repeat(64))
    expect(info.hwModel).toBe('s3p-n16')
  })

  it('探测的 BULK 可写长度小于设备 chunk_max 时按 (探测长度 - 4) 分块', async () => {
    const device = new FakeOtaDevice({ chunkMax: 249, windowBytes: 512, probeResult: 100 })
    const client = makeClient(device)
    await client.connect()
    const file = makeFile(250)
    const result = await client.uploadFirmware(file)
    expect(result.bytesSent).toBe(250)
    expect(device.bulkPackets.every((packet) => packet.length <= 100)).toBe(true)
    const packets = device.bulkPackets.map(decodeBulkPacket)
    expect(packets.map((p) => p.data.length)).toEqual([96, 96, 58])
    expect(packets.map((p) => p.offset)).toEqual([0, 96, 192])
    expect(device.endCount).toBe(1)
  })

  it('本地校验：仅接受 .bin 非空文件，拒绝时不探测/BEGIN', async () => {
    const device = new FakeOtaDevice()
    const client = makeClient(device)
    await client.connect()
    const before = device.operations.length
    await expect(client.uploadFirmware(makeFile(100, 'app.ehfw'))).rejects.toMatchObject({
      code: 'invalid-argument',
      message: expect.stringContaining('.bin'),
    })
    await expect(client.uploadFirmware(makeFile(0))).rejects.toMatchObject({
      code: 'invalid-argument',
    })
    await expect(client.otaBegin(makeFile(100, 'app.ehfw'))).rejects.toMatchObject({
      code: 'invalid-argument',
    })
    expect(device.probeCalls).toBe(0)
    expect(device.beginCount).toBe(0)
    expect(device.operations).toHaveLength(before)
  })

  it('未连接/未鉴权时拒绝，不发送任何 OTA 命令', async () => {
    const device = new FakeOtaDevice()
    const client = makeClient(device)
    await expect(client.uploadFirmware(makeFile(100))).rejects.toMatchObject({ code: 'disconnected' })
    await expect(client.otaBegin(makeFile(100))).rejects.toMatchObject({ code: 'disconnected' })
    await expect(client.otaStatus()).rejects.toMatchObject({ code: 'disconnected' })

    // transport 已连接但未完成握手：必须 unauthorized
    device.connected = true
    await expect(client.uploadFirmware(makeFile(100))).rejects.toMatchObject({ code: 'unauthorized' })
    await expect(client.otaBegin(makeFile(100))).rejects.toMatchObject({ code: 'unauthorized' })
    await expect(client.otaStatus()).rejects.toMatchObject({ code: 'unauthorized' })
    expect(device.beginCount).toBe(0)
    expect(device.bulkCalls).toBe(0)
  })

  it('传输层没有 BULK 写无响应能力时明确报 unsupported 且不 BEGIN', async () => {
    const device = new FakeOtaDevice()
    const base = device.asTransport()
    const noBulk: BleTransport = {
      get connected() {
        return base.connected
      },
      get onDisconnect() {
        return base.onDisconnect
      },
      set onDisconnect(value) {
        base.onDisconnect = value
      },
      connect: (options) => base.connect(options),
      disconnect: () => base.disconnect(),
      write: (packet) => base.write(packet),
      subscribe: (handler) => base.subscribe(handler),
    }
    const client = new BleClient({
      transport: noBulk,
      nodeId: device.nodeId,
      authKeyProvider: async () => device.key,
    })
    await client.connect()
    await expect(client.uploadFirmware(makeFile(100))).rejects.toMatchObject({
      code: 'unsupported',
      message: expect.stringContaining('BULK'),
    })
    expect(device.probeCalls).toBe(0)
    expect(device.beginCount).toBe(0)
  })

  it('BULK 探测失败：不发送 OTA_BEGIN，原错误抛出', async () => {
    const device = new FakeOtaDevice({
      probeError: new BleError('write-failed', '探测可写长度失败'),
    })
    const client = makeClient(device)
    await client.connect()
    const phases: OtaPhase[] = []
    await expect(
      client.uploadFirmware(makeFile(100), { onPhase: (p) => phases.push(p) }),
    ).rejects.toMatchObject({ code: 'write-failed', message: '探测可写长度失败' })
    expect(device.probeCalls).toBe(1)
    expect(device.beginCount).toBe(0)
    expect(device.abortCount).toBe(0)
    expect(phases).toEqual(['begin', 'error'])
  })

  it('固件超过设备 max_image_size：otaBegin 拒绝并调用 OTA_ABORT', async () => {
    const device = new FakeOtaDevice({ maxImageSize: 500 })
    const client = makeClient(device)
    await client.connect()
    await expect(client.otaBegin(makeFile(1300))).rejects.toMatchObject({
      code: 'invalid-argument',
      message: expect.stringContaining('超过设备允许上限'),
    })
    expect(device.beginCount).toBe(1)
    expect(device.abortCount).toBe(1)
    expect(device.bulkCalls).toBe(0)
  })

  it('传输中设备判失败（state=4/last_error）：抛 device-error、调用 OTA_ABORT、不 OTA_END', async () => {
    const device = new FakeOtaDevice({ chunkMax: 150, windowBytes: 200 })
    device.failOnBulkCall = 2
    const client = makeClient(device)
    await client.connect()
    const phases: OtaPhase[] = []
    await expect(
      client.uploadFirmware(makeFile(300), { onPhase: (p) => phases.push(p) }),
    ).rejects.toMatchObject({
      code: 'device-error',
      message: expect.stringContaining('last_error=9'),
    })
    expect(device.abortCount).toBe(1)
    expect(device.endCount).toBe(0)
    expect(phases[0]).toBe('begin')
    expect(phases).toContain('transfer')
    expect(phases[phases.length - 1]).toBe('error')
  })

  it('取消升级：停止发送、调用 OTA_ABORT、不 OTA_END，错误码 cancelled', async () => {
    const device = new FakeOtaDevice({ chunkMax: 150, windowBytes: 200 })
    const controller = new AbortController()
    device.onBulkCall = () => controller.abort()
    const client = makeClient(device)
    await client.connect()
    const phases: OtaPhase[] = []
    const progress: OtaProgress[] = []
    await expect(
      client.uploadFirmware(makeFile(600), {
        signal: controller.signal,
        onPhase: (p) => phases.push(p),
        onProgress: (p) => progress.push(p),
      }),
    ).rejects.toMatchObject({ code: 'cancelled' })
    expect(device.bulkCalls).toBe(1)
    expect(device.abortCount).toBe(1)
    expect(device.endCount).toBe(0)
    expect(phases[phases.length - 1]).toBe('aborted')
    expect(progress.length).toBeGreaterThan(0)
  })

  it('上传期间其它管理命令被拒（ota-busy），不会与 OTA 交错', async () => {
    const device = new FakeOtaDevice({ chunkMax: 150, windowBytes: 200 })
    let releaseGate: () => void = () => {}
    device.bulkGate = new Promise<void>((resolve) => {
      releaseGate = resolve
    })
    const client = makeClient(device)
    await client.connect()
    const upload = client.uploadFirmware(makeFile(300))
    await waitUntil(() => device.bulkCalls >= 1)

    await expect(client.getInfo()).rejects.toMatchObject({
      code: 'device-error',
      detail: 'ota-busy',
    })
    await expect(client.wifiSet('MyWiFi', 'secret123')).rejects.toMatchObject({
      code: 'device-error',
      detail: 'ota-busy',
    })
    await expect(client.uploadFirmware(makeFile(300))).rejects.toMatchObject({
      code: 'device-error',
      detail: 'ota-busy',
    })
    expect(device.infoCount).toBe(0)

    releaseGate()
    await expect(upload).resolves.toMatchObject({ bytesWritten: 300 })
    // 上传结束后其它命令恢复正常
    expect((await client.getInfo()).nodeId).toBe(device.nodeId)
  })

  it('上传中断连：抛 disconnected、不发送 OTA_ABORT；重连后重新整包升级成功', async () => {
    const device = new FakeOtaDevice({ chunkMax: 100, windowBytes: 200 })
    device.dropOnBulkCall = 2
    const client = makeClient(device)
    await client.connect()
    await expect(client.uploadFirmware(makeFile(500))).rejects.toMatchObject({
      code: 'disconnected',
    })
    expect(client.state).toBe('disconnected')
    expect(client.isAuthenticated).toBe(false)
    expect(device.abortCount).toBe(0)
    expect(device.endCount).toBe(0)

    device.dropOnBulkCall = null
    device.bulkCalls = 0
    await client.connect()
    expect(client.isAuthenticated).toBe(true)
    const result = await client.uploadFirmware(makeFile(500))
    expect(result.bytesWritten).toBe(500)
    expect(device.endCount).toBe(1)
    expect(device.abortCount).toBe(0)
  })

  it('公开方法 otaBegin/otaStatus/otaEnd/otaAbort 编码解码；otaEnd 缺省沿用 BEGIN 的 sha256', async () => {
    const device = new FakeOtaDevice({ skipEndSizeCheck: true })
    const client = makeClient(device)
    await client.connect()
    const file = makeFile(256)
    const bytes = await fileBytes(file)
    const expectedSha = createHash('sha256').update(bytes).digest('hex')

    const begin = await client.otaBegin(file)
    expect(begin).toEqual({
      chunkMax: 249,
      windowBytes: 512,
      maxImageSize: 2 * 1024 * 1024,
      partitionSize: Math.floor(3.5 * 1024 * 1024),
    })
    expect(device.beginRequests[0].sha256).toBe(expectedSha)

    const status = await client.otaStatus()
    expect(status).toMatchObject({ state: OTA_STATE.RECEIVING, totalSize: 256 })

    const end = await client.otaEnd()
    expect(end).toEqual({ verified: true, bytes: 0, version: '2.10.0' })
    expect(device.endRequests).toEqual([expectedSha])

    const begin2 = await client.otaBegin(file)
    expect(begin2.chunkMax).toBe(249)
    const abort = await client.otaAbort()
    expect(abort).toEqual({ aborted: true })
    expect(device.abortCount).toBe(1)
    const afterAbort = await client.otaStatus()
    expect(afterAbort.state).toBe(OTA_STATE.ABORTED)
  })
})
