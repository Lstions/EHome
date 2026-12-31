export * from './searchTypes'

import { actionProvider } from './providers/actionProvider'
import { edgeDeviceProvider } from './providers/edgeDeviceProvider'
import { nodeProvider } from './providers/nodeProvider'
import { pageProvider } from './providers/pageProvider'
import type { SearchProvider } from './searchTypes'

/**
 * 默认搜索 providers。数组顺序即 UI 分组渲染顺序（页面 → 动作 → 节点 → 设备），不可随意调换。
 */
export function createDefaultSearchProviders(): SearchProvider[] {
  return [pageProvider, actionProvider, nodeProvider, edgeDeviceProvider]
}
