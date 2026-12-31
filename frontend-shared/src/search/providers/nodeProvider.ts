import { nodeApi } from '@/api/node'
import { deepLinks } from '@/utils/deepLinks'
import { rankBy } from '../searchRank'
import type { SearchItem, SearchProvider } from '../searchTypes'

/**
 * 错误契约：provider 内部不吞错，请求失败直接 reject，由上层 composable 统一捕获并降级为空组，
 * 避免某个接口报错拖垮整个搜索面板或静默伪装成「无匹配节点」。
 */
export const nodeProvider: SearchProvider = {
  group: 'node',
  async search({ query, limit }): Promise<SearchItem[]> {
    const q = query.trim()
    // 空 query 不打后端，避免搜索框刚聚焦就刷出一屏无意义的节点列表
    if (!q) return []

    const res = await nodeApi.getList({ search: q, page: 1, page_size: limit })
    const items = rankBy(q, res.items, n => n.name, n => [n.node_id, n.model])

    return items.map(node => ({
      id: 'node-detail-' + node.node_id,
      group: 'node',
      kind: 'resource',
      title: node.name || node.node_id,
      subtitle: node.node_id + (node.model ? ' · ' + node.model : ''),
      badge: '节点',
      // 详情路由参数是物理序列号 node_id，不是数据库自增 id
      to: deepLinks.nodeDetail(node.node_id),
    }))
  },
}
