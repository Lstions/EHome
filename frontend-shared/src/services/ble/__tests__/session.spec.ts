import { describe, expect, it } from 'vitest'
import {
  createCipheriv,
  createDecipheriv,
  createECDH,
  createHmac,
  hkdfSync,
} from 'node:crypto'
import {
  buildProvisionAad,
  decodeProvisioningPayload,
  decryptProvisionPayload,
  deriveEcdhSharedSecret,
  deriveHmacProvisionSessionKey,
  deriveProvisionSessionKey,
  encodeProvisioningPayload,
  encryptProvisionPayload,
  generateEcdhKeyPair,
  hkdfSha256,
} from '../session'
import { BLE_PROVISION_DOMAIN, BLE_PROVISION_IV_BYTES } from '../types'
import { TlvReader } from '../tlv'
import { BleError } from '../errors'


function bytes(length: number, fill: (index: number) => number): Uint8Array {
  const out = new Uint8Array(length)
  for (let i = 0; i < length; i += 1) out[i] = fill(i) & 0xff
  return out
}

function b64url(buf: Buffer): string {
  return buf.toString('base64url')
}

/** 用 node:crypto 的 P-256 ECDH 生成固定私钥与公钥（raw 65B）。 */
function nodeEcdhPair(scalar: number): { privateKey: Buffer; publicKey: Buffer } {
  const ecdh = createECDH('prime256v1')
  const privateKey = Buffer.alloc(32)
  privateKey[31] = scalar
  ecdh.setPrivateKey(privateKey)
  return { privateKey, publicKey: ecdh.getPublicKey() }
}

describe('配网会话加密（§5.4 / §10）', () => {
  it('AAD = "EHOME-BLE-PROVISION-V1" || 0x16 || request_id_le32', () => {
    const aad = buildProvisionAad(0x16, 0x01020304)
    const expected = Buffer.concat([
      Buffer.from(BLE_PROVISION_DOMAIN),
      Buffer.from([0x16]),
      Buffer.from([0x04, 0x03, 0x02, 0x01]),
    ])
    expect(Buffer.from(aad).equals(expected)).toBe(true)
    expect(() => buildProvisionAad(0x16, -1)).toThrow(BleError)
    expect(() => buildProvisionAad(0x16, 0x1_0000_0000)).toThrow(BleError)
  })

  it('ECDH：WebCrypto 结果与 node:crypto 参考实现一致（固定私钥参考向量）', async () => {
    const alice = nodeEcdhPair(1)
    const bob = nodeEcdhPair(2)
    const reference = createECDH('prime256v1')
    reference.setPrivateKey(alice.privateKey)
    const expectedShared = reference.computeSecret(bob.publicKey)

    // 用固定私钥构造 JWK 导入 WebCrypto（与浏览器 ECDH 同一原语）。
    const jwk = {
      kty: 'EC',
      crv: 'P-256',
      d: b64url(alice.privateKey),
      x: b64url(alice.publicKey.subarray(1, 33)),
      y: b64url(alice.publicKey.subarray(33, 65)),
    }
    const subtle = globalThis.crypto.subtle
    const privateKey = await subtle.importKey(
      'jwk',
      jwk,
      { name: 'ECDH', namedCurve: 'P-256' },
      false,
      ['deriveBits'],
    )
    const shared = await deriveEcdhSharedSecret(privateKey, new Uint8Array(bob.publicKey))
    expect(Buffer.from(shared).equals(expectedShared)).toBe(true)
  })

  it('generateEcdhKeyPair + 双向派生得到相同共享秘密，公钥为 65B 未压缩点', async () => {
    const a = await generateEcdhKeyPair()
    const b = await generateEcdhKeyPair()
    expect(a.publicKey).toHaveLength(65)
    expect(a.publicKey[0]).toBe(0x04)
    const sharedA = await deriveEcdhSharedSecret(a.privateKey, b.publicKey)
    const sharedB = await deriveEcdhSharedSecret(b.privateKey, a.publicKey)
    expect(sharedA).toHaveLength(32)
    expect(Buffer.from(sharedA).equals(Buffer.from(sharedB))).toBe(true)
  })

  it('HKDF-SHA256 与 node:crypto hkdfSync 一致', async () => {
    const ikm = bytes(32, (i) => i + 1)
    const salt = bytes(64, (i) => (i * 3) & 0xff)
    const info = Buffer.from(BLE_PROVISION_DOMAIN + 'node-abc')
    const actual = await hkdfSha256(ikm, salt, info, 32)
    const expected = hkdfSync('sha256', Buffer.from(ikm), Buffer.from(salt), info, 32)
    expect(Buffer.from(actual).equals(Buffer.from(expected))).toBe(true)
  })

  it('未配置会话 K_sess = HKDF(salt=client_pub||server_pub, ikm=shared, info=域||node_id)', async () => {
    const alice = nodeEcdhPair(3)
    const bob = nodeEcdhPair(4)
    const sharedRef = createECDH('prime256v1')
    sharedRef.setPrivateKey(alice.privateKey)
    const shared = sharedRef.computeSecret(bob.publicKey)
    const nodeId = 'node-abc'
    const actual = await deriveProvisionSessionKey({
      sharedSecret: new Uint8Array(shared),
      clientPublicKey: new Uint8Array(alice.publicKey),
      serverPublicKey: new Uint8Array(bob.publicKey),
      nodeId,
    })
    const expected = hkdfSync(
      'sha256',
      shared,
      Buffer.concat([alice.publicKey, bob.publicKey]),
      Buffer.from(BLE_PROVISION_DOMAIN + nodeId),
      32,
    )
    expect(actual).toHaveLength(32)
    expect(Buffer.from(actual).equals(Buffer.from(expected))).toBe(true)
  })

  it('已配置会话 K_sess = HMAC-SHA256(ble_auth_key, 域||node_id||0x00||client_nonce||server_nonce)', async () => {
    const bleAuthKey = bytes(16, (i) => i)
    const clientNonce = bytes(16, (i) => 0x10 + i)
    const serverNonce = bytes(16, (i) => 0x30 + i)
    const nodeId = 'node-xyz'
    const actual = await deriveHmacProvisionSessionKey({
      bleAuthKey,
      nodeId,
      clientNonce,
      serverNonce,
    })
    const expected = createHmac('sha256', Buffer.from(bleAuthKey))
      .update(
        Buffer.concat([
          Buffer.from(BLE_PROVISION_DOMAIN),
          Buffer.from(nodeId),
          Buffer.from([0x00]),
          Buffer.from(clientNonce),
          Buffer.from(serverNonce),
        ]),
      )
      .digest()
    expect(Buffer.from(actual).equals(expected)).toBe(true)
  })

  it('AES-256-GCM：cipher+tag 与 node:crypto createCipheriv 逐字节一致，AAD 绑定 request_id', async () => {
    const key = bytes(32, (i) => i + 1)
    const iv = bytes(BLE_PROVISION_IV_BYTES, (i) => 0xa0 + i)
    const requestId = 0x01020304
    const payload = encodeProvisioningPayload({
      wifiSsid: 'home-wifi',
      wifiPassword: 'passw0rd!',
      linkHost: 'ehome.example.com',
      linkPort: 8883,
      linkPsk: bytes(32, (i) => 0x40 + i),
      bleAuthKey: bytes(16, (i) => 0x80 + i),
    })
    const aad = buildProvisionAad(0x16, requestId)
    const { iv: outIv, ciphertext } = await encryptProvisionPayload({ key, requestId, plaintext: payload, iv })
    expect(Buffer.from(outIv).equals(Buffer.from(iv))).toBe(true)

    const cipher = createCipheriv('aes-256-gcm', Buffer.from(key), Buffer.from(iv))
    cipher.setAAD(Buffer.from(aad))
    const encrypted = Buffer.concat([cipher.update(Buffer.from(payload)), cipher.final()])
    const tag = cipher.getAuthTag()
    expect(Buffer.from(ciphertext).equals(Buffer.concat([encrypted, tag]))).toBe(true)

    // 用 node:crypto 独立解密我们生成的密文（设备端等价实现）
    const decipher = createDecipheriv('aes-256-gcm', Buffer.from(key), Buffer.from(iv))
    decipher.setAAD(Buffer.from(aad))
    decipher.setAuthTag(tag)
    const nodePlain = Buffer.concat([
      decipher.update(Buffer.from(ciphertext).subarray(0, ciphertext.length - 16)),
      decipher.final(),
    ])
    expect(nodePlain.equals(Buffer.from(payload))).toBe(true)

    // 我们自己的解密函数可还原文案
    const back = await decryptProvisionPayload({ key, requestId, iv, ciphertext })
    expect(Buffer.from(back).equals(Buffer.from(payload))).toBe(true)

    // AAD 里 request_id 不同 -> 认证失败（防止跨请求重放）
    await expect(
      decryptProvisionPayload({ key, requestId: requestId + 1, iv, ciphertext }),
    ).rejects.toThrow()
  })

  it('PROVISION 内层 TLV：字段 10 ssid、11 password、12 host、13 port、14 psk(32B)、15 ble_auth_key(16B)', () => {
    const psk = bytes(32, (i) => i)
    const bleAuthKey = bytes(16, (i) => 0xf0 + i)
    const encoded = encodeProvisioningPayload({
      wifiSsid: '农场WiFi',
      wifiPassword: 'secret123',
      linkHost: 'ehome.example.com',
      linkPort: 8883,
      linkPsk: psk,
      bleAuthKey,
    })
    // 直接核对 TLV 字段号（避免只测自己的 roundtrip 假绿）
    const reader = new TlvReader(encoded)
    const decoded = decodeProvisioningPayload(encoded)
    expect(decoded.wifiSsid).toBe('农场WiFi')
    expect(decoded.wifiPassword).toBe('secret123')
    expect(decoded.linkHost).toBe('ehome.example.com')
    expect(decoded.linkPort).toBe(8883)
    expect(Buffer.from(decoded.linkPsk).equals(Buffer.from(psk))).toBe(true)
    expect(Buffer.from(decoded.bleAuthKey).equals(Buffer.from(bleAuthKey))).toBe(true)

    // 用 TlvReader 精确断言字段号与 wire 值（字段 10 是 string 不能 getVarint，这里用 has）
    for (const field of [10, 11, 12, 13, 14, 15]) {
      expect(reader.has(field), `缺少字段 ${field}`).toBe(true)
    }
    expect(reader.getString(10)).toBe('农场WiFi')
    expect(reader.getString(11)).toBe('secret123')
    expect(reader.getString(12)).toBe('ehome.example.com')
    expect(reader.getVarint(13)).toBe(8883)
    expect(reader.getBytes(14).length).toBe(32)
    expect(reader.getBytes(15).length).toBe(16)
  })

  it('encodeProvisioningPayload 本地校验：ssid/host/port/psk/ble_auth_key 非法即拒绝', () => {
    const base = {
      wifiSsid: 'ok-wifi',
      wifiPassword: '',
      linkHost: 'ehome.example.com',
      linkPort: 8883,
      linkPsk: bytes(32, () => 1),
      bleAuthKey: bytes(16, () => 2),
    }
    expect(() => encodeProvisioningPayload({ ...base, wifiSsid: '' })).toThrow(/WiFi/)
    expect(() => encodeProvisioningPayload({ ...base, linkHost: 'bad host' })).toThrow(BleError)
    expect(() => encodeProvisioningPayload({ ...base, linkPort: 0 })).toThrow(BleError)
    expect(() => encodeProvisioningPayload({ ...base, linkPsk: bytes(31, () => 1) })).toThrow(/PSK/)
    expect(() => encodeProvisioningPayload({ ...base, bleAuthKey: bytes(15, () => 1) })).toThrow(/BLE/)
  })
})
