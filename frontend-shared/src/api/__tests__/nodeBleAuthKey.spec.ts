import { beforeEach, describe, expect, it, vi } from 'vitest'

const mockClient = vi.hoisted(() => ({ get: vi.fn() }))
vi.mock('../client', () => ({ default: mockClient }))

import { isBleAuthKeyHex, nodeBleAuthKeyApi } from '../nodeBleAuthKey'

// GET /api/v1/nodes/:nodeId/ble-auth-key（后端 task-4 契约）：
// data:{node_id, ble_auth_key:"<32位hex>"}。页面拿到密钥前必须校验形态，
// 否则会把“接口未就绪/返回脱敏串”当成握手失败，现场无法判断该找谁。
describe('nodeBleAuthKeyApi', () => {
  beforeEach(() => vi.clearAllMocks())

  it('请求约定路径并返回 {node_id, ble_auth_key}', async () => {
    mockClient.get.mockResolvedValue({
      data: { node_id: 'node-1', ble_auth_key: '00112233445566778899aabbccddeeff' },
    })
    const result = await nodeBleAuthKeyApi.get('node-1')
    expect(mockClient.get).toHaveBeenCalledWith('/api/v1/nodes/node-1/ble-auth-key')
    expect(result.node_id).toBe('node-1')
    expect(result.ble_auth_key).toHaveLength(32)
  })

  it('node_id 做 URL 编码，空节点 ID 本地拒绝', async () => {
    mockClient.get.mockResolvedValue({
      data: { node_id: 'a/b', ble_auth_key: '00112233445566778899aabbccddeeff' },
    })
    await nodeBleAuthKeyApi.get('a/b')
    expect(mockClient.get).toHaveBeenCalledWith('/api/v1/nodes/a%2Fb/ble-auth-key')
    await expect(nodeBleAuthKeyApi.get('  ')).rejects.toThrow(/不能为空/)
    expect(mockClient.get).toHaveBeenCalledTimes(1)
  })

  it('isBleAuthKeyHex 只接受 32 位十六进制', () => {
    expect(isBleAuthKeyHex('00112233445566778899AABBCCDDEEFF')).toBe(true)
    expect(isBleAuthKeyHex('0011')).toBe(false)
    expect(isBleAuthKeyHex('zz'.repeat(16))).toBe(false)
    expect(isBleAuthKeyHex('')).toBe(false)
    expect(isBleAuthKeyHex(null)).toBe(false)
  })
})
