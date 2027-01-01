import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { reactive } from 'vue'
import NodeList from '@/views/node/NodeList.vue'
import type { NodeListParams } from '@/api/node'

// 深链复用场景（列表页内点另一处入口跳到同路由不同 query）组件不会重新挂载，
// 因此 route.query 必须是响应式的，模拟真实 vue-router 对同页导航的原地更新。
const { mockFetchNodes, routeHolder, mockProfileState, mockReplace } = vi.hoisted(() => ({
  mockReplace: vi.fn(),
  mockFetchNodes: vi.fn<(params?: NodeListParams, force?: boolean) => Promise<void>>(() => Promise.resolve()),
  routeHolder: { route: undefined as any },
  mockProfileState: {
    profiles: [],
    catalogReady: true,
    loading: false,
    error: '',
    ensureLoaded: vi.fn(() => Promise.resolve()),
    retry: vi.fn(() => Promise.resolve()),
  },
}))

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn(), replace: mockReplace }),
  useRoute: () => routeHolder.route,
}))
vi.mock('@/api/node', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/node')>()
  return { ...actual, nodeApi: { ...actual.nodeApi, create: vi.fn() } }
})
vi.mock('element-plus', async (importOriginal) => {
  const actual = await importOriginal<typeof import('element-plus')>()
  return {
    ...actual,
    ElMessage: Object.assign(vi.fn(), { success: vi.fn(), warning: vi.fn(), info: vi.fn(), error: vi.fn() }),
  }
})
vi.mock('@/stores/node', () => ({
  useNodeStore: () => ({
    fetchNodes: mockFetchNodes,
    hasCachedList: vi.fn(() => true),
    hasFreshList: vi.fn(() => true),
    getCachedList: vi.fn(() => ({ items: [], total: 0 })),
  }),
}))
vi.mock('@/stores/websocket', () => ({ useWebSocketStore: () => ({ connected: false, subscribe: vi.fn(() => vi.fn()) }) }))
vi.mock('@/stores/deviceProfile', () => ({ useDeviceProfileStore: () => mockProfileState }))
vi.mock('@/events/events', () => ({ WS_EVENT: { NODE_STATUS: 'node_status' } }))
vi.mock('@/stores/firmware', () => ({ useFirmwareStore: () => ({ list: [], fetchList: vi.fn(() => Promise.resolve()) }) }))

function mountList() {
  return mount(NodeList, {
    global: {
      stubs: {
        SkeletonCard: { template: '<div />' },
        EmptyState: { template: '<div />' },
        CountUp: { template: '<span />' },
        NodeProvisioningDialog: { name: 'NodeProvisioningDialog', props: ['modelValue', 'mode'], template: '<div data-test="np-stub" />' },
      },
    },
  })
}

describe('NodeList 深链 query 响应', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    routeHolder.route = reactive({ query: {} })
  })

  afterEach(() => {
    routeHolder.route = reactive({ query: {} })
  })

  it('初始 ?search= 与 ?status= 生效并带入首次取数参数', async () => {
    routeHolder.route.query = { search: 'collector', status: 'online' }
    const wrapper = mountList()
    const vm = wrapper.vm as any
    expect(vm.searchKeyword).toBe('collector')
    expect(vm.statusFilter).toBe('online')
    await flushPromises()
    // debouncedSearch 初值与 searchKeyword 对齐，首屏一次请求即带上 search/status
    expect(mockFetchNodes).toHaveBeenCalledTimes(1)
    expect(mockFetchNodes.mock.calls[0][0]).toMatchObject({ page: 1, search: 'collector', status: 'online' })
    wrapper.unmount()
  })

  it('同页修改 route.query.search 走防抖链下发并重置页码，非 string 归一化为清空', async () => {
    const wrapper = mountList()
    const vm = wrapper.vm as any
    await flushPromises()
    vm.currentPage = 3
    mockFetchNodes.mockClear()

    routeHolder.route.query.search = 'alpha'
    await flushPromises()
    expect(vm.searchKeyword).toBe('alpha')
    // 未过 300ms 防抖前不发新请求（清空除外）
    expect(mockFetchNodes).not.toHaveBeenCalled()
    await new Promise(resolve => setTimeout(resolve, 350))
    await flushPromises()
    expect(vm.currentPage).toBe(1)
    expect(mockFetchNodes.mock.calls.at(-1)?.[0]).toMatchObject({ page: 1, search: 'alpha' })

    mockFetchNodes.mockClear()
    routeHolder.route.query.search = ['not-string']
    await flushPromises()
    expect(vm.searchKeyword).toBe('')
    await flushPromises()
    expect(mockFetchNodes.mock.calls.at(-1)?.[0]).not.toHaveProperty('search')
    wrapper.unmount()
  })

  it('同页 status 只接受 online/offline/空串，非法值忽略；action=add 只开不关', async () => {
    const wrapper = mountList()
    const vm = wrapper.vm as any
    await flushPromises()
    expect(vm.addDialogVisible).toBe(false)

    routeHolder.route.query.status = 'offline'
    await flushPromises()
    expect(vm.statusFilter).toBe('offline')
    routeHolder.route.query.status = 'invalid'
    await flushPromises()
    expect(vm.statusFilter).toBe('offline')
    routeHolder.route.query.status = ''
    await flushPromises()
    expect(vm.statusFilter).toBe('')

    routeHolder.route.query.action = 'add'
    await flushPromises()
    expect(vm.addDialogVisible).toBe(true)
    routeHolder.route.query.search = 'keep-open'
    routeHolder.route.query.action = ''
    await flushPromises()
    expect(vm.addDialogVisible).toBe(true)
    wrapper.unmount()
  })

  it('?action=add 弹窗关闭后清掉 URL action，便于下次再次触发新建动作', async () => {
    routeHolder.route.query = { action: 'add' }
    const wrapper = mountList()
    const vm = wrapper.vm as any
    await flushPromises()
    expect(vm.addDialogVisible).toBe(true)
    mockReplace.mockClear()
    vm.addDialogVisible = false
    await flushPromises()
    expect(mockReplace).toHaveBeenCalledWith({ query: {} })
    wrapper.unmount()
  })
})
