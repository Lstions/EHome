/**
 * 固件身份块（EHOMEID1）解析与 BLE 预检（方案 §3.2 / §3.6 / §4.4）。
 *
 * 与后端 Go、ESP32 C、打包器 Python 共用同一份格式与 golden vectors：
 *   protocol/firmware-identity/README.md
 *   protocol/firmware-identity/vectors/cases.json
 *
 * 身份块固定 72 字节（小端）：
 *   0..7   magic 'EHOMEID1'
 *   8      format_version = 1
 *   9      flags = 0
 *   10..11 chip_id (0x0009=S3, 0x000D=C6)
 *   12..13 flash_mb
 *   14     psram 0/1
 *   15     reserved = 0
 *   16..31 profile（ASCII，NUL 补齐，^[a-z0-9][a-z0-9-]{0,14}$）
 *   32..63 version（ASCII，X.Y.Z，NUL 补齐）
 *   64..67 reserved = 0
 *   68..71 CRC-32 IEEE（前 68 字节）
 */

export const FW_IDENTITY_MAGIC = 'EHOMEID1'
export const FW_IDENTITY_MAGIC_BYTES = Uint8Array.of(0x45, 0x48, 0x4f, 0x4d, 0x45, 0x49, 0x44, 0x31)
export const FW_IDENTITY_BLOCK_SIZE = 72
export const FW_IDENTITY_FORMAT_VERSION = 1
export const FW_IDENTITY_PROFILE_WIDTH = 16
export const FW_IDENTITY_VERSION_WIDTH = 32
export const FW_IDENTITY_SCAN_OVERLAP = 71

export const FW_CHIP_BY_ID: Record<number, string> = {
  0x0009: 'esp32s3',
  0x000d: 'esp32c6',
}

/** ESP 应用镜像头/app descriptor 偏移表（与 backend/internal/firmwareid/identity.go 一致）。 */
export const FW_IMAGE_OFFSETS = {
  magic: 0x00,
  spiSize: 0x03,
  chipId: 0x0c,
  descMagic: 0x20,
  version: 0x30,
  project: 0x50,
  time: 0x70,
  date: 0x80,
  idfVer: 0x90,
  elfSha256: 0xb0,
} as const
export const FW_IMAGE_HEADER_SIZE = 0xd0
export const FW_IMAGE_MAGIC = 0xe9
export const FW_IMAGE_DESC_MAGIC = 0xabcd5432
export const FW_IMAGE_PROJECT = 'ehome_collector'
export const FW_FLASH_MB_BY_SPI_SIZE: Record<number, number> = { 3: 8, 4: 16 }

const PROFILE_RE = /^[a-z0-9][a-z0-9-]{0,14}$/
const VERSION_RE = /^[0-9]+\.[0-9]+\.[0-9]+$/

let crcTable: Uint32Array | null = null

function getCrcTable(): Uint32Array {
  if (crcTable) return crcTable
  const table = new Uint32Array(256)
  for (let i = 0; i < 256; i += 1) {
    let c = i
    for (let k = 0; k < 8; k += 1) {
      c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1
    }
    table[i] = c >>> 0
  }
  crcTable = table
  return table
}

/** CRC-32 IEEE 802.3（反射多项式 0xEDB88320，初值/异或 0xFFFFFFFF；与 zlib.crc32 一致）。 */
export function crc32Ieee(bytes: Uint8Array): number {
  const table = getCrcTable()
  let crc = 0xffffffff
  for (let i = 0; i < bytes.length; i += 1) {
    crc = table[(crc ^ bytes[i]) & 0xff] ^ (crc >>> 8)
  }
  return (crc ^ 0xffffffff) >>> 0
}

function readUint16LE(bytes: Uint8Array, offset: number): number {
  return (bytes[offset] | (bytes[offset + 1] << 8)) & 0xffff
}

function readUint32LE(bytes: Uint8Array, offset: number): number {
  return (
    (bytes[offset] |
      (bytes[offset + 1] << 8) |
      (bytes[offset + 2] << 16) |
      (bytes[offset + 3] << 24)) >>>
    0
  )
}

export interface FwIdentity {
  formatVersion: number
  flags: number
  chipId: number
  chip: string
  flashMb: number
  psram: boolean
  profile: string
  version: string
  crc32: number
}

export type FwIdentityBlockParse =
  | { ok: true; identity: FwIdentity }
  | { ok: false; reason: string }

function parseFixedCString(bytes: Uint8Array, start: number, width: number):
  | { ok: true; text: string }
  | { ok: false; reason: string } {
  let nul = -1
  for (let i = 0; i < width; i += 1) {
    if (bytes[start + i] === 0) {
      nul = i
      break
    }
  }
  if (nul < 0) return { ok: false, reason: '字符串缺少 NUL 终止' }
  for (let i = 0; i < nul; i += 1) {
    const value = bytes[start + i]
    if (value < 0x20 || value > 0x7e) return { ok: false, reason: '字符串包含非可打印 ASCII 字符' }
  }
  for (let i = nul + 1; i < width; i += 1) {
    if (bytes[start + i] !== 0) return { ok: false, reason: '字符串 NUL 之后存在非零字节' }
  }
  return { ok: true, text: String.fromCharCode(...bytes.subarray(start, start + nul)) }
}

/** 块级解析：必须恰好 72 字节；只做结构/CRC 校验，不判档位目录归属。 */
export function parseIdentityBlock(bytes: Uint8Array): FwIdentityBlockParse {
  if (!(bytes instanceof Uint8Array) || bytes.length !== FW_IDENTITY_BLOCK_SIZE) {
    return { ok: false, reason: `身份块长度非法（应为 ${FW_IDENTITY_BLOCK_SIZE} 字节，实际 ${bytes?.length ?? 0} 字节）` }
  }
  for (let i = 0; i < FW_IDENTITY_MAGIC_BYTES.length; i += 1) {
    if (bytes[i] !== FW_IDENTITY_MAGIC_BYTES[i]) return { ok: false, reason: '身份块魔数不是 EHOMEID1' }
  }
  const expectedCrc = readUint32LE(bytes, 68)
  const actualCrc = crc32Ieee(bytes.subarray(0, 68))
  if (expectedCrc !== actualCrc) {
    return { ok: false, reason: `身份块 CRC 校验失败（记录 ${expectedCrc.toString(16)}，计算 ${actualCrc.toString(16)}）` }
  }
  const formatVersion = bytes[8]
  if (formatVersion !== FW_IDENTITY_FORMAT_VERSION) {
    return { ok: false, reason: `身份块格式版本不支持（${formatVersion}）` }
  }
  if (bytes[9] !== 0) return { ok: false, reason: '身份块 flags 必须为 0' }
  const chipId = readUint16LE(bytes, 10)
  const chip = FW_CHIP_BY_ID[chipId]
  if (!chip) return { ok: false, reason: `身份块芯片 ID 不支持（0x${chipId.toString(16).padStart(4, '0')}）` }
  const flashMb = readUint16LE(bytes, 12)
  if (bytes[14] !== 0 && bytes[14] !== 1) return { ok: false, reason: '身份块 psram 字节必须为 0 或 1' }
  const psram = bytes[14] === 1
  if (bytes[15] !== 0) return { ok: false, reason: '身份块保留字节必须为 0' }
  for (let i = 64; i < 68; i += 1) {
    if (bytes[i] !== 0) return { ok: false, reason: '身份块尾部保留区必须全为 0' }
  }
  const profileParsed = parseFixedCString(bytes, 16, FW_IDENTITY_PROFILE_WIDTH)
  if (!profileParsed.ok) return { ok: false, reason: `身份块 profile ${profileParsed.reason}` }
  if (!PROFILE_RE.test(profileParsed.text)) {
    return { ok: false, reason: `身份块 profile 格式非法（${JSON.stringify(profileParsed.text)}）` }
  }
  const versionParsed = parseFixedCString(bytes, 32, FW_IDENTITY_VERSION_WIDTH)
  if (!versionParsed.ok) return { ok: false, reason: `身份块 version ${versionParsed.reason}` }
  if (versionParsed.text.length > 31 || !VERSION_RE.test(versionParsed.text)) {
    return { ok: false, reason: `身份块 version 格式非法（应为 X.Y.Z，实际 ${JSON.stringify(versionParsed.text)}）` }
  }
  return {
    ok: true,
    identity: {
      formatVersion,
      flags: 0,
      chipId,
      chip,
      flashMb,
      psram,
      profile: profileParsed.text,
      version: versionParsed.text,
      crc32: actualCrc,
    },
  }
}

export type FwIdentityScanResult =
  | { status: 'ok'; identity: FwIdentity; offset: number }
  | { status: 'no_identity' }
  | { status: 'identity_invalid'; reason: string }

function indexOfMagic(bytes: Uint8Array, from: number): number {
  const last = bytes.length - FW_IDENTITY_MAGIC_BYTES.length
  for (let i = from; i <= last; i += 1) {
    let match = true
    for (let k = 0; k < FW_IDENTITY_MAGIC_BYTES.length; k += 1) {
      if (bytes[i + k] !== FW_IDENTITY_MAGIC_BYTES[k]) {
        match = false
        break
      }
    }
    if (match) return i
  }
  return -1
}

function concatChunks(a: Uint8Array, b: Uint8Array): Uint8Array {
  if (a.length === 0) return b
  if (b.length === 0) return a
  const out = new Uint8Array(a.length + b.length)
  out.set(a, 0)
  out.set(b, a.length)
  return out
}

/**
 * 流式扫描器：按任意读取块大小喂入镜像，结果与一次性扫描一致。
 *
 * 规则（与 protocol/firmware-identity/README.md 一致）：
 *   · 每个 EHOMEID1 起始位置都是候选（跨读取块边界必须能找到）；
 *   · 魔数后不足 72 字节（截断到 EOF）或任一块非法 → identity_invalid；
 *   · 合法块多于一个 → identity_invalid；
 *   · 全镜像无魔数 → no_identity；恰好一个合法块 → ok。
 */
export class FwIdentityScanner {
  private buffer: Uint8Array = new Uint8Array(0)
  private bufferStart = 0
  private found: { identity: FwIdentity; offset: number } | null = null
  private invalidReason: string | null = null
  private finished = false

  feed(chunk: Uint8Array): FwIdentityScanResult | null {
    if (this.finished) return this.finish()
    if (this.invalidReason !== null) return { status: 'identity_invalid', reason: this.invalidReason }
    if (chunk && chunk.length > 0) this.buffer = concatChunks(this.buffer, chunk)
    return this.process(false)
  }

  finish(): FwIdentityScanResult {
    if (!this.finished) {
      this.finished = true
      if (this.invalidReason === null) this.process(true)
    }
    if (this.invalidReason !== null) return { status: 'identity_invalid', reason: this.invalidReason }
    if (this.found) return { status: 'ok', identity: this.found.identity, offset: this.found.offset }
    return { status: 'no_identity' }
  }

  private fail(reason: string): FwIdentityScanResult {
    this.invalidReason = reason
    return { status: 'identity_invalid', reason }
  }

  private process(finished: boolean): FwIdentityScanResult | null {
    while (true) {
      if (this.invalidReason !== null) return { status: 'identity_invalid', reason: this.invalidReason }
      const idx = indexOfMagic(this.buffer, 0)
      if (idx < 0) {
        // 保留末尾至多 71 字节（魔数/块跨读取块边界）；结束时可丢弃全部。
        const keep = finished ? 0 : Math.min(this.buffer.length, FW_IDENTITY_SCAN_OVERLAP)
        if (keep === 0) {
          this.bufferStart += this.buffer.length
          this.buffer = new Uint8Array(0)
        } else if (this.buffer.length > keep) {
          this.bufferStart += this.buffer.length - keep
          this.buffer = this.buffer.subarray(this.buffer.length - keep)
        }
        return null
      }
      if (this.buffer.length - idx < FW_IDENTITY_BLOCK_SIZE) {
        if (finished) return this.fail('身份块不完整（截断到镜像末尾）')
        if (idx > 0) {
          this.bufferStart += idx
          this.buffer = this.buffer.subarray(idx)
        }
        return null
      }
      const parsed = parseIdentityBlock(this.buffer.subarray(idx, idx + FW_IDENTITY_BLOCK_SIZE))
      if (!parsed.ok) return this.fail(parsed.reason)
      if (this.found) return this.fail('镜像内存在多个合法的固件身份块')
      this.found = { identity: parsed.identity, offset: this.bufferStart + idx }
      const consume = idx + FW_IDENTITY_BLOCK_SIZE
      this.bufferStart += consume
      this.buffer = this.buffer.subarray(consume)
    }
  }
}

export interface FwIdentityScanOptions {
  /** 模拟设备/流式读取的块大小；任意切块大小必须得到同一结果。 */
  chunkSize?: number
}

/** 整镜像扫描（可指定读取块大小，覆盖跨块边界）。 */
export function scanFirmwareIdentity(bytes: Uint8Array, options: FwIdentityScanOptions = {}): FwIdentityScanResult {
  const scanner = new FwIdentityScanner()
  const chunkSize = Math.floor(options.chunkSize ?? bytes.length ?? 0)
  if (!bytes || bytes.length === 0) {
    const first = scanner.feed(new Uint8Array(0))
    return first ?? scanner.finish()
  }
  if (!Number.isFinite(chunkSize) || chunkSize <= 0) {
    const fed = scanner.feed(bytes)
    return fed ?? scanner.finish()
  }
  for (let offset = 0; offset < bytes.length; offset += chunkSize) {
    const result = scanner.feed(bytes.subarray(offset, Math.min(bytes.length, offset + chunkSize)))
    if (result) return result
  }
  return scanner.finish()
}

export interface FwImageHeader {
  chipId: number
  chip: string
  flashMb: number
  version: string
  project: string
  /** app_elf_sha256（64 位小写 hex，来自 app descriptor，不是整镜像 SHA-256） */
  elfSha256: string
}

export type FwImageHeaderParse =
  | { ok: true; header: FwImageHeader }
  | { ok: false; reason: string }

function cStringAt(bytes: Uint8Array, offset: number, width: number): string {
  const slice = bytes.subarray(offset, offset + width)
  let end = slice.length
  for (let i = 0; i < slice.length; i += 1) {
    if (slice[i] === 0) {
      end = i
      break
    }
  }
  let text = ''
  for (let i = 0; i < end; i += 1) text += String.fromCharCode(slice[i])
  return text.trim()
}

function toHex(bytes: Uint8Array): string {
  let out = ''
  for (let i = 0; i < bytes.length; i += 1) out += bytes[i].toString(16).padStart(2, '0')
  return out
}

/** 解析 ESP 应用镜像头 + app descriptor（0xD0 字节；与后端/设备同偏移表）。 */
export function parseFirmwareImageHeader(bytes: Uint8Array): FwImageHeaderParse {
  if (!(bytes instanceof Uint8Array) || bytes.length < FW_IMAGE_HEADER_SIZE) {
    return { ok: false, reason: `固件镜像过短（至少需要 ${FW_IMAGE_HEADER_SIZE} 字节）` }
  }
  if (bytes[FW_IMAGE_OFFSETS.magic] !== FW_IMAGE_MAGIC) {
    return { ok: false, reason: '不是 ESP 固件镜像（magic 不是 0xE9）' }
  }
  const descMagic = readUint32LE(bytes, FW_IMAGE_OFFSETS.descMagic)
  if (descMagic !== FW_IMAGE_DESC_MAGIC) {
    return { ok: false, reason: 'app descriptor 魔数非法（镜像头被截断或不是应用镜像）' }
  }
  const project = cStringAt(bytes, FW_IMAGE_OFFSETS.project, 32)
  if (project !== FW_IMAGE_PROJECT) {
    return { ok: false, reason: `镜像 project 不是 ${FW_IMAGE_PROJECT}` }
  }
  const chipId = readUint16LE(bytes, FW_IMAGE_OFFSETS.chipId)
  const chip = FW_CHIP_BY_ID[chipId]
  if (!chip) return { ok: false, reason: `镜像芯片 ID 不受支持（0x${chipId.toString(16).padStart(4, '0')}）` }
  const spiSize = bytes[FW_IMAGE_OFFSETS.spiSize] >> 4
  const flashMb = FW_FLASH_MB_BY_SPI_SIZE[spiSize]
  if (!flashMb) return { ok: false, reason: `镜像 Flash 容量不受支持（spi_size=${spiSize}）` }
  const version = cStringAt(bytes, FW_IMAGE_OFFSETS.version, 32)
  const elfSha256 = toHex(bytes.subarray(FW_IMAGE_OFFSETS.elfSha256, FW_IMAGE_OFFSETS.elfSha256 + 32))
  return { ok: true, header: { chipId, chip, flashMb, version, project, elfSha256 } }
}

export type FwIdentityIssue = 'image_invalid' | 'no_identity' | 'identity_invalid' | 'identity_conflict'

export interface FwIdentityPrecheck {
  ok: boolean
  issue?: FwIdentityIssue
  message?: string
  profile?: string
  version?: string
  chipId?: number
  chip?: string
  flashMb?: number
  psram?: boolean
  offset?: number
  identity?: FwIdentity
  header?: FwImageHeader
}

/**
 * BLE 页面预检：镜像头/描述符 → 身份块扫描 → 块与镜像头交叉核对。
 *
 * 与设备端同顺序：镜像头非法先报 image_invalid；缺块/坏块各有明确原因；
 * 身份块的 chip_id/flash_mb/version 必须与镜像头一致（否则 identity_conflict）。
 * 档位目录归属与设备档位比较由页面结合设备 `hw_profile` 单独判断。
 */
export function precheckFirmwareIdentity(bytes: Uint8Array): FwIdentityPrecheck {
  const headerParsed = parseFirmwareImageHeader(bytes)
  if (!headerParsed.ok) {
    return { ok: false, issue: 'image_invalid', message: `固件镜像头非法：${headerParsed.reason}` }
  }
  const header = headerParsed.header
  const scan = scanFirmwareIdentity(bytes)
  if (scan.status === 'no_identity') {
    return {
      ok: false,
      issue: 'no_identity',
      message: '固件镜像缺少身份块（EHOMEID1），无法进行 BLE 本地升级',
      header,
    }
  }
  if (scan.status === 'identity_invalid') {
    return {
      ok: false,
      issue: 'identity_invalid',
      message: `固件身份块损坏：${scan.reason}`,
      header,
    }
  }
  const identity = scan.identity
  const mismatches: string[] = []
  if (identity.chipId !== header.chipId) {
    mismatches.push(`chip_id 身份块=0x${identity.chipId.toString(16)} 镜像头=0x${header.chipId.toString(16)}`)
  }
  if (identity.flashMb !== header.flashMb) {
    mismatches.push(`flash_mb 身份块=${identity.flashMb} 镜像头=${header.flashMb}`)
  }
  if (identity.version !== header.version) {
    mismatches.push(`version 身份块=${identity.version} 镜像头=${header.version}`)
  }
  if (mismatches.length > 0) {
    return {
      ok: false,
      issue: 'identity_conflict',
      message: `身份块与镜像头不一致：${mismatches.join('；')}`,
      identity,
      header,
    }
  }
  return {
    ok: true,
    profile: identity.profile,
    version: identity.version,
    chipId: identity.chipId,
    chip: identity.chip,
    flashMb: identity.flashMb,
    psram: identity.psram,
    offset: scan.offset,
    identity,
    header,
  }
}
