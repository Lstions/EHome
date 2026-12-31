import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { reactive } from 'vue'
import ChannelList from '@/views/channel/ChannelList.vue'

const { mockGetPage, routeHolder, NODES } = vi.hoisted(() => {
  const nodes = [
    { id: 1, node_id: 'F0F5BDFFFE02', name: 'Collector-A', status: 'online' },
    { id: 2, node_id: 'A1B2C3D4E5F6', name: 'Collector-B', status: 'offline' },
  ]
  return {
    mockGetPage: vi.fn<(params?: Record<string, unknown>) => Promise<{ items: any[]; total: number; page: number; page_size: number }>>(() => Promise.resolve({
      items: [
        { id: 1, node_id: 'F0F5BDFFFE02', name: 'I2C0_0x77', hardware_type: 'I2C' },
        { id: 2, node_id: 'A1B2C3D4E5F6', name: 'UART0', hardware_type: 'UART' },
      ],
      total: 2,
      page: 1,
      page_size: 20,
    })),
    routeHolder: { route: undefined as any },
    NODES: nodes,
  }
})

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
  useRoute: () => routeHolder.route,
}))
vi.mock('@/api/channel', () => ({
  CHANNEL_LIST_MAX_PAGE_SIZE: 200,
  NODE_FILTER_MAX_PAGE_SIZE: 200,
  channelApi: { getPage: mockGetPage, scan: vi.fn() },
}))
vi.mock('@/stores/node', () => ({
  useNodeStore: () => ({
    fetchNodes: vi.fn(() => Promise.resolve()),
    getCachedList: vi.fn(() => ({ items: NODES, total: NODES.length })),
  }),
}))

function lastParams() {
  const calls = mockGetPage.mock.calls
  return calls.at(-1)?.[0]
}

describe('ChannelList 深链 query 响应', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    routeHolder.route = reactive({ query: {} })
  })

  it('初始 ?search= 生效，且首屏只发一次 getPage（不与 onMounted 双发）', async () => {
    routeHolder.route.query = { search: 'UART' }
    const wrapper = mount(ChannelList)
    const vm = wrapper.vm as any
    expect(vm.searchKeyword).toBe('UART')
    await flushPromises()
    expect(mockGetPage).toHaveBeenCalledTimes(1)
    expect(vm.visibleChannels).toHaveLength(1)
    expect(vm.visibleChannels[0].name).toBe('UART0')
    wrapper.unmount()
  })

  it('同页修改 route.query.search 调用 handleSearch 重置页码并重新取数', async () => {
    const wrapper = mount(ChannelList)
    const vm = wrapper.vm as any
    await flushPromises()
    mockGetPage.mockClear()

    routeHolder.route.query.search = 'I2C'
    await flushPromises()
    expect(vm.searchKeyword).toBe('I2C')
    expect(vm.currentPage).toBe(1)
    expect(mockGetPage).toHaveBeenCalledTimes(1)

    // 值没变或再改成同值不重复触发
    routeHolder.route.query.search = 'I2C'
    await flushPromises()
    expect(mockGetPage).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('初始 ?node= 与同页 node 变化都更新 nodeFilter 并重新请求 node_id', async () => {
    routeHolder.route.query = { node: 'F0F5BDFFFE02' }
    const wrapper = mount(ChannelList)
    const vm = wrapper.vm as any
    await flushPromises()
    expect(vm.nodeFilter).toBe('F0F5BDFFFE02')
    expect(lastParams()?.node_id).toBe('F0F5BDFFFE02')

    mockGetPage.mockClear()
    routeHolder.route.query.node = 'A1B2C3D4E5F6'
    await flushPromises()
    expect(vm.nodeFilter).toBe('A1B2C3D4E5F6')
    expect(mockGetPage).toHaveBeenCalledTimes(1)
    expect(lastParams()?.node_id).toBe('A1B2C3D4E5F6')
    wrapper.unmount()
  })
})
