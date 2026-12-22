import { describe, expect, it, vi } from 'vitest'
import { createHash } from 'node:crypto'
import {
  OTA_BULK_WRITE_CANDIDATES,
  computeFirmwareSha256,
  decodeBulkPacket,
  decodeOtaAbort,
  decodeOtaBegin,
  decodeOtaEnd,
  decodeOtaStatus,
  encodeBulkPacket,
  encodeOtaAbort,
  encodeOtaBegin,
  encodeOtaEnd,
  encodeOtaStatus,
  isOtaOpcode,
  iterOtaPackets,
  normalizeSha256Hex,
  otaErrorLabel,
  planOtaChunks,
  runOtaUpload,
  validateFirmwareFile,
  type OtaUploadOptions,
} from '../ota'
import { TlvReader, TlvWriter } from '../tlv'
import { BLE_OPCODES, OTA_STATE, type OtaEndResult, type OtaStatus } from '../types'
import { BleError } from '../errors'

const SHA = '0123456789abcdef'.repeat(4)
const shaOf = (bytes: Uint8Array): string => createHash('sha256').update(bytes).digest('hex')

function tlv(build: (writer: TlvWriter) => void): TlvReader {
  const writer = new TlvWriter()
  build(writer)
  return new TlvReader(writer.finish())
}

function bytesOf(length: number): Uint8Array {
  return Uint8Array.from({ length }, (_, i) => (i * 7 + 3) & 0xff)
}

interface HarnessOptions {
  totalSize?: number
  chunkMax?: number
  windowBytes?: number
  initialNow?: number
  /** 每次 sendPacket 后时钟推进（ms） */
  sendClockMs?: number
  /** 设备已收字节数更新策略：默认收到即入队（bytes_received += len），bytes_written 同步 */
  onSend?: (offset: number, length: number, state: DeviceSim) => void
  onStatus?: (state: DeviceSim) => OtaStatus
  onEnd?: (state: DeviceSim, sha256: string) => OtaEndResult
  sendError?: (call: number, state: DeviceSim) => unknown
}

interface DeviceSim {
  received: number
  written: number
  state: number
  lastError: number
  totalSize: number
  endCalls: string[]
}

/**
 * 假 OTA 设备 + 可控时钟：默认发送即入队、状态查询返回真实进度；
 * 可通过 onSend/onStatus/onEnd/sendError 注入失败、停滞、校验失败等场景。
 */
function makeHarness(options: HarnessOptions = {}) {
  const totalSize = options.totalSize ?? 1000
  const chunkMax = options.chunkMax ?? 300
  const windowBytes = options.windowBytes ?? 500
  const source = bytesOf(totalSize)
  const sentPackets: Array<{ offset: number; length: number }> = []
  const statusStates = { bytesReceived: 0, bytesWritten: 0 }
  let clock = options.initialNow ?? 0
  const sleeps: number[] = []
  const abortCalls: string[] = []
  const phases: string[] = []
  const progress: Array<{ bytesSent: number; bytesReceived: number; bytesWritten: number; percent: number; speedBps: number; elapsedMs: number; totalBytes: number }> = []
  const sim: DeviceSim = {
    received: 0,
    written: 0,
    state: OTA_STATE.RECEIVING,
    lastError: 0,
    totalSize,
    endCalls: [],
  }
  let sendCalls = 0
  let endHash = ''

  const upload: OtaUploadOptions = {
    totalSize,
    sha256: shaOf(source),
    chunkMax,
    windowBytes,
    readData: async (offset, length) => source.slice(offset, offset + length),
    sendPacket: async (packet) => {
      sendCalls += 1
      if (options.sendError) {
        const error = options.sendError(sendCalls, sim)
        if (error !== undefined) throw error
      }
      const { offset, data } = decodeBulkPacket(packet)
      expect(offset).toBe(sim.received)
      expect(data.length).toBeLessThanOrEqual(chunkMax)
      sentPackets.push({ offset, length: data.length })
      if (options.onSend) options.onSend(offset, data.length, sim)
      else {
        sim.received += data.length
        sim.written += data.length
      }
      if (options.sendClockMs) clock += options.sendClockMs
    },
    status: async () => {
      const status: OtaStatus =
        options.onStatus?.(sim) ?? {
          state: sim.state,
          bytesReceived: sim.received,
          bytesWritten: sim.written,
          totalSize: sim.totalSize,
          lastError: sim.lastError,
        }
      statusStates.bytesReceived = status.bytesReceived
      statusStates.bytesWritten = status.bytesWritten
      return status
    },
    end: async (sha256) => {
      sim.endCalls.push(sha256)
      endHash = sha256
      if (options.onEnd) return options.onEnd(sim, sha256)
      return { verified: true, bytes: sim.received, version: '2.10.0' }
    },
    abort: async () => {
      abortCalls.push('abort')
    },
    callbacks: {
      onPhase: (phase) => phases.push(phase),
      onProgress: (p) => progress.push({ ...p }),
    },
    sleep: async (ms) => {
      sleeps.push(ms)
      clock += ms
    },
    now: () => clock,
    statusPollIntervalMs: 10,
    maxStallMs: 100,
  }
  return {
    upload,
    source,
    sim,
    sentPackets,
    statusStates,
    sleeps,
    abortCalls,
    phases,
    progress,
    get endHash() {
      return endHash
    },
    get clock() {
      return clock
    },
    get sendCalls() {
      return sendCalls
    },
  }
}

describe('OTA 命令编解码（0x40~0x43）', () => {
  it('encodeOtaBegin：字段 2 total_size / 3 sha256(hex64 小写) / 4 version 可选 / 5 confirm=1', () => {
    const frame = encodeOtaBegin(7, 123456, SHA.toUpperCase(), '2.10.0')
    expect(frame[0]).toBe(BLE_OPCODES.OTA_BEGIN)
    expect(BLE_OPCODES.OTA_BEGIN).toBe(0x40)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getVarint(1)).toBe(7)
    expect(reader.getVarint(2)).toBe(123456)
    expect(reader.getString(3)).toBe(SHA)
    expect(reader.getString(4)).toBe('2.10.0')
    expect(reader.getVarint(5)).toBe(1)

    const noVersion = encodeOtaBegin(8, 1, SHA, '')
    const r2 = new TlvReader(noVersion.subarray(1))
    expect(r2.has(4)).toBe(false)
    expect(r2.getVarint(5)).toBe(1)
  })

  it('encodeOtaBegin 拒绝非法 total_size / sha256 / version', () => {
    for (const badSize of [0, -1, 1.5, Number.NaN]) {
      expect(() => encodeOtaBegin(1, badSize, SHA)).toThrow(BleError)
    }
    expect(() => encodeOtaBegin(1, 10, 'abc')).toThrow(/SHA-256/)
    expect(() => encodeOtaBegin(1, 10, 'g'.repeat(64))).toThrow(/SHA-256/)
    expect(() => encodeOtaBegin(1, 10, SHA.slice(0, 63))).toThrow(/SHA-256/)
  })

  it('encodeOtaEnd：字段 2 sha256 可选，提供时必须合法', () => {
    const withSha = encodeOtaEnd(9, SHA)
    expect(withSha[0]).toBe(BLE_OPCODES.OTA_END)
    expect(BLE_OPCODES.OTA_END).toBe(0x42)
    const r1 = new TlvReader(withSha.subarray(1))
    expect(r1.getVarint(1)).toBe(9)
    expect(r1.getString(2)).toBe(SHA)

    const withoutSha = encodeOtaEnd(10)
    const r2 = new TlvReader(withoutSha.subarray(1))
    expect(r2.getVarint(1)).toBe(10)
    expect(r2.has(2)).toBe(false)

    expect(() => encodeOtaEnd(1, 'not-hex')).toThrow(BleError)
  })

  it('encodeOtaStatus(0x41) / encodeOtaAbort(0x43) 只有公共字段 request_id', () => {
    const status = encodeOtaStatus(11)
    expect(status[0]).toBe(0x41)
    expect(status).toHaveLength(3)
    const rs = new TlvReader(status.subarray(1))
    expect(rs.fieldNumbers()).toEqual([1])
    expect(rs.getVarint(1)).toBe(11)

    const abort = encodeOtaAbort(12)
    expect(abort[0]).toBe(0x43)
    expect(abort).toHaveLength(3)
    const ra = new TlvReader(abort.subarray(1))
    expect(ra.getVarint(1)).toBe(12)
  })

  it('decodeOtaBegin 解码字段 10~13；chunk_max/window_bytes 缺失或为 0 抛 protocol-error', () => {
    const reader = tlv((w) => {
      w.writeVarint(10, 249)
      w.writeVarint(11, 4096)
      w.writeVarint(12, 2097152)
      w.writeVarint(13, 3670016)
    })
    expect(decodeOtaBegin(reader)).toEqual({
      chunkMax: 249,
      windowBytes: 4096,
      maxImageSize: 2097152,
      partitionSize: 3670016,
    })

    expect(() => decodeOtaBegin(tlv((w) => w.writeVarint(11, 4096)))).toThrow(/chunk_max/)
    expect(() => decodeOtaBegin(tlv((w) => w.writeVarint(10, 0)))).toThrow(/chunk_max/)
    expect(() => decodeOtaBegin(tlv((w) => w.writeVarint(10, 249)))).toThrow(/window_bytes/)
    expect(() => decodeOtaBegin(tlv((w) => {
      w.writeVarint(10, 249)
      w.writeVarint(11, 0)
    }))).toThrow(/window_bytes/)

    const minimal = decodeOtaBegin(tlv((w) => {
      w.writeVarint(10, 1)
      w.writeVarint(11, 1)
    }))
    expect(minimal).toEqual({ chunkMax: 1, windowBytes: 1, maxImageSize: 0, partitionSize: 0 })
  })

  it('decodeOtaStatus 解码字段 10~14；decodeOtaEnd / decodeOtaAbort 解码响应', () => {
    const status = decodeOtaStatus(tlv((w) => {
      w.writeVarint(10, OTA_STATE.RECEIVING)
      w.writeVarint(11, 512)
      w.writeVarint(12, 256)
      w.writeVarint(13, 1024)
      w.writeVarint(14, 3)
    }))
    expect(status).toEqual({
      state: 1,
      bytesReceived: 512,
      bytesWritten: 256,
      totalSize: 1024,
      lastError: 3,
    })
    expect(decodeOtaStatus(tlv(() => {}))).toEqual({
      state: 0,
      bytesReceived: 0,
      bytesWritten: 0,
      totalSize: 0,
      lastError: 0,
    })

    expect(decodeOtaEnd(tlv((w) => {
      w.writeVarint(10, 1)
      w.writeVarint(11, 1000)
      w.writeString(12, '2.10.0')
    }))).toEqual({ verified: true, bytes: 1000, version: '2.10.0' })
    expect(decodeOtaEnd(tlv((w) => w.writeVarint(10, 0)))).toEqual({
      verified: false,
      bytes: 0,
      version: '',
    })
    expect(decodeOtaAbort(tlv((w) => w.writeVarint(10, 1)))).toEqual({ aborted: true })
    expect(decodeOtaAbort(tlv((w) => w.writeVarint(10, 0)))).toEqual({ aborted: false })
  })
})

describe('OTA BULK 数据包与分块', () => {
  it('encodeBulkPacket = offset(uint32 LE) + data；decodeBulkPacket 可往返', () => {
    const data = Uint8Array.of(0xaa, 0xbb, 0xcc)
    const packet = encodeBulkPacket(0x12345678, data)
    expect([...packet]).toEqual([0x78, 0x56, 0x34, 0x12, 0xaa, 0xbb, 0xcc])
    const decoded = decodeBulkPacket(packet)
    expect(decoded.offset).toBe(0x12345678)
    expect([...decoded.data]).toEqual([0xaa, 0xbb, 0xcc])
    // subarray 视图（byteOffset 非 0）也必须按 byteOffset 读 offset
    const padded = new Uint8Array([0, 0, ...packet])
    expect(decodeBulkPacket(padded.subarray(2)).offset).toBe(0x12345678)
  })

  it('拒绝非法 offset / 空数据 / 过短包', () => {
    expect(() => encodeBulkPacket(-1, Uint8Array.of(1))).toThrow(BleError)
    expect(() => encodeBulkPacket(0x100000000, Uint8Array.of(1))).toThrow(BleError)
    expect(() => encodeBulkPacket(1.5, Uint8Array.of(1))).toThrow(BleError)
    expect(() => encodeBulkPacket(0, new Uint8Array(0))).toThrow(BleError)
    expect(() => decodeBulkPacket(new Uint8Array(4))).toThrow(BleError)
    expect(() => decodeBulkPacket(new Uint8Array(0))).toThrow(BleError)
  })

  it('planOtaChunks 按 chunkMax 分块，支持 startOffset，拒绝非法参数', () => {
    expect(planOtaChunks(1000, 249)).toEqual([
      { offset: 0, length: 249 },
      { offset: 249, length: 249 },
      { offset: 498, length: 249 },
      { offset: 747, length: 249 },
      { offset: 996, length: 4 },
    ])
    expect(planOtaChunks(10, 4, 5)).toEqual([
      { offset: 5, length: 4 },
      { offset: 9, length: 1 },
    ])
    expect(planOtaChunks(10, 100)).toEqual([{ offset: 0, length: 10 }])
    expect(planOtaChunks(10, 4, 10)).toEqual([])
    expect(() => planOtaChunks(0, 4)).toThrow(BleError)
    expect(() => planOtaChunks(10, 0)).toThrow(BleError)
    expect(() => planOtaChunks(10, 4, -1)).toThrow(BleError)
    expect(() => planOtaChunks(10, 4, 11)).toThrow(BleError)
  })

  it('iterOtaPackets 逐块读取 Blob 并产出 offset+data 包', async () => {
    const bytes = bytesOf(730)
    const file = new Blob([bytes as unknown as BlobPart])
    const packets: Uint8Array[] = []
    for await (const packet of iterOtaPackets(file, 300)) packets.push(packet)
    expect(packets).toHaveLength(3)
    const decoded = packets.map(decodeBulkPacket)
    expect(decoded.map((p) => p.offset)).toEqual([0, 300, 600])
    expect(decoded.map((p) => p.data.length)).toEqual([300, 300, 130])
    expect([...decoded[0].data]).toEqual([...bytes.slice(0, 300)])
    expect([...decoded[2].data]).toEqual([...bytes.slice(600, 730)])

    const resumed: number[] = []
    for await (const packet of iterOtaPackets(file, 300, 300)) resumed.push(decodeBulkPacket(packet).offset)
    expect(resumed).toEqual([300, 600])
    await expect(iterOtaPackets(file, 0).next()).rejects.toMatchObject({ code: 'invalid-argument' })
    await expect(iterOtaPackets(file, 300, 731).next()).rejects.toMatchObject({ code: 'invalid-argument' })
  })

  it('computeFirmwareSha256 与 Node crypto 一致（字节 / Blob）', async () => {
    const bytes = bytesOf(1024)
    const expected = shaOf(bytes)
    await expect(computeFirmwareSha256(bytes)).resolves.toBe(expected)
    await expect(
      computeFirmwareSha256(new Blob([bytes as unknown as BlobPart])),
    ).resolves.toBe(expected)
  })

  it('首期只接受非空 .bin；validateFirmwareFile 给出中文原因', () => {
    expect(validateFirmwareFile({ size: 1024, name: 'app.bin' } as Blob & { name?: string })).toBeNull()
    expect(validateFirmwareFile({ size: 1024, name: 'APP.BIN' } as Blob & { name?: string })).toBeNull()
    expect(validateFirmwareFile({ size: 1024 } as Blob)).toBeNull()
    expect(validateFirmwareFile(null)).toContain('请选择')
    expect(validateFirmwareFile({ size: 0, name: 'app.bin' } as Blob & { name?: string })).toContain('为空')
    expect(validateFirmwareFile({ size: 1024, name: 'app.ehfw' } as Blob & { name?: string })).toContain('.bin')
    expect(validateFirmwareFile({ size: 1.5, name: 'app.bin' } as Blob & { name?: string })).toContain('大小非法')
  })

  it('normalizeSha256Hex / otaErrorLabel / isOtaOpcode', () => {
    expect(normalizeSha256Hex(SHA.toUpperCase())).toBe(SHA)
    expect(() => normalizeSha256Hex('zz')).toThrow(BleError)
    expect(otaErrorLabel(0)).toBe('无错误')
    expect(otaErrorLabel(3)).toContain('分区容量')
    expect(otaErrorLabel(6)).toContain('SHA-256')
    expect(otaErrorLabel(7)).toContain('镜像')
    expect(otaErrorLabel(11)).toContain('尚未传完')
    const newCodes = [12, 13, 14, 15, 16, 17, 18]
    for (const code of newCodes) {
      const label = otaErrorLabel(code)
      expect(label, '新错误码 ' + code + ' 需要中文文案').not.toContain('设备错误码')
      expect(/[\u4e00-\u9fa5]/.test(label)).toBe(true)
    }
    expect(otaErrorLabel(13)).toContain('身份块')
    expect(otaErrorLabel(15)).toContain('档位')
    expect(otaErrorLabel(9)).toContain('超时')
    expect(otaErrorLabel(99)).toContain('设备错误码 99')
    expect(isOtaOpcode(0x40)).toBe(true)
    expect(isOtaOpcode(0x43)).toBe(true)
    expect(isOtaOpcode(0x30)).toBe(false)
    expect(isOtaOpcode(0x44)).toBe(false)
    expect(OTA_BULK_WRITE_CANDIDATES[0]).toBe(253)
    expect(OTA_BULK_WRITE_CANDIDATES[OTA_BULK_WRITE_CANDIDATES.length - 1]).toBe(20)
  })
})

describe('runOtaUpload 窗口流控与状态机', () => {
  it('按窗口发送 BULK：窗口放不下时查 OTA_STATUS，收齐后 OTA_END 校验通过', async () => {
    const h = makeHarness({ totalSize: 1000, chunkMax: 300, windowBytes: 500 })
    const result = await runOtaUpload(h.upload)
    expect(h.sentPackets).toEqual([
      { offset: 0, length: 300 },
      { offset: 300, length: 300 },
      { offset: 600, length: 300 },
      { offset: 900, length: 100 },
    ])
    // 每个 BULK 包都满足发送前 已发送 - 已接收 + 本包 <= windowBytes
    expect(h.sim.received).toBe(1000)
    expect(h.sim.written).toBe(1000)
    expect(h.endHash).toBe(shaOf(h.source))
    expect(result).toMatchObject({
      sha256: shaOf(h.source),
      totalSize: 1000,
      bytesSent: 1000,
      bytesWritten: 1000,
      end: { verified: true, bytes: 1000, version: '2.10.0' },
    })
    expect(h.abortCalls).toEqual([])
    expect(h.phases).toEqual(['transfer', 'verify', 'done'])
  })

  it('单包长度取 min(chunkMax, windowBytes)，不会让首包超过窗口', async () => {
    const h = makeHarness({ totalSize: 450, chunkMax: 300, windowBytes: 200 })
    await runOtaUpload(h.upload)
    expect(h.sentPackets.map((p) => p.length)).toEqual([200, 200, 50])
    expect(h.sentPackets.map((p) => p.offset)).toEqual([0, 200, 400])
  })

  it('进度按设备 bytes_written 计算（percent/speedBps/elapsedMs），最后为 100%', async () => {
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      sendClockMs: 1000,
    })
    const result = await runOtaUpload(h.upload)
    expect(result.elapsedMs).toBe(2000)
    expect(result.bytesWritten).toBe(400)
    expect(h.progress.length).toBeGreaterThanOrEqual(3)
    // 百分比单调不减，最终 100
    for (let i = 1; i < h.progress.length; i += 1) {
      expect(h.progress[i].percent).toBeGreaterThanOrEqual(h.progress[i - 1].percent)
    }
    expect(h.progress[h.progress.length - 1]).toMatchObject({
      bytesSent: 400,
      bytesReceived: 400,
      bytesWritten: 400,
      totalBytes: 400,
      percent: 100,
      elapsedMs: 2000,
      speedBps: 200,
    })
    expect(h.progress.some((p) => p.percent > 0 && p.percent < 100)).toBe(true)
  })

  it('窗口有界：发送前差值超过 window 时先查状态，不发送超窗数据', async () => {
    // 设备接收滞后：先只确认一半，窗口持续满时等待并再次轮询，直到设备推进。
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onSend: (offset, length, sim) => {
        if (offset === 0) sim.received += length
        // 第 2 包发送后设备暂不入队（模拟 Flash/队列滞后）
      },
      onStatus: (sim) => ({
        state: OTA_STATE.RECEIVING,
        bytesReceived: sim.received,
        bytesWritten: sim.written,
        totalSize: sim.totalSize,
        lastError: 0,
      }),
    })
    let calls = 0
    const originalStatus = h.upload.status
    h.upload.status = async () => {
      calls += 1
      // 让设备在第二次状态查询时才确认第 2 包，验证窗口等待/轮询。
      if (calls === 3) {
        h.sim.received = 400
        h.sim.written = 400
      }
      return originalStatus()
    }
    const result = await runOtaUpload(h.upload)
    expect(result.bytesSent).toBe(400)
    expect(calls).toBeGreaterThanOrEqual(3)
    expect(h.sentPackets).toEqual([
      { offset: 0, length: 200 },
      { offset: 200, length: 200 },
    ])
  })

  it('设备返回 state=4 失败：抛 device-error 并带 last_error，调用 OTA_ABORT、不调 OTA_END', async () => {
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onStatus: () => ({
        state: OTA_STATE.ERROR,
        bytesReceived: 200,
        bytesWritten: 0,
        totalSize: 400,
        lastError: 7,
      }),
    })
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
      code: 'device-error',
      message: expect.stringContaining('last_error=7'),
    })
    expect(h.abortCalls).toEqual(['abort'])
    expect(h.sim.endCalls).toEqual([])
    expect(h.phases).toEqual(['transfer', 'error'])
  })

  it('设备返回 state=5（已终止）与 state=0（空闲）都判定失败', async () => {
    for (const [state, pattern] of [
      [OTA_STATE.ABORTED, /last_error=/],
      [OTA_STATE.IDLE, /未处于固件接收状态/],
    ] as const) {
      const h = makeHarness({
        totalSize: 400,
        chunkMax: 200,
        windowBytes: 200,
        onStatus: () => ({
          state,
          bytesReceived: 200,
          bytesWritten: 0,
          totalSize: 400,
          lastError: 0,
        }),
      })
      await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
        code: 'device-error',
        message: expect.stringMatching(pattern),
      })
      expect(h.abortCalls).toEqual(['abort'])
    }
  })

  it('BULK 写入失败：原错误抛出并调用 OTA_ABORT', async () => {
    const writeError = new BleError('write-failed', 'GATT 写入失败：测试注入')
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      sendError: (call) => (call === 2 ? writeError : undefined),
    })
    await expect(runOtaUpload(h.upload)).rejects.toBe(writeError)
    expect(h.abortCalls).toEqual(['abort'])
    expect(h.sim.endCalls).toEqual([])
  })

  it('设备长时间不推进 bytes_received：按 maxStallMs 超时并调用 OTA_ABORT', async () => {
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onSend: () => {
        // 设备不接收任何数据（模拟卡死）
      },
      onStatus: () => ({
        state: OTA_STATE.RECEIVING,
        bytesReceived: 0,
        bytesWritten: 0,
        totalSize: 400,
        lastError: 0,
      }),
    })
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
      code: 'timeout',
      detail: 'ota-stall',
    })
    expect(h.abortCalls).toEqual(['abort'])
    expect(h.sleeps.length).toBeGreaterThan(0)
    expect(h.sentPackets).toEqual([{ offset: 0, length: 200 }])
  })

  it('OTA_END verified=0 / bytes 不一致：失败并调用 OTA_ABORT', async () => {
    const unverified = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onEnd: () => ({ verified: false, bytes: 400, version: '2.10.0' }),
    })
    await expect(runOtaUpload(unverified.upload)).rejects.toMatchObject({
      code: 'device-error',
      detail: 'ota-verify-failed',
    })
    expect(unverified.abortCalls).toEqual(['abort'])
    expect(unverified.phases).toEqual(['transfer', 'verify', 'error'])

    const wrongBytes = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onEnd: () => ({ verified: true, bytes: 399, version: '2.10.0' }),
    })
    await expect(runOtaUpload(wrongBytes.upload)).rejects.toMatchObject({
      code: 'protocol-error',
    })
    expect(wrongBytes.abortCalls).toEqual(['abort'])
  })

  it('OTA_END verified=0 失败响应：追加一次 OTA_STATUS 读取按 last_error 映射文案', async () => {
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onEnd: () => ({ verified: false, bytes: 400, version: '2.10.0' }),
      onStatus: (sim) => ({
        state: sim.endCalls.length > 0 ? OTA_STATE.ERROR : OTA_STATE.RECEIVING,
        bytesReceived: sim.received,
        bytesWritten: sim.written,
        totalSize: sim.totalSize,
        lastError: sim.endCalls.length > 0 ? 13 : 0,
      }),
    })
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
      code: 'device-error',
      detail: 'ota-verify-failed',
      message: expect.stringContaining('固件身份块损坏'),
    })
    expect(h.abortCalls).toEqual(['abort'])
    expect(h.sim.endCalls).toEqual([shaOf(h.source)])
  })

  it('OTA_END 返回错误短码：追加 OTA_STATUS 读取 last_error 映射新文案', async () => {
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onEnd: () => {
        throw new BleError('device-error', 'image_invalid')
      },
      onStatus: (sim) => ({
        state: sim.endCalls.length > 0 ? OTA_STATE.ERROR : OTA_STATE.RECEIVING,
        bytesReceived: sim.received,
        bytesWritten: sim.written,
        totalSize: sim.totalSize,
        lastError: sim.endCalls.length > 0 ? 16 : 0,
      }),
    })
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
      code: 'device-error',
      message: expect.stringContaining('镜像与设备硬件'),
    })
    expect(h.abortCalls).toEqual(['abort'])
  })

  it('OTA_END 失败后 OTA_STATUS 查询失败：退回通用错误（verified=0 / 原错误）', async () => {
    const unverified = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onEnd: () => ({ verified: false, bytes: 400, version: '2.10.0' }),
      onStatus: (sim) => {
        if (sim.endCalls.length > 0) throw new Error('status io error')
        return {
          state: OTA_STATE.RECEIVING,
          bytesReceived: sim.received,
          bytesWritten: sim.written,
          totalSize: sim.totalSize,
          lastError: 0,
        }
      },
    })
    await expect(runOtaUpload(unverified.upload)).rejects.toMatchObject({
      code: 'device-error',
      detail: 'ota-verify-failed',
      message: expect.stringContaining('verified=0'),
    })
    expect(unverified.abortCalls).toEqual(['abort'])

    const rejected = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onEnd: () => {
        throw new BleError('disconnected', '蓝牙连接已断开')
      },
      onStatus: (sim) => {
        if (sim.endCalls.length > 0) throw new Error('status io error')
        return {
          state: OTA_STATE.RECEIVING,
          bytesReceived: sim.received,
          bytesWritten: sim.written,
          totalSize: sim.totalSize,
          lastError: 0,
        }
      },
    })
    await expect(runOtaUpload(rejected.upload)).rejects.toMatchObject({
      code: 'disconnected',
      message: '蓝牙连接已断开',
    })
  })

  it('OTA_STATUS total_size 不一致或越界：protocol-error 并终止', async () => {
    const mismatch = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onStatus: () => ({
        state: OTA_STATE.RECEIVING,
        bytesReceived: 200,
        bytesWritten: 0,
        totalSize: 399,
        lastError: 0,
      }),
    })
    await expect(runOtaUpload(mismatch.upload)).rejects.toMatchObject({ code: 'protocol-error' })
    expect(mismatch.abortCalls).toEqual(['abort'])

    const overflow = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onStatus: () => ({
        state: OTA_STATE.RECEIVING,
        bytesReceived: 401,
        bytesWritten: 0,
        totalSize: 400,
        lastError: 0,
      }),
    })
    await expect(runOtaUpload(overflow.upload)).rejects.toMatchObject({ code: 'protocol-error' })
  })

  it('取消：发送中 signal.abort 立即停止、抛 cancelled 并调用 OTA_ABORT，不再发送后续包', async () => {
    const controller = new AbortController()
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      onSend: (_offset, length, sim) => {
        sim.received += length
        controller.abort()
      },
    })
    h.upload.callbacks = { ...h.upload.callbacks, signal: controller.signal }
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
      code: 'cancelled',
      message: expect.stringContaining('取消'),
    })
    expect(h.sentPackets).toHaveLength(1)
    expect(h.abortCalls).toEqual(['abort'])
    expect(h.sim.endCalls).toEqual([])
    expect(h.phases).toEqual(['transfer', 'aborted'])
  })

  it('开始前已取消：不发送任何包、不调 OTA_END，调用 OTA_ABORT', async () => {
    const controller = new AbortController()
    controller.abort()
    const h = makeHarness({ totalSize: 400, chunkMax: 200, windowBytes: 200 })
    h.upload.callbacks = { ...h.upload.callbacks, signal: controller.signal }
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({ code: 'cancelled' })
    expect(h.sentPackets).toEqual([])
    expect(h.sim.endCalls).toEqual([])
    expect(h.abortCalls).toEqual(['abort'])
  })

  it('进度/阶段回调抛异常不影响升级完成；OTA_ABORT 自身失败不覆盖原错误', async () => {
    const h = makeHarness({
      totalSize: 400,
      chunkMax: 200,
      windowBytes: 200,
      sendError: (call) => (call === 2 ? new BleError('write-failed', '注入写入失败') : undefined),
    })
    h.upload.abort = async () => {
      throw new Error('abort failed')
    }
    await expect(runOtaUpload(h.upload)).rejects.toMatchObject({
      code: 'write-failed',
      message: '注入写入失败',
    })

    const ok = makeHarness({ totalSize: 200, chunkMax: 200, windowBytes: 200 })
    ok.upload.callbacks = {
      onPhase: () => {
        throw new Error('phase boom')
      },
      onProgress: () => {
        throw new Error('progress boom')
      },
    }
    await expect(runOtaUpload(ok.upload)).resolves.toMatchObject({ bytesWritten: 200 })
  })

  it('非法参数（sha256/chunkMax/windowBytes/readData 长度）抛出并在已开始时终止', async () => {
    const badSha = makeHarness({ totalSize: 200, chunkMax: 200, windowBytes: 200 })
    badSha.upload.sha256 = 'bad'
    await expect(runOtaUpload(badSha.upload)).rejects.toMatchObject({ code: 'invalid-argument' })
    expect(badSha.abortCalls).toEqual(['abort'])

    const zeroWindow = makeHarness({ totalSize: 200, chunkMax: 200, windowBytes: 0 })
    await expect(runOtaUpload(zeroWindow.upload)).rejects.toMatchObject({ code: 'protocol-error' })
    expect(zeroWindow.abortCalls).toEqual(['abort'])

    const shortRead = makeHarness({ totalSize: 200, chunkMax: 200, windowBytes: 200 })
    shortRead.upload.readData = async () => new Uint8Array(1)
    await expect(runOtaUpload(shortRead.upload)).rejects.toMatchObject({ code: 'invalid-argument' })
    expect(shortRead.abortCalls).toEqual(['abort'])
  })

  it('onProgress 每次携带完整字段且 bytesSent/bytesReceived/bytesWritten 不回退', async () => {
    const h = makeHarness({ totalSize: 1000, chunkMax: 300, windowBytes: 400 })
    await runOtaUpload(h.upload)
    let prev = { sent: -1, received: -1, written: -1 }
    let prevElapsed = -1
    for (const p of h.progress) {
      expect(Object.keys(p).sort()).toEqual([
        'bytesReceived',
        'bytesSent',
        'bytesWritten',
        'elapsedMs',
        'percent',
        'speedBps',
        'totalBytes',
      ])
      expect(p.bytesSent).toBeGreaterThanOrEqual(prev.sent)
      expect(p.bytesReceived).toBeGreaterThanOrEqual(prev.received)
      expect(p.bytesWritten).toBeGreaterThanOrEqual(prev.written)
      expect(p.elapsedMs).toBeGreaterThanOrEqual(prevElapsed)
      expect(p.totalBytes).toBe(1000)
      expect(p.percent).toBeGreaterThanOrEqual(0)
      expect(p.percent).toBeLessThanOrEqual(100)
      prev = { sent: p.bytesSent, received: p.bytesReceived, written: p.bytesWritten }
      prevElapsed = p.elapsedMs
    }
    expect(h.progress[h.progress.length - 1].percent).toBe(100)
    expect(vi.isMockFunction(h.upload.status)).toBe(false)
  })
})
