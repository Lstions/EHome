import { ACTION_CATALOG } from '../actionCatalog'
import { matchScore } from '../searchRank'
import type { SearchItem, SearchProvider } from '../searchTypes'

export const actionProvider: SearchProvider = {
  group: 'action',
  async search({ query, limit }): Promise<SearchItem[]> {
    const q = query.trim()
    // 空 query 时展示目录前几项作为快捷入口；非空只保留有匹配的动作
    const scored = ACTION_CATALOG
      .map(action => ({ action, score: q ? matchScore(q, action.title, action.aliases) : 1 }))
      .filter(entry => entry.score > 0)
      .sort((a, b) => b.score - a.score)

    return scored.slice(0, limit).map(({ action }) => ({
      id: 'action-' + action.title,
      group: 'action',
      kind: 'action',
      title: action.title,
      subtitle: action.subtitle,
      badge: '动作',
      to: action.to,
    }))
  },
}
