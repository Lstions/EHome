/**
 * 未配置蓝牙配网会话：ECDH P-256 + HKDF-SHA256 + AES-256-GCM 与 PROVISION 明文编解码。
 *
 * 依据：docs/设计/设备凭据加密存储与蓝牙配网方案-2026-12-31.md §5.4 / §10。
 * 纯逻辑（只依赖 WebCrypto 与 TLV 编解码，不碰 GATT）：协议向量在 vitest 里用 node:crypto 独立复算。
 */
import { BleError } from './errors'
import { hmacSha256, randomNonce, requireSubtleCrypto } from './hmac'
import { concatBytes, TlvReader, TlvWriter } from './tlv'
import {
  validateLinkHost,
  validateLinkPort,
  validateWifiPassword,
  validateWifiSsid,
} from './commands'
import {
  BLE_AUTH_KEY_BYTES,
  BLE_AUTH_NONCE_BYTES,
  BLE_ECDH_PUBLIC_KEY_BYTES,
  BLE_LINK_PSK_BYTES,
  BLE_OPCODES,
  BLE_PROVISION_DOMAIN,
  BLE_PROVISION_IV_BYTES,
  BLE_PROVISION_KEY_BYTES,
  BLE_PROVISION_TAG_BYTES,
  PROVISION_TLV_FIELDS,
} from './types'

const textEncoder = new TextEncoder()

/** 生成 PROVISION 的 AAD："EHOME-BLE-PROVISION-V1" || opcode(0x16) || request_id_le32。 */
export function buildProvisionAad(opcode: number, requestId: number): Uint8Array {
  if (!Number.isSafeInteger(opcode) || opcode < 0 || opcode > 0xff) {
    throw new BleError('invalid-argument', `AAD 的 opcode 非法：${opcode}`)
  }
  if (!Number.isSafeInteger(requestId) || requestId < 0 || requestId > 0xffffffff) {
    throw new BleError('invalid-argument', `AAD 的 request_id 非法：${requestId}`)
  }
  const prefix = textEncoder.encode(BLE_PROVISION_DOMAIN)
  const out = new Uint8Array(prefix.length + 1 + 4)
  out.set(prefix, 0)
  out[prefix.length] = opcode & 0xff
  new DataView(out.buffer).setUint32(prefix.length + 1, requestId >>> 0, true)
  return out
}

/** 校验未压缩 P-256 公钥（65 字节，0x04 开头）；非法抛 invalid-argument。 */
export function assertEcdhPublicKey(raw: Uint8Array, label = 'ECDH 公钥'): void {
  if (raw.length !== BLE_ECDH_PUBLIC_KEY_BYTES || raw[0] !== 0x04) {
    throw new BleError(
      'invalid-argument',
      `${label}非法：必须为 ${BLE_ECDH_PUBLIC_KEY_BYTES} 字节未压缩 P-256 公钥（0x04 开头）`,
    )
  }
}

export interface EcdhKeyPair {
  /** 私钥（不可导出；只用于 deriveEcdhSharedSecret） */
  privateKey: CryptoKey
  /** 65 字节未压缩公钥（0x04 || X || Y） */
  publicKey: Uint8Array
}

/** 生成临时 P-256 ECDH 密钥对（私钥不可导出，公钥按 raw 65B 导出）。 */
export async function generateEcdhKeyPair(): Promise<EcdhKeyPair> {
  const subtle = requireSubtleCrypto()
  const pair = (await subtle.generateKey(
    { name: 'ECDH', namedCurve: 'P-256' } as EcKeyGenParams,
    false,
    ['deriveBits'],
  )) as CryptoKeyPair
  const exported = await subtle.exportKey('raw', pair.publicKey)
  const publicKey = new Uint8Array(exported)
  assertEcdhPublicKey(publicKey, '本地生成的 ECDH 公钥')
  return { privateKey: pair.privateKey, publicKey }
}

/** 导入对端 65B 未压缩公钥。 */
export async function importEcdhPublicKey(publicKeyRaw: Uint8Array): Promise<CryptoKey> {
  assertEcdhPublicKey(publicKeyRaw)
  const subtle = requireSubtleCrypto()
  return subtle.importKey(
    'raw',
    publicKeyRaw as unknown as BufferSource,
    { name: 'ECDH', namedCurve: 'P-256' },
    false,
    [],
  )
}

/** 计算 ECDH 共享秘密（32 字节）。 */
export async function deriveEcdhSharedSecret(
  privateKey: CryptoKey,
  peerPublicKeyRaw: Uint8Array,
): Promise<Uint8Array> {
  const subtle = requireSubtleCrypto()
  const peerPublicKey = await importEcdhPublicKey(peerPublicKeyRaw)
  const bits = await subtle.deriveBits(
    { name: 'ECDH', public: peerPublicKey } as EcdhKeyDeriveParams,
    privateKey,
    256,
  )
  return new Uint8Array(bits)
}

/** HKDF-SHA256（ikm/salt/info 原始字节，输出 length 字节）。 */
export async function hkdfSha256(
  ikm: Uint8Array,
  salt: Uint8Array,
  info: Uint8Array,
  length: number = BLE_PROVISION_KEY_BYTES,
): Promise<Uint8Array> {
  if (!Number.isSafeInteger(length) || length <= 0 || length > 255 * 32) {
    throw new BleError('invalid-argument', `HKDF 输出长度非法：${length}`)
  }
  const subtle = requireSubtleCrypto()
  const key = await subtle.importKey(
    'raw',
    ikm as unknown as BufferSource,
    'HKDF',
    false,
    ['deriveBits'],
  )
  const bits = await subtle.deriveBits(
    {
      name: 'HKDF',
      hash: 'SHA-256',
      salt: salt as unknown as BufferSource,
      info: info as unknown as BufferSource,
    },
    key,
    length * 8,
  )
  return new Uint8Array(bits)
}

export interface ProvisionSessionKeyInput {
  /** ECDH(priv, peer_pub) 共享秘密 32B */
  sharedSecret: Uint8Array
  /** 客户端 65B 未压缩公钥 */
  clientPublicKey: Uint8Array
  /** 设备 65B 未压缩公钥 */
  serverPublicKey: Uint8Array
  /** 设备 node_id（UTF-8，无长度前缀） */
  nodeId: string
}

/**
 * 未配置模式会话密钥：K_sess = HKDF-SHA256(salt = client_pub || server_pub, ikm = shared,
 * info = "EHOME-BLE-PROVISION-V1" || node_id)，输出 32 字节。
 */
export async function deriveProvisionSessionKey(
  input: ProvisionSessionKeyInput,
): Promise<Uint8Array> {
  const { sharedSecret, clientPublicKey, serverPublicKey, nodeId } = input
  if (sharedSecret.length !== BLE_PROVISION_KEY_BYTES) {
    throw new BleError('invalid-argument', `ECDH 共享秘密必须为 ${BLE_PROVISION_KEY_BYTES} 字节`)
  }
  assertEcdhPublicKey(clientPublicKey, '客户端公钥')
  assertEcdhPublicKey(serverPublicKey, '设备公钥')
  if (!nodeId) throw new BleError('invalid-argument', 'node_id 不能为空')
  const salt = concatBytes(clientPublicKey, serverPublicKey)
  const info = concatBytes(textEncoder.encode(BLE_PROVISION_DOMAIN), textEncoder.encode(nodeId))
  return hkdfSha256(sharedSecret, salt, info, BLE_PROVISION_KEY_BYTES)
}

export interface HmacProvisionSessionKeyInput {
  /** 16 字节 ble_auth_key */
  bleAuthKey: Uint8Array
  nodeId: string
  /** 握手阶段客户端 nonce 16B */
  clientNonce: Uint8Array
  /** 握手阶段设备 nonce 16B */
  serverNonce: Uint8Array
}

/**
 * 已配置模式会话密钥：K_sess = HMAC-SHA256(ble_auth_key,
 * "EHOME-BLE-PROVISION-V1" || node_id || 0x00 || client_nonce || server_nonce)。
 * 本轮页面只走未配置 ECDH 流程，此纯函数按协议实现并测试，供后续已配置会话复用。
 */
export async function deriveHmacProvisionSessionKey(
  input: HmacProvisionSessionKeyInput,
): Promise<Uint8Array> {
  const { bleAuthKey, nodeId, clientNonce, serverNonce } = input
  if (bleAuthKey.length !== BLE_AUTH_KEY_BYTES) {
    throw new BleError('invalid-argument', `ble_auth_key 必须为 ${BLE_AUTH_KEY_BYTES} 字节`)
  }
  if (clientNonce.length !== BLE_AUTH_NONCE_BYTES || serverNonce.length !== BLE_AUTH_NONCE_BYTES) {
    throw new BleError('invalid-argument', `握手 nonce 必须为 ${BLE_AUTH_NONCE_BYTES} 字节`)
  }
  if (!nodeId) throw new BleError('invalid-argument', 'node_id 不能为空')
  const message = concatBytes(
    textEncoder.encode(BLE_PROVISION_DOMAIN),
    textEncoder.encode(nodeId),
    Uint8Array.of(0x00),
    clientNonce,
    serverNonce,
  )
  return hmacSha256(bleAuthKey, message)
}

async function importAesGcmKey(key: Uint8Array, usages: KeyUsage[]): Promise<CryptoKey> {
  if (key.length !== BLE_PROVISION_KEY_BYTES) {
    throw new BleError('invalid-argument', `AES-256-GCM 会话密钥必须为 ${BLE_PROVISION_KEY_BYTES} 字节`)
  }
  const subtle = requireSubtleCrypto()
  return subtle.importKey(
    'raw',
    key as unknown as BufferSource,
    { name: 'AES-GCM' },
    false,
    usages,
  )
}

export interface EncryptProvisionInput {
  /** 32 字节会话密钥 */
  key: Uint8Array
  /** 该次 PROVISION 请求的 request_id（进入 AAD，必须与实际发送帧一致） */
  requestId: number
  /** 内层明文（encodeProvisioningPayload 的结果） */
  plaintext: Uint8Array
  /** 可选固定 IV（测试注入；生产省略则随机 12B） */
  iv?: Uint8Array
}

export interface EncryptedProvisionPayload {
  iv: Uint8Array
  /** AES-GCM 密文 + 16B tag（WebCrypto 输出即 ciphertext||tag） */
  ciphertext: Uint8Array
}

/** 加密 PROVISION 明文：AES-256-GCM，IV 12B，AAD 绑定 opcode 与 request_id。 */
export async function encryptProvisionPayload(
  input: EncryptProvisionInput,
): Promise<EncryptedProvisionPayload> {
  const { key, requestId, plaintext } = input
  const iv = input.iv ? new Uint8Array(input.iv) : randomNonce(BLE_PROVISION_IV_BYTES)
  if (iv.length !== BLE_PROVISION_IV_BYTES) {
    throw new BleError('invalid-argument', `PROVISION IV 必须为 ${BLE_PROVISION_IV_BYTES} 字节`)
  }
  const cryptoKey = await importAesGcmKey(key, ['encrypt'])
  const subtle = requireSubtleCrypto()
  const aad = buildProvisionAad(BLE_OPCODES.PROVISION, requestId)
  const encrypted = await subtle.encrypt(
    {
      name: 'AES-GCM',
      iv: iv as unknown as BufferSource,
      additionalData: aad as unknown as BufferSource,
      tagLength: BLE_PROVISION_TAG_BYTES * 8,
    },
    cryptoKey,
    plaintext as unknown as BufferSource,
  )
  return { iv, ciphertext: new Uint8Array(encrypted) }
}

export interface DecryptProvisionInput {
  key: Uint8Array
  requestId: number
  iv: Uint8Array
  /** 密文 + 16B tag */
  ciphertext: Uint8Array
}

/** 解密 PROVISION 明文（设备端/测试参考实现；页面不调用）。 */
export async function decryptProvisionPayload(input: DecryptProvisionInput): Promise<Uint8Array> {
  const { key, requestId, iv, ciphertext } = input
  if (iv.length !== BLE_PROVISION_IV_BYTES) {
    throw new BleError('invalid-argument', `PROVISION IV 必须为 ${BLE_PROVISION_IV_BYTES} 字节`)
  }
  if (ciphertext.length < BLE_PROVISION_TAG_BYTES) {
    throw new BleError('invalid-argument', 'PROVISION 密文缺少 GCM tag')
  }
  const cryptoKey = await importAesGcmKey(key, ['decrypt'])
  const subtle = requireSubtleCrypto()
  const aad = buildProvisionAad(BLE_OPCODES.PROVISION, requestId)
  const plaintext = await subtle.decrypt(
    {
      name: 'AES-GCM',
      iv: iv as unknown as BufferSource,
      additionalData: aad as unknown as BufferSource,
      tagLength: BLE_PROVISION_TAG_BYTES * 8,
    },
    cryptoKey,
    ciphertext as unknown as BufferSource,
  )
  return new Uint8Array(plaintext)
}

export interface ProvisioningPayloadInput {
  wifiSsid: string
  /** 开放网络为空串 */
  wifiPassword: string
  linkHost: string
  linkPort: number
  /** 32 字节链路 PSK */
  linkPsk: Uint8Array
  /** 16 字节 BLE 鉴权 key（未配置模式必填） */
  bleAuthKey: Uint8Array
}

/** 校验并编码 PROVISION 内层明文 TLV（字段 10 ssid、11 password、12 host、13 port、14 psk、15 ble_auth_key）。 */
export function encodeProvisioningPayload(input: ProvisioningPayloadInput): Uint8Array {
  const ssidError = validateWifiSsid(input.wifiSsid)
  if (ssidError) throw new BleError('invalid-argument', ssidError)
  const passwordError = validateWifiPassword(input.wifiPassword)
  if (passwordError) throw new BleError('invalid-argument', passwordError)
  const hostError = validateLinkHost(input.linkHost)
  if (hostError) throw new BleError('invalid-argument', hostError)
  const portError = validateLinkPort(input.linkPort)
  if (portError) throw new BleError('invalid-argument', portError)
  if (input.linkPsk.length !== BLE_LINK_PSK_BYTES) {
    throw new BleError('invalid-argument', `链路 PSK 必须为 ${BLE_LINK_PSK_BYTES} 字节`)
  }
  if (input.bleAuthKey.length !== BLE_AUTH_KEY_BYTES) {
    throw new BleError('invalid-argument', `BLE 鉴权密钥必须为 ${BLE_AUTH_KEY_BYTES} 字节`)
  }
  const writer = new TlvWriter()
  writer.writeString(PROVISION_TLV_FIELDS.wifiSsid, input.wifiSsid)
  writer.writeString(PROVISION_TLV_FIELDS.wifiPassword, input.wifiPassword)
  writer.writeString(PROVISION_TLV_FIELDS.linkHost, input.linkHost.trim())
  writer.writeVarint(PROVISION_TLV_FIELDS.linkPort, Number(input.linkPort))
  writer.writeBytes(PROVISION_TLV_FIELDS.linkPsk, input.linkPsk)
  writer.writeBytes(PROVISION_TLV_FIELDS.bleAuthKey, input.bleAuthKey)
  return writer.finish()
}

/** 解码 PROVISION 内层明文（仅测试/诊断；页面不调用）。 */
export function decodeProvisioningPayload(bytes: Uint8Array): ProvisioningPayloadInput {
  const reader = new TlvReader(bytes)
  return {
    wifiSsid: reader.getString(PROVISION_TLV_FIELDS.wifiSsid, ''),
    wifiPassword: reader.getString(PROVISION_TLV_FIELDS.wifiPassword, ''),
    linkHost: reader.getString(PROVISION_TLV_FIELDS.linkHost, ''),
    linkPort: reader.getVarint(PROVISION_TLV_FIELDS.linkPort, 0),
    linkPsk: reader.getBytes(PROVISION_TLV_FIELDS.linkPsk, new Uint8Array(0)),
    bleAuthKey: reader.getBytes(PROVISION_TLV_FIELDS.bleAuthKey, new Uint8Array(0)),
  }
}

