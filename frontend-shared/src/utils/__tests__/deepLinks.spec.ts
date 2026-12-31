import { describe, expect, it } from 'vitest'
import { deepLinks } from '../deepLinks'

describe('deepLinks 深链契约', () => {
  it('nodeList 剔除空值并保留有效筛选', () => {
    expect(deepLinks.nodeList({ search: ' abc ', status: undefined })).toEqual({ path: '/node', query: { search: 'abc' } })
    expect(deepLinks.nodeList({ action: 'add' })).toEqual({ path: '/node', query: { action: 'add' } })
    expect(deepLinks.nodeList()).toEqual({ path: '/node', query: {} })
  })
  it('nodeDetail 使用物理序列号 node_id', () => {
    expect(deepLinks.nodeDetail('F0F5BDFFFE02')).toEqual({ path: '/node/F0F5BDFFFE02' })
  })
  it('deviceData 生成带默认 range 的数据面板深链', () => {
    expect(deepLinks.deviceData(42)).toEqual({ path: '/data', query: { device: '42', range: '24h' } })
    expect(deepLinks.deviceData(7, '7d')).toEqual({ path: '/data', query: { device: '7', range: '7d' } })
  })
  it('deviceDetail / channelList / dataSourceTab', () => {
    expect(deepLinks.deviceDetail(3)).toEqual({ path: '/edge-device/3' })
    expect(deepLinks.channelList({ search: 'temp', node: '' })).toEqual({ path: '/channel', query: { search: 'temp' } })
    expect(deepLinks.dataSourceTab('groups')).toEqual({ path: '/data-sources', query: { tab: 'groups' } })
  })
})
