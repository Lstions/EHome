/**
 * BLE 握手鉴权（方案 §6.2「鉴权抽象接口」+ 协调定稿）。
 *
 * 握手（无需 PIN / 按键 / 配对弹窗）：
 *   1. App → 设备  AUTH_HELLO(client_nonce, 16B)，设备回 device_nonce(16B)；
 *   2. App → 设备  AUTH_PROOF(client_proof, 16B)，设备回 server_proof(16B)；
 *   3. 双方各自用 16 字节 ble_auth_key 计算：
 *        HMAC-SHA256(key, "EHOME-BLE-AUTH-V1" || node_id || 先发 nonce || 后发 nonce)[0:16]
 *      client_proof = HMAC(..., client_nonce || device_nonce)[0:16]
 *      server_proof = HMAC(..., device_nonce || client_nonce)[0:16]
 *      两个方向拼接顺序相反，防止把一方的 proof 反射回去冒充另一方。
 *
 * 全部用 WebCrypto（crypto.subtle），它只在**安全上下文**（HTTPS / localhost）可用；
 * 不可用时抛 insecure-context，页面据此给出 HTTPS 提示而不是“未知错误”。
 */
import { BleError } from './errors'
import { BLE_AUTH_KEY_BYTES, BLE_AUTH_NONCE_BYTES, BLE_AUTH_PREFIX } from './types'
import { concatBytes } from './tlv'

const textEncoder = new TextEncoder()

/** 取 WebCrypto（非安全上下文/老浏览器时抛 insecure-context）。 */
export function requireSubtleCrypto(): SubtleCrypto {
  const cryptoApi = globalThis.crypto
  if (!cryptoApi?.subtle) {
    throw new BleError(
      'insecure-context',
      'WebCrypto 不可用：Web Bluetooth 与握手加密都要求 HTTPS（或 localhost）安全上下文',
    )
  }
  return cryptoApi.subtle
}

/** HMAC-SHA256（key 为原始字节）。 */
export async function hmacSha256(key: Uint8Array, data: Uint8Array): Promise<Uint8Array> {
  const subtle = requireSubtleCrypto()
  const cryptoKey = await subtle.importKey(
    'raw',
    key as unknown as BufferSource,
    { name: 'HMAC', hash: 'SHA-256' },
    false,
    ['sign'],
  )
  const signature = await subtle.sign('HMAC', cryptoKey, data as unknown as BufferSource)
  return new Uint8Array(signature)
}

/** SHA-256 摘要（证书包的 sha256 上报用）。 */
export async function sha256(data: Uint8Array): Promise<Uint8Array> {
  const subtle = requireSubtleCrypto()
  const digest = await subtle.digest('SHA-256', data as unknown as BufferSource)
  return new Uint8Array(digest)
}

export async function sha256Hex(data: Uint8Array): Promise<string> {
  return toHex(await sha256(data))
}

/** 字节 → 小写 hex。 */
export function toHex(bytes: Uint8Array): string {
  let out = ''
  for (const byte of bytes) out += byte.toString(16).padStart(2, '0')
  return out
}

/** hex → 字节（容忍空白、`0x` 前缀与大写；非法输入抛 invalid-argument）。 */
export function fromHex(hex: string): Uint8Array {
  let normalized = hex.trim().replace(/^0x/i, '').replace(/[\s:]/g, '')
  if (normalized.length === 0) {
    throw new BleError('invalid-argument', '鉴权密钥为空')
  }
  if (normalized.length % 2 !== 0 || !/^[0-9a-f]+$/i.test(normalized)) {
    // 不把原始输入拼入错误消息，避免密钥片段进入 toast/日志。
    throw new BleError('invalid-argument', '鉴权密钥不是合法的十六进制字符串：应为偶数长度的 0-9a-f 字符')
  }
  const out = new Uint8Array(normalized.length / 2)
  for (let i = 0; i < out.length; i += 1) {
    out[i] = Number.parseInt(normalized.slice(i * 2, i * 2 + 2), 16)
  }
  return out
}

/** 生成密码学随机 nonce。 */
export function randomNonce(length: number = BLE_AUTH_NONCE_BYTES): Uint8Array {
  if (!Number.isSafeInteger(length) || length <= 0) {
    throw new BleError('invalid-argument', `nonce 长度非法：${length}`)
  }
  const cryptoApi = globalThis.crypto
  if (!cryptoApi?.getRandomValues) {
    throw new BleError('insecure-context', '缺少安全随机源（crypto.getRandomValues），请使用 HTTPS 访问')
  }
  const nonce = new Uint8Array(length)
  cryptoApi.getRandomValues(nonce)
  return nonce
}

/** 定长恒时比较（避免用 `===` 比较 proof 带来的时间侧信道）。 */
export function constantTimeEqual(a: Uint8Array, b: Uint8Array): boolean {
  if (a.length !== b.length) return false
  let diff = 0
  for (let i = 0; i < a.length; i += 1) diff |= a[i] ^ b[i]
  return diff === 0
}

export interface AuthProofInput {
  /** 16 字节 ble_auth_key */
  key: Uint8Array
  /** 设备 node_id（UTF-8，不含长度前缀） */
  nodeId: string
  /** App 生成并随 AUTH_HELLO 发出的 nonce */
  clientNonce: Uint8Array
  /** 设备在 AUTH_HELLO 响应里返回的 nonce */
  deviceNonce: Uint8Array
}

export interface AuthProofs {
  clientProof: Uint8Array
  serverProof: Uint8Array
}

/** 按协议计算双向 proof（各取 HMAC-SHA256 前 16 字节）。 */
export async function computeAuthProofs(input: AuthProofInput): Promise<AuthProofs> {
  const { key, nodeId, clientNonce, deviceNonce } = input
  if (key.length !== BLE_AUTH_KEY_BYTES) {
    throw new BleError(
      'invalid-argument',
      `BLE 鉴权密钥必须为 ${BLE_AUTH_KEY_BYTES} 字节，实际 ${key.length} 字节`,
    )
  }
  if (clientNonce.length === 0 || deviceNonce.length === 0) {
    throw new BleError('invalid-argument', '握手 nonce 不能为空')
  }
  const prefix = textEncoder.encode(BLE_AUTH_PREFIX + nodeId)
  const clientInput = concatBytes(prefix, clientNonce, deviceNonce)
  const serverInput = concatBytes(prefix, deviceNonce, clientNonce)
  const [clientDigest, serverDigest] = await Promise.all([
    hmacSha256(key, clientInput),
    hmacSha256(key, serverInput),
  ])
  return {
    clientProof: clientDigest.slice(0, 16),
    serverProof: serverDigest.slice(0, 16),
  }
}
