import { describe, expect, it, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { ElMessage } from 'element-plus'
import NodeList from '@/views/node/NodeList.vue'
import { describeNodeDeleteError } from '@/views/node/composables/useNodeList'
import pageSource from '@/views/node/NodeList.vue?raw'
import useNodeListSource from '@/views/node/composables/useNodeList.ts?raw'
import nodeGridCardSource from '@/views/node/components/NodeGridCard.vue?raw'
import nodeTableSource from '@/views/node/components/NodeTable.vue?raw'
import OTAForm from '@/components/forms/OTAForm.vue'
import type { NodeListParams } from '@/api/node'

/**
 * 2026-11-12 列表页纯搬移拆分后，**源码结构断言的读取对象 = 页面 + 搬出去的文件**：
 * 脚本逻辑进了 composables/useNodeList.ts，卡片/宽表两个自包含模板片段进了 components/。
 * 继续只读页面会让 toContain 直接变红，而 not.toContain 一类会变成**假绿**
 *（页面里根本没有该字符串了）。
 *
 * ⚠ 纪律：expect 的匹配条件一个字符都没改，只把「从哪个文件读」补全。
 * 页面排在最前，保持「页面模板里必须有 X」一类断言的原始口径不变。
 */
const source = [pageSource, useNodeListSource, nodeGridCardSource, nodeTableSource].join('\n')

// 显式标注 mock 签名: 无参 `vi.fn(() => ...)` 会把 `mock.calls` 推成 `[][]`
// (长度 0 的元组), 之后读 `calls[0][0]` 会报 TS2493。标注后 calls 是
// `[params?, force?][]`, 既能断言参数、也不需要任何 `as any`。
const BASE_PROFILES = [
  { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
  { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
]

const {
  mockFetchNodes,
  mockGetCachedList,
  mockPush,
  mockRouteQuery,
  mockProfileState,
  mockDeleteNode,
  mockConfirmDanger,
  mockFeedbackError,
} = vi.hoisted(() => ({
  mockFetchNodes: vi.fn<(params?: NodeListParams, force?: boolean) => Promise<void>>(() => Promise.resolve()),
  mockDeleteNode: vi.fn<
    (id: number | string, options?: { factoryReset?: boolean }) => Promise<{
      deleted?: boolean
      factory_reset?: 'performed' | 'skipped_offline'
    }>
  >(),
  mockConfirmDanger: vi.fn<(message: string, options?: unknown) => Promise<boolean>>(),
  mockFeedbackError: vi.fn<(message: string) => void>(),
  mockGetCachedList: vi.fn(() => ({
    items: [
      { id: 1, node_id: 'node-1', name: 'Collector-A', model: 'ESP32', platform: 'esp32c6', hw_profile: 'c6-n8', hw_source: 'reported', status: 'online' },
      { id: 2, node_id: 'node-2', name: 'Collector-B', model: 'RPi4', platform: 'esp32s3', hw_profile: 's3p-n16', hw_source: 'manual', status: 'offline' },
      { id: 3, node_id: 'node-3', name: 'Collector-C', model: 'ESP32', status: 'online' },
    ],
    total: 3,
  })),
  mockProfileState: {
    profiles: [
      { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
      { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
    ],
    catalogReady: true,
    loading: false,
    error: '',
    ensureLoaded: vi.fn(() => Promise.resolve()),
    retry: vi.fn(() => Promise.resolve()),
  } as {
    profiles: typeof BASE_PROFILES
    catalogReady: boolean
    loading: boolean
    error: string
    ensureLoaded: ReturnType<typeof vi.fn>
    retry: ReturnType<typeof vi.fn>
  },
  mockPush: vi.fn(),
  // `?action=add` 深链用例要在 mount 前改这个对象, 因此必须是可变的共享引用。
  mockRouteQuery: {} as Record<string, string>,
}))
vi.mock('vue-router', () => ({
  useRouter: () => ({ push: mockPush }),
  useRoute: () => ({ query: mockRouteQuery }),
}))
// 成功/失败文案要能被断言, 但不要把整个 element-plus 换掉 (ElDialog 等 stub 依赖它)。
// ElMessage 本体仍是**可调用函数**(feedback.error → ElMessage({...})), 只能挂钩子、
// 不能整体替换成对象 —— 否则 feedback 会抛 "ElMessage is not a function"。
vi.mock('element-plus', async (importOriginal) => {
  const actual = await importOriginal<typeof import('element-plus')>()
  return {
    ...actual,
    ElMessage: Object.assign((opts: unknown) => (actual.ElMessage as any)(opts), {
      success: vi.fn(),
      warning: vi.fn(),
      info: vi.fn(),
      error: vi.fn(),
    }),
  }
})
vi.mock('@/utils/feedback', () => {
  const feedbackMock = {
    confirmDanger: mockConfirmDanger,
    error: mockFeedbackError,
    handleError: vi.fn(),
    handleErrorWithContext: vi.fn(),
    success: vi.fn(),
    warning: vi.fn(),
    info: vi.fn(),
  }
  return {
    default: feedbackMock,
    feedback: feedbackMock,
    extractErrorMessage: vi.fn((_error: unknown, fallback = '操作失败') => fallback),
    RESPONSE_TIMEOUT_MESSAGE: '请求超时，请检查网络后重试',
    NETWORK_ERROR_MESSAGE: '网络连接失败，请检查网络后重试',
    focusDangerConfirmSafeSide: vi.fn(() => true),
  }
})
vi.mock('@/stores/node', () => ({
  useNodeStore: () => ({
    fetchNodes: mockFetchNodes,
    hasCachedList: vi.fn(() => true),
    hasFreshList: vi.fn(() => true),
    getCachedList: mockGetCachedList,
    deleteNode: mockDeleteNode,
  }),
}))
vi.mock('@/stores/websocket', () => ({ useWebSocketStore: () => ({ connected: false, subscribe: vi.fn(() => vi.fn()) }) }))
vi.mock('@/stores/deviceProfile', () => ({ useDeviceProfileStore: () => mockProfileState }))
vi.mock('@/events/events', () => ({ WS_EVENT: { NODE_STATUS: 'node_status' } }))
// OTAForm(生产组件) 挂载即拉固件列表: 不 mock 会真的发 HTTP, 用例不再自洽。
vi.mock('@/stores/firmware', () => ({ useFirmwareStore: () => ({ list: [], fetchList: vi.fn(() => Promise.resolve()) }) }))

const NodeProvisioningDialogStub = {
  name: 'NodeProvisioningDialog',
  props: ['modelValue', 'mode', 'nodeId'],
  emits: ['update:modelValue', 'added', 'reprovisioned'],
  template: '<div data-test="node-provisioning-dialog-stub" :data-open="String(modelValue)" :data-mode="mode" />',
}

const stubs = {
  SkeletonCard: { template: '<div data-testid="skeleton-card" />' },
  EmptyState: { template: '<div data-testid="empty-state" />' },
  CountUp: { template: '<span data-testid="count-up">{{ $attrs.value }}</span>' },
  NodeProvisioningDialog: NodeProvisioningDialogStub,
}

function mountList() {
  return mount(NodeList, { global: { stubs } })
}

describe('NodeList.vue', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    mockProfileState.profiles = [...BASE_PROFILES]
    mockProfileState.catalogReady = true
    mockProfileState.loading = false
    mockProfileState.error = ''
    for (const key of Object.keys(mockRouteQuery)) delete mockRouteQuery[key]
    mockDeleteNode.mockReset()
    mockDeleteNode.mockResolvedValue({ deleted: true, factory_reset: 'performed' })
    mockConfirmDanger.mockReset()
    mockConfirmDanger.mockResolvedValue(true)
  })

  it('renders the collector page, reads cache, and validates the list on mount', async () => {
    const wrapper = mountList()
    await flushPromises()
    expect(wrapper.find('.collector-page').exists()).toBe(true)
    expect(mockFetchNodes).toHaveBeenCalled()
    expect(wrapper.find('[data-testid="skeleton-card"]').exists()).toBe(false)
  })

  it('renders four summary cards without obsolete action or trend controls', async () => {
    const wrapper = mountList()
    await flushPromises()
    expect(wrapper.findAll('.stat-card')).toHaveLength(4)
    expect(wrapper.find('.stat-action').exists()).toBe(false)
    expect(wrapper.find('.stat-trend').exists()).toBe(false)
  })

  it('guards list requests and keeps explicit refresh errors observable', () => {
    expect(source).toContain('sequence !== listRequestSequence')
    expect(source).toContain('fetchNodes(false, true, true)')
    expect(source).toContain('节点已删除，但列表刷新失败')
    expect(source).toContain('nodes.value = nodes.value.filter')
  })

  it('uses search, status, profile filters and restores page one when filters reset', () => {
    expect(source).toContain('searchKeyword')
    expect(source).toContain('statusFilter')
    expect(source).toContain('profileFilter')
    expect(source).toContain('const filteredNodes = computed')
    expect(source).toContain('currentPage.value = 1')
    expect(source).not.toContain('modelFilter')
    expect(source).not.toContain('collector-model')
  })

  it('initializes query filters, offers grid/list views, and routes detail navigation', () => {
    expect(source).toContain("const viewMode = ref<'grid' | 'list'>('grid')")
    expect(source).toContain("router.push(`/node/${nodeId}`)")
    expect(source).toContain('route.query.search')
    expect(source).toContain('route.query.status')
  })

  it('wraps the wide table view with the mobile scroll container and hint', () => {
    // 移动端宽表（规范 §4.3.4.1 MUST）：表格必须包在 .mobile-table-wrapper 内并提供横滑提示
    expect(source).toContain('<div class="mobile-table-wrapper">')
    expect(source).toContain('<div class="mobile-table-hint">')
    // 容器必须真的包住 el-table，而不是只出现在注释里
    expect(/<div class="mobile-table-wrapper">[\s\S]*<el-table[\s\S]*<\/el-table>[\s\S]*<\/div>/.test(source)).toBe(true)
    // 操作列宽度收窄到能容纳"详情/删除"两个 2 字按钮（原 240px 在 390px 视口占 62%）
    expect(source).toContain('<el-table-column label="操作" width="120" fixed="right">')
    expect(source).not.toContain('<el-table-column label="操作" width="240" fixed="right">')
  })

  it('deletes through the danger confirm contract instead of a bare ElMessageBox', () => {
    // 危险确认（规范 §3.4.3 / §4.3.4 MUST）：删除节点必须带对象身份 + 不可逆影响，
    // 并走 feedback.confirmDanger（danger 确认键 + 焦点不落在破坏性按钮上）。
    expect(source).toContain('feedback.confirmDanger(')
    expect(source).toContain('此操作不可恢复')
    expect(source).toContain("confirmText: '删除'")
    expect(source).not.toContain('ElMessageBox')
    // 取消必须直接 return，不能继续执行删除
    expect(source).toContain('if (!confirmed) return')
  })

  it('删除节点：确认文案说明同步恢复出厂，在线成功提示设备已恢复出厂', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any
    mockDeleteNode.mockResolvedValueOnce({ deleted: true, factory_reset: 'performed' })
    await vm.handleDelete({ id: 1, node_id: 'node-1', name: 'Collector-A' })
    await flushPromises()

    expect(mockConfirmDanger).toHaveBeenCalledTimes(1)
    const confirmMessage = mockConfirmDanger.mock.calls[0][0]
    expect(confirmMessage).toContain('同步让设备恢复出厂')
    expect(confirmMessage).toContain('清除设备 WiFi、服务器与密钥配置并重启')
    expect(confirmMessage).toContain('设备在线时自动执行')
    expect(confirmMessage).toContain('离线时删除后需手动重置设备')
    expect(mockDeleteNode).toHaveBeenCalledWith(1, { factoryReset: true })
    expect(vi.mocked(ElMessage.success)).toHaveBeenCalledWith('节点已删除，设备已恢复出厂')
  })

  it('删除节点：设备离线时警告已删除但未执行恢复出厂，需手动重置', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any
    mockDeleteNode.mockResolvedValueOnce({ deleted: true, factory_reset: 'skipped_offline' })
    await vm.handleDelete({ id: 2, node_id: 'node-2', name: 'Collector-B' })
    await flushPromises()

    expect(mockDeleteNode).toHaveBeenCalledWith(2, { factoryReset: true })
    expect(vi.mocked(ElMessage.warning)).toHaveBeenCalledWith(
      '节点已删除；设备当前离线，未执行恢复出厂，请手动重置设备',
    )
    expect(vi.mocked(ElMessage.success)).not.toHaveBeenCalledWith('节点已删除，设备已恢复出厂')
  })

  it('删除节点：取消确认不调用删除接口', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any
    mockConfirmDanger.mockResolvedValueOnce(false)
    await vm.handleDelete({ id: 1, node_id: 'node-1', name: 'Collector-A' })
    expect(mockDeleteNode).not.toHaveBeenCalled()
    expect(mockFeedbackError).not.toHaveBeenCalled()
  })

  it('删除节点失败（设备拒绝/未确认）不删节点并显示明确中文提示', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any
    mockFetchNodes.mockClear()
    mockDeleteNode.mockRejectedValueOnce(
      Object.assign(new Error('device rejected'), {
        status: 409,
        errorCode: 'FACTORY_RESET_REJECTED',
      }),
    )
    await vm.handleDelete({ id: 1, node_id: 'node-1', name: 'Collector-A' })
    await flushPromises()

    expect(mockFeedbackError).toHaveBeenCalledTimes(1)
    expect(mockFeedbackError.mock.calls[0][0]).toContain('设备拒绝恢复出厂')
    expect(mockFeedbackError.mock.calls[0][0]).toContain('节点未删除')
    expect(mockFetchNodes).not.toHaveBeenCalled()
    expect(vm.filteredNodes).toHaveLength(3)
    expect(vi.mocked(ElMessage.success)).not.toHaveBeenCalledWith('节点已删除，设备已恢复出厂')
  })

  it('删除失败错误映射：设备拒绝/操作在途/未确认超时/服务端原因', () => {
    expect(describeNodeDeleteError({ status: 409 })).toContain('设备拒绝恢复出厂')
    expect(describeNodeDeleteError({ errorCode: 'FACTORY_RESET_IN_PROGRESS' })).toContain(
      '正在执行其他操作',
    )
    expect(describeNodeDeleteError({ status: 504 })).toContain('未在限定时间内确认恢复出厂')
    expect(
      describeNodeDeleteError({ status: 500, response: { data: { message: '内部错误' } } }),
    ).toContain('内部错误')
    expect(describeNodeDeleteError(new Error('boom'))).toContain('节点未删除')
  })

  it('derives summary stats and profile options from the device profile catalog', () => {
    expect(source).toContain('const stats = reactive')
    expect(source).toContain('const profileOptions = computed')
    expect(source).toContain('NODE_PROFILE_UNKNOWN_FILTER')
    expect(source).toContain("stats.online = list.filter(c => c.status === 'online').length")
  })

  // ── 负债 I-11: 真分页行为 (真实请求参数, 不是源码契约) ──

  it('I-11: 挂载时带分页参数请求第 1 页', async () => {
    mountList()
    await flushPromises()
    expect(mockFetchNodes).toHaveBeenCalled()
    expect(mockFetchNodes.mock.calls[0][0]).toMatchObject({ page: 1, page_size: 20 })
  })

  it('I-11: 翻页发 page=2 并重新取数 (服务端分页, 不是本地切片)', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any
    mockFetchNodes.mockClear()

    vm.currentPage = 2
    await vm.fetchNodes()
    await flushPromises()

    expect(mockFetchNodes).toHaveBeenCalledTimes(1)
    expect(mockFetchNodes.mock.calls[0][0]).toMatchObject({ page: 2, page_size: 20 })
  })

  it('I-11: 渲染接口返回的当前页, 不再本地切片 (total 驱动分页器)', async () => {
    // 后端说 total=57 但本页只给 3 条 —— 本地切片会渲染出错误行数或错误页数。
    mockGetCachedList.mockReturnValue({
      items: [
        { id: 1, node_id: 'n1', name: 'Collector-A', model: 'ESP32', platform: 'esp32c6', hw_profile: 'c6-n8', hw_source: 'reported', status: 'online' },
        { id: 2, node_id: 'n2', name: 'Collector-B', model: 'RPi4', platform: 'esp32s3', hw_profile: 's3p-n16', hw_source: 'manual', status: 'offline' },
        { id: 3, node_id: 'n3', name: 'Collector-C', model: 'ESP32', status: 'online' },
      ],
      total: 57,
    })
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any

    expect(vm.filteredNodes).toHaveLength(3)
    expect(vm.total).toBe(57)
  })

  it('I-11: 状态筛选重置 page=1 并作为服务端参数下发 (§3.2.6 MUST)', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any

    vm.currentPage = 3
    await vm.fetchNodes()
    await flushPromises()
    mockFetchNodes.mockClear()

    vm.statusFilter = 'online'
    await flushPromises()

    expect(vm.currentPage).toBe(1)
    // 改前 handleFilter 只重置 currentPage、**从不重新请求** —— 页码归 1 但数据是旧的。
    expect(mockFetchNodes.mock.calls.at(-1)![0]).toMatchObject({ page: 1, page_size: 20, status: 'online' })
  })

  it('I-11: 硬件档位筛选重置页码并作为服务端 profile 参数下发', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any

    vm.currentPage = 3
    await vm.fetchNodes()
    await flushPromises()
    mockFetchNodes.mockClear()

    vm.profileFilter = 'c6-n8'
    await flushPromises()

    expect(vm.currentPage).toBe(1)
    expect(mockFetchNodes.mock.calls.at(-1)![0]).toMatchObject({ page: 1, profile: 'c6-n8' })
  })

  it('I-11: 档位筛选合成「待识别（unknown）」选项并可下发 profile=unknown', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any
    expect(vm.profileOptions.map((o: any) => o.value)).toContain('unknown')
    expect(vm.profileOptions.map((o: any) => o.value)).toContain('c6-n8')
    expect(vm.profileOptions.find((o: any) => o.value === 'unknown')?.label).toContain('待识别')

    vm.currentPage = 2
    await vm.fetchNodes()
    await flushPromises()
    mockFetchNodes.mockClear()
    vm.profileFilter = 'unknown'
    await flushPromises()
    expect(vm.currentPage).toBe(1)
    expect(mockFetchNodes.mock.calls.at(-1)![0]).toMatchObject({ page: 1, profile: 'unknown' })
  })

  it('档位目录加载失败：禁用档位下拉并显示错误与重试（不渲染空下拉）', async () => {
    mockProfileState.catalogReady = false
    mockProfileState.error = '档位目录加载失败：Request failed with status code 404'
    mockProfileState.profiles = []
    const wrapper = mountList()
    await flushPromises()
    const errorBox = wrapper.find('[data-testid="node-profile-catalog-error"]')
    expect(errorBox.exists()).toBe(true)
    expect(errorBox.text()).toContain('档位目录加载失败')
    // 工具栏里的第二个 select 是硬件档位筛选；目录失败时必须 disabled
    const selects = wrapper.findAll('.toolbar-left select')
    expect(selects.length).toBeGreaterThanOrEqual(2)
    expect(selects[1].attributes('disabled')).toBeDefined()
    const retry = wrapper.findAll('button').find(b => b.text().includes('重试'))
    expect(retry).toBeTruthy()
    await retry!.trigger('click')
    await flushPromises()
    expect(mockProfileState.retry).toHaveBeenCalled()
  })

  it('I-11: 搜索变化重置页码并作为服务端 search 参数下发', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any

    vm.currentPage = 2
    await vm.fetchNodes()
    await flushPromises()
    mockFetchNodes.mockClear()

    vm.searchKeyword = 'collector-a'
    await new Promise(resolve => setTimeout(resolve, 350))
    await flushPromises()

    expect(vm.currentPage).toBe(1)
    expect(mockFetchNodes.mock.calls.at(-1)![0]).toMatchObject({ page: 1, search: 'collector-a' })
  })

  it('I-11: 清空筛选只触发一次取数且不残留筛选参数 (watch 收口)', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any

    vm.statusFilter = 'online'
    vm.profileFilter = 'c6-n8'
    vm.searchKeyword = 'collector'
    await new Promise(resolve => setTimeout(resolve, 350))
    await flushPromises()
    mockFetchNodes.mockClear()

    vm.clearFilters()
    await flushPromises()

    // 三个 ref 在同一 tick 内变更 → Vue 批处理成一次 watch 回调 → 一次取数。
    expect(mockFetchNodes).toHaveBeenCalledTimes(1)
    // 用 toEqual 钉死**恰好**只剩分页两项: toMatchObject 对多余字段视而不见,
    // 会漏掉"清空没清干净"。
    expect(mockFetchNodes.mock.calls[0][0]).toEqual({ page: 1, page_size: 20 })
  })

  it('I-11: 每页条数变化回到第 1 页 (原页在新页长下可能越界)', async () => {
    const wrapper = mountList()
    await flushPromises()
    const vm = wrapper.vm as any

    vm.currentPage = 5
    await vm.fetchNodes()
    await flushPromises()
    mockFetchNodes.mockClear()

    vm.pageSize = 50
    vm.handlePageSizeChange()
    await flushPromises()

    expect(vm.currentPage).toBe(1)
    expect(mockFetchNodes.mock.calls.at(-1)![0]).toMatchObject({ page: 1, page_size: 50 })
  })

  // ── A1: 节点页只有「添加节点」主入口（蓝牙配网弹窗），无手动注册入口 ──

  it('A1: 主按钮「添加节点」打开蓝牙配网弹窗，无手动注册入口', async () => {
    const wrapper = mountList()
    await flushPromises()
    expect(wrapper.find('.el-dialog').exists()).toBe(false)

    const primary = wrapper.find('[data-test="node-add-node"]')
    expect(primary, '工具栏必须有「添加节点」主按钮').toBeTruthy()
    expect(primary.text()).toContain('添加节点')
    await primary.trigger('click')
    await flushPromises()
    const provisioning = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(provisioning.exists()).toBe(true)
    expect(provisioning.props('modelValue')).toBe(true)
    expect(provisioning.props('mode')).toBe('add')
    expect(mockPush).not.toHaveBeenCalledWith('/device-provisioning')

    expect(wrapper.find('[data-test="node-manual-add"]').exists()).toBe(false)
    expect(wrapper.find('.el-dialog').exists()).toBe(false)
    expect(source).not.toContain('手动注册')
  })

  it('NodeProvisioningDialog 发出 added 后刷新节点列表', async () => {
    const wrapper = mountList()
    await flushPromises()
    const provisioning = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    mockFetchNodes.mockClear()
    provisioning.vm.$emit('added', 'F0F5BD02F35C')
    await flushPromises()
    expect(mockFetchNodes).toHaveBeenCalled()
    expect(mockFetchNodes.mock.calls.at(-1)?.[1]).toBe(true)
  })

  it('A1: 带 ?action=add 挂载即打开添加节点弹窗 (深链 query 现在真被消费)', async () => {
    mockRouteQuery.action = 'add'
    const wrapper = mountList()
    await flushPromises()
    const provisioning = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(provisioning.exists()).toBe(true)
    expect(provisioning.props('modelValue')).toBe(true)
    expect(provisioning.props('mode')).toBe('add')
    expect(source).toContain("route.query.action === 'add'")
  })

  // ── A4: 「升级」死入口 (改前 push('/firmware?node=X'), FirmwareManage 不消费) ──

  it('A4: 「升级」按钮打开本页 OTA 对话框, 且不再 push /firmware', async () => {
    const wrapper = mountList()
    await flushPromises()

    const otaButton = wrapper.findAll('button').find(b => b.text().includes('升级'))!
    expect(otaButton, '卡片操作区必须有「升级」按钮').toBeTruthy()
    await otaButton.trigger('click')
    await flushPromises()

    const dialog = wrapper.find('.el-dialog')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('OTA 固件升级')
    expect(mockPush).not.toHaveBeenCalled()
  })

  it('A4: OTA 对话框按 OTAForm 契约拿到该节点的 node_id / model / 当前版本', async () => {
    const wrapper = mountList()
    await flushPromises()

    const node = (wrapper.vm as any).filteredNodes[1]
    ;(wrapper.vm as any).handleQuickAction('ota', node)
    await flushPromises()

    const otaForm = wrapper.findComponent(OTAForm)
    expect(otaForm.exists()).toBe(true)
    expect(otaForm.props('visible')).toBe(true)
    expect(otaForm.props('collectorId')).toBe(node.node_id)
    expect(otaForm.props('hwProfile')).toBe('s3p-n16')
    expect(otaForm.props('hwSource')).toBe('manual')
    expect((otaForm.props() as unknown as Record<string, unknown>).collectorModel).toBeUndefined()
    // config/tab 分支保持原样: 那条 query 由 NodeOverview 消费, 不是本轮死入口。
    expect(source).toContain("router.push(`/node/${node.node_id}?tab=config`)")
  })
})
