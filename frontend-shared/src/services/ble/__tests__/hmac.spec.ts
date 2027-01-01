import { describe, expect, it } from 'vitest'
import { createHash, createHmac } from 'node:crypto'
import {
  computeAuthProofs,
  constantTimeEqual,
  fromHex,
  hmacSha256,
  randomNonce,
  sha256Hex,
  toHex,
} from '../hmac'
import { BLE_AUTH_PREFIX } from '../types'
import { BleError } from '../errors'

// 用 Node 的 crypto 作为独立参考实现：WebCrypto 与 Node 的 HMAC-SHA256 必须逐字节一致，
// 否则设备端（OpenSSL/mbedtls）与浏览器的 proof 对不上，握手永远失败。
describe('HMAC-SHA256 握手（方案 §6.2）', () => {
  const key = fromHex('00112233445566778899aabbccddeeff')
  const clientNonce = fromHex('0102030405060708090a0b0c0d0e0f10')
  const deviceNonce = fromHex('1112131415161718191a1b1c1d1e1f20')
  const nodeId = 'node-abc123'

  it('hmacSha256 与 Node createHmac 一致', async () => {
    const data = new TextEncoder().encode('payload')
    const expected = createHmac('sha256', key).update(data).digest()
    const actual = await hmacSha256(key, data)
    expect(Buffer.from(actual).equals(expected)).toBe(true)
  })

  it('双向 proof 拼接顺序相反，各取前 16 字节', async () => {
    const prefix = new TextEncoder().encode(BLE_AUTH_PREFIX + nodeId)
    const clientInput = Buffer.concat([prefix, clientNonce, deviceNonce])
    const serverInput = Buffer.concat([prefix, deviceNonce, clientNonce])
    const expectedClient = createHmac('sha256', key).update(clientInput).digest().subarray(0, 16)
    const expectedServer = createHmac('sha256', key).update(serverInput).digest().subarray(0, 16)

    const { clientProof, serverProof } = await computeAuthProofs({
      key,
      nodeId,
      clientNonce,
      deviceNonce,
    })
    expect(clientProof).toHaveLength(16)
    expect(serverProof).toHaveLength(16)
    expect(Buffer.from(clientProof).equals(expectedClient)).toBe(true)
    expect(Buffer.from(serverProof).equals(expectedServer)).toBe(true)
    // 两个方向必须不同（防止反射攻击）
    expect(Buffer.from(clientProof).equals(Buffer.from(serverProof))).toBe(false)
  })

  it('前缀按协议字面量拼 node_id（无长度分隔符）', async () => {
    const prefix = new TextEncoder().encode('EHOME-BLE-AUTH-V1' + 'n1')
    const input = Buffer.concat([prefix, clientNonce, deviceNonce])
    const expected = createHmac('sha256', key).update(input).digest().subarray(0, 16)
    const { clientProof } = await computeAuthProofs({
      key,
      nodeId: 'n1',
      clientNonce,
      deviceNonce,
    })
    expect(Buffer.from(clientProof).equals(expected)).toBe(true)
  })

  it('拒绝非法密钥长度 / 空 nonce', async () => {
    await expect(
      computeAuthProofs({ key: new Uint8Array(8), nodeId, clientNonce, deviceNonce }),
    ).rejects.toThrow(BleError)
    await expect(
      computeAuthProofs({ key, nodeId, clientNonce: new Uint8Array(0), deviceNonce }),
    ).rejects.toThrow(/nonce/)
  })

  it('sha256Hex 与 Node 摘要一致', async () => {
    const data = new TextEncoder().encode('cert-bundle')
    const expected = createHash('sha256').update(data).digest('hex')
    expect(await sha256Hex(data)).toBe(expected)
    expect(await sha256Hex(data)).toHaveLength(64)
  })
})

describe('hex / nonce / 比较工具', () => {
  it('fromHex / toHex 往返，并容忍 0x 前缀、空白、大写', () => {
    const bytes = fromHex('0x0A0b 0C0d')
    expect([...bytes]).toEqual([0x0a, 0x0b, 0x0c, 0x0d])
    expect(toHex(bytes)).toBe('0a0b0c0d')
    expect(fromHex('AB')).toEqual(Uint8Array.of(0xab))
  })

  it('fromHex 拒绝空串 / 奇数长度 / 非 hex 字符，错误消息不泄露原始输入片段', () => {
    expect(() => fromHex('')).toThrow(BleError)
    expect(() => fromHex('abc')).toThrow(/十六进制/)
    expect(() => fromHex('zz')).toThrow(/十六进制/)
    const secretFragment = 'deadbeefcafebabe1234'
    let message = ''
    try {
      fromHex(secretFragment + 'zz')
    } catch (error) {
      message = (error as Error).message
    }
    expect(message).toMatch(/十六进制/)
    expect(message).toMatch(/偶数长度/)
    expect(message).not.toContain(secretFragment)
    expect(message).not.toContain('deadbeef')
    expect(message).not.toContain('zz')
  })

  it('randomNonce 产生 16 字节且两次不同', () => {
    const a = randomNonce()
    const b = randomNonce()
    expect(a).toHaveLength(16)
    expect(b).toHaveLength(16)
    expect(toHex(a)).not.toBe(toHex(b))
  })

  it('constantTimeEqual 逐字节比较', () => {
    expect(constantTimeEqual(Uint8Array.of(1, 2), Uint8Array.of(1, 2))).toBe(true)
    expect(constantTimeEqual(Uint8Array.of(1, 2), Uint8Array.of(1, 3))).toBe(false)
    expect(constantTimeEqual(Uint8Array.of(1, 2), Uint8Array.of(1))).toBe(false)
  })
})
