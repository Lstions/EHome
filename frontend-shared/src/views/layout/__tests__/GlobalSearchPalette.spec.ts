import { afterEach, beforeEach, describe, expect, it, vi, type Mock } from 'vitest'
import { mount, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import type { SearchGroupKey, SearchItem, SearchProvider } from '@/search'
import CommandPaletteDialog from '@/views/layout/components/CommandPaletteDialog.vue'
import GlobalSearch from '@/views/layout/components/GlobalSearch.vue'
import MainLayout from '@/views/layout/MainLayout.vue'

const { mockPush, providersState } = vi.hoisted(() => ({
  mockPush: vi.fn(),
  providersState: { providers: [] as unknown[] },
}))

vi.mock('@/search', () => ({
  createDefaultSearchProviders: () => providersState.providers,
}))

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: mockPush }),
  useRoute: () => ({ path: '/dashboard', query: {} }),
}))

// MainLayout 挂载所需的最小依赖 mock（与 MainLayoutKeyboardNav 同口径）
vi.mock('@/composables/useResponsive', async () => {
  const { ref } = await import('vue')
  return {
    useResponsive: () => ({
      isMobile: ref(false),
      isTablet: ref(false),
      isDesktop: ref(true),
      width: ref(1280),
    }),
  }
})

vi.mock('@/stores/user', () => ({
  useUserStore: () => ({ userInfo: { username: 'Tester', email: 't@example.com' }, logout: vi.fn(() => Promise.resolve()) }),
}))
vi.mock('@/stores/ui', () => ({
  useUIStore: () => ({ sidebarCollapsed: false, toggleSidebar: vi.fn() }),
}))
vi.mock('@/stores/websocket', () => ({
  useWebSocketStore: () => ({
    connected: false,
    isAuthenticated: true,
    sessionInvalidated: false,
    isCurrentSessionInvalidated: () => false,
    authInvalidationNonce: 0,
    reconnectWithFreshSession: vi.fn(),
    connect: vi.fn(),
    disconnect: vi.fn(),
    subscribe: vi.fn(() => vi.fn()),
    onConnected: vi.fn(() => vi.fn()),
  }),
}))
vi.mock('@/stores/node', () => ({ useNodeStore: () => ({ fetchNodes: vi.fn(() => Promise.resolve()) }) }))
vi.mock('@/stores/deviceProfile', () => ({ useDeviceProfileStore: () => ({ ensureLoaded: vi.fn(() => Promise.resolve()) }) }))
vi.mock('@/stores/edgeDevice', () => ({ useEdgeDeviceStore: () => ({ fetchList: vi.fn(() => Promise.resolve()) }) }))
vi.mock('@/api/notification', () => ({
  getNotifications: vi.fn(() => Promise.resolve([])),
  getUnreadCount: vi.fn(() => Promise.resolve(0)),
  markAsRead: vi.fn(() => Promise.resolve()),
  markAllAsRead: vi.fn(() => Promise.resolve()),
}))
vi.mock('@/router/routeLoaders', () => ({ preloadPrimaryRoutes: vi.fn(() => Promise.resolve([])) }))
vi.mock('@/utils/feedback', () => ({
  default: { success: vi.fn(), info: vi.fn(), warning: vi.fn(), error: vi.fn(), handleError: vi.fn(), confirmDanger: vi.fn(() => Promise.resolve(true)) },
}))
vi.mock('@/utils/logger', () => ({ logger: { debug: vi.fn(), info: vi.fn(), warn: vi.fn(), error: vi.fn() } }))
vi.mock('element-plus', () => ({
  ElMessage: Object.assign(vi.fn(), { success: vi.fn(), error: vi.fn(), warning: vi.fn(), info: vi.fn() }),
  ElMessageBox: { confirm: vi.fn() },
  ElNotification: vi.fn(() => ({ close: vi.fn() })),
}))
vi.mock('@/components/common/ThemeSwitch.vue', () => ({ default: { template: '<div class="theme-switch-stub" />' } }))

const item = (id: string, group: SearchGroupKey, title: string, extra: Partial<SearchItem> = {}): SearchItem => ({
  id,
  group,
  kind: group === 'node' || group === 'device' ? 'resource' : 'action',
  title,
  to: { path: `/open/${id}` },
  ...extra,
})

let pageSearch: Mock<SearchProvider['search']>
let actionSearch: Mock<SearchProvider['search']>
let nodeSearch: Mock<SearchProvider['search']>
let deviceSearch: Mock<SearchProvider['search']>

const makeFakeProviders = (): SearchProvider[] => {
  pageSearch = vi.fn<SearchProvider['search']>(async ({ query }) => query.trim()
    ? [item('page-match', 'page', `页面-${query}`, { to: { path: '/page-match' } })]
    : [item('page-home', 'page', '仪表盘', { to: { path: '/dashboard' } }), item('page-node', 'page', '节点列表', { to: { path: '/node' } })])
  actionSearch = vi.fn<SearchProvider['search']>(async ({ query }) => [
    item('action-default', 'action', `动作-${query.trim() || '默认'}`, { to: { path: '/action-run' } }),
  ])
  nodeSearch = vi.fn<SearchProvider['search']>(async ({ query }) => query.trim()
    ? [
        item('node-a', 'node', '一号节点', {
          to: { path: '/node/N1/data' },
          secondaryTo: { path: '/node/N1' },
          secondaryLabel: '节点详情',
        }),
        item('node-b', 'node', '二号节点', { to: { path: '/node/N2/data' } }),
      ]
    : [])
  deviceSearch = vi.fn<SearchProvider['search']>(async ({ query }) => query.trim()
    ? [item('dev-a', 'device', '边缘盒子A', { to: { path: '/edge-device/D1/data' }, secondaryTo: { path: '/edge-device/D1' } })]
    : [])

  return [
    { group: 'page', search: pageSearch },
    { group: 'action', search: actionSearch },
    { group: 'node', search: nodeSearch },
    { group: 'device', search: deviceSearch },
  ]
}

/** 直接派发原生 KeyboardEvent，确保 isComposing / altKey 等字段跨 DOM 实现稳定 */
const fireKeydown = async (target: Element | Document, init: KeyboardEventInit & { isComposing?: boolean }) => {
  const event = new KeyboardEvent('keydown', { bubbles: true, cancelable: true, ...init })
  if (init.isComposing !== undefined) {
    Object.defineProperty(event, 'isComposing', { value: init.isComposing })
  }
  target.dispatchEvent(event)
  await nextTick()
}

const advance = async (ms: number) => {
  await vi.advanceTimersByTimeAsync(ms)
  await nextTick()
}

const activeRowId = (wrapper: VueWrapper) => wrapper.find('.palette-item.is-active').attributes('data-item-id')

describe('GlobalSearch 与 CommandPaletteDialog', () => {
  beforeEach(() => {
    vi.useFakeTimers()
    setActivePinia(createPinia())
    vi.clearAllMocks()
    document.body.innerHTML = ''
    providersState.providers = makeFakeProviders()
  })

  afterEach(() => {
    vi.useRealTimers()
    document.body.innerHTML = ''
  })

  it('GlobalSearch 渲染带快捷键提示的原生触发按钮，点击 emit open', async () => {
    const wrapper = mount(GlobalSearch)
    const root = wrapper.find('button.global-search')
    expect(root.exists()).toBe(true)
    expect(root.attributes('type')).toBe('button')
    expect(root.attributes('aria-label')).toBe('快速跳转')
    expect(wrapper.find('input').exists()).toBe(false)
    expect(wrapper.find('.global-search-placeholder').text()).toBe('快速跳转 / 搜索设备、节点…')
    expect(['⌘K', 'Ctrl K']).toContain(wrapper.find('kbd.search-kbd').text())

    await root.trigger('click')
    expect(wrapper.emitted('open')).toHaveLength(1)
    wrapper.unmount()
  })

  it('弹窗打开即展示本地默认候选并聚焦输入框，输入后渲染远程分组与列表页兜底', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
    })
    await advance(20)

    expect(pageSearch).toHaveBeenCalledTimes(1)
    expect(nodeSearch).not.toHaveBeenCalled()
    expect(document.activeElement).toBe(wrapper.find('input.el-input__inner').element)

    const initialIds = wrapper.findAll('.palette-item').map(n => n.attributes('data-item-id'))
    expect(initialIds).toEqual(['page-home', 'page-node', 'action-default'])

    await wrapper.find('input.el-input__inner').setValue('节点')
    // 本地同步重算、远程还在防抖窗口内
    expect(nodeSearch).not.toHaveBeenCalled()
    await advance(0)
    expect(wrapper.find('.palette-item[data-item-id="page-match"]').exists()).toBe(true)
    const fallbackGroup = wrapper.find('.palette-group[data-group="fallback"]')
    expect(fallbackGroup.exists()).toBe(true)
    expect(fallbackGroup.text()).toContain('在列表页中筛选')
    expect(fallbackGroup.text()).toContain('在节点列表中搜索 “节点”')

    await advance(300)
    expect(nodeSearch).toHaveBeenCalledTimes(1)
    expect(wrapper.find('.palette-group[data-group="node"]').exists()).toBe(true)
    expect(wrapper.find('.palette-group[data-group="device"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('↑↓ 环绕移动高亮（与渲染顺序一致）并按 Enter 执行主跳转、emit 关闭', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
    })
    await advance(0)
    await wrapper.find('input.el-input__inner').setValue('节点')
    await advance(300)

    // 顺序：page-match(0), action-default(1), node-a(2), node-b(3), dev-a(4), fallback-node(5), fallback-device(6)
    expect(activeRowId(wrapper)).toBe('page-match')
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'ArrowDown' })
    expect(activeRowId(wrapper)).toBe('action-default')
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'ArrowUp' })
    expect(activeRowId(wrapper)).toBe('page-match')
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'ArrowUp' })
    expect(activeRowId(wrapper)).toBe('fallback-device-节点')
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'ArrowDown' })
    expect(activeRowId(wrapper)).toBe('page-match')

    // 所有非 active 行 aria-selected 为 false，active 行为 true
    expect(wrapper.findAll('.palette-item[aria-selected="true"]')).toHaveLength(1)

    await fireKeydown(wrapper.find('.command-palette').element, { key: 'Enter' })
    expect(mockPush).toHaveBeenCalledTimes(1)
    expect(mockPush).toHaveBeenCalledWith({ path: '/page-match' })
    expect(wrapper.emitted('update:modelValue')?.some(args => args[0] === false)).toBe(true)
    expect((wrapper.find('input.el-input__inner').element as HTMLInputElement).value).toBe('')
    wrapper.unmount()
  })

  it('输入法组词 Enter 不跳转，Alt+Enter 在存在 secondaryTo 时执行次级动作', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
    })
    await advance(0)
    await wrapper.find('input.el-input__inner').setValue('节点')
    await advance(300)

    // 移到 node-a（index 2）
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'ArrowDown' })
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'ArrowDown' })
    expect(activeRowId(wrapper)).toBe('node-a')

    await fireKeydown(wrapper.find('.command-palette').element, { key: 'Enter', isComposing: true })
    expect(mockPush).not.toHaveBeenCalled()
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()

    await fireKeydown(wrapper.find('.command-palette').element, { key: 'Enter', altKey: true })
    expect(mockPush).toHaveBeenCalledTimes(1)
    expect(mockPush).toHaveBeenCalledWith({ path: '/node/N1' })
    expect(wrapper.emitted('update:modelValue')?.some(args => args[0] === false)).toBe(true)
    wrapper.unmount()
  })

  it('次级按钮与主按钮是兄弟节点，点击次级按钮触发 secondaryTo 且不触发主跳转', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
    })
    await advance(0)
    await wrapper.find('input.el-input__inner').setValue('节点')
    await advance(300)

    const row = wrapper.find('.palette-item[data-item-id="node-a"]')
    const mainBtn = row.find('button.item-main')
    const secondaryBtn = row.find('button.item-secondary')
    expect(mainBtn.exists()).toBe(true)
    expect(secondaryBtn.exists()).toBe(true)
    expect(secondaryBtn.element.parentElement).toBe(row.element)
    expect(mainBtn.element.parentElement).toBe(row.element)
    expect(mainBtn.find('button').exists()).toBe(false)
    expect(secondaryBtn.text()).toBe('节点详情')

    await secondaryBtn.trigger('click')
    expect(mockPush).toHaveBeenCalledTimes(1)
    expect(mockPush).toHaveBeenCalledWith({ path: '/node/N1' })
    expect(mockPush).not.toHaveBeenCalledWith({ path: '/node/N1/data' })
    wrapper.unmount()
  })

  it('焦点在行内次级按钮上按 Enter 交给原生 click，不被外层劫持成高亮项', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
    })
    await advance(0)
    await wrapper.find('input.el-input__inner').setValue('节点')
    await advance(300)
    expect(activeRowId(wrapper)).toBe('page-match')

    const secondaryBtn = wrapper.find('.palette-item[data-item-id="node-a"] button.item-secondary')
    const notPrevented = secondaryBtn.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true }))
    expect(notPrevented).toBe(true)
    expect(mockPush).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it('Escape 关闭并通知父组件，props.modelValue 外部切换时同步重置与清理状态', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
    })
    await advance(0)
    await wrapper.find('input.el-input__inner').setValue('节点')
    await advance(300)

    await fireKeydown(wrapper.find('.command-palette').element, { key: 'Escape' })
    expect(wrapper.emitted('update:modelValue')?.some(args => args[0] === false)).toBe(true)
    expect((wrapper.find('input.el-input__inner').element as HTMLInputElement).value).toBe('')

    await wrapper.setProps({ modelValue: false })
    await advance(0)
    await wrapper.setProps({ modelValue: true })
    await advance(0)
    expect(wrapper.find('.palette-item[data-item-id="page-home"]').exists()).toBe(true)
    expect(nodeSearch).toHaveBeenCalledTimes(1) // 重开为空 query，未重新触发远程
    wrapper.unmount()
  })

  it('MainLayout：关闭时不搜索，Ctrl/⌘+K 切换面板，窄屏按钮与 GlobalSearch 都能打开并可用 Esc 关闭', async () => {
    const layoutSource = readFileSync(resolve(process.cwd(), 'src/views/layout/MainLayout.vue'), 'utf8')
    expect(layoutSource.match(/document\.addEventListener\('keydown'/g)).toHaveLength(1)

    const wrapper = mount(MainLayout, {
      attachTo: document.body,
      global: {
        stubs: {
          RouterView: { template: '<div class="router-view" />' },
        },
      },
    })
    await advance(0)

    const dialogComponent = () => wrapper.findComponent(CommandPaletteDialog)
    expect(dialogComponent().exists()).toBe(true)
    expect(dialogComponent().props('modelValue')).toBe(false)
    // 弹窗未打开时不得触发任何 provider 搜索
    expect(pageSearch).not.toHaveBeenCalled()
    expect(nodeSearch).not.toHaveBeenCalled()

    // Ctrl+K 打开，再按关闭
    await fireKeydown(document, { key: 'k', ctrlKey: true })
    expect(dialogComponent().props('modelValue')).toBe(true)
    expect(pageSearch).toHaveBeenCalledTimes(1)
    expect(nodeSearch).not.toHaveBeenCalled()

    await fireKeydown(document, { key: 'k', metaKey: true })
    expect(dialogComponent().props('modelValue')).toBe(false)

    // 输入法组词中的 Ctrl+K 不切换
    await fireKeydown(document, { key: 'k', ctrlKey: true, isComposing: true })
    expect(dialogComponent().props('modelValue')).toBe(false)

    // 窄屏入口按钮位于 .header-right 内
    const narrowBtn = wrapper.find('.header-right .header-palette-btn')
    expect(narrowBtn.exists()).toBe(true)
    expect(narrowBtn.attributes('aria-label')).toBe('快速跳转')
    await narrowBtn.trigger('click')
    await nextTick()
    expect(dialogComponent().props('modelValue')).toBe(true)

    // 弹窗内部 Esc 通过 v-model 把 MainLayout 的 paletteVisible 收回 false
    await fireKeydown(wrapper.find('.command-palette').element, { key: 'Escape' })
    await nextTick()
    expect(dialogComponent().props('modelValue')).toBe(false)

    // 顶栏 GlobalSearch 点击打开
    await wrapper.find('.header-center .global-search').trigger('click')
    await nextTick()
    expect(dialogComponent().props('modelValue')).toBe(true)

    wrapper.unmount()
  })
})
