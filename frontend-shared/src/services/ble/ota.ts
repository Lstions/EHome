/**
 * BLE 固件升级（OTA）协议层：命令编解码、BULK 数据包、分块/窗口流控与上传状态机。
 *
 * 协议依据：docs/计划/节点存储可靠性与蓝牙本地管理方案-2026-12-17.md §6.6。
 *   · 控制命令走 RX 特征 TLV（0x40 OTA_BEGIN / 0x41 OTA_STATUS / 0x42 OTA_END / 0x43 OTA_ABORT）；
 *   · 数据走 BULK 特征 Write Without Response：offset(uint32 little-endian) + data，
 *     data 长度 ≤ chunk_max；不经过分片/TLV；
 *   · 流控：仅当 已发送 - 设备已接收 + 本包长度 ≤ window_bytes 时逐包发送，否则先查 OTA_STATUS；
 *   · 失败/取消必须调用 OTA_ABORT；成功仅在 OTA_END verified=1 后返回。
 *
 * 本文件是纯协议/状态机代码（不直接触碰 Web Bluetooth / DOM 事件），
 * 因此可在 vitest 中逐字节、逐窗口覆盖；BleClient 只负责把钩子接到真实链路。
 */
import { BleError, isBleError } from './errors'
import { sha256Hex } from './hmac'
import { encodeRequest } from './commands'
import { TlvReader } from './tlv'
import {
  BLE_OPCODES,
  OTA_ABORT_RESPONSE_FIELDS,
  OTA_BEGIN_REQUEST_FIELDS,
  OTA_BEGIN_RESPONSE_FIELDS,
  OTA_END_REQUEST_FIELDS,
  OTA_END_RESPONSE_FIELDS,
  OTA_STATE,
  OTA_STATUS_FIELDS,
  type OtaAbortResult,
  type OtaBeginResult,
  type OtaEndResult,
  type OtaPhase,
  type OtaProgress,
  type OtaStatus,
  type OtaUploadCallbacks,
  type OtaUploadResult,
} from './types'

/** OTA_BEGIN 请求字段 3 的 sha256 必须是 64 位十六进制。 */
export const OTA_SHA256_HEX_LENGTH = 64
/** BULK 数据包的 offset 头长度（uint32 little-endian）。 */
export const OTA_BULK_OFFSET_BYTES = 4
/** BULK 探测候选下限（对应 BLE 最小 ATT 载荷 20 字节）。 */
export const OTA_BULK_MIN_PACKET_BYTES = 20
/**
 * BULK 单次可写长度探测候选（含 4 字节 offset 头），从 253（MTU 256 - 3）递减到 20
 * （MTU 23 - 3）。常见协商 MTU 的 ATT 载荷（253/247/244/240…）都在候选内，
 * 写失败（载荷超过协商 MTU）就取更小候选并缓存，避免每次上传重复探测。
 */
export const OTA_BULK_WRITE_CANDIDATES: readonly number[] = [
  253, 247, 244, 240, 224, 208, 192, 176, 160, 144, 128, 112, 96, 80, 64, 48, 40, 32, 24, 20,
]
/** 窗口流控等待设备确认时的默认轮询间隔（ms）。 */
export const OTA_STATUS_POLL_INTERVAL_MS = 100
/** 传输中设备 bytes_received 长时间不推进的默认超时（ms，与固件 15s 无数据超时对齐）。 */
export const OTA_MAX_STALL_MS = 15000

/* === 校验与纯工具 === */

/** 校验并规范化 sha256（64 位 hex，返回小写）。 */
export function normalizeSha256Hex(raw: string): string {
  if (typeof raw !== 'string' || !/^[0-9a-fA-F]{64}$/.test(raw)) {
    throw new BleError('invalid-argument', 'SHA-256 必须是 64 位十六进制字符串')
  }
  return raw.toLowerCase()
}

/** 首期固件文件校验：仅接受非空 .bin 裸镜像（不解包 .ehfw）。返回中文错误或 null。 */
export function validateFirmwareFile(file: (Blob & { name?: string }) | null | undefined): string | null {
  if (!file) return '请选择固件文件'
  if (typeof file.size !== 'number' || !Number.isSafeInteger(file.size)) return '固件文件大小非法'
  if (file.size <= 0) return '固件文件为空'
  const name = typeof file.name === 'string' ? file.name : ''
  if (name && !/\.bin$/i.test(name)) {
    return '首期仅支持 .bin 裸固件镜像（不支持 .ehfw 解包）'
  }
  return null
}

/** 计算固件 SHA-256（WebCrypto；也接受已读入的字节）。 */
export async function computeFirmwareSha256(file: Blob | Uint8Array): Promise<string> {
  const bytes =
    file instanceof Uint8Array ? file : new Uint8Array(await file.arrayBuffer())
  return sha256Hex(bytes)
}

/**
 * BLE OTA 错误码（OTA_LOCAL_ERR_* 与 BLE_OTA_ERR_* 数值对齐；方案 §3.6）。
 * 12–18 为身份/校验细分错误，3/6/7/11 沿用既有码。
 */
export const OTA_ERROR_CODE = {
  NONE: 0,
  NOT_RUNNING: 1,
  BUSY: 2,
  TOO_LARGE: 3,
  OFFSET_MISMATCH: 4,
  FLASH_ERROR: 5,
  SHA_MISMATCH: 6,
  IMAGE_INVALID: 7,
  QUEUE_FULL: 8,
  TIMEOUT: 9,
  INVALID_PARAM: 10,
  INCOMPLETE: 11,
  IDENTITY_MISSING: 12,
  IDENTITY_INVALID: 13,
  IDENTITY_CONFLICT: 14,
  PROFILE_MISMATCH: 15,
  HARDWARE_MISMATCH: 16,
  VERSION_MISMATCH: 17,
  SIZE_MISMATCH: 18,
} as const

const OTA_ERROR_LABELS: Record<number, string> = {
  [OTA_ERROR_CODE.NOT_RUNNING]: '升级会话未开始',
  [OTA_ERROR_CODE.BUSY]: '设备忙（已有升级进行中）',
  [OTA_ERROR_CODE.TOO_LARGE]: '固件超过升级分区容量',
  [OTA_ERROR_CODE.OFFSET_MISMATCH]: '固件数据偏移不一致',
  [OTA_ERROR_CODE.FLASH_ERROR]: 'Flash 写入/擦除失败',
  [OTA_ERROR_CODE.SHA_MISMATCH]: '固件 SHA-256 校验不一致',
  [OTA_ERROR_CODE.IMAGE_INVALID]: '镜像格式或校验和非法',
  [OTA_ERROR_CODE.QUEUE_FULL]: '设备接收队列已满',
  [OTA_ERROR_CODE.TIMEOUT]: '设备接收超时',
  [OTA_ERROR_CODE.INVALID_PARAM]: '升级参数非法',
  [OTA_ERROR_CODE.INCOMPLETE]: '固件尚未传完',
  [OTA_ERROR_CODE.IDENTITY_MISSING]: '固件缺少身份块',
  [OTA_ERROR_CODE.IDENTITY_INVALID]: '固件身份块损坏',
  [OTA_ERROR_CODE.IDENTITY_CONFLICT]: '身份块与镜像头/清单不一致',
  [OTA_ERROR_CODE.PROFILE_MISMATCH]: '固件档位与设备档位不一致',
  [OTA_ERROR_CODE.HARDWARE_MISMATCH]: '镜像与设备硬件（芯片/Flash/PSRAM）不一致',
  [OTA_ERROR_CODE.VERSION_MISMATCH]: '固件版本不一致',
  [OTA_ERROR_CODE.SIZE_MISMATCH]: '固件大小与镜像/声明不符',
}

/** OTA_STATUS 的 last_error 展示文案（0=无错误；未定义短码显示原始码）。 */
export function otaErrorLabel(code: number): string {
  if (!code) return '无错误'
  return OTA_ERROR_LABELS[code] ?? `设备错误码 ${code}`
}

/** 是否 OTA 命令 opcode（0x40~0x43）。 */
export function isOtaOpcode(opcode: number): boolean {
  return (
    opcode === BLE_OPCODES.OTA_BEGIN ||
    opcode === BLE_OPCODES.OTA_STATUS ||
    opcode === BLE_OPCODES.OTA_END ||
    opcode === BLE_OPCODES.OTA_ABORT
  )
}

/* === 命令编解码 === */

/** 编码 OTA_BEGIN（0x40）：字段 2 total_size、3 sha256(hex64)、4 version(可选)、5 confirm=1。 */
export function encodeOtaBegin(
  requestId: number,
  totalSize: number,
  sha256Hex: string,
  version?: string,
): Uint8Array {
  if (!Number.isSafeInteger(totalSize) || totalSize <= 0) {
    throw new BleError('invalid-argument', `固件大小非法：${totalSize}`)
  }
  const sha256 = normalizeSha256Hex(sha256Hex)
  return encodeRequest(BLE_OPCODES.OTA_BEGIN, requestId, (writer) => {
    writer.writeVarint(OTA_BEGIN_REQUEST_FIELDS.totalSize, totalSize)
    writer.writeString(OTA_BEGIN_REQUEST_FIELDS.sha256, sha256)
    if (version !== undefined && version.length > 0) {
      writer.writeString(OTA_BEGIN_REQUEST_FIELDS.version, version)
    }
    writer.writeVarint(OTA_BEGIN_REQUEST_FIELDS.confirm, 1)
  })
}

/** 编码 OTA_STATUS（0x41）：仅公共字段 request_id。 */
export function encodeOtaStatus(requestId: number): Uint8Array {
  return encodeRequest(BLE_OPCODES.OTA_STATUS, requestId)
}

/** 编码 OTA_END（0x42）：字段 2 sha256(可选；若提供必须与 BEGIN 一致)。 */
export function encodeOtaEnd(requestId: number, sha256Hex?: string): Uint8Array {
  return encodeRequest(BLE_OPCODES.OTA_END, requestId, (writer) => {
    if (sha256Hex !== undefined) {
      writer.writeString(OTA_END_REQUEST_FIELDS.sha256, normalizeSha256Hex(sha256Hex))
    }
  })
}

/** 编码 OTA_ABORT（0x43）：仅公共字段 request_id。 */
export function encodeOtaAbort(requestId: number): Uint8Array {
  return encodeRequest(BLE_OPCODES.OTA_ABORT, requestId)
}

/* === 响应解码 === */

export function decodeOtaBegin(reader: TlvReader): OtaBeginResult {
  const chunkMax = reader.getVarint(OTA_BEGIN_RESPONSE_FIELDS.chunkMax, 0)
  const windowBytes = reader.getVarint(OTA_BEGIN_RESPONSE_FIELDS.windowBytes, 0)
  const maxImageSize = reader.getVarint(OTA_BEGIN_RESPONSE_FIELDS.maxImageSize, 0)
  const partitionSize = reader.getVarint(OTA_BEGIN_RESPONSE_FIELDS.partitionSize, 0)
  if (!Number.isSafeInteger(chunkMax) || chunkMax <= 0) {
    throw new BleError('protocol-error', `OTA_BEGIN 响应的 chunk_max 非法：${chunkMax}`)
  }
  if (!Number.isSafeInteger(windowBytes) || windowBytes <= 0) {
    throw new BleError('protocol-error', `OTA_BEGIN 响应的 window_bytes 非法：${windowBytes}`)
  }
  return { chunkMax, windowBytes, maxImageSize, partitionSize }
}

export function decodeOtaStatus(reader: TlvReader): OtaStatus {
  return {
    state: reader.getVarint(OTA_STATUS_FIELDS.state, 0),
    bytesReceived: reader.getVarint(OTA_STATUS_FIELDS.bytesReceived, 0),
    bytesWritten: reader.getVarint(OTA_STATUS_FIELDS.bytesWritten, 0),
    totalSize: reader.getVarint(OTA_STATUS_FIELDS.totalSize, 0),
    lastError: reader.getVarint(OTA_STATUS_FIELDS.lastError, 0),
  }
}

export function decodeOtaEnd(reader: TlvReader): OtaEndResult {
  return {
    verified: reader.getVarint(OTA_END_RESPONSE_FIELDS.verified, 0) !== 0,
    bytes: reader.getVarint(OTA_END_RESPONSE_FIELDS.bytes, 0),
    version: reader.getString(OTA_END_RESPONSE_FIELDS.version, ''),
  }
}

export function decodeOtaAbort(reader: TlvReader): OtaAbortResult {
  return { aborted: reader.getVarint(OTA_ABORT_RESPONSE_FIELDS.aborted, 0) !== 0 }
}

/* === BULK 数据包 === */

/** 编码 BULK 数据包：offset(uint32 LE) + data。 */
export function encodeBulkPacket(offset: number, data: Uint8Array): Uint8Array {
  if (!Number.isSafeInteger(offset) || offset < 0 || offset > 0xffffffff) {
    throw new BleError('invalid-argument', `BULK 偏移非法：${offset}`)
  }
  if (!(data instanceof Uint8Array) || data.length === 0) {
    throw new BleError('invalid-argument', 'BULK 数据不能为空')
  }
  const packet = new Uint8Array(OTA_BULK_OFFSET_BYTES + data.length)
  new DataView(packet.buffer).setUint32(0, offset, true)
  packet.set(data, OTA_BULK_OFFSET_BYTES)
  return packet
}

/** 解码 BULK 数据包（测试/诊断用）：返回 offset 与 data 视图。 */
export function decodeBulkPacket(packet: Uint8Array): { offset: number; data: Uint8Array } {
  if (!(packet instanceof Uint8Array) || packet.length < OTA_BULK_OFFSET_BYTES + 1) {
    throw new BleError('protocol-error', `BULK 数据包过短：${packet?.length ?? 0} 字节`)
  }
  const offset = new DataView(packet.buffer, packet.byteOffset, packet.byteLength).getUint32(0, true)
  return { offset, data: packet.subarray(OTA_BULK_OFFSET_BYTES) }
}

/* === 分块 === */

export interface OtaChunk {
  offset: number
  length: number
}

/** 按 chunkMax 规划分块（startOffset 仅用于诊断/重试；首期不实现断点续传）。 */
export function planOtaChunks(totalSize: number, chunkMax: number, startOffset = 0): OtaChunk[] {
  if (!Number.isSafeInteger(totalSize) || totalSize <= 0) {
    throw new BleError('invalid-argument', `固件大小非法：${totalSize}`)
  }
  if (!Number.isSafeInteger(chunkMax) || chunkMax <= 0) {
    throw new BleError('invalid-argument', `OTA 分块长度非法：${chunkMax}`)
  }
  if (!Number.isSafeInteger(startOffset) || startOffset < 0 || startOffset > totalSize) {
    throw new BleError('invalid-argument', `OTA 起始偏移非法：${startOffset}`)
  }
  const chunks: OtaChunk[] = []
  for (let offset = startOffset; offset < totalSize; offset += chunkMax) {
    chunks.push({ offset, length: Math.min(chunkMax, totalSize - offset) })
  }
  return chunks
}

/** 按 chunkMax 逐块读取 Blob/File 并产出 BULK 数据包（offset LE + data）。 */
export async function* iterOtaPackets(
  file: Blob,
  chunkMax: number,
  startOffset = 0,
): AsyncGenerator<Uint8Array> {
  if (!Number.isSafeInteger(chunkMax) || chunkMax <= 0) {
    throw new BleError('invalid-argument', `OTA 分块长度非法：${chunkMax}`)
  }
  if (!Number.isSafeInteger(startOffset) || startOffset < 0 || startOffset > file.size) {
    throw new BleError('invalid-argument', `OTA 起始偏移非法：${startOffset}`)
  }
  if (file.size <= 0) return
  for (const chunk of planOtaChunks(file.size, chunkMax, startOffset)) {
    const buffer = await file.slice(chunk.offset, chunk.offset + chunk.length).arrayBuffer()
    const data = new Uint8Array(buffer)
    if (data.length !== chunk.length) {
      throw new BleError(
        'invalid-argument',
        `读取固件文件失败：偏移 ${chunk.offset} 期望 ${chunk.length} 字节，实际 ${data.length} 字节`,
      )
    }
    yield encodeBulkPacket(chunk.offset, data)
  }
}

/* === 上传状态机（窗口流控 + OTA_STATUS + OTA_END/OTA_ABORT） === */

export interface OtaUploadOptions {
  totalSize: number
  sha256: string
  /** 设备 OTA_BEGIN 返回的 chunk_max（数据字节数，不含 4 字节 offset 头）与探测上限取小 */
  chunkMax: number
  /** 设备 OTA_BEGIN 返回的 window_bytes */
  windowBytes: number
  /** 读取固件分片（offset, length） */
  readData: (offset: number, length: number) => Promise<Uint8Array>
  /** 发送一个 BULK 数据包（已串行化、逐包 await） */
  sendPacket: (packet: Uint8Array) => Promise<void>
  /** 查询 OTA_STATUS */
  status: () => Promise<OtaStatus>
  /** 发送 OTA_END；参数为固件 SHA-256（与 BEGIN 一致） */
  end: (sha256: string) => Promise<OtaEndResult>
  /** 发送 OTA_ABORT（失败/取消时尽力调用；幂等） */
  abort: () => Promise<void>
  callbacks?: OtaUploadCallbacks
  sleep?: (ms: number) => Promise<void>
  now?: () => number
  statusPollIntervalMs?: number
  maxStallMs?: number
}

function defaultSleep(ms: number): Promise<void> {
  return new Promise<void>((resolve) => setTimeout(resolve, ms))
}

/** 校验设备状态是否允许继续；ERROR/ABORTED/IDLE 或计数异常直接抛错。 */
function applyOtaStatus(
  status: OtaStatus,
  totalSize: number,
  previous: { bytesReceived: number; bytesWritten: number },
): { bytesReceived: number; bytesWritten: number } {
  if (!Number.isSafeInteger(status.state) || !Number.isSafeInteger(status.bytesReceived) ||
      !Number.isSafeInteger(status.bytesWritten) || !Number.isSafeInteger(status.lastError)) {
    throw new BleError('protocol-error', 'OTA_STATUS 响应字段非法')
  }
  if (status.state === OTA_STATE.ERROR || status.state === OTA_STATE.ABORTED) {
    const detail = `state=${status.state}, last_error=${status.lastError}`
    throw new BleError(
      'device-error',
      `设备报告固件升级失败（${detail}，${otaErrorLabel(status.lastError)}）`,
      { detail },
    )
  }
  if (status.state === OTA_STATE.IDLE) {
    throw new BleError(
      'device-error',
      '设备未处于固件接收状态（可能已中止或重启）',
      { detail: 'ota-idle' },
    )
  }
  if (status.totalSize > 0 && status.totalSize !== totalSize) {
    throw new BleError(
      'protocol-error',
      `设备报告的固件大小不一致：期望 ${totalSize}，设备 ${status.totalSize}`,
    )
  }
  if (status.bytesReceived > totalSize) {
    throw new BleError(
      'protocol-error',
      `设备报告的已接收字节数越界：${status.bytesReceived} > ${totalSize}`,
    )
  }
  if (status.bytesWritten > totalSize) {
    throw new BleError(
      'protocol-error',
      `设备报告的已写入字节数越界：${status.bytesWritten} > ${totalSize}`,
    )
  }
  const bytesReceived = Math.max(previous.bytesReceived, status.bytesReceived)
  const bytesWritten = Math.max(previous.bytesWritten, status.bytesWritten)
  return { bytesReceived, bytesWritten }
}

/**
 * 执行一次完整的 BLE OTA 数据上传与收尾（OTA_BEGIN 已成功后调用）。
 *
 * 窗口流控：发送前要求 `bytesSent - bytesReceived + dataLen <= windowBytes`；
 * 放不下时发 OTA_STATUS 获取最新 bytes_received/bytes_written，若设备未推进则按
 * statusPollIntervalMs 等待，超过 maxStallMs 判超时。每个 BULK 包逐包 await。
 * 任何失败/取消都会尽力调用 OTA_ABORT，然后抛出原错误（取消为 BleError('cancelled')）。
 */
export async function runOtaUpload(options: OtaUploadOptions): Promise<OtaUploadResult> {
  const { callbacks } = options
  const now = options.now ?? (() => Date.now())
  const sleep = options.sleep ?? defaultSleep
  const signal = callbacks?.signal
  const startedAt = now()

  let bytesSent = 0
  let bytesReceived = 0
  let bytesWritten = 0
  let lastReceivedAt = startedAt

  const safeCall = (fn: (() => void) | undefined): void => {
    if (!fn) return
    try {
      fn()
    } catch {
      // 页面回调异常不能中断协议流程。
    }
  }
  const emitPhase = (phase: OtaPhase): void => safeCall(callbacks?.onPhase ? () => callbacks.onPhase?.(phase) : undefined)
  const emitProgress = (): OtaProgress => {
    const elapsedMs = Math.max(0, now() - startedAt)
    const percent =
      options.totalSize > 0
        ? Math.min(100, Math.floor((bytesWritten / options.totalSize) * 100))
        : 0
    const speedBps = elapsedMs > 0 ? Math.round((bytesWritten * 1000) / elapsedMs) : 0
    const progress: OtaProgress = {
      bytesSent,
      bytesReceived,
      bytesWritten,
      totalBytes: options.totalSize,
      percent,
      speedBps,
      elapsedMs,
    }
    safeCall(callbacks?.onProgress ? () => callbacks.onProgress?.(progress) : undefined)
    return progress
  }
  const checkCancelled = (): void => {
    if (signal?.aborted) {
      throw new BleError('cancelled', '固件升级已取消')
    }
  }
  const abortQuietly = async (): Promise<void> => {
    try {
      await options.abort()
    } catch {
      // 失败/取消时的终止是尽力而为：连接已断或设备已进失败态都无需覆盖原错误。
    }
  }
  /**
   * OTA_END 失败后的原因透出（方案 §3.6）：设备在 OTA_END 响应前把细分错误写入
   * OTA_STATUS.last_error；追加一次 OTA_STATUS 查询并按码映射文案，查询失败再退回通用错误。
   */
  const describeEndFailure = async (
    fallbackMessage: string,
    fallbackError?: unknown,
  ): Promise<BleError> => {
    let label = ''
    try {
      const status = await options.status()
      if (status && Number.isSafeInteger(status.lastError) && status.lastError > 0) {
        label = otaErrorLabel(status.lastError)
      }
    } catch {
      // 查询失败：退回通用错误/OTA_END 原始错误，不掩盖失败本身。
    }
    if (label) {
      return new BleError('device-error', `固件校验失败：${label}`, { detail: 'ota-verify-failed' })
    }
    if (isBleError(fallbackError)) return fallbackError
    return new BleError('device-error', fallbackMessage, { detail: 'ota-verify-failed' })
  }

  try {
    const sha256 = normalizeSha256Hex(options.sha256)
    if (!Number.isSafeInteger(options.totalSize) || options.totalSize <= 0) {
      throw new BleError('invalid-argument', `固件大小非法：${options.totalSize}`)
    }
    if (!Number.isSafeInteger(options.windowBytes) || options.windowBytes <= 0) {
      throw new BleError('protocol-error', `设备返回的 window_bytes 非法：${options.windowBytes}`)
    }
    if (!Number.isSafeInteger(options.chunkMax) || options.chunkMax <= 0) {
      throw new BleError('protocol-error', `OTA 数据分块长度非法：${options.chunkMax}`)
    }
    // 单包必须能放进窗口，否则窗口会永远放不下首包。
    const chunkMax = Math.min(options.chunkMax, options.windowBytes)
    const totalSize = options.totalSize
    const windowBytes = options.windowBytes
    const pollInterval = Math.max(0, options.statusPollIntervalMs ?? OTA_STATUS_POLL_INTERVAL_MS)
    const maxStallMs = Math.max(0, options.maxStallMs ?? OTA_MAX_STALL_MS)

    const pollStatus = async (): Promise<OtaStatus> => {
      checkCancelled()
      const status = await options.status()
      checkCancelled()
      const next = applyOtaStatus(
        status,
        totalSize,
        { bytesReceived, bytesWritten },
      )
      if (next.bytesReceived > bytesReceived) lastReceivedAt = now()
      bytesReceived = next.bytesReceived
      bytesWritten = next.bytesWritten
      emitProgress()
      return status
    }

    emitPhase('transfer')
    emitProgress()

    let offset = 0
    while (offset < totalSize) {
      checkCancelled()
      const dataLen = Math.min(chunkMax, totalSize - offset)
      // 窗口放不下本包：先向设备查询已接收/已写入进度，必要时轮询等待。
      while (bytesSent - bytesReceived + dataLen > windowBytes) {
        checkCancelled()
        await pollStatus()
        checkCancelled()
        if (bytesSent - bytesReceived + dataLen <= windowBytes) break
        if (now() - lastReceivedAt >= maxStallMs) {
          throw new BleError(
            'timeout',
            `设备长时间未确认固件数据（已发送 ${bytesSent} 字节，设备已接收 ${bytesReceived} 字节）`,
            { detail: 'ota-stall' },
          )
        }
        await sleep(pollInterval)
        checkCancelled()
      }
      checkCancelled()
      const data = await options.readData(offset, dataLen)
      if (!(data instanceof Uint8Array) || data.length !== dataLen) {
        throw new BleError(
          'invalid-argument',
          `读取固件文件失败：偏移 ${offset} 期望 ${dataLen} 字节，实际 ${data?.length ?? 0} 字节`,
        )
      }
      const packet = encodeBulkPacket(offset, data)
      await options.sendPacket(packet)
      bytesSent += dataLen
      offset += dataLen
      checkCancelled()
    }

    // 全部写完并不代表设备已收齐：BULK 无 ATT 响应，必须通过 OTA_STATUS 确认
    // bytes_received == total_size（失败/乱序也会体现在 state=4/last_error）。
    while (bytesReceived < totalSize) {
      checkCancelled()
      await pollStatus()
      checkCancelled()
      if (bytesReceived >= totalSize) break
      if (now() - lastReceivedAt >= maxStallMs) {
        throw new BleError(
          'timeout',
          `设备未收齐固件数据（已发送 ${bytesSent} 字节，设备已接收 ${bytesReceived} 字节）`,
          { detail: 'ota-stall' },
        )
      }
      await sleep(pollInterval)
      checkCancelled()
    }

    checkCancelled()
    emitPhase('verify')
    let endResult: OtaEndResult
    try {
      endResult = await options.end(sha256)
    } catch (endError) {
      const generic =
        endError instanceof Error && endError.message ? endError.message : 'OTA_END 失败'
      throw await describeEndFailure(generic, endError)
    }
    // OTA_END 已发出后不再响应取消：设备可能已校验并切换启动分区，
    // 此时误报“已取消”会与设备实际状态相反；等待 END 结果为准。
    if (!endResult.verified) {
      throw await describeEndFailure('固件校验未通过（设备返回 verified=0）')
    }
    if (endResult.bytes !== totalSize) {
      throw new BleError(
        'protocol-error',
        `设备校验的字节数不一致：期望 ${totalSize}，设备 ${endResult.bytes}`,
      )
    }
    bytesReceived = totalSize
    bytesWritten = totalSize
    const elapsedMs = Math.max(0, now() - startedAt)
    const progress: OtaProgress = {
      bytesSent,
      bytesReceived,
      bytesWritten,
      totalBytes: totalSize,
      percent: 100,
      speedBps: elapsedMs > 0 ? Math.round((bytesWritten * 1000) / elapsedMs) : 0,
      elapsedMs,
    }
    safeCall(callbacks?.onProgress ? () => callbacks.onProgress?.(progress) : undefined)
    emitPhase('done')
    return {
      sha256,
      totalSize,
      bytesSent,
      bytesWritten,
      elapsedMs,
      end: endResult,
    }
  } catch (error) {
    await abortQuietly()
    const cancelled = (isBleError(error) && error.code === 'cancelled') || Boolean(signal?.aborted)
    emitPhase(cancelled ? 'aborted' : 'error')
    throw error
  }
}
