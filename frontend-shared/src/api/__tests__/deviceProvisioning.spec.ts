import { beforeEach, describe, expect, it, vi } from 'vitest'

const mockClient = vi.hoisted(() => ({
  get: vi.fn(),
  post: vi.fn(),
  delete: vi.fn(),
}))
vi.mock('../client', () => ({ default: mockClient }))

import {
  DEVICE_PROVISIONING_ERROR_CODES,
  DeviceProvisioningValidationError,
  INVALID_NAME,
  INVALID_NODE_ID,
  NODE_ALREADY_EXISTS,
  NODE_NOT_FOUND,
  PROVISIONING_UNAVAILABLE,
  describeDeviceProvisioningError,
  deviceProvisioningApi,
  extractAlreadyExistsNode,
  isNodeAlreadyExistsError,
  isNodeNotFoundError,
  isProvisioningUnavailableError,
  parseProvisioningBundle,
  parseProvisioningDefaults,
} from '../deviceProvisioning'

const KEY_HEX = '00112233445566778899aabbccddeeff'
const PSK_HEX = '00'.repeat(32)
const BUNDLE = {
  session_id: 7,
  node_id: 'F0F5BD02F35C',
  ble_auth_key: KEY_HEX,
  link_host: 'ehome.example.com',
  link_port: 8883,
  link_psk: PSK_HEX,
}
const NODE = { id: 3, node_id: 'F0F5BD02F35C', name: '一号节点', status: 'online' }

describe('deviceProvisioningApi.getDefaults', () => {
  beforeEach(() => vi.clearAllMocks())

  it('GET /device-provisioning/defaults 返回并校验 link_host/link_port', async () => {
    mockClient.get.mockResolvedValue({ data: { link_host: 'ehome.example.com', link_port: 8883 } })
    await expect(deviceProvisioningApi.getDefaults()).resolves.toEqual({
      link_host: 'ehome.example.com',
      link_port: 8883,
    })
    expect(mockClient.get).toHaveBeenCalledWith('/api/v1/device-provisioning/defaults')
  })

  it('默认服务器配置非法时严格拒绝（不把坏 host/port 带去配网）', () => {
    expect(() => parseProvisioningDefaults({ link_host: '', link_port: 8883 })).toThrow(/服务器地址/)
    expect(() => parseProvisioningDefaults({ link_host: 'ehome.example.com', link_port: 0 })).toThrow(/端口/)
    expect(() => parseProvisioningDefaults({ link_host: 'ehome.example.com', link_port: '8883' })).toThrow(/整数/)
    expect(() => parseProvisioningDefaults(null)).toThrow(DeviceProvisioningValidationError)
  })
})

describe('deviceProvisioningApi.lookup', () => {
  beforeEach(() => vi.clearAllMocks())

  it('GET /device-provisioning/lookup?node_id=：new / node 两态', async () => {
    mockClient.get.mockResolvedValueOnce({ data: { state: 'new' } })
    await expect(deviceProvisioningApi.lookup(' F0F5BD02F35C ')).resolves.toEqual({ state: 'new' })
    expect(mockClient.get).toHaveBeenCalledWith('/api/v1/device-provisioning/lookup', {
      params: { node_id: 'F0F5BD02F35C' },
    })

    mockClient.get.mockResolvedValueOnce({ data: { state: 'node', node: NODE } })
    await expect(deviceProvisioningApi.lookup('F0F5BD02F35C')).resolves.toEqual({
      state: 'node',
      node: NODE,
    })
  })

  it('旧 pending 状态/缺节点摘要/非法 node_id 均严格拒绝', async () => {
    mockClient.get.mockResolvedValueOnce({ data: { state: 'pending', claim: {} } })
    await expect(deviceProvisioningApi.lookup('node-1')).rejects.toMatchObject({ code: 'invalid-lookup' })
    mockClient.get.mockResolvedValueOnce({ data: { state: 'node' } })
    await expect(deviceProvisioningApi.lookup('node-1')).rejects.toMatchObject({ code: 'invalid-lookup' })
    await expect(deviceProvisioningApi.lookup('')).rejects.toMatchObject({ code: 'invalid-node-id' })
    for (const bad of ['a b', 'a#b', 'a=b', 'a'.repeat(33), '节点', 'a\u0001b']) {
      await expect(deviceProvisioningApi.lookup(bad), bad).rejects.toMatchObject({ code: 'invalid-node-id' })
    }
  })

  it('node_id 校验与后端 ValidateKeyIdentity 一致：允许 1~32 位可打印 ASCII（除 # 与 =）', async () => {
    mockClient.get.mockResolvedValue({ data: { state: 'new' } })
    for (const good of ['a/b', 'node:1', 'A.B_C-D', '~!$%&()*+,;?@[]^{}|', 'x'.repeat(32)]) {
      await expect(deviceProvisioningApi.lookup(good), good).resolves.toEqual({ state: 'new' })
    }
    await expect(deviceProvisioningApi.lookup('x'.repeat(33))).rejects.toMatchObject({ code: 'invalid-node-id' })
  })
})

describe('deviceProvisioningApi sessions / nodeBundle', () => {
  beforeEach(() => vi.clearAllMocks())

  it('POST /device-provisioning/sessions {node_id,name?} → session_id + 配网材料', async () => {
    mockClient.post.mockResolvedValue({ data: BUNDLE })
    const result = await deviceProvisioningApi.createSession('F0F5BD02F35C', ' 一号节点 ')
    expect(mockClient.post).toHaveBeenCalledWith('/api/v1/device-provisioning/sessions', {
      node_id: 'F0F5BD02F35C',
      name: '一号节点',
    })
    expect(result.session_id).toBe(7)
    expect(result.ble_auth_key).toBe(KEY_HEX)
    expect(result.link_psk).toBe(PSK_HEX)
  })

  it('名称留空不发 name；名称按字符（code point）≤64 本地校验；材料缺 session_id 拒绝', async () => {
    mockClient.post.mockResolvedValueOnce({ data: { ...BUNDLE, name: undefined } })
    await deviceProvisioningApi.createSession('node-1')
    expect(mockClient.post).toHaveBeenCalledWith('/api/v1/device-provisioning/sessions', { node_id: 'node-1' })
    await expect(deviceProvisioningApi.createSession('node-1', 'x'.repeat(65))).rejects.toMatchObject({
      code: 'invalid-name',
    })
    // 64 个中文字符/emoji（UTF-16 码元或 UTF-8 字节都会超 64，但按字符恰好 64）应放行。
    for (const name of ['汉'.repeat(64), '😀'.repeat(64)]) {
      mockClient.post.mockResolvedValueOnce({ data: BUNDLE })
      await expect(deviceProvisioningApi.createSession('node-1', name), name).resolves.toMatchObject({
        session_id: 7,
      })
    }
    await expect(deviceProvisioningApi.createSession('node-1', '汉'.repeat(65))).rejects.toMatchObject({
      code: 'invalid-name',
    })
    await expect(deviceProvisioningApi.createSession('node-1', '😀'.repeat(65))).rejects.toMatchObject({
      code: 'invalid-name',
    })
    mockClient.post.mockResolvedValueOnce({ data: { ...BUNDLE, session_id: undefined } })
    await expect(deviceProvisioningApi.createSession('node-1')).rejects.toThrow(/session_id/)
  })

  it('bundle 严格校验 hex 长度(32/64)、host/port；不合法即拒绝', async () => {
    const cases: Array<[Record<string, unknown>, RegExp]> = [
      [{ ...BUNDLE, ble_auth_key: '00'.repeat(15) }, /32 位十六进制/],
      [{ ...BUNDLE, link_psk: '00'.repeat(31) }, /64 位十六进制/],
      [{ ...BUNDLE, link_host: 'bad host' }, /服务器地址/],
      [{ ...BUNDLE, link_port: 0 }, /端口/],
      [{ ...BUNDLE, link_port: '8883' }, /整数/],
    ]
    for (const [payload, pattern] of cases) {
      mockClient.post.mockResolvedValueOnce({ data: payload })
      await expect(deviceProvisioningApi.createSession('node-1'), JSON.stringify(payload)).rejects.toThrow(pattern)
    }
    expect(parseProvisioningBundle(BUNDLE, { requireSessionId: true }).session_id).toBe(7)
    expect(() => parseProvisioningBundle({ ...BUNDLE, ble_auth_key: 'x' }, {})).toThrow(DeviceProvisioningValidationError)
  })

  it('DELETE /device-provisioning/sessions/:id 仅接受 {released:true}（失败自动释放）', async () => {
    mockClient.delete.mockResolvedValue({ data: { released: true } })
    await deviceProvisioningApi.releaseSession(7)
    expect(mockClient.delete).toHaveBeenCalledWith('/api/v1/device-provisioning/sessions/7')
    mockClient.delete.mockResolvedValueOnce({ data: { released: false } })
    await expect(deviceProvisioningApi.releaseSession(7)).rejects.toMatchObject({ code: 'invalid-session' })
    await expect(deviceProvisioningApi.releaseSession(0)).rejects.toMatchObject({ code: 'invalid-session-id' })
  })

  it('nodeBundle：POST /nodes/:id/provisioning-bundle（不要求 session_id，编码 node_id）', async () => {
    const { session_id: _sessionId, ...nodeOnly } = BUNDLE
    mockClient.post.mockResolvedValue({ data: nodeOnly })
    const result = await deviceProvisioningApi.nodeBundle('node:1')
    expect(mockClient.post).toHaveBeenCalledWith('/api/v1/nodes/node%3A1/provisioning-bundle')
    expect(result.node_id).toBe('F0F5BD02F35C')
    expect(result.session_id).toBeUndefined()
  })
})

describe('错误码与中文提示（不再出现认领/待配网概念）', () => {
  it('isNodeAlreadyExistsError / isNodeNotFoundError / isProvisioningUnavailableError 判定', () => {
    expect(isNodeAlreadyExistsError({ status: 409, errorCode: NODE_ALREADY_EXISTS })).toBe(true)
    expect(isNodeAlreadyExistsError({ status: 409 })).toBe(true)
    expect(isNodeAlreadyExistsError({ status: 400 })).toBe(false)
    expect(isNodeNotFoundError({ status: 404, errorCode: NODE_NOT_FOUND })).toBe(true)
    expect(isNodeNotFoundError({ status: 404 })).toBe(true)
    expect(isProvisioningUnavailableError({ status: 503, errorCode: PROVISIONING_UNAVAILABLE })).toBe(true)
    expect(isProvisioningUnavailableError({ status: 500 })).toBe(false)
    expect(DEVICE_PROVISIONING_ERROR_CODES[NODE_ALREADY_EXISTS]).toBe(NODE_ALREADY_EXISTS)
  })

  it('describeDeviceProvisioningError：409/404/503 与新错误码给出可执行中文', () => {
    expect(describeDeviceProvisioningError({ status: 409, errorCode: NODE_ALREADY_EXISTS })).toContain('已是节点')
    expect(describeDeviceProvisioningError({ status: 404, errorCode: NODE_NOT_FOUND })).toContain('节点不存在')
    const unavailable = describeDeviceProvisioningError({ status: 503, errorCode: PROVISIONING_UNAVAILABLE })
    expect(unavailable).toContain('暂不可用')
    expect(unavailable).toContain('服务器')
    expect(describeDeviceProvisioningError({ status: 400, errorCode: INVALID_NODE_ID })).toContain('node_id 非法')
    expect(describeDeviceProvisioningError({ status: 400, errorCode: INVALID_NAME })).toContain('设备名称非法')
    for (const text of [
      describeDeviceProvisioningError({ status: 409 }),
      describeDeviceProvisioningError({ status: 404 }),
      describeDeviceProvisioningError({ status: 503 }),
    ]) {
      for (const banned of ['认领', '待配网', '过期', '继续配网', '设备接入']) {
        expect(text).not.toContain(banned)
      }
    }
    expect(describeDeviceProvisioningError(new Error('boom'))).toBe('boom')
    expect(describeDeviceProvisioningError(null, '兜底')).toBe('兜底')
  })

  it('无服务端响应的超时/断网收敛为中文文案，不直接透出 axios 英文', () => {
    const timeoutByCode = describeDeviceProvisioningError({
      code: 'ECONNABORTED',
      message: 'timeout of 10000ms exceeded',
    })
    expect(timeoutByCode).toContain('请求超时')
    expect(timeoutByCode).not.toContain('timeout of')
    const timeoutByMessage = describeDeviceProvisioningError({
      message: 'timeout of 10000ms exceeded',
    })
    expect(timeoutByMessage).toContain('请求超时')
    expect(timeoutByMessage).not.toContain('timeout of')
    expect(describeDeviceProvisioningError({ code: 'ETIMEDOUT', message: 'socket timeout' })).toContain(
      '请求超时',
    )
    const networkByCode = describeDeviceProvisioningError({ code: 'ERR_NETWORK', message: 'Network Error' })
    expect(networkByCode).toContain('网络连接失败')
    expect(networkByCode).not.toContain('Network Error')
    const networkByMessage = describeDeviceProvisioningError({ message: 'Network Error' })
    expect(networkByMessage).toContain('网络连接失败')
    expect(networkByMessage).not.toContain('Network Error')
    // 有服务端响应时仍保留后端原因（不被传输层规则覆盖）。
    expect(describeDeviceProvisioningError({ status: 500, message: '后端内部错误' })).toBe('后端内部错误')
  })

  it('extractAlreadyExistsNode 从 409 响应 data.node 提取节点摘要', () => {
    const error = {
      status: 409,
      errorCode: NODE_ALREADY_EXISTS,
      response: { data: { code: 409, message: 'node exists', data: { node: NODE } } },
    }
    expect(extractAlreadyExistsNode(error)).toEqual(NODE)
    expect(extractAlreadyExistsNode({ status: 409, response: { data: {} } })).toBeNull()
    expect(extractAlreadyExistsNode(new Error('x'))).toBeNull()
  })
})

