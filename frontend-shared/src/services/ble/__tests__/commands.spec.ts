import { describe, expect, it } from 'vitest'
import {
  assertResponseOpcode,
  decodeCertBundle,
  decodeCertCommit,
  decodeCertStatus,
  decodeDeviceInfo,
  decodeDeviceStatus,
  decodeLinkConfig,
  decodeResponse,
  decodeSetLinkConfig,
  decodeWifiScan,
  encodeAuthHello,
  encodeAuthProof,
  encodeCertBegin,
  encodeCertCommit,
  encodeCertData,
  encodeCertBundle,
  encodeFactoryReset,
  encodeRequest,
  encodeSetLinkConfig,
  encodeWifiSet,
  planCertChunks,
  responseOpcodeFor,
  toSignedInt32,
  validateLinkHost,
  validateLinkPort,
  validateWifiPassword,
  validateWifiSsid,
} from '../commands'
import { TlvReader, TlvWriter } from '../tlv'
import { BLE_OPCODES, CERT_DATA_CHUNK_BYTES, CERT_SLOT_HINT } from '../types'
import { BleError } from '../errors'

/** 构造一个响应帧（首字节 opcode|0x80 + 公共字段 + payload）。 */
function responseFrame(
  requestOpcode: number,
  requestId: number,
  build?: (writer: TlvWriter) => void,
  status = 0,
  error?: string,
): Uint8Array {
  const writer = new TlvWriter()
  writer.writeVarint(1, requestId)
  writer.writeVarint(2, status)
  if (error !== undefined) writer.writeString(3, error)
  build?.(writer)
  const payload = writer.finish()
  const frame = new Uint8Array(payload.length + 1)
  frame[0] = responseOpcodeFor(requestOpcode)
  frame.set(payload, 1)
  return frame
}

describe('请求帧编码（首字节 opcode + 字段1 request_id）', () => {
  it('公共结构：opcode + field1 varint(request_id)', () => {
    const frame = encodeRequest(BLE_OPCODES.GET_STATUS, 7)
    expect([...frame]).toEqual([0x11, 0x08, 0x07])
  })

  it('AUTH_HELLO：field2 = client_nonce(16B)', () => {
    const nonce = Uint8Array.from({ length: 16 }, (_, i) => i)
    const frame = encodeAuthHello(1, nonce)
    expect(frame[0]).toBe(0x01)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getVarint(1)).toBe(1)
    expect([...reader.getBytes(2)]).toEqual([...nonce])
  })

  it('AUTH_PROOF：field2 = client_proof(16B)', () => {
    const proof = new Uint8Array(16).fill(0xab)
    const frame = encodeAuthProof(2, proof)
    expect(frame[0]).toBe(0x02)
    const reader = new TlvReader(frame.subarray(1))
    expect([...reader.getBytes(2)]).toEqual([...proof])
  })

  it('WIFI_SET：field2 ssid / field3 password', () => {
    const frame = encodeWifiSet(3, 'MyWiFi', 'secret123')
    expect(frame[0]).toBe(0x13)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getString(2)).toBe('MyWiFi')
    expect(reader.getString(3)).toBe('secret123')
  })

  it('SET_LINK_CFG：field2 host / field3 port', () => {
    const frame = encodeSetLinkConfig(4, 'ehome.example.com', 8883)
    expect(frame[0]).toBe(0x15)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getString(2)).toBe('ehome.example.com')
    expect(reader.getVarint(3)).toBe(8883)
  })

  it('CERT_BEGIN：field2 total_len / field3 sha256 hex / field4 slot_hint 可选', () => {
    const sha = 'a'.repeat(64)
    const withHint = encodeCertBegin(5, 4096, sha, 2)
    expect(withHint[0]).toBe(0x20)
    const reader = new TlvReader(withHint.subarray(1))
    expect(reader.getVarint(2)).toBe(4096)
    expect(reader.getString(3)).toBe(sha)
    expect(reader.getVarint(4)).toBe(2)

    const withoutHint = encodeCertBegin(6, 4096, sha)
    const reader2 = new TlvReader(withoutHint.subarray(1))
    expect(reader2.has(4)).toBe(false)
  })

  it('CERT_DATA：field2 offset / field3 data', () => {
    const data = Uint8Array.of(1, 2, 3, 4)
    const frame = encodeCertData(7, 512, data)
    expect(frame[0]).toBe(0x21)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getVarint(2)).toBe(512)
    expect([...reader.getBytes(3)]).toEqual([1, 2, 3, 4])
  })

  it('CERT_COMMIT / REBOOT 无额外字段', () => {
    const commit = encodeCertCommit(8)
    expect([...commit]).toEqual([0x22, 0x08, 0x08])
    const reboot = encodeRequest(BLE_OPCODES.REBOOT, 9)
    expect([...reboot]).toEqual([0x30, 0x08, 0x09])
  })

  it('FACTORY_RESET：field2 confirm=1', () => {
    const frame = encodeFactoryReset(10)
    expect(frame[0]).toBe(0x31)
    const reader = new TlvReader(frame.subarray(1))
    expect(reader.getVarint(2)).toBe(1)
  })
})

describe('响应帧解码', () => {
  it('响应 opcode = 请求 opcode | 0x80', () => {
    expect(responseOpcodeFor(0x10)).toBe(0x90)
    expect(responseOpcodeFor(0x01)).toBe(0x81)
    expect(responseOpcodeFor(0x31)).toBe(0xb1)
    // 幂等：已经是响应 opcode 时不变
    expect(responseOpcodeFor(0x90)).toBe(0x90)
  })

  it('OK 响应：request_id / status=0 / reader 可读 payload', () => {
    const frame = responseFrame(0x10, 7, (w) => w.writeString(10, 'node-1'))
    const resp = decodeResponse(frame)
    expect(resp.opcode).toBe(0x90)
    expect(resp.requestId).toBe(7)
    expect(resp.status).toBe(0)
    expect(resp.error).toBeUndefined()
    expect(resp.reader.getString(10)).toBe('node-1')
  })

  it('ERROR 响应：status=1 且 error 透出原因', () => {
    const frame = responseFrame(0x13, 3, undefined, 1, 'UNAUTHORIZED')
    const resp = decodeResponse(frame)
    expect(resp.status).toBe(1)
    expect(resp.error).toBe('UNAUTHORIZED')
  })

  it('AUTH 响应 error 在字段 4（字段 3 留给 nonce/proof）', () => {
    const frame = responseFrame(0x02, 5, (w) => w.writeString(4, 'auth_failed'), 1)
    const resp = decodeResponse(frame)
    expect(resp.opcode).toBe(0x82)
    expect(resp.status).toBe(1)
    expect(resp.error).toBe('auth_failed')
  })

  it('非 AUTH 响应的字段 4 是 payload，不当作 error 读取', () => {
    const frame = responseFrame(0x15, 1, (w) => w.writeVarint(4, 1))
    const resp = decodeResponse(frame)
    expect(resp.status).toBe(0)
    expect(resp.error).toBeUndefined()
    expect(resp.reader.getVarint(4)).toBe(1)
  })

  it('CERT_SLOT_HINT 与固件 cert_slot_t / 默认值一致（A=0 B=1 AUTO=0xFF）', () => {
    expect(CERT_SLOT_HINT.A).toBe(0)
    expect(CERT_SLOT_HINT.B).toBe(1)
    expect(CERT_SLOT_HINT.AUTO).toBe(0xff)
    const frame = encodeCertBegin(5, 4096, 'a'.repeat(64), CERT_SLOT_HINT.B)
    expect(new TlvReader(frame.subarray(1)).getVarint(4)).toBe(1)
  })

  it('缺字段1 / 帧过短抛 protocol-error', () => {
    expect(() => decodeResponse(Uint8Array.of(0x90))).toThrow(/过短/)
    expect(() => decodeResponse(Uint8Array.of(0x90, 0x10, 0x01))).toThrow(BleError)
  })

  it('assertResponseOpcode 校验错帧', () => {
    expect(() => assertResponseOpcode(0x10, 0x90)).not.toThrow()
    expect(() => assertResponseOpcode(0x10, 0x91)).toThrow(/不匹配/)
  })
})

describe('各命令 payload 解码', () => {
  it('GET_INFO（0x90）全部字段（含字段 19 hw_profile / 20 fw_elf_sha256）', () => {
    const frame = responseFrame(0x10, 1, (w) => {
      w.writeString(10, 'node-xyz')
      w.writeString(11, 'c6-n8')
      w.writeString(12, '2.9.0')
      w.writeVarint(13, 3600)
      w.writeVarint(14, 2)
      w.writeVarint(15, 1)
      w.writeVarint(16, 1)
      w.writeVarint(17, 5)
      w.writeVarint(18, 42)
      w.writeString(19, 'c6-n8')
      w.writeString(20, 'b'.repeat(64))
    })
    const reader = decodeResponse(frame).reader
    expect(decodeDeviceInfo(reader)).toEqual({
      nodeId: 'node-xyz',
      hwModel: 'c6-n8',
      fwVersion: '2.9.0',
      uptimeSec: 3600,
      wifiState: 2,
      linkState: 1,
      certActiveSlot: 1,
      certEpoch: 5,
      nvsFreeEntries: 42,
      hwProfile: 'c6-n8',
      fwElfSha256: 'b'.repeat(64),
    })
  })

  it('旧固件 GET_INFO 缺字段 19/20：hwProfile/fwElfSha256 为 undefined', () => {
    const frame = responseFrame(0x10, 1, (w) => {
      w.writeString(10, 'node-old')
      w.writeString(11, 'c6-n8')
      w.writeString(12, '2.0.0')
    })
    const info = decodeDeviceInfo(decodeResponse(frame).reader)
    expect(info.hwProfile).toBeUndefined()
    expect(info.fwElfSha256).toBeUndefined()
  })

  it('纯 PSK 固件 GET_INFO 缺字段 16/17：certActiveSlot/certEpoch 为 undefined', () => {
    const frame = responseFrame(0x10, 1, (w) => {
      w.writeString(10, 'node-psk')
      w.writeString(11, 'c6-n8')
      w.writeString(12, '2.11.0')
      w.writeVarint(13, 10)
      w.writeString(19, 'c6-n8')
    })
    const info = decodeDeviceInfo(decodeResponse(frame).reader)
    expect(info.certActiveSlot).toBeUndefined()
    expect(info.certEpoch).toBeUndefined()
    expect(info.hwProfile).toBe('c6-n8')
  })

  it('GET_STATUS（0x91）含负 RSSI（32 位补码 varint）', () => {
    const frame = responseFrame(0x11, 1, (w) => {
      w.writeVarint(10, 120000)
      w.writeVarint(11, 90000)
      w.writeVarint(12, 0xffffffff)
      w.writeVarint(13, -60 >>> 0)
      w.writeVarint(14, 1)
    })
    const status = decodeDeviceStatus(decodeResponse(frame).reader)
    expect(status).toEqual({
      freeHeap: 120000,
      minHeap: 90000,
      lastError: -1,
      wifiRssi: -60,
      linkConnected: true,
    })
    expect(toSignedInt32(0x7fffffff)).toBe(0x7fffffff)
    expect(toSignedInt32(0x80000000)).toBe(-0x80000000)
  })

  it('WIFI_SCAN（0x92）：count + 重复 AP 子消息（字段1 ssid / 2 rssi / 3 authmode）', () => {
    const ap = (ssid: string, rssi: number, auth: number): Uint8Array => {
      const w = new TlvWriter()
      w.writeString(1, ssid)
      w.writeVarint(2, rssi >>> 0)
      w.writeVarint(3, auth)
      return w.finish()
    }
    const frame = responseFrame(0x12, 1, (w) => {
      w.writeVarint(10, 2)
      w.writeBytes(11, ap('ap-one', -45, 3))
      w.writeBytes(11, ap('ap-two', -80, 0))
    })
    const result = decodeWifiScan(decodeResponse(frame).reader)
    expect(result.count).toBe(2)
    expect(result.aps).toEqual([
      { ssid: 'ap-one', rssi: -45, authMode: 3 },
      { ssid: 'ap-two', rssi: -80, authMode: 0 },
    ])
  })

  it('WIFI_SCAN 空结果（count=0）', () => {
    const frame = responseFrame(0x12, 1, (w) => w.writeVarint(10, 0))
    expect(decodeWifiScan(decodeResponse(frame).reader)).toEqual({ count: 0, aps: [] })
  })

  it('GET_LINK_CFG（0x94）', () => {
    const frame = responseFrame(0x14, 1, (w) => {
      w.writeString(10, 'ehome.example.com')
      w.writeVarint(11, 8883)
      w.writeVarint(12, 1)
    })
    expect(decodeLinkConfig(decodeResponse(frame).reader)).toEqual({
      host: 'ehome.example.com',
      port: 8883,
      source: 1,
    })
  })

  it('SET_LINK_CFG（0x95）applied', () => {
    const frame = responseFrame(0x15, 1, (w) => w.writeVarint(4, 1))
    expect(decodeSetLinkConfig(decodeResponse(frame).reader)).toEqual({ applied: true })
  })

  it('CERT_STATUS（0xA3）', () => {
    const frame = responseFrame(0x23, 1, (w) => {
      w.writeVarint(10, 2)
      w.writeVarint(11, 3)
      w.writeVarint(12, 0)
      w.writeVarint(13, 7)
      w.writeVarint(14, 1)
    })
    expect(decodeCertStatus(decodeResponse(frame).reader)).toEqual({
      slotAState: 2,
      slotBState: 3,
      activeSlot: 0,
      epoch: 7,
      legacyNvs: true,
    })
  })

  it('CERT_COMMIT（0xA2）：active_slot / epoch', () => {
    const frame = responseFrame(0x22, 1, (w) => {
      w.writeVarint(4, 1)
      w.writeVarint(5, 8)
    })
    expect(decodeCertCommit(decodeResponse(frame).reader)).toEqual({ activeSlot: 1, epoch: 8 })
  })
})

describe('证书字节流（little-endian u16 长度前缀）', () => {
  const ca = '-----BEGIN CERTIFICATE-----\nCA\n-----END CERTIFICATE-----\n'
  const cert = '-----BEGIN CERTIFICATE-----\nCERT\n-----END CERTIFICATE-----\n'
  const key = '-----BEGIN PRIVATE KEY-----\nKEY\n-----END PRIVATE KEY-----\n'

  it('编码布局与解码往返', () => {
    const stream = encodeCertBundle({ caPem: ca, certPem: cert, keyPem: key })
    const expectedLength = 2 + ca.length + 2 + cert.length + 2 + key.length
    expect(stream).toHaveLength(expectedLength)
    // 第一段长度前缀是小端
    expect(stream[0] | (stream[1] << 8)).toBe(ca.length)
    expect(decodeCertBundle(stream)).toEqual({ caPem: ca, certPem: cert, keyPem: key })
  })

  it('接受 Uint8Array 输入', () => {
    const enc = new TextEncoder()
    const stream = encodeCertBundle({
      caPem: enc.encode(ca),
      certPem: enc.encode(cert),
      keyPem: enc.encode(key),
    })
    expect(decodeCertBundle(stream).caPem).toBe(ca)
  })

  it('空文件 / 超长文件被拒绝', () => {
    expect(() => encodeCertBundle({ caPem: '', certPem: cert, keyPem: key })).toThrow(/为空/)
    // 固件 CERT_PEM_MAX_BYTES=4096：超过 4096 本地即拒（不是等到 CERT_BEGIN 的 invalid_param）
    expect(() =>
      encodeCertBundle({ caPem: 'x'.repeat(4097), certPem: cert, keyPem: key }),
    ).toThrow(/4096/)
    expect(() =>
      encodeCertBundle({ caPem: 'x'.repeat(0x10000), certPem: cert, keyPem: key }),
    ).toThrow(/超过/)
  })

  it('解码拒绝越界与尾部多余字节', () => {
    expect(() => decodeCertBundle(Uint8Array.of(1))).toThrow(/越界/)
    expect(() =>
      decodeCertBundle(Uint8Array.of(0xff, 0x00, 0x41)),
    ).toThrow(/越界/)
    const good = encodeCertBundle({ caPem: ca, certPem: cert, keyPem: key })
    expect(() => decodeCertBundle(new Uint8Array([...good, 0x00]))).toThrow(/多余数据/)
  })

  it('planCertChunks 按 ≤512 字节切片且覆盖完整长度', () => {
    const chunks = planCertChunks(1200, CERT_DATA_CHUNK_BYTES)
    expect(chunks).toEqual([
      { offset: 0, length: 512 },
      { offset: 512, length: 512 },
      { offset: 1024, length: 176 },
    ])
    expect(planCertChunks(512)).toEqual([{ offset: 0, length: 512 }])
    expect(planCertChunks(1)).toEqual([{ offset: 0, length: 1 }])
    expect(() => planCertChunks(0)).toThrow(BleError)
    expect(() => planCertChunks(10, 0)).toThrow(BleError)
  })
})

describe('本地参数校验', () => {
  it('validateLinkHost：IPv4 与域名合法，非法形态被拒', () => {
    expect(validateLinkHost('192.168.1.10')).toBeNull()
    expect(validateLinkHost('ehome.example.com')).toBeNull()
    expect(validateLinkHost('localhost')).toBeNull()
    expect(validateLinkHost('')).toMatch(/请输入/)
    expect(validateLinkHost('256.1.1.1')).toMatch(/IPv4/)
    expect(validateLinkHost('ehome_1.example.com')).toBeNull()
    expect(validateLinkHost('bad host')).toMatch(/不合法/)
    expect(validateLinkHost('-bad.example.com')).toMatch(/不合法/)
    expect(validateLinkHost('a'.repeat(64))).toMatch(/63/)
    expect(validateLinkHost('a..b')).toMatch(/不合法/)
  })

  it('validateLinkPort：1~65535', () => {
    expect(validateLinkPort(1)).toBeNull()
    expect(validateLinkPort(8883)).toBeNull()
    expect(validateLinkPort('65535')).toBeNull()
    expect(validateLinkPort(0)).toMatch(/1~65535/)
    expect(validateLinkPort(65536)).toMatch(/1~65535/)
    expect(validateLinkPort('abc')).toMatch(/整数/)
    expect(validateLinkPort('')).toMatch(/请输入/)
  })

  it('validateWifiSsid / validateWifiPassword', () => {
    expect(validateWifiSsid('MyWiFi')).toBeNull()
    expect(validateWifiSsid('')).toMatch(/请输入/)
    expect(validateWifiSsid('x'.repeat(33))).toMatch(/32/)
    expect(validateWifiPassword('')).toBeNull() // 开放网络
    expect(validateWifiPassword('secret123')).toBeNull()
    expect(validateWifiPassword('short')).toMatch(/8~63/)
    expect(validateWifiPassword('a'.repeat(64))).toBeNull()
    expect(validateWifiPassword('a'.repeat(65))).toMatch(/8~63/)
  })
})
