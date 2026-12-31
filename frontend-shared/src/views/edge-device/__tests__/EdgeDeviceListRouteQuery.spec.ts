import { describe, expect, it, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { reactive } from 'vue'
import EdgeDeviceList from '@/views/edge-device/EdgeDeviceList.vue'
import type { EdgeDeviceListParams } from '@/api/edgeDevice'

const { mockGetList, routeHolder } = vi.hoisted(() => ({
  mockGetList: vi.fn<(params?: EdgeDeviceListParams) => Promise<{ items: unknown[]; total: number }>>(() => Promise.resolve({
    items: [{ id: 1, name: 'Device A', status: 'active', device_type: 'temp_humidity' }],
    total: 1,
  })),
  routeHolder: { route: undefined as any },
}))

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
  useRoute: () => routeHolder.route,
}))
vi.mock('@/api/edgeDevice', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/edgeDevice')>()
  return {
    ...actual,
    edgeDeviceApi: {
      ...actual.edgeDeviceApi,
      getList: mockGetList,
      getDeleted: vi.fn(() => Promise.resolve({ items: [], total: 0, page: 1, page_size: 20 })),
      getDataSummary: vi.fn(() => Promise.resolve({ target: null, sources: [] })),
    },
  }
})
vi.mock('@/api/channel', () => ({
  compactChannelList: () => [],
  channelApi: { getList: vi.fn(() => Promise.resolve([])) },
}))
vi.mock('@/api/deviceConfig', () => ({ deviceConfigApi: { getList: vi.fn(() => Promise.resolve({ list: [] })) } }))
vi.mock('@/api/parser', () => ({ parserApi: { getList: vi.fn(() => Promise.resolve([])) } }))
vi.mock('@/api/client', () => ({ default: { get: vi.fn(() => Promise.resolve({ data_count_today: 0 })) } }))
vi.mock('@/api/node', () => ({ nodeApi: { getCapabilities: vi.fn(() => Promise.resolve({ buses: {} })) } }))

function mountList() {
  return mount(EdgeDeviceList, {
    global: {
      stubs: {
        SkeletonCard: { template: '<div />' },
        EmptyState: { template: '<div />' },
        CountUp: { template: '<span />' },
      },
    },
  })
}

describe('EdgeDeviceList 深链 query 响应', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    routeHolder.route = reactive({ query: {} })
  })

  it('初始 ?search= 与 ?status= 生效', async () => {
    routeHolder.route.query = { search: 'bms', status: 'offline' }
    const wrapper = mountList()
    const vm = wrapper.vm as any
    expect(vm.searchKeyword).toBe('bms')
    expect(vm.statusFilter).toBe('offline')
    await flushPromises()
    // debouncedKeyword 初值与 routeSearch 对齐：首屏只发一次请求且带上 search，不再 300ms 后补发全量+筛选两次
    expect(mockGetList).toHaveBeenCalledTimes(1)
    expect(mockGetList.mock.calls[0][0]).toMatchObject({ page: 1, search: 'bms', status: 'offline' })
    await new Promise(resolve => setTimeout(resolve, 350))
    await flushPromises()
    expect(mockGetList).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('同页 query.search 变化经防抖下发 search 参数，非 string 归一化清空', async () => {
    const wrapper = mountList()
    const vm = wrapper.vm as any
    await flushPromises()
    vm.currentPage = 2

    routeHolder.route.query.search = 'modbus'
    await flushPromises()
    expect(vm.searchKeyword).toBe('modbus')
    await new Promise(resolve => setTimeout(resolve, 350))
    await flushPromises()
    expect(vm.currentPage).toBe(1)
    const lastCall = mockGetList.mock.calls.at(-1)?.[0]
    expect(lastCall).toMatchObject({ page: 1, search: 'modbus' })

    routeHolder.route.query.search = ['array-value']
    await flushPromises()
    expect(vm.searchKeyword).toBe('')
    wrapper.unmount()
  })

  it('同页 status 沿用白名单校验，非法值忽略', async () => {
    const wrapper = mountList()
    const vm = wrapper.vm as any
    await flushPromises()

    routeHolder.route.query.status = 'warning'
    await flushPromises()
    expect(vm.statusFilter).toBe('warning')

    routeHolder.route.query.status = 'not-a-status'
    await flushPromises()
    expect(vm.statusFilter).toBe('warning')

    // URL 清掉 status（如点侧栏回干净 /edge-device）时同步清空筛选
    routeHolder.route.query = {}
    await flushPromises()
    expect(vm.statusFilter).toBe('')
    wrapper.unmount()
  })
})
