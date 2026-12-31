import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useCommandPalette } from '../useCommandPalette'
import type { SearchGroupKey, SearchItem, SearchProvider } from '@/search'

const flushMicrotasks = async () => {
  for (let i = 0; i < 6; i++) await Promise.resolve()
}

function deferred<T>() {
  let resolve!: (value: T) => void
  let reject!: (reason?: unknown) => void
  const promise = new Promise<T>((res, rej) => {
    resolve = res
    reject = rej
  })
  return { promise, resolve, reject }
}

const makeItem = (id: string, group: SearchGroupKey, extra: Partial<SearchItem> = {}): SearchItem => ({
  id,
  group,
  kind: group === 'node' || group === 'device' ? 'resource' : 'action',
  title: `标题-${id}`,
  to: { path: `/go/${id}` },
  ...extra,
})

const providerOf = (group: SearchGroupKey, search: SearchProvider['search']): SearchProvider => ({ group, search })

describe('useCommandPalette', () => {
  beforeEach(() => {
    vi.useFakeTimers()
  })

  afterEach(() => {
    vi.useRealTimers()
    document.body.innerHTML = ''
  })

  it('本地候选立即执行（含空 query 默认推荐），远程候选 300ms 防抖且非空 query 追加兜底分组', async () => {
    const pageSearch = vi.fn(async ({ query }: { query: string }) => [makeItem(`page-${query || 'default'}`, 'page')])
    const actionSearch = vi.fn(async () => [makeItem('act-1', 'action')])
    const nodeSearch = vi.fn(async () => [makeItem('node-1', 'node')])
    const devSearch = vi.fn(async () => [makeItem('dev-1', 'device')])
    const navigate = vi.fn()

    const palette = useCommandPalette({
      providers: [
        providerOf('page', pageSearch),
        providerOf('action', actionSearch),
        providerOf('node', nodeSearch),
        providerOf('device', devSearch),
      ],
      navigate,
      limitPerGroup: 5,
    })

    // 未打开前不主动发任何搜索
    expect(pageSearch).not.toHaveBeenCalled()
    expect(nodeSearch).not.toHaveBeenCalled()

    palette.openPalette()
    // 本地 provider 在 openPalette/setQuery 调用当下同步触发，不经过防抖
    expect(pageSearch).toHaveBeenCalledTimes(1)
    expect(palette.open.value).toBe(true)
    await flushMicrotasks()
    expect(palette.groups.value.map(g => g.key)).toEqual(['page', 'action', 'node', 'device'])
    expect(palette.flatItems.value.map(i => i.id)).toEqual(['page-default', 'act-1'])

    palette.setQuery('温度')
    expect(palette.query.value).toBe('温度')
    expect(pageSearch).toHaveBeenCalledTimes(2)
    expect(pageSearch).toHaveBeenLastCalledWith({ query: '温度', limit: 5 })
    expect(nodeSearch).not.toHaveBeenCalled()

    // 防抖窗口内远程未发请求，但兜底分组已随非空 query 立即出现
    await vi.advanceTimersByTimeAsync(299)
    expect(nodeSearch).not.toHaveBeenCalled()
    const fallback = palette.groups.value[palette.groups.value.length - 1]
    expect(fallback.key).toBe('fallback')
    expect(fallback.label).toBe('在列表页中筛选')
    expect(fallback.items).toHaveLength(2)
    expect(fallback.items[0].title).toBe('在节点列表中搜索 “温度”')
    expect(fallback.items[0]).toMatchObject({ group: 'node', kind: 'action', badge: '列表', to: { path: '/node', query: { search: '温度' } } })
    expect(fallback.items[1].to).toEqual({ path: '/edge-device', query: { search: '温度' } })

    await vi.advanceTimersByTimeAsync(1)
    expect(nodeSearch).toHaveBeenCalledTimes(1)
    expect(devSearch).toHaveBeenCalledTimes(1)
    await flushMicrotasks()
    expect(palette.loading.value).toBe(false)
    expect(palette.groups.value.find(g => g.key === 'node')?.items[0].id).toBe('node-1')
  })

  it('远程防抖只执行最后一次输入的 query', async () => {
    const nodeSearch = vi.fn(async ({ query }: { query: string }) => [makeItem(query, 'node')])
    const palette = useCommandPalette({
      providers: [providerOf('node', nodeSearch)],
      navigate: vi.fn(),
    })

    palette.setQuery('a')
    await vi.advanceTimersByTimeAsync(100)
    palette.setQuery('ab')
    await vi.advanceTimersByTimeAsync(200)
    expect(nodeSearch).not.toHaveBeenCalled()

    await vi.advanceTimersByTimeAsync(100)
    expect(nodeSearch).toHaveBeenCalledTimes(1)
    expect(nodeSearch).toHaveBeenCalledWith(expect.objectContaining({ query: 'ab' }))
  })

  it('快速连续 setQuery 时旧慢响应不覆盖新结果', async () => {
    const pending: Record<string, ReturnType<typeof deferred<SearchItem[]>>> = {}
    const nodeSearch = vi.fn(({ query }: { query: string }) => {
      const d = deferred<SearchItem[]>()
      pending[query] = d
      return d.promise
    })
    const palette = useCommandPalette({
      providers: [providerOf('node', nodeSearch)],
      navigate: vi.fn(),
    })

    palette.setQuery('旧词')
    await vi.advanceTimersByTimeAsync(300)
    expect(nodeSearch).toHaveBeenCalledTimes(1)
    expect(palette.loading.value).toBe(true)

    palette.setQuery('新词')
    await vi.advanceTimersByTimeAsync(300)
    expect(nodeSearch).toHaveBeenCalledTimes(2)
    expect(palette.loading.value).toBe(true)

    // 新请求先回来
    pending['新词'].resolve([makeItem('new-node', 'node')])
    await flushMicrotasks()
    expect(palette.loading.value).toBe(false)
    expect(palette.groups.value.find(g => g.key === 'node')?.items.map(i => i.id)).toEqual(['new-node'])

    // 旧请求后回来也不能覆盖新结果
    pending['旧词'].resolve([makeItem('old-node', 'node')])
    await flushMicrotasks()
    expect(palette.groups.value.find(g => g.key === 'node')?.items.map(i => i.id)).toEqual(['new-node'])
    expect(palette.loading.value).toBe(false)
  })

  it('单个远程 provider reject 不影响其它分组与兜底项', async () => {
    const palette = useCommandPalette({
      providers: [
        providerOf('page', async () => [makeItem('page-ok', 'page')]),
        providerOf('node', async () => { throw new Error('节点接口失败') }),
        providerOf('device', async () => [makeItem('dev-ok', 'device')]),
      ],
      navigate: vi.fn(),
    })

    palette.setQuery('泵')
    await vi.advanceTimersByTimeAsync(300)
    await flushMicrotasks()

    expect(palette.loading.value).toBe(false)
    expect(palette.groups.value.map(g => g.key)).toEqual(['page', 'node', 'device', 'fallback'])
    expect(palette.groups.value.find(g => g.key === 'page')?.items.map(i => i.id)).toEqual(['page-ok'])
    expect(palette.groups.value.find(g => g.key === 'node')?.items).toEqual([])
    expect(palette.groups.value.find(g => g.key === 'device')?.items.map(i => i.id)).toEqual(['dev-ok'])
    const ids = palette.flatItems.value.map(i => i.id)
    expect(ids).toContain('page-ok')
    expect(ids).toContain('dev-ok')
    expect(ids).toContain('fallback-node-泵')
    expect(ids).toContain('fallback-device-泵')
  })

  it('flatItems 严格等于 groups 展平，moveActive 环绕取模且 setQuery/结果变化重置 activeIndex', async () => {
    const palette = useCommandPalette({
      providers: [
        providerOf('page', async () => [makeItem('p1', 'page'), makeItem('p2', 'page')]),
        providerOf('node', async () => [makeItem('n1', 'node'), makeItem('n2', 'node')]),
      ],
      navigate: vi.fn(),
    })

    palette.setQuery('x')
    await vi.advanceTimersByTimeAsync(300)
    await flushMicrotasks()

    expect(palette.flatItems.value).toEqual(palette.groups.value.flatMap(g => g.items))
    const len = palette.flatItems.value.length
    expect(len).toBe(6) // 2 page + 2 node + 2 fallback

    expect(palette.activeIndex.value).toBe(0)
    palette.moveActive(-1)
    expect(palette.activeIndex.value).toBe(len - 1)
    palette.moveActive(1)
    expect(palette.activeIndex.value).toBe(0)
    palette.moveActive(3)
    expect(palette.activeIndex.value).toBe(3)

    palette.setQuery('y')
    expect(palette.activeIndex.value).toBe(0)
    palette.activeIndex.value = 4
    await vi.advanceTimersByTimeAsync(300)
    await flushMicrotasks()
    expect(palette.flatItems.value).toEqual(palette.groups.value.flatMap(g => g.items))

    const emptyPalette = useCommandPalette({
      providers: [providerOf('page', async () => [])],
      navigate: vi.fn(),
    })
    expect(emptyPalette.flatItems.value).toEqual([])
    emptyPalette.moveActive(1)
    emptyPalette.moveActive(-1)
    expect(emptyPalette.activeIndex.value).toBe(0)
  })

  it('executeItem 支持次级 secondaryTo 跳转并在跳转前关闭面板', async () => {
    const navigate = vi.fn(async () => undefined)
    const palette = useCommandPalette({
      providers: [providerOf('page', async () => [])],
      navigate,
    })
    const item = makeItem('res-1', 'device', {
      to: { path: '/data', query: { id: '1' } },
      secondaryTo: { path: '/edge-device', query: { detail: '1' } },
    })

    palette.openPalette()
    palette.setQuery('设备')
    await palette.executeItem(item, true)
    expect(navigate).toHaveBeenLastCalledWith(item.secondaryTo)
    expect(palette.open.value).toBe(false)
    expect(palette.query.value).toBe('')

    palette.openPalette()
    await palette.executeItem(item, false)
    expect(navigate).toHaveBeenLastCalledWith(item.to)

    // 无 secondaryTo 时即使传 true 也回退主目标
    const noSecondary = makeItem('plain', 'page')
    await palette.executeItem(noSecondary, true)
    expect(navigate).toHaveBeenLastCalledWith(noSecondary.to)
  })

  it('closePalette 清防抖 timer 且不再发远程请求，并把焦点还给仍在 DOM 的触发元素', async () => {
    const trigger = document.createElement('button')
    trigger.textContent = '打开面板'
    document.body.appendChild(trigger)
    trigger.focus()
    expect(document.activeElement).toBe(trigger)

    const nodeSearch = vi.fn(async () => [makeItem('n1', 'node')])
    const palette = useCommandPalette({
      providers: [providerOf('node', nodeSearch)],
      navigate: vi.fn(),
    })

    palette.openPalette()
    palette.setQuery('节点')
    await vi.advanceTimersByTimeAsync(100)
    palette.closePalette()

    expect(palette.open.value).toBe(false)
    expect(palette.query.value).toBe('')
    expect(palette.loading.value).toBe(false)
    expect(document.activeElement).toBe(trigger)

    await vi.advanceTimersByTimeAsync(1000)
    await flushMicrotasks()
    expect(nodeSearch).not.toHaveBeenCalled()
    expect(palette.flatItems.value).toEqual([])

    // 触发元素随跨页跳转卸载后，closePalette 不应抛错
    trigger.focus()
    palette.openPalette()
    trigger.remove()
    expect(() => palette.closePalette()).not.toThrow()
  })

  it('兼容 localProviders / remoteProviders 入参形式', async () => {
    const local = vi.fn(async () => [makeItem('local-1', 'action')])
    const remote = vi.fn(async () => [makeItem('remote-1', 'device')])
    const palette = useCommandPalette({
      localProviders: [providerOf('action', local)],
      remoteProviders: [providerOf('device', remote)],
      navigate: vi.fn(),
    })

    palette.setQuery('泵')
    expect(local).toHaveBeenCalledTimes(1)
    expect(remote).not.toHaveBeenCalled()
    await vi.advanceTimersByTimeAsync(300)
    await flushMicrotasks()
    expect(remote).toHaveBeenCalledTimes(1)
    expect(palette.flatItems.value.map(i => i.id)).toEqual(['local-1', 'remote-1', 'fallback-node-泵', 'fallback-device-泵'])
  })

  it('异步候选回来时列表变短会收敛 activeIndex，避免回车落空', async () => {
    const slow = deferred<SearchItem[]>()
    let localItems = [makeItem('p1', 'page'), makeItem('p2', 'page'), makeItem('p3', 'page')]
    const palette = useCommandPalette({
      providers: [
        providerOf('page', async () => localItems),
        providerOf('device', vi.fn(() => slow.promise)),
      ],
      remoteGroups: ['device'],
      debounceMs: 0,
      navigate: vi.fn(),
    })
    palette.openPalette()
    palette.setQuery('p')
    await flushMicrotasks()
    palette.activeIndex.value = 3 // 指向 fallback 第一项（共 5 项）
    // 本地候选清空且远程返回空：flatItems 只剩 2 条兜底，activeIndex 必须压回 <= 1
    localItems = []
    palette.setQuery('p2')
    slow.resolve([])
    await flushMicrotasks()
    expect(palette.flatItems.value.length).toBe(2)
    expect(palette.activeIndex.value).toBe(0)
  })
})
