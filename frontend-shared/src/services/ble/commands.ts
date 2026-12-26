/**
 * BLE 管理命令编解码（协调定稿字段表）。
 *
 * 请求帧 = [opcode][TLV 字段...]；响应帧 = [opcode | 0x80][TLV 字段...]。
 * 公共字段：请求 1 = request_id；响应 1 = request_id、2 = status(0=OK/1=ERROR)、
 * 3 = error(str, 可选)。各命令 payload 字段号见 types.ts 的 *FIELDS 常量。
 *
 * 本文件是**纯编解码**（不碰 GATT、不碰 crypto 之外的浏览器 API），
 * 因此协议层可以在 vitest 里逐字段断言 —— 固件/App 联调时能直接对照字节。
 */
import { BleError } from './errors'
import { TlvWriter, TlvReader, concatBytes } from './tlv'
import {
  BLE_OPCODES,
  BLE_RESPONSE_FIELDS,
  BLE_RESPONSE_OPCODE_OFFSET,
  BLE_STATUS,
  AUTH_HELLO_REQUEST_FIELDS,
  AUTH_PROOF_REQUEST_FIELDS,
  CERT_BEGIN_REQUEST_FIELDS,
  CERT_COMMIT_RESPONSE_FIELDS,
  CERT_DATA_CHUNK_BYTES,
  CERT_DATA_REQUEST_FIELDS,
  CERT_PEM_MAX_BYTES,
  CERT_STATUS_FIELDS,
  CERT_STREAM_MAX_BYTES,
  CERT_STREAM_LENGTH_BYTES,
  FACTORY_RESET_REQUEST_FIELDS,
  INFO_FIELDS,
  LINK_CFG_FIELDS,
  SET_LINK_CFG_REQUEST_FIELDS,
  SET_LINK_CFG_RESPONSE_FIELDS,
  STATUS_FIELDS,
  WIFI_AP_FIELDS,
  WIFI_SCAN_FIELDS,
  WIFI_SET_REQUEST_FIELDS,
  type BleOpcode,
  type CertBundleFiles,
  type CertCommitResult,
  type CertStatus,
  type DeviceInfo,
  type DeviceStatus,
  type LinkConfig,
  type SetLinkConfigResult,
  type WifiAp,
  type WifiScanResult,
} from './types'

const textEncoder = new TextEncoder()
const textDecoder = new TextDecoder()

/** 请求 opcode → 响应 opcode。 */
export function responseOpcodeFor(opcode: number): number {
  return (opcode | BLE_RESPONSE_OPCODE_OFFSET) & 0xff
}

/** 编码一条完整 TLV 帧（首字节 opcode，随后是公共字段 1=request_id 与 payload）。 */
export function encodeRequest(
  opcode: BleOpcode,
  requestId: number,
  write?: (writer: TlvWriter) => void,
): Uint8Array {
  const writer = new TlvWriter()
  writer.writeVarint(1, requestId)
  write?.(writer)
  return concatBytes(Uint8Array.of(opcode), writer.finish())
}

/** 响应帧解码结果（status=ERROR 时 error 带设备原因）。 */
export interface BleResponse {
  opcode: number
  requestId: number
  status: number
  error?: string
  reader: TlvReader
}

/** 解码响应帧（协议错误抛 protocol-error，不静默）。 */
export function decodeResponse(frame: Uint8Array): BleResponse {
  if (frame.length < 2) {
    throw new BleError('protocol-error', `响应帧过短：${frame.length} 字节`)
  }
  const opcode = frame[0]
  const reader = new TlvReader(frame.subarray(1))
  const requestId = reader.getVarint(BLE_RESPONSE_FIELDS.requestId)
  const status = reader.getVarint(BLE_RESPONSE_FIELDS.status, BLE_STATUS.OK)
  // 契约：AUTH_HELLO/AUTH_PROOF 的 error 在字段 4（字段 3 留给 nonce/proof），
  // 其余命令在字段 3。注意非 AUTH 响应的字段 4 是 payload（applied/active_slot），
  // 绝不能拿来当 error 读；只有 status != OK 时才解析 error。
  const requestOpcode = opcode & 0x7f
  const isAuth = requestOpcode === BLE_OPCODES.AUTH_HELLO || requestOpcode === BLE_OPCODES.AUTH_PROOF
  const errorField = isAuth ? BLE_RESPONSE_FIELDS.authError : BLE_RESPONSE_FIELDS.error
  const error =
    status !== BLE_STATUS.OK && reader.has(errorField) ? reader.getString(errorField) : undefined
  return { opcode, requestId, status, error, reader }
}

/** 校验响应 opcode 与请求 opcode 匹配（错帧直接丢弃）。 */
export function assertResponseOpcode(requestOpcode: number, responseOpcode: number): void {
  const expected = responseOpcodeFor(requestOpcode)
  if (responseOpcode !== expected) {
    throw new BleError(
      'protocol-error',
      `响应 opcode 0x${responseOpcode.toString(16)} 与请求 0x${requestOpcode.toString(16)} 不匹配`,
    )
  }
}

/* === 请求编码 === */

export function encodeAuthHello(requestId: number, clientNonce: Uint8Array): Uint8Array {
  return encodeRequest(BLE_OPCODES.AUTH_HELLO, requestId, (writer) =>
    writer.writeBytes(AUTH_HELLO_REQUEST_FIELDS.clientNonce, clientNonce),
  )
}

export function encodeAuthProof(requestId: number, clientProof: Uint8Array): Uint8Array {
  return encodeRequest(BLE_OPCODES.AUTH_PROOF, requestId, (writer) =>
    writer.writeBytes(AUTH_PROOF_REQUEST_FIELDS.clientProof, clientProof),
  )
}

export function encodeWifiSet(requestId: number, ssid: string, password: string): Uint8Array {
  return encodeRequest(BLE_OPCODES.WIFI_SET, requestId, (writer) => {
    writer.writeString(WIFI_SET_REQUEST_FIELDS.ssid, ssid)
    writer.writeString(WIFI_SET_REQUEST_FIELDS.password, password)
  })
}

export function encodeSetLinkConfig(requestId: number, host: string, port: number): Uint8Array {
  return encodeRequest(BLE_OPCODES.SET_LINK_CFG, requestId, (writer) => {
    writer.writeString(SET_LINK_CFG_REQUEST_FIELDS.host, host)
    writer.writeVarint(SET_LINK_CFG_REQUEST_FIELDS.port, port)
  })
}

export function encodeCertBegin(
  requestId: number,
  totalLength: number,
  sha256Hex: string,
  slotHint?: number,
): Uint8Array {
  return encodeRequest(BLE_OPCODES.CERT_BEGIN, requestId, (writer) => {
    writer.writeVarint(CERT_BEGIN_REQUEST_FIELDS.totalLength, totalLength)
    writer.writeString(CERT_BEGIN_REQUEST_FIELDS.sha256, sha256Hex)
    if (slotHint !== undefined) writer.writeVarint(CERT_BEGIN_REQUEST_FIELDS.slotHint, slotHint)
  })
}

export function encodeCertData(requestId: number, offset: number, data: Uint8Array): Uint8Array {
  return encodeRequest(BLE_OPCODES.CERT_DATA, requestId, (writer) => {
    writer.writeVarint(CERT_DATA_REQUEST_FIELDS.offset, offset)
    writer.writeBytes(CERT_DATA_REQUEST_FIELDS.data, data)
  })
}

export function encodeCertCommit(requestId: number): Uint8Array {
  return encodeRequest(BLE_OPCODES.CERT_COMMIT, requestId)
}

export function encodeFactoryReset(requestId: number): Uint8Array {
  return encodeRequest(BLE_OPCODES.FACTORY_RESET, requestId, (writer) =>
    writer.writeVarint(FACTORY_RESET_REQUEST_FIELDS.confirm, 1),
  )
}

/* === 响应解码 === */

export function decodeDeviceInfo(reader: TlvReader): DeviceInfo {
  return {
    nodeId: reader.getString(INFO_FIELDS.nodeId, ''),
    hwModel: reader.getString(INFO_FIELDS.hwModel, ''),
    fwVersion: reader.getString(INFO_FIELDS.fwVersion, ''),
    uptimeSec: reader.getVarint(INFO_FIELDS.uptimeSec, 0),
    wifiState: reader.getVarint(INFO_FIELDS.wifiState, 0),
    linkState: reader.getVarint(INFO_FIELDS.linkState, 0),
    // 字段 16/17 仅旧证书固件上报；纯 PSK 固件不发即 undefined（页面据此隐藏证书 UI）。
    certActiveSlot: reader.has(INFO_FIELDS.certActiveSlot)
      ? reader.getVarint(INFO_FIELDS.certActiveSlot, 0)
      : undefined,
    certEpoch: reader.has(INFO_FIELDS.certEpoch)
      ? reader.getVarint(INFO_FIELDS.certEpoch, 0)
      : undefined,
    nvsFreeEntries: reader.getVarint(INFO_FIELDS.nvsFreeEntries, 0),
    // 字段 19/20 是方案新增：旧固件不发即 undefined，页面据此禁用 BLE 升级。
    hwProfile: reader.has(INFO_FIELDS.hwProfile) ? reader.getString(INFO_FIELDS.hwProfile, '') : undefined,
    fwElfSha256: reader.has(INFO_FIELDS.fwElfSha256) ? reader.getString(INFO_FIELDS.fwElfSha256, '') : undefined,
  }
}

/** 设备把 RSSI 等有符号量按 32 位补码放进 varint 时，还原为有符号数。 */
export function toSignedInt32(value: number): number {
  return value > 0x7fffffff ? value - 0x100000000 : value
}

export function decodeDeviceStatus(reader: TlvReader): DeviceStatus {
  return {
    freeHeap: reader.getVarint(STATUS_FIELDS.freeHeap, 0),
    minHeap: reader.getVarint(STATUS_FIELDS.minHeap, 0),
    lastError: toSignedInt32(reader.getVarint(STATUS_FIELDS.lastError, 0)),
    wifiRssi: toSignedInt32(reader.getVarint(STATUS_FIELDS.wifiRssi, 0)),
    linkConnected: reader.getVarint(STATUS_FIELDS.linkConnected, 0) !== 0,
  }
}

export function decodeWifiScan(reader: TlvReader): WifiScanResult {
  const aps: WifiAp[] = reader.getAll(WIFI_SCAN_FIELDS.ap).map((value) => {
    if (value.bytes === undefined) {
      throw new BleError('protocol-error', 'WIFI_SCAN 的 AP 子消息不是 length-delimited')
    }
    const ap = new TlvReader(value.bytes)
    return {
      ssid: ap.getString(WIFI_AP_FIELDS.ssid, ''),
      rssi: toSignedInt32(ap.getVarint(WIFI_AP_FIELDS.rssi, 0)),
      authMode: ap.getVarint(WIFI_AP_FIELDS.authMode, 0),
    }
  })
  return {
    count: reader.getVarint(WIFI_SCAN_FIELDS.count, aps.length),
    aps,
  }
}

export function decodeLinkConfig(reader: TlvReader): LinkConfig {
  return {
    host: reader.getString(LINK_CFG_FIELDS.host, ''),
    port: reader.getVarint(LINK_CFG_FIELDS.port, 0),
    source: reader.getVarint(LINK_CFG_FIELDS.source, 0),
  }
}

export function decodeSetLinkConfig(reader: TlvReader): SetLinkConfigResult {
  return { applied: reader.getVarint(SET_LINK_CFG_RESPONSE_FIELDS.applied, 0) !== 0 }
}

export function decodeCertStatus(reader: TlvReader): CertStatus {
  return {
    slotAState: reader.getVarint(CERT_STATUS_FIELDS.slotAState, 0),
    slotBState: reader.getVarint(CERT_STATUS_FIELDS.slotBState, 0),
    activeSlot: reader.getVarint(CERT_STATUS_FIELDS.activeSlot, 0),
    epoch: reader.getVarint(CERT_STATUS_FIELDS.epoch, 0),
    legacyNvs: reader.getVarint(CERT_STATUS_FIELDS.legacyNvs, 0) !== 0,
  }
}

export function decodeCertCommit(reader: TlvReader): CertCommitResult {
  return {
    activeSlot: reader.getVarint(CERT_COMMIT_RESPONSE_FIELDS.activeSlot, 0),
    epoch: reader.getVarint(CERT_COMMIT_RESPONSE_FIELDS.epoch, 0),
  }
}

/* === 证书包（BLE 证书上传字节流）=== */

function toBytes(value: string | Uint8Array): Uint8Array {
  if (typeof value === 'string') return textEncoder.encode(value)
  return value
}

function writeUint16LE(buffer: Uint8Array, offset: number, value: number): void {
  if (!Number.isSafeInteger(value) || value < 0 || value > 0xffff) {
    throw new BleError('invalid-argument', `u16 越界：${value}`)
  }
  buffer[offset] = value & 0xff
  buffer[offset + 1] = (value >> 8) & 0xff
}

function readUint16LE(buffer: Uint8Array, offset: number): number {
  return buffer[offset] | (buffer[offset + 1] << 8)
}

/**
 * 证书上传字节流（协调定稿）：
 *   [u16 ca_len][ca_pem][u16 cert_len][cert_pem][u16 key_len][key_pem]（全部 little-endian）
 * 不含 ble_auth_key（设备保留现有密钥）；total_len / sha256 对**完整字节流**计算。
 */
export function encodeCertBundle(files: CertBundleFiles): Uint8Array {
  const ca = toBytes(files.caPem)
  const cert = toBytes(files.certPem)
  const key = toBytes(files.keyPem)
  for (const [label, bytes] of [['CA 证书', ca], ['设备证书', cert], ['设备私钥', key]] as const) {
    if (bytes.length === 0) {
      throw new BleError('invalid-argument', `${label}文件为空`)
    }
    // 固件侧 CERT_PEM_MAX_BYTES 是 4096：提前本地拒绝，避免整包传到 CERT_BEGIN 才报 invalid_param。
    if (bytes.length > CERT_PEM_MAX_BYTES) {
      throw new BleError(
        'invalid-argument',
        `${label}文件超过设备上限 ${CERT_PEM_MAX_BYTES} 字节（当前 ${bytes.length} 字节）`,
      )
    }
  }
  const total =
    CERT_STREAM_LENGTH_BYTES * 3 + ca.length + cert.length + key.length
  if (total > CERT_STREAM_MAX_BYTES) {
    throw new BleError(
      'invalid-argument',
      `证书包共 ${total} 字节，超过设备上限 ${CERT_STREAM_MAX_BYTES} 字节`,
    )
  }
  const buffer = new Uint8Array(total)
  let offset = 0
  writeUint16LE(buffer, offset, ca.length)
  offset += CERT_STREAM_LENGTH_BYTES
  buffer.set(ca, offset)
  offset += ca.length
  writeUint16LE(buffer, offset, cert.length)
  offset += CERT_STREAM_LENGTH_BYTES
  buffer.set(cert, offset)
  offset += cert.length
  writeUint16LE(buffer, offset, key.length)
  offset += CERT_STREAM_LENGTH_BYTES
  buffer.set(key, offset)
  return buffer
}

/** 解码证书流（仅供测试/诊断：页面不需要它，但联调时要能自证格式）。 */
export function decodeCertBundle(bytes: Uint8Array): { caPem: string; certPem: string; keyPem: string } {
  let offset = 0
  const readPart = (): Uint8Array => {
    if (offset + CERT_STREAM_LENGTH_BYTES > bytes.length) {
      throw new BleError('protocol-error', '证书流长度前缀越界')
    }
    const length = readUint16LE(bytes, offset)
    offset += CERT_STREAM_LENGTH_BYTES
    if (offset + length > bytes.length) {
      throw new BleError('protocol-error', '证书流负载越界')
    }
    const part = bytes.subarray(offset, offset + length)
    offset += length
    return part
  }
  const caPem = textDecoder.decode(readPart())
  const certPem = textDecoder.decode(readPart())
  const keyPem = textDecoder.decode(readPart())
  if (offset !== bytes.length) {
    throw new BleError('protocol-error', `证书流尾部有 ${bytes.length - offset} 字节多余数据`)
  }
  return { caPem, certPem, keyPem }
}

/** 把证书流切成 CERT_DATA 分片（默认每片 ≤ 512 字节）。 */
export function planCertChunks(
  totalLength: number,
  chunkBytes: number = CERT_DATA_CHUNK_BYTES,
): Array<{ offset: number; length: number }> {
  if (!Number.isSafeInteger(totalLength) || totalLength <= 0) {
    throw new BleError('invalid-argument', `证书流长度非法：${totalLength}`)
  }
  if (!Number.isSafeInteger(chunkBytes) || chunkBytes <= 0) {
    throw new BleError('invalid-argument', `证书分片长度非法：${chunkBytes}`)
  }
  const chunks: Array<{ offset: number; length: number }> = []
  for (let offset = 0; offset < totalLength; offset += chunkBytes) {
    chunks.push({ offset, length: Math.min(chunkBytes, totalLength - offset) })
  }
  return chunks
}

/* === 本地校验（保存前先拒，避免把非法配置写进设备 NVS）=== */

const HOSTNAME_RE =
  /^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?(?:\.[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)*$/
const MAX_HOST_BYTES = 63

function isIpv4(host: string): boolean {
  const parts = host.split('.')
  if (parts.length !== 4) return false
  return parts.every((part) => /^\d{1,3}$/.test(part) && Number(part) <= 255)
}

/** 服务器地址校验（IPv4 或域名，≤63 字节）；返回中文错误或 null。 */
export function validateLinkHost(raw: string): string | null {
  const host = raw.trim()
  if (!host) return '请输入服务器地址（IPv4 或域名）'
  if (textEncoder.encode(host).length > MAX_HOST_BYTES) {
    return `服务器地址不能超过 ${MAX_HOST_BYTES} 字节`
  }
  if (isIpv4(host)) return null
  if (/^[\d.]+$/.test(host)) return 'IPv4 地址不合法（每段需在 0~255 之间）'
  if (!HOSTNAME_RE.test(host)) {
    return '服务器地址不合法：只允许字母、数字、连字符与点，且不能以连字符开头或结尾'
  }
  return null
}

/** 端口校验（1~65535）；返回中文错误或 null。 */
export function validateLinkPort(raw: number | string): string | null {
  const text = String(raw).trim()
  if (!text) return '请输入端口'
  if (!/^\d+$/.test(text)) return '端口必须是 1~65535 的整数'
  const port = Number(text)
  if (!Number.isSafeInteger(port) || port < 1 || port > 65535) {
    return '端口必须在 1~65535 之间'
  }
  return null
}

/** WiFi SSID 校验（1~32 字节）；返回中文错误或 null。 */
export function validateWifiSsid(raw: string): string | null {
  const ssid = raw
  if (!ssid) return '请输入 WiFi 名称（SSID）'
  const length = textEncoder.encode(ssid).length
  if (length > 32) return 'WiFi 名称不能超过 32 字节'
  return null
}

/** WiFi 密码校验（开放网络留空；否则 8~63 字节或 64 位 hex）；返回中文错误或 null。 */
export function validateWifiPassword(raw: string): string | null {
  if (!raw) return null
  if (/^[0-9a-fA-F]{64}$/.test(raw)) return null
  const length = textEncoder.encode(raw).length
  if (length < 8 || length > 63) return 'WiFi 密码需为 8~63 个字符（或 64 位十六进制）'
  return null
}
