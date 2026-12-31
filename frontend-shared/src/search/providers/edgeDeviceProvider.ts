import { edgeDeviceApi } from '@/api/edgeDevice'
import { deepLinks } from '@/utils/deepLinks'
import { getDeviceTypeLabel } from '@/utils/deviceType'
import { rankBy } from '../searchRank'
import type { SearchItem, SearchProvider } from '../searchTypes'

/**
 * 已知边界：后端 search 只对 LOWER(name) / LOWER(type) 做模糊匹配，不支持中文类型标签。
 * 因此中文标签只参与前端 rankBy 重排（后端按英文 type 命中时能排到前面），
 * 不能指望输入「温湿度」让后端直接筛出 temp_humidity 设备。
 *
 * 错误契约同 nodeProvider：内部不吞错，由上层 composable 统一捕获降级。
 */
export const edgeDeviceProvider: SearchProvider = {
  group: 'device',
  async search({ query, limit }): Promise<SearchItem[]> {
    const q = query.trim()
    if (!q) return []

    const res = await edgeDeviceApi.getList({ search: q, page: 1, page_size: limit })
    const items = rankBy(q, res.items, d => d.name, d => [d.device_type, getDeviceTypeLabel(d.device_type)])

    return items.map(device => ({
      id: 'device-data-' + device.id,
      group: 'device',
      kind: 'resource',
      title: device.name,
      subtitle: getDeviceTypeLabel(device.device_type) || device.device_type,
      badge: '数据',
      // 设备高频诉求是看实时/历史数据，回车直达数据面板；详情放在 secondaryTo 供次级快捷键进入
      to: deepLinks.deviceData(device.id),
      secondaryTo: deepLinks.deviceDetail(device.id),
      secondaryLabel: '详情',
    }))
  },
}
