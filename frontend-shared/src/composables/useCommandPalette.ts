import { computed, getCurrentInstance, onUnmounted, ref } from 'vue'
import type { RouteLocationRaw } from 'vue-router'
import type { SearchGroupKey, SearchItem, SearchProvider } from '@/search'

export interface CommandPaletteGroup {
  key: string
  label: string
  items: SearchItem[]
}

export interface UseCommandPaletteOptions {
  /** 统一传入全部 providers 时，按 remoteGroups 划分哪些走防抖远程查询 */
  providers?: SearchProvider[]
  /** 也可显式传本地/远程两组；分组展示顺序为 localProviders 后接 remoteProviders */
  localProviders?: SearchProvider[]
  remoteProviders?: SearchProvider[]
  /** 走防抖远程查询的 group，默认 ['node', 'device']，其余视为本地即时源 */
  remoteGroups?: SearchGroupKey[]
  navigate: (to: RouteLocationRaw) => unknown
  debounceMs?: number
  limitPerGroup?: number
}

const GROUP_LABELS: Record<string, string> = {
  page: '页面',
  action: '动作',
  node: '节点',
  device: '设备',
}

export function useCommandPalette(options: UseCommandPaletteOptions) {
  const debounceMs = options.debounceMs ?? 300
  const limitPerGroup = options.limitPerGroup ?? 8
  // 优先用统一 providers 保持调用方给定顺序；否则拼成本地在前、远程在后
  const orderedProviders: SearchProvider[] = options.providers
    ?? [...(options.localProviders ?? []), ...(options.remoteProviders ?? [])]
  const remoteGroupSet = new Set<string>(
    options.remoteGroups
      ?? (options.localProviders !== undefined || options.remoteProviders !== undefined
        ? (options.remoteProviders ?? []).map(p => p.group)
        : ['node', 'device']),
  )

  const open = ref(false)
  const query = ref('')
  const loading = ref(false)
  const activeIndex = ref(0)
  // 按下标存每个 provider 的结果，再按 providers 顺序归组，天然对齐 flatItems 与渲染顺序
  const providerResults = ref<SearchItem[][]>(orderedProviders.map(() => []))

  let timer: ReturnType<typeof setTimeout> | null = null
  // 单调递增代数：setQuery / closePalette 都会推进，旧慢响应回来后因代数不等直接丢弃
  let gen = 0
  let previousActiveElement: HTMLElement | null = null

  const isRemoteGroup = (key: string) => remoteGroupSet.has(key)

  const clearTimer = () => {
    if (timer !== null) {
      clearTimeout(timer)
      timer = null
    }
  }

  // 异步结果回来可能让列表变短（或上方插入新分组项）：保证 activeIndex 始终落在有效下标内，
  // 避免用户停留在旧下标时按回车取不到任何候选。
  const syncActiveBounds = () => {
    if (activeIndex.value >= flatItems.value.length) activeIndex.value = 0
  }

  // 结果刷新时优先保持「当前高亮项」身份不变：上方插入新候选时 activeIndex 跟着移动，
  // 避免用户选中的项被挤到别处后回车跳错；若该项消失或下标越界则收回首项。
  const applyResults = (next: SearchItem[][]) => {
    // 用户未主动移动高亮时保持首项 0，不去追随 setQuery 初期短暂占据首位的兜底项；
    // 只有用户已按方向键移到非 0 项时，才按 id 跟随原选中项防止跳错行。
    const prevId = activeIndex.value > 0 ? flatItems.value[activeIndex.value]?.id : undefined
    providerResults.value = next
    if (prevId) {
      const nextIndex = flatItems.value.findIndex(item => item.id === prevId)
      if (nextIndex >= 0) {
        activeIndex.value = nextIndex
        return
      }
    }
    syncActiveBounds()
  }

  const writeProviderResult = (index: number, items: SearchItem[]) => {
    const next = providerResults.value.slice()
    next[index] = items
    applyResults(next)
  }

  const runLocal = (q: string, myGen: number) => {
    orderedProviders.forEach((provider, idx) => {
      if (isRemoteGroup(provider.group)) return
      let result: Promise<SearchItem[]> | SearchItem[]
      try {
        result = provider.search({ query: q, limit: limitPerGroup })
      } catch {
        result = []
      }
      Promise.resolve(result)
        .then(items => {
          if (myGen !== gen) return
          writeProviderResult(idx, Array.isArray(items) ? items : [])
        })
        .catch(() => {
          if (myGen !== gen) return
          writeProviderResult(idx, [])
        })
    })
  }

  const runRemote = async (q: string, myGen: number) => {
    const remoteIndexes = orderedProviders
      .map((p, idx) => (isRemoteGroup(p.group) ? idx : -1))
      .filter(idx => idx >= 0)
    if (remoteIndexes.length === 0) return

    loading.value = true
    // 单个 provider reject 只降级自己的分组为空，不影响其它分组和兜底项
    const settled = await Promise.all(remoteIndexes.map(async (idx) => {
      try {
        const items = await orderedProviders[idx].search({ query: q, limit: limitPerGroup })
        return { idx, items: Array.isArray(items) ? items : [] }
      } catch {
        return { idx, items: [] as SearchItem[] }
      }
    }))

    if (myGen !== gen) return
    const next = providerResults.value.slice()
    for (const { idx, items } of settled) next[idx] = items
    applyResults(next)
    loading.value = false
  }

  const scheduleRemote = (q: string, myGen: number) => {
    const hasRemote = orderedProviders.some(p => isRemoteGroup(p.group))
    if (!q.trim() || !hasRemote) {
      // 空关键词立即清掉远程候选，避免上次搜索残留到空关键词推荐态
      const next = providerResults.value.slice()
      orderedProviders.forEach((p, idx) => {
        if (isRemoteGroup(p.group)) next[idx] = []
      })
      providerResults.value = next
      loading.value = false
      return
    }
    timer = setTimeout(() => {
      timer = null
      if (myGen !== gen) return
      void runRemote(q, myGen)
    }, debounceMs)
  }

  const setQuery = (q: string) => {
    query.value = q
    activeIndex.value = 0
    clearTimer()
    const myGen = ++gen
    // 输入新词后立即清掉上一关键词的远程候选，避免防抖窗口内用户对着旧候选按回车。
    const next = providerResults.value.slice()
    orderedProviders.forEach((p, idx) => {
      if (isRemoteGroup(p.group)) next[idx] = []
    })
    providerResults.value = next
    runLocal(q, myGen)
    scheduleRemote(q, myGen)
  }

  const openPalette = () => {
    if (!open.value && typeof document !== 'undefined') {
      previousActiveElement = document.activeElement instanceof HTMLElement ? document.activeElement : null
    }
    open.value = true
    setQuery(query.value)
  }

  const closePalette = () => {
    open.value = false
    clearTimer()
    gen++
    loading.value = false
    query.value = ''
    activeIndex.value = 0
    providerResults.value = orderedProviders.map(() => [])
  }

  // 焦点归还放在 el-dialog 的 @closed（等 ElFocusTrap 完全释放后）执行，
  // 否则 trap 未释放时 focus 到弹窗外会立刻被拉回弹窗，造成焦点抖动。
  const restoreFocus = () => {
    const target = previousActiveElement
    previousActiveElement = null
    if (target && target.isConnected && target instanceof HTMLElement) {
      target.focus()
    }
  }

  const groups = computed<CommandPaletteGroup[]>(() => {
    const list: CommandPaletteGroup[] = []
    const byKey = new Map<string, CommandPaletteGroup>()
    orderedProviders.forEach((provider, idx) => {
      let group = byKey.get(provider.group)
      if (!group) {
        group = {
          key: provider.group,
          label: GROUP_LABELS[provider.group] ?? provider.group,
          items: [],
        }
        byKey.set(provider.group, group)
        list.push(group)
      }
      const items = providerResults.value[idx] ?? []
      if (items.length > 0) group.items.push(...items)
    })

    const trimmed = query.value.trim()
    if (trimmed) {
      list.push({
        key: 'fallback',
        label: '在列表页中筛选',
        items: [
          {
            id: 'fallback-node-' + trimmed,
            group: 'node',
            kind: 'action',
            title: `在节点列表中搜索 “${trimmed}”`,
            badge: '列表',
            to: { path: '/node', query: { search: trimmed } },
          },
          {
            id: 'fallback-device-' + trimmed,
            group: 'device',
            kind: 'action',
            title: `在边缘设备列表中搜索 “${trimmed}”`,
            badge: '列表',
            to: { path: '/edge-device', query: { search: trimmed } },
          },
        ],
      })
    }
    return list
  })

  const flatItems = computed<SearchItem[]>(() => groups.value.flatMap(g => g.items))

  const moveActive = (delta: number) => {
    const len = flatItems.value.length
    if (len === 0) {
      activeIndex.value = 0
      return
    }
    activeIndex.value = (((activeIndex.value + delta) % len) + len) % len
  }

  const executeItem = async (item: SearchItem, useSecondary = false) => {
    const to = useSecondary && item.secondaryTo ? item.secondaryTo : item.to
    closePalette()
    await options.navigate(to)
  }

  if (getCurrentInstance()) {
    onUnmounted(() => {
      clearTimer()
      gen++
    })
  }

  return {
    open,
    query,
    loading,
    activeIndex,
    groups,
    flatItems,
    isRemoteGroup,
    openPalette,
    closePalette,
    restoreFocus,
    setQuery,
    moveActive,
    executeItem,
  }
}
