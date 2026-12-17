/**
 * TLV 编解码（与固件 frame_codec 逐字节兼容）。
 *
 * 固件 `esp32-collector/components/frame/frame_codec.c` 用的是 **protobuf wire format**：
 *   tag = (field_num << 3) | wire_type  —— tag 本身也是 varint；
 *   wire_type 0 = varint（值 LEB128）；
 *   wire_type 2 = length-delimited（长度 varint + 负载，字符串与 bytes 同构）。
 * BLE 管理协议直接复用这套编码（方案 §6.3「复用现有 frame_codec 的 TLV 编码风格」），
 * 因此这里不发明第二套二进制格式：字段号、varint、长度前缀与设备端完全一致。
 *
 * 能力边界：只实现本协议用到的两种 wire type（varint / length-delimited），
 * 遇到 fixed32/fixed64 按规范**跳过**（未知字段前向兼容），遇到 group/未知 wire type
 * 一律抛 protocol-error —— 静默吞掉会让“设备发了但我们读不懂”变成“设备没发”。
 */
import { BleError } from './errors'

export const WIRE_VARINT = 0
export const WIRE_FIXED64 = 1
export const WIRE_LENGTH_DELIMITED = 2
export const WIRE_START_GROUP = 3
export const WIRE_END_GROUP = 4
export const WIRE_FIXED32 = 5

const MAX_VARINT_BYTES = 10
const MAX_FIELD_NUMBER = 0x1fffffff

const textEncoder = new TextEncoder()
const textDecoder = new TextDecoder()

export interface TlvValue {
  field: number
  wireType: number
  /** wireType = VARINT 时的值 */
  varint?: number
  /** wireType = LENGTH_DELIMITED 时的负载 */
  bytes?: Uint8Array
}

/** LEB128 编码（值必须是非负安全整数，与固件 frame_encode_varint 一致）。 */
export function encodeVarint(value: number): Uint8Array {
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new BleError('invalid-argument', `varint 值非法：${value}`)
  }
  const out: number[] = []
  let rest = value
  while (rest > 0x7f) {
    out.push((rest & 0x7f) | 0x80)
    rest = Math.floor(rest / 128)
  }
  out.push(rest & 0x7f)
  return Uint8Array.from(out)
}

/** varint 编码后的字节数（分配缓冲区用）。 */
export function varintByteLength(value: number): number {
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new BleError('invalid-argument', `varint 值非法：${value}`)
  }
  let size = 1
  let rest = value
  while (rest > 0x7f) {
    rest = Math.floor(rest / 128)
    size += 1
  }
  return size
}

export function encodeTag(field: number, wireType: number): Uint8Array {
  assertFieldNumber(field)
  return encodeVarint(field * 8 + wireType)
}

function assertFieldNumber(field: number): void {
  if (!Number.isSafeInteger(field) || field <= 0 || field > MAX_FIELD_NUMBER) {
    throw new BleError('invalid-argument', `TLV 字段号非法：${field}`)
  }
}

/** 拼接若干字节块（协议层的唯一拼接入口，避免各调用方各写一套）。 */
export function concatBytes(...parts: Uint8Array[]): Uint8Array {
  let total = 0
  for (const part of parts) total += part.length
  const out = new Uint8Array(total)
  let offset = 0
  for (const part of parts) {
    out.set(part, offset)
    offset += part.length
  }
  return out
}

/** TLV 写入器：按字段号顺序追加，finish() 输出整段字节。 */
export class TlvWriter {
  private readonly chunks: Uint8Array[] = []
  private size = 0

  get byteLength(): number {
    return this.size
  }

  writeVarint(field: number, value: number): this {
    this.push(encodeTag(field, WIRE_VARINT))
    this.push(encodeVarint(value))
    return this
  }

  writeBool(field: number, value: boolean): this {
    return this.writeVarint(field, value ? 1 : 0)
  }

  writeBytes(field: number, data: Uint8Array): this {
    this.push(encodeTag(field, WIRE_LENGTH_DELIMITED))
    this.push(encodeVarint(data.length))
    this.push(data)
    return this
  }

  writeString(field: number, value: string): this {
    return this.writeBytes(field, textEncoder.encode(value))
  }

  finish(): Uint8Array {
    return concatBytes(...this.chunks)
  }

  private push(chunk: Uint8Array): void {
    this.chunks.push(chunk)
    this.size += chunk.length
  }
}

/** TLV 读取器：一次性解析为字段 → 值列表，支持重复字段（WIFI_SCAN 的 AP 子消息）。 */
export class TlvReader {
  private readonly values = new Map<number, TlvValue[]>()

  constructor(private readonly data: Uint8Array) {
    this.parse()
  }

  get byteLength(): number {
    return this.data.length
  }

  has(field: number): boolean {
    return this.values.has(field)
  }

  /** 取第一个 varint 值；缺失且未给 fallback 时抛 protocol-error。 */
  getVarint(field: number, fallback?: number): number {
    const value = this.values.get(field)?.[0]
    if (!value) {
      if (fallback !== undefined) return fallback
      throw new BleError('protocol-error', `响应缺少字段 ${field}`)
    }
    if (value.varint === undefined) {
      throw new BleError('protocol-error', `字段 ${field} 不是 varint`)
    }
    return value.varint
  }

  /** 取第一个 length-delimited 值；缺失且未给 fallback 时抛 protocol-error。 */
  getBytes(field: number, fallback?: Uint8Array): Uint8Array {
    const value = this.values.get(field)?.[0]
    if (!value) {
      if (fallback !== undefined) return fallback
      throw new BleError('protocol-error', `响应缺少字段 ${field}`)
    }
    if (value.bytes === undefined) {
      throw new BleError('protocol-error', `字段 ${field} 不是 bytes`)
    }
    return value.bytes
  }

  getString(field: number, fallback?: string): string {
    const value = this.values.get(field)?.[0]
    if (!value) {
      if (fallback !== undefined) return fallback
      throw new BleError('protocol-error', `响应缺少字段 ${field}`)
    }
    if (value.bytes === undefined) {
      throw new BleError('protocol-error', `字段 ${field} 不是字符串`)
    }
    return textDecoder.decode(value.bytes)
  }

  /** 取某字段的全部值（保持出现顺序）。 */
  getAll(field: number): TlvValue[] {
    return this.values.get(field) ?? []
  }

  /** 已解析出的字段号（按首次出现顺序）。 */
  fieldNumbers(): number[] {
    return [...this.values.keys()]
  }

  private parse(): void {
    const data = this.data
    let pos = 0
    while (pos < data.length) {
      const tag = readVarint(data, pos)
      pos = tag.next
      const field = Math.floor(tag.value / 8)
      const wireType = tag.value % 8
      if (field === 0) {
        throw new BleError('protocol-error', 'TLV 字段号为 0（非法）')
      }
      if (wireType === WIRE_VARINT) {
        const value = readVarint(data, pos)
        pos = value.next
        this.add({ field, wireType, varint: value.value })
      } else if (wireType === WIRE_LENGTH_DELIMITED) {
        const length = readVarint(data, pos)
        pos = length.next
        if (pos + length.value > data.length) {
          throw new BleError('protocol-error', `TLV 字段 ${field} 长度越界`)
        }
        const bytes = data.subarray(pos, pos + length.value)
        pos += length.value
        this.add({ field, wireType, bytes })
      } else if (wireType === WIRE_FIXED32 || wireType === WIRE_FIXED64) {
        const width = wireType === WIRE_FIXED32 ? 4 : 8
        if (pos + width > data.length) {
          throw new BleError('protocol-error', `TLV 字段 ${field} fixed 值越界`)
        }
        pos += width
      } else {
        // group（3/4）与未定义 wire type：本协议不使用，遇到即判为协议错误。
        throw new BleError('protocol-error', `不支持的 wire type ${wireType}（字段 ${field}）`)
      }
    }
  }

  private add(value: TlvValue): void {
    const list = this.values.get(value.field)
    if (list) list.push(value)
    else this.values.set(value.field, [value])
  }
}

function readVarint(data: Uint8Array, start: number): { value: number; next: number } {
  let result = 0
  let shift = 1
  let pos = start
  for (let i = 0; i < MAX_VARINT_BYTES; i += 1) {
    if (pos >= data.length) {
      throw new BleError('protocol-error', 'varint 截断')
    }
    const byte = data[pos]
    pos += 1
    result += (byte & 0x7f) * shift
    if ((byte & 0x80) === 0) {
      if (!Number.isSafeInteger(result)) {
        throw new BleError('protocol-error', 'varint 超过安全整数范围')
      }
      return { value: result, next: pos }
    }
    shift *= 128
  }
  throw new BleError('protocol-error', 'varint 超过 10 字节')
}
