import { deepLinks } from '@/utils/deepLinks'
import { NAV_DESTINATIONS } from '@/views/layout/menuModel'
import { matchScore } from '../searchRank'
import type { SearchItem, SearchProvider } from '../searchTypes'

/**
 * 路径 → 别名表。标题严格取自 NAV_DESTINATIONS.title，别名覆盖旧 8 组关键词与常见口语叫法。
 * 菜单项增删改 path 时这里若漏配，只会少别名兜底，单测会用 title 反查保证全部导航项都覆盖。
 */
export const PAGE_ALIASES: Readonly<Record<string, readonly string[]>> = {
  '/dashboard': ['dashboard', '首页', '总览'],
  '/node': ['node', '节点列表'],
  '/edge-device': ['设备', 'device', '边缘设备列表'],
  '/channel': ['通道', 'channel'],
  '/device-configs': ['配置', 'config', '模板'],
  '/data-sources': ['数据来源', '数据源', 'source', '字段目录', '数据源总览'],
  '/data': ['数据', 'data', '历史数据'],
  '/alerts': ['告警', 'alert'],
  '/automation': ['自动化', 'automation', '策略'],
  '/notification-channels': ['通知', '通知通道', 'notification'],
  '/notification-deliveries': ['投递', '发送记录'],
  '/firmware': ['固件', 'firmware', '升级包'],
  '/monitor': ['监控', 'monitor'],
}

// 空 query 推荐 8 个最高频页面（而非机械取前 8 项，避开较少直接访问的配置模板/通知配置页）。
const DEFAULT_PAGE_PATHS = [
  '/dashboard',
  '/node',
  '/edge-device',
  '/channel',
  '/data',
  '/alerts',
  '/firmware',
  '/monitor',
] as const

const DEFAULT_PAGES = DEFAULT_PAGE_PATHS
  .map(path => NAV_DESTINATIONS.find(d => d.path === path))
  .filter((d): d is NonNullable<typeof d> => Boolean(d))

export const pageProvider: SearchProvider = {
  group: 'page',
  async search({ query, limit }): Promise<SearchItem[]> {
    const q = query.trim()
    const toItem = (dest: { path: string; title: string }): SearchItem => ({
      id: 'page-' + dest.path,
      group: 'page',
      kind: 'page',
      title: dest.title,
      badge: '页面',
      to: deepLinks.page(dest.path),
    })

    if (!q) return DEFAULT_PAGES.map(toItem)

    return NAV_DESTINATIONS
      .map(dest => ({ dest, score: matchScore(q, dest.title, PAGE_ALIASES[dest.path]) }))
      .filter(entry => entry.score > 0)
      .sort((a, b) => b.score - a.score)
      // 页面组给稍宽的上限，避免别名相近时把次优目标截掉
      .slice(0, Math.max(limit, 10))
      .map(entry => toItem(entry.dest))
  },
}
