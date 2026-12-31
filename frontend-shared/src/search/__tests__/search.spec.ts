import { beforeEach, describe, expect, it, vi } from 'vitest'
import type { RouteLocationRaw } from 'vue-router'
import { NAV_DESTINATIONS } from '@/views/layout/menuModel'
import { deepLinks } from '@/utils/deepLinks'
import { createDefaultSearchProviders } from '../index'
import { matchScore, rankBy } from '../searchRank'
import { pageProvider } from '../providers/pageProvider'
import { actionProvider } from '../providers/actionProvider'
import { nodeProvider } from '../providers/nodeProvider'
import { edgeDeviceProvider } from '../providers/edgeDeviceProvider'
import { nodeApi } from '@/api/node'
import { edgeDeviceApi } from '@/api/edgeDevice'

vi.mock('@/api/node', () => ({
  nodeApi: { getList: vi.fn() },
}))

vi.mock('@/api/edgeDevice', () => ({
  edgeDeviceApi: { getList: vi.fn() },
}))

const mockedNodeList = vi.mocked(nodeApi.getList)
const mockedDeviceList = vi.mocked(edgeDeviceApi.getList)

/** 把本地 RouteLocationRaw 归一成 path + 排序后的 query 串，用于查重。 */
function locationKey(to: RouteLocationRaw): string {
  if (typeof to !== 'object' || !('path' in to) || !to.path) throw new Error('unexpected route location')
  const query = 'query' in to && to.query ? to.query : {}
  const entries = Object.entries(query).sort(([a], [b]) => a.localeCompare(b))
  return to.path + '?' + JSON.stringify(entries)
}

describe('matchScore', () => {
  it('全等 > 前缀 > 子串 > 不命中', () => {
    expect(matchScore('Node', 'node')).toBe(100)
    expect(matchScore('node', 'node-list')).toBe(80)
    expect(matchScore('node', 'my-node')).toBe(60)
    expect(matchScore('abc', '节点列表')).toBe(0)
    expect(matchScore('  节点  ', '节点列表')).toBe(80)
  })

  it('空 query 返回默认分，别名与主标题取最高分', () => {
    expect(matchScore('   ', '任意标题')).toBeGreaterThan(0)
    expect(matchScore('设备', '边缘设备', ['设备'])).toBe(100)
    expect(matchScore('边缘', '边缘设备', ['设备'])).toBe(80)
  })

  it('rankBy 稳定降序且绝不把后端已命中的项过滤掉', () => {
    const items = [
      { name: 'beta-1', sn: 'SN100' },
      { name: 'alpha', sn: 'SN200' },
      { name: 'beta-2', sn: 'SN300' },
    ]
    // beta-2 / beta-1 都含 beta，分数相同保持原先后顺序
    expect(rankBy('beta', items, i => i.name).map(i => i.sn)).toEqual(['SN100', 'SN300', 'SN200'])
    // 后端可能按 sn 命中，标题里根本没有 'SN100'，也必须保留
    const bySn = rankBy('SN100', items, i => i.name, i => [i.sn])
    expect(bySn).toHaveLength(3)
    expect(bySn[0].sn).toBe('SN100')
  })
})

describe('pageProvider', () => {
  it('NAV_DESTINATIONS 全部 13 项用各自 title 均可搜到且 title 一致', async () => {
    expect(NAV_DESTINATIONS).toHaveLength(13)
    for (const dest of NAV_DESTINATIONS) {
      const items = await pageProvider.search({ query: dest.title, limit: 10 })
      const hit = items.find(i => locationKey(i.to) === locationKey(deepLinks.page(dest.path)))
      expect(hit, `title=${dest.title} path=${dest.path}`).toBeTruthy()
      expect(hit!.title).toBe(dest.title)
    }
  })

  it('旧关键词都能命中正确目标', async () => {
    const cases: [string, string][] = [
      ['设备', '/edge-device'],
      ['数据', '/data'],
      ['配置', '/device-configs'],
      ['监控', '/monitor'],
      ['固件', '/firmware'],
      ['通道', '/channel'],
      ['仪表盘', '/dashboard'],
      ['节点', '/node'],
    ]
    for (const [keyword, path] of cases) {
      const items = await pageProvider.search({ query: keyword, limit: 10 })
      expect(items.some(i => locationKey(i.to) === locationKey(deepLinks.page(path))), keyword).toBe(true)
      expect(items[0].badge).toBe('页面')
    }
  })

  it('空 query 返回 8 个常用推荐页面，group/kind 一致', async () => {
    const items = await pageProvider.search({ query: '', limit: 10 })
    expect(items).toHaveLength(8)
    expect(items.every(i => i.group === 'page' && i.kind === 'page')).toBe(true)
  })
})

describe('actionProvider 与去重', () => {
  it('动作可搜到且与 pageProvider 结果的 path+query 不重复', async () => {
    const actions = await actionProvider.search({ query: '新建', limit: 10 })
    expect(actions.map(a => a.title)).toContain('新建节点')
    expect(actions.find(a => a.title === '新建节点')!.to).toEqual(deepLinks.nodeList({ action: 'add' }))

    const allActions = await actionProvider.search({ query: '', limit: 20 })
    const pages = await pageProvider.search({ query: '', limit: 20 })
    const pageKeys = new Set(pages.map(p => locationKey(p.to)))
    for (const a of allActions) {
      expect(pageKeys.has(locationKey(a.to))).toBe(false)
    }
    expect(allActions.length).toBeGreaterThanOrEqual(4)
    expect(allActions.length).toBeLessThanOrEqual(6)
  })
})

describe('nodeProvider', () => {
  beforeEach(() => {
    mockedNodeList.mockReset()
  })

  it('空 query 直接返回 [] 且不发请求', async () => {
    expect(await nodeProvider.search({ query: '  ', limit: 5 })).toEqual([])
    expect(mockedNodeList).not.toHaveBeenCalled()
  })

  it('按 node_id 物理序列号拼详情深链并做稳定重排', async () => {
    mockedNodeList.mockResolvedValue({
      total: 2, page: 1, page_size: 5,
      items: [
        { id: 11, node_id: 'SN002', name: '二号机房', model: 'X1' },
        { id: 22, node_id: 'SN001', name: '', model: '' },
      ],
    } as Awaited<ReturnType<typeof nodeApi.getList>>)

    const items = await nodeProvider.search({ query: 'SN001', limit: 5 })
    expect(mockedNodeList).toHaveBeenCalledWith({ search: 'SN001', page: 1, page_size: 5 })
    expect(items[0]).toMatchObject({
      id: 'node-detail-SN001',
      group: 'node',
      kind: 'resource',
      title: 'SN001',
      subtitle: 'SN001',
      badge: '节点',
      to: { path: '/node/SN001' },
    })
    expect(items[1].subtitle).toBe('SN002 · X1')
  })

  it('接口异常向上抛，不在 provider 内吞错', async () => {
    mockedNodeList.mockRejectedValue(new Error('network down'))
    await expect(nodeProvider.search({ query: 'abc', limit: 5 })).rejects.toThrow('network down')
  })
})

describe('edgeDeviceProvider', () => {
  beforeEach(() => {
    mockedDeviceList.mockReset()
  })

  it('空 query 不发请求', async () => {
    expect(await edgeDeviceProvider.search({ query: '', limit: 5 })).toEqual([])
    expect(mockedDeviceList).not.toHaveBeenCalled()
  })

  it('主 to 为 deviceData 深链，secondaryTo 为 deviceDetail 深链', async () => {
    mockedDeviceList.mockResolvedValue({
      total: 1, page: 1, page_size: 5,
      items: [{ id: 42, name: '大棚一号', device_type: 'temp_humidity' }],
    } as Awaited<ReturnType<typeof edgeDeviceApi.getList>>)

    const items = await edgeDeviceProvider.search({ query: '大棚', limit: 5 })
    expect(mockedDeviceList).toHaveBeenCalledWith({ search: '大棚', page: 1, page_size: 5 })
    expect(items).toEqual([{
      id: 'device-data-42',
      group: 'device',
      kind: 'resource',
      title: '大棚一号',
      subtitle: '温湿度传感器',
      badge: '数据',
      to: deepLinks.deviceData(42),
      secondaryTo: deepLinks.deviceDetail(42),
      secondaryLabel: '详情',
    }])
  })
})

describe('createDefaultSearchProviders', () => {
  it('顺序固定为 [page, action, node, device] 且与 provider.group 一致', async () => {
    const providers = createDefaultSearchProviders()
    expect(providers.map(p => p.group)).toEqual(['page', 'action', 'node', 'device'])
    mockedNodeList.mockResolvedValue({ total: 0, page: 1, page_size: 5, items: [] })
    mockedDeviceList.mockResolvedValue({ total: 0, page: 1, page_size: 5, items: [] })
    for (const p of providers) {
      const items = await p.search({ query: '节点', limit: 5 })
      expect(items.every(i => i.group === p.group)).toBe(true)
    }
  })
})
