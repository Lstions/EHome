import { describe, expect, it } from 'vitest'
import {
  decodeDeviceInfo,
  decodeProvisionResult,
  decodeProvKeyExchange,
  encodeProvision,
  encodeProvKeyExchange,
} from '../commands'
import { TlvReader, TlvWriter } from '../tlv'
import {
  BLE_ECDH_PUBLIC_KEY_BYTES,
  BLE_OPCODES,
  BLE_PROVISION_IV_BYTES,
  BLE_PROVISION_TAG_BYTES,
  INFO_FIELDS,
} from '../types'
import { BleError } from '../errors'

function filled(length: number, fill: (index: number) => number) {
  const out = new Uint8Array(length)
  for (let i = 0; i < length; i += 1) out[i] = fill(i)
  return out
}

function uncompressedPublicKey(seed = 0x04): Uint8Array {
  const key = new Uint8Array(BLE_ECDH_PUBLIC_KEY_BYTES)
  key[0] = 0x04
  for (let i = 1; i < key.length; i += 1) key[i] = (seed + i) & 0xff
  return key
}

function responseFrame(
  requestOpcode: number,
  requestId: number,
  build?: (writer: TlvWriter) => void,
): Uint8Array {
  const writer = new TlvWriter()
  writer.writeVarint(1, requestId)
  writer.writeVarint(2, 0)
  build?.(writer)
  const payload = writer.finish()
  const frame = new Uint8Array(payload.length + 1)
  frame[0] = (requestOpcode | 0x80) & 0xff
  frame.set(payload, 1)
  return frame
}

describe('配网协议字段与编解码（§10）', () => {
  it('opcode 与字段号：PROVISION=0x16、PROV_KEY_EXCHANGE=0x17、INFO.caps=21', () => {
    expect(BLE_OPCODES.PROVISION).toBe(0x16)
    expect(BLE_OPCODES.PROV_KEY_EXCHANGE).toBe(0x17)
    expect(INFO_FIELDS.caps).toBe(21)
  })

  it('encodeProvKeyExchange：field 2 = 65B 未压缩公钥', () => {
    const pub = uncompressedPublicKey(0x11)
    const frame = encodeProvKeyExchange(7, pub)
    expect(frame[0]).toBe(0x17)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getVarint(1)).toBe(7)
    expect([...reader.getBytes(2)]).toEqual([...pub])
  })

  it('encodeProvKeyExchange 拒绝非法公钥长度/首字节', () => {
    expect(() => encodeProvKeyExchange(1, new Uint8Array(64))).toThrow(BleError)
    const wrongPrefix = uncompressedPublicKey()
    wrongPrefix[0] = 0x03
    expect(() => encodeProvKeyExchange(1, wrongPrefix)).toThrow(/0x04/)
  })

  it('decodeProvKeyExchange：field 3 = 设备 65B 公钥；长度/前缀非法抛 protocol-error', () => {
    const pub = uncompressedPublicKey(0x33)
    const frame = responseFrame(0x17, 9, (w) => w.writeBytes(3, pub))
    const reader = new TlvReader(frame.subarray(1))
    expect([...decodeProvKeyExchange(reader)]).toEqual([...pub])

    const badLen = responseFrame(0x17, 9, (w) => w.writeBytes(3, new Uint8Array(64)))
    expect(() => decodeProvKeyExchange(new TlvReader(badLen.subarray(1)))).toThrow(/公钥非法/)
    const badPrefix = uncompressedPublicKey()
    badPrefix[0] = 0x02
    const badPrefixFrame = responseFrame(0x17, 9, (w) => w.writeBytes(3, badPrefix))
    expect(() => decodeProvKeyExchange(new TlvReader(badPrefixFrame.subarray(1)))).toThrow(BleError)
  })

  it('encodeProvision：field 2 = iv(12B)，field 3 = 密文+tag', () => {
    const iv = filled(BLE_PROVISION_IV_BYTES, (i) => 0xa0 + i)
    const ciphertext = filled(40, (i) => i)
    const frame = encodeProvision(5, iv, ciphertext)
    expect(frame[0]).toBe(0x16)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getVarint(1)).toBe(5)
    expect([...reader.getBytes(2)]).toEqual([...iv])
    expect([...reader.getBytes(3)]).toEqual([...ciphertext])
  })

  it('encodeProvision 拒绝非法 IV 与过短密文', () => {
    const iv = new Uint8Array(BLE_PROVISION_IV_BYTES)
    expect(() => encodeProvision(1, new Uint8Array(11), new Uint8Array(32))).toThrow(/IV/)
    expect(() => encodeProvision(1, iv, new Uint8Array(BLE_PROVISION_TAG_BYTES - 1))).toThrow(/GCM tag/)
  })

  it('decodeProvisionResult：field 10 applied、field 11 reboot_required', () => {
    const frame = responseFrame(0x16, 3, (w) => {
      w.writeVarint(10, 1)
      w.writeVarint(11, 1)
    })
    expect(decodeProvisionResult(new TlvReader(frame.subarray(1)))).toEqual({
      applied: true,
      rebootRequired: true,
    })
    const zero = new TlvReader(new TlvWriter().finish())
    expect(decodeProvisionResult(zero)).toEqual({ applied: false, rebootRequired: false })
  })

  it('decodeDeviceInfo：caps 可选；旧固件缺失为 undefined', () => {
    const withCaps = new TlvWriter()
    withCaps.writeString(10, 'node-1')
    withCaps.writeString(11, 'c6-n8')
    withCaps.writeString(12, '2.9.0')
    withCaps.writeVarint(21, 3)
    const decoded = decodeDeviceInfo(new TlvReader(withCaps.finish()))
    expect(decoded.caps).toBe(3)

    const withoutCaps = new TlvWriter()
    withoutCaps.writeString(10, 'node-1')
    withoutCaps.writeString(12, '2.8.0')
    expect(decodeDeviceInfo(new TlvReader(withoutCaps.finish())).caps).toBeUndefined()
  })
})
