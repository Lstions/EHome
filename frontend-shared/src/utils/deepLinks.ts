import type { RouteLocationRaw } from 'vue-router'

/** 数据面板支持的时间范围档位（与 DataPanel TIME_RANGE_VALUES 对齐）。 */
export type DataRange = '24h' | '7d' | '30d'

/**
 * 全站 URL 深链构建的唯一真值源。
 *
 * 页面跳转、搜索面板、列表页「查看数据 / 查看全部」等入口都从这里拿 RouteLocationRaw，
 * 避免各处手写 query 拼出参数名不一致或带空字符串的脏 URL。
 */
export const deepLinks = {
  page(path: string): RouteLocationRaw {
    return { path }
  },

  dataSourceTab(tab: 'overview' | 'groups'): RouteLocationRaw {
    return { path: '/data-sources', query: { tab } }
  },

  nodeList(filter?: { search?: string; status?: 'online' | 'offline'; action?: 'add' }): RouteLocationRaw {
    return { path: '/node', query: compactQuery(filter) }
  },

  /** 节点详情参数沿用前端惯例：物理序列号 node.node_id。 */
  nodeDetail(nodeId: string): RouteLocationRaw {
    return { path: `/node/${encodeURIComponent(nodeId)}` }
  },

  deviceList(filter?: { search?: string; status?: string }): RouteLocationRaw {
    return { path: '/edge-device', query: compactQuery(filter) }
  },

  /** 边缘设备详情与数据面板都使用设备数值主键 id。 */
  deviceDetail(id: number): RouteLocationRaw {
    return { path: `/edge-device/${id}` }
  },

  deviceData(deviceId: number, range: DataRange = '24h'): RouteLocationRaw {
    return { path: '/data', query: { device: String(deviceId), range } }
  },

  channelList(filter?: { search?: string; node?: string }): RouteLocationRaw {
    return { path: '/channel', query: compactQuery(filter) }
  },
}

/** 剔除空串、空白串和 undefined，避免生成 ?search= 这类空参数。 */
function compactQuery(
  filter?: Record<string, string | undefined>,
): Record<string, string> {
  const query: Record<string, string> = {}
  if (!filter) return query
  for (const [key, value] of Object.entries(filter)) {
    if (typeof value === 'string' && value.trim() !== '') query[key] = value.trim()
  }
  return query
}
