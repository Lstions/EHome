/**
 * BLE 管理协议分片层（方案 §6.2「BLE 分片」+ 协调定稿）。
 *
 * 分片头固定 8 字节、**小端**：
 *   byte 0  ver        = 1
 *   byte 1  opcode     = 命令/响应 opcode
 *   byte 2  flags      = bit0 FIRST | bit1 LAST
 *   byte 3  seq        = 分片序号（从 0 开始，按 256 回绕）
 *   u16     offset     = 本片数据在整条 TLV 帧中的字节偏移
 *   u16     total_len  = 整条 TLV 帧长度
 * 头后紧跟本片数据；整条 TLV 帧 = [opcode][TLV 字段...]（首字节与头里的 opcode 一致，
 * 重组时交叉校验 —— 头与负载不一致说明链路/设备端串帧，必须直接丢弃）。
 *
 * 重组上限 2048 字节（超过即丢弃并回 ERROR）；偏移不连续、序号跳变、版本不符、
 * 首片偏移非 0 一律丢弃并抛 fragment-error —— 静默拼错会让设备端拿到半条命令。
 */
import { BleError } from './errors'
import { BLE_FRAGMENT } from './types'

export interface BleFragmentHeader {
  version: number
  opcode: number
  flags: number
  seq: number
  offset: number
  totalLength: number
}

export interface EncodedFragment {
  /** 完整分片包（8 字节头 + 本片数据） */
  packet: Uint8Array
  header: BleFragmentHeader
}

/** 解析分片头（越界/长度不足时抛 fragment-error）。 */
export function parseFragmentHeader(packet: Uint8Array): BleFragmentHeader {
  if (packet.length < BLE_FRAGMENT.headerSize) {
    throw new BleError(
      'fragment-error',
      `分片长度不足：${packet.length} < ${BLE_FRAGMENT.headerSize}`,
    )
  }
  const view = new DataView(packet.buffer, packet.byteOffset, packet.byteLength)
  return {
    version: view.getUint8(0),
    opcode: view.getUint8(1),
    flags: view.getUint8(2),
    seq: view.getUint8(3),
    offset: view.getUint16(4, true),
    totalLength: view.getUint16(6, true),
  }
}

/**
 * 把一条完整 TLV 帧切成若干分片包。
 *
 * @param frame      完整帧（首字节 = opcode）
 * @param opcode     帧的 opcode（与 frame[0] 交叉校验）
 * @param chunkBytes 每个 GATT 写入可承载的数据字节数（= 协商后的 ATT 载荷 - 8）
 */
export function encodeFragments(frame: Uint8Array, opcode: number, chunkBytes: number): EncodedFragment[] {
  if (frame.length === 0) {
    throw new BleError('invalid-argument', '不能对空帧分片')
  }
  if (frame[0] !== opcode) {
    throw new BleError('invalid-argument', `帧首字节 0x${frame[0].toString(16)} 与 opcode 0x${opcode.toString(16)} 不一致`)
  }
  if (frame.length > BLE_FRAGMENT.maxMessageBytes) {
    throw new BleError(
      'fragment-error',
      `消息长度 ${frame.length} 超过 BLE 重组上限 ${BLE_FRAGMENT.maxMessageBytes}`,
    )
  }
  if (!Number.isSafeInteger(chunkBytes) || chunkBytes <= 0) {
    throw new BleError('invalid-argument', `分片数据长度非法：${chunkBytes}`)
  }

  const fragments: EncodedFragment[] = []
  let offset = 0
  let seq = 0
  while (offset < frame.length) {
    const length = Math.min(chunkBytes, frame.length - offset)
    const packet = new Uint8Array(BLE_FRAGMENT.headerSize + length)
    const view = new DataView(packet.buffer)
    let flags = 0
    if (offset === 0) flags |= BLE_FRAGMENT.flagFirst
    if (offset + length === frame.length) flags |= BLE_FRAGMENT.flagLast
    view.setUint8(0, BLE_FRAGMENT.version)
    view.setUint8(1, opcode)
    view.setUint8(2, flags)
    view.setUint8(3, seq & 0xff)
    view.setUint16(4, offset, true)
    view.setUint16(6, frame.length, true)
    packet.set(frame.subarray(offset, offset + length), BLE_FRAGMENT.headerSize)
    fragments.push({
      packet,
      header: {
        version: BLE_FRAGMENT.version,
        opcode,
        flags,
        seq: seq & 0xff,
        offset,
        totalLength: frame.length,
      },
    })
    offset += length
    seq += 1
  }
  return fragments
}

/**
 * 重组器：逐包 push，整条 TLV 帧收齐时返回它，否则返回 null。
 *
 * 一个连接只应有一个重组器实例（管理命令并发 ≤ 1，见方案 §6.2 资源约束）。
 */
export class FragmentAssembler {
  private buffer: Uint8Array | null = null
  private totalLength = 0
  private received = 0
  private expectedSeq = 0
  private opcode = 0

  /** 是否有未完成的消息（用于断线/重试时判断是否需要先复位）。 */
  get pending(): boolean {
    return this.buffer !== null
  }

  reset(): void {
    this.buffer = null
    this.totalLength = 0
    this.received = 0
    this.expectedSeq = 0
    this.opcode = 0
  }

  push(packet: Uint8Array): Uint8Array | null {
    const header = parseFragmentHeader(packet)
    if (header.version !== BLE_FRAGMENT.version) {
      this.reset()
      throw new BleError('fragment-error', `分片版本不支持：${header.version}`)
    }
    if (header.totalLength === 0 || header.totalLength > BLE_FRAGMENT.maxMessageBytes) {
      this.reset()
      throw new BleError(
        'fragment-error',
        `消息长度 ${header.totalLength} 超出 [1, ${BLE_FRAGMENT.maxMessageBytes}]`,
      )
    }
    const payload = packet.subarray(BLE_FRAGMENT.headerSize)
    if (header.offset + payload.length > header.totalLength) {
      this.reset()
      throw new BleError('fragment-error', '分片偏移 + 长度越过整帧长度')
    }
    if (header.seq !== this.expectedSeq) {
      this.reset()
      throw new BleError('fragment-error', `分片序号跳变：期望 ${this.expectedSeq}，收到 ${header.seq}`)
    }

    if (this.buffer === null) {
      if ((header.flags & BLE_FRAGMENT.flagFirst) === 0 || header.offset !== 0) {
        this.reset()
        throw new BleError('fragment-error', '首片必须带 FIRST 标志且 offset=0')
      }
      this.buffer = new Uint8Array(header.totalLength)
      this.totalLength = header.totalLength
      this.opcode = header.opcode
    } else if (header.offset !== this.received) {
      this.reset()
      throw new BleError(
        'fragment-error',
        `分片偏移不连续：期望 ${this.received}，收到 ${header.offset}`,
      )
    }
    if (this.buffer === null) {
      // 理论不可达（上一分支已赋值），仅用于类型收窄。
      throw new BleError('fragment-error', '重组缓冲未初始化')
    }
    if (header.opcode !== this.opcode) {
      this.reset()
      throw new BleError('fragment-error', '同一消息的分片 opcode 不一致')
    }

    this.buffer.set(payload, header.offset)
    this.received += payload.length
    this.expectedSeq = (this.expectedSeq + 1) & 0xff

    const complete = this.received >= this.totalLength
    if (!complete) {
      if ((header.flags & BLE_FRAGMENT.flagLast) !== 0) {
        this.reset()
        throw new BleError('fragment-error', '尾片提前出现（数据未收齐）')
      }
      return null
    }

    if ((header.flags & BLE_FRAGMENT.flagLast) === 0) {
      this.reset()
      throw new BleError('fragment-error', '数据已收齐但尾片缺少 LAST 标志')
    }
    const frame = this.buffer
    this.reset()
    if (frame[0] !== header.opcode) {
      throw new BleError(
        'fragment-error',
        `帧首字节 0x${frame[0].toString(16)} 与分片头 opcode 0x${header.opcode.toString(16)} 不一致`,
      )
    }
    return frame
  }
}
