import { describe, expect, it } from 'vitest'
import { FragmentAssembler, encodeFragments, parseFragmentHeader } from '../fragment'
import { BLE_FRAGMENT } from '../types'
import { BleError } from '../errors'

function frameOf(length: number, opcode = 0x10): Uint8Array {
  const frame = new Uint8Array(length)
  frame[0] = opcode
  for (let i = 1; i < length; i += 1) frame[i] = i & 0xff
  return frame
}

function setHeaderUint16(packet: Uint8Array, offset: number, value: number): void {
  new DataView(packet.buffer, packet.byteOffset, packet.byteLength).setUint16(offset, value, true)
}

describe('BLE 分片头（8 字节小端）', () => {
  it('单条短帧只有一个分片，带 FIRST | LAST', () => {
    const frame = frameOf(3, 0x30)
    const fragments = encodeFragments(frame, 0x30, 20)
    expect(fragments).toHaveLength(1)
    const { header, packet } = fragments[0]
    expect(packet).toHaveLength(BLE_FRAGMENT.headerSize + 3)
    expect(header).toEqual({
      version: 1,
      opcode: 0x30,
      flags: BLE_FRAGMENT.flagFirst | BLE_FRAGMENT.flagLast,
      seq: 0,
      offset: 0,
      totalLength: 3,
    })
    // 头后即整帧（首字节 opcode）
    expect([...packet.subarray(BLE_FRAGMENT.headerSize)]).toEqual([...frame])
  })

  it('多分片：offset 递增、首尾标志正确、offset/total 小端', () => {
    const frame = frameOf(30, 0x20)
    const fragments = encodeFragments(frame, 0x20, 12)
    expect(fragments.map((f) => f.header.offset)).toEqual([0, 12, 24])
    expect(fragments.map((f) => f.header.seq)).toEqual([0, 1, 2])
    expect(fragments[0].header.flags).toBe(BLE_FRAGMENT.flagFirst)
    expect(fragments[1].header.flags).toBe(0)
    expect(fragments[2].header.flags).toBe(BLE_FRAGMENT.flagLast)
    // offset=12 的 u16 小端应为 0x0c 0x00，total=30 应为 0x1e 0x00
    const header = parseFragmentHeader(fragments[1].packet)
    expect(header.offset).toBe(12)
    expect(header.totalLength).toBe(30)
    expect([...fragments[1].packet.subarray(4, 8)]).toEqual([0x0c, 0x00, 0x1e, 0x00])
  })

  it('拒绝空帧 / 超限 / opcode 不一致 / 非法分片长度', () => {
    expect(() => encodeFragments(new Uint8Array(0), 0x10, 20)).toThrow(BleError)
    expect(() => encodeFragments(frameOf(BLE_FRAGMENT.maxMessageBytes + 1), 0x10, 20)).toThrow(
      /重组上限/,
    )
    expect(() => encodeFragments(frameOf(4, 0x10), 0x11, 20)).toThrow(/不一致/)
    expect(() => encodeFragments(frameOf(4, 0x10), 0x10, 0)).toThrow(BleError)
  })

  it('分片头长度不足时抛 fragment-error', () => {
    expect(() => parseFragmentHeader(Uint8Array.of(1, 2, 3))).toThrow(/分片长度不足/)
  })
})

describe('FragmentAssembler 重组', () => {
  it('逐片重组成整帧', () => {
    const frame = frameOf(30, 0x20)
    const assembler = new FragmentAssembler()
    const fragments = encodeFragments(frame, 0x20, 12)
    expect(assembler.push(fragments[0].packet)).toBeNull()
    expect(assembler.pending).toBe(true)
    expect(assembler.push(fragments[1].packet)).toBeNull()
    const assembled = assembler.push(fragments[2].packet)
    expect(assembled).not.toBeNull()
    expect([...assembled!]).toEqual([...frame])
    expect(assembler.pending).toBe(false)
  })

  it('序号跳变立即丢弃并复位', () => {
    const frame = frameOf(30)
    const [first, , third] = encodeFragments(frame, 0x10, 12)
    const assembler = new FragmentAssembler()
    assembler.push(first.packet)
    expect(() => assembler.push(third.packet)).toThrow(/分片序号跳变/)
    expect(assembler.pending).toBe(false)
  })

  it('偏移不连续（序号正确）同样丢弃', () => {
    const frame = frameOf(30)
    const fragments = encodeFragments(frame, 0x10, 12)
    const assembler = new FragmentAssembler()
    assembler.push(fragments[0].packet)
    const offsetGap = fragments[1].packet.slice()
    // 偏移跳过 12 直接写 6：长度未越界，专门命中“偏移不连续”分支
    setHeaderUint16(offsetGap, 4, 6)
    expect(() => assembler.push(offsetGap)).toThrow(/偏移不连续/)
    expect(assembler.pending).toBe(false)
  })

  it('首片偏移非 0 / 版本不符 / 超限', () => {
    const frame = frameOf(30)
    const fragments = encodeFragments(frame, 0x10, 12)

    const firstNotZero = fragments[1].packet.slice()
    firstNotZero[2] = BLE_FRAGMENT.flagFirst | BLE_FRAGMENT.flagLast
    firstNotZero[3] = 0 // 序号对齐，专门验证首片 offset 非 0 被拒
    expect(() => new FragmentAssembler().push(firstNotZero)).toThrow(/首片必须带 FIRST/)

    const badVersion = fragments[0].packet.slice()
    badVersion[0] = 2
    expect(() => new FragmentAssembler().push(badVersion)).toThrow(/版本不支持/)

    const tooLarge = fragments[0].packet.slice()
    setHeaderUint16(tooLarge, 6, BLE_FRAGMENT.maxMessageBytes + 1)
    expect(() => new FragmentAssembler().push(tooLarge)).toThrow(/超出/)
  })

  it('同一消息的首片 opcode 与负载首字节不一致时丢弃', () => {
    const frame = frameOf(20, 0x21)
    const fragments = encodeFragments(frame, 0x21, 20)
    const packet = fragments[0].packet.slice()
    packet[1] = 0x22 // 头里 opcode 改成 0x22，但负载首字节仍是 0x21
    expect(() => new FragmentAssembler().push(packet)).toThrow(/不一致/)
  })

  it('尾片提前出现 / 数据收齐却缺 LAST 标志', () => {
    const frame = frameOf(2, 0x30)
    const [single] = encodeFragments(frame, 0x30, 20)
    const noLast = single.packet.slice()
    noLast[2] = BLE_FRAGMENT.flagFirst
    expect(() => new FragmentAssembler().push(noLast)).toThrow(/缺少 LAST/)

    const earlyLast = encodeFragments(frameOf(30), 0x10, 12)[0].packet.slice()
    earlyLast[2] = BLE_FRAGMENT.flagFirst | BLE_FRAGMENT.flagLast
    expect(() => new FragmentAssembler().push(earlyLast)).toThrow(/尾片提前出现/)
  })

  it('reset 后可重新开始（断线重试不残留半条消息）', () => {
    const frame = frameOf(30)
    const fragments = encodeFragments(frame, 0x10, 12)
    const assembler = new FragmentAssembler()
    assembler.push(fragments[0].packet)
    assembler.reset()
    expect(assembler.pending).toBe(false)
    expect(assembler.push(fragments[0].packet)).toBeNull()
    expect(assembler.push(fragments[1].packet)).toBeNull()
    expect([...assembler.push(fragments[2].packet)!]).toEqual([...frame])
  })
})
