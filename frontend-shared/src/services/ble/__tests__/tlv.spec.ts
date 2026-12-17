import { describe, expect, it } from 'vitest'
import {
  TlvReader,
  TlvWriter,
  WIRE_LENGTH_DELIMITED,
  WIRE_VARINT,
  concatBytes,
  encodeTag,
  encodeVarint,
  varintByteLength,
} from '../tlv'
import { BleError } from '../errors'

const textEncoder = new TextEncoder()

describe('TLV varint（与固件 frame_codec 的 protobuf wire format 一致）', () => {
  it('编码已知向量', () => {
    expect([...encodeVarint(0)]).toEqual([0x00])
    expect([...encodeVarint(1)]).toEqual([0x01])
    expect([...encodeVarint(127)]).toEqual([0x7f])
    expect([...encodeVarint(128)]).toEqual([0x80, 0x01])
    expect([...encodeVarint(300)]).toEqual([0xac, 0x02])
    expect([...encodeVarint(0xffffffff)]).toEqual([0xff, 0xff, 0xff, 0xff, 0x0f])
  })

  it('varintByteLength 与编码长度一致', () => {
    for (const value of [0, 1, 127, 128, 300, 16383, 16384, 0xffffffff, Number.MAX_SAFE_INTEGER]) {
      expect(varintByteLength(value)).toBe(encodeVarint(value).length)
    }
  })

  it('tag = (field << 3) | wireType（字段号从 1 开始）', () => {
    // 字段 1 varint → 0x08；字段 10 varint → 0x50；字段 3 length-delimited → 0x1a
    expect([...encodeTag(1, WIRE_VARINT)]).toEqual([0x08])
    expect([...encodeTag(10, WIRE_VARINT)]).toEqual([0x50])
    expect([...encodeTag(3, WIRE_LENGTH_DELIMITED)]).toEqual([0x1a])
  })

  it('拒绝非法输入', () => {
    expect(() => encodeVarint(-1)).toThrow(BleError)
    expect(() => encodeVarint(1.5)).toThrow(BleError)
    expect(() => encodeTag(0, WIRE_VARINT)).toThrow(BleError)
  })
})

describe('TlvWriter / TlvReader 往返', () => {
  it('varint / string / bytes / bool 全部可读回', () => {
    const writer = new TlvWriter()
    writer.writeVarint(1, 42)
    writer.writeString(2, 'hello 节点')
    writer.writeBytes(3, Uint8Array.of(0xde, 0xad, 0xbe, 0xef))
    writer.writeBool(4, true)
    writer.writeVarint(5, 0)
    const reader = new TlvReader(writer.finish())

    expect(reader.getVarint(1)).toBe(42)
    expect(reader.getString(2)).toBe('hello 节点')
    expect([...reader.getBytes(3)]).toEqual([0xde, 0xad, 0xbe, 0xef])
    expect(reader.getVarint(4)).toBe(1)
    expect(reader.getVarint(5)).toBe(0)
    expect(reader.fieldNumbers()).toEqual([1, 2, 3, 4, 5])
  })

  it('重复字段保留出现顺序（WIFI_SCAN 的 AP 子消息）', () => {
    const writer = new TlvWriter()
    writer.writeBytes(11, textEncoder.encode('ap-1'))
    writer.writeBytes(11, textEncoder.encode('ap-2'))
    const reader = new TlvReader(writer.finish())

    expect(reader.getAll(11).map((value) => new TextDecoder().decode(value.bytes))).toEqual([
      'ap-1',
      'ap-2',
    ])
  })

  it('缺失字段：有 fallback 时返回 fallback，否则抛 protocol-error', () => {
    const reader = new TlvReader(new Uint8Array(0))
    expect(reader.getVarint(9, 7)).toBe(7)
    expect(reader.getString(9, 'x')).toBe('x')
    expect(reader.getBytes(9, new Uint8Array(0))).toHaveLength(0)
    expect(() => reader.getVarint(9)).toThrow(BleError)
    expect(reader.has(9)).toBe(false)
  })

  it('类型不匹配抛 protocol-error（不是静默 0）', () => {
    const writer = new TlvWriter()
    writer.writeString(1, 'text')
    const reader = new TlvReader(writer.finish())
    expect(() => reader.getVarint(1)).toThrow(/不是 varint/)
  })

  it('未知 fixed32 / fixed64 字段按规范跳过（前向兼容）', () => {
    // 手工拼：字段 7 fixed32 + 字段 1 varint=5
    const fixed32 = concatBytes(
      encodeTag(7, 5),
      Uint8Array.of(1, 2, 3, 4),
    )
    const varint = concatBytes(encodeTag(1, WIRE_VARINT), encodeVarint(5))
    const reader = new TlvReader(concatBytes(fixed32, varint))
    expect(reader.getVarint(1)).toBe(5)
    expect(reader.has(7)).toBe(false)
  })

  it('group wire type / 字段 0 / 截断 / 越界一律抛 protocol-error', () => {
    expect(() => new TlvReader(Uint8Array.of((3 << 3) | 3))).toThrow(BleError)
    expect(() => new TlvReader(Uint8Array.of(0x00, 0x01))).toThrow(/字段号为 0/)
    expect(() => new TlvReader(Uint8Array.of(0x80))).toThrow(/varint 截断/)
    // 字段 1 声明长度 3 但只剩 1 字节
    expect(() => new TlvReader(Uint8Array.of(0x0a, 0x03, 0x41))).toThrow(/长度越界/)
    // 超过 10 字节的 varint
    expect(() => new TlvReader(Uint8Array.of(0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01))).toThrow(
      /超过 10 字节/,
    )
  })
})
