import { computed, nextTick, ref, type Ref } from 'vue'
import { getByteCount } from '../terminalCodec'

/**
 * 终端日志（TX/RX 双面板）状态组合式：追加 / 上限截断 / 暂停 / 展开 / 导出。
 *
 * 边界依据（2026-11-12 纯搬移拆分，行为零变化）：
 *   · 搬入的是**只依赖日志状态**的工作：追加后的自动滚底（滚底需要模板 ref，故由调用方
 *     注入）、1000 条上限并保留末 800 条、暂停门闩、展开集合、导出文本。
 *   · 没搬：
 *       - DOM 结构（.panel-log / .panel-entry 两个面板仍由 ChannelTerminal.vue 渲染）；
 *       - scoped CSS（.terminal-actions 等由原组件持有，ChannelTerminal.spec.ts 直接编译
 *         原文件样式做级联断言）；
 *       - displayMode（HEX/ASCII 展示档）留在原组件：它是展示偏好，且日志文本格式化
 *         是纯函数（terminalCodec.ts），本组合式不必感知。
 *   · exportLog 需要「当前所选通道 id」，由调用方以参数传入，避免本组合式反向依赖
 *     会话状态机（日志与会话互不影响，便于独立推理）。
 */
export interface LogEntry {
  type: 'send' | 'recv' | 'error' | 'info'
  direction: 'TX' | 'RX'
  time: string
  data: string
  source: 'scheduled' | 'interactive' | 'manual' | 'passive'
  channelId?: number
  errorCode?: number
  eventId?: string
  decodeStatus?: string
  /** Non-hex placeholder text for empty raw frames (kept out of data so HEX/ASCII formatting stays valid). */
  note?: string
}

export interface TerminalLogContainers {
  txLogContainer: Ref<HTMLDivElement | undefined>
  rxLogContainer: Ref<HTMLDivElement | undefined>
}

export function useChannelTerminalLogs(containers: TerminalLogContainers) {
  const { txLogContainer, rxLogContainer } = containers

  const logEntries = ref<LogEntry[]>([])
  const isPaused = ref(false)
  const expandedEntries = ref(new Set<string>())
  // Incremented on every clear; in-flight history requests compare their captured
  // epoch and are dropped if the user cleared or switched channels meanwhile.
  const logEpoch = ref(0)
  const seenEventIds = new Set<string>()

  const txEntries = computed(() => logEntries.value.filter(e => e.direction === 'TX'))
  const rxEntries = computed(() => logEntries.value.filter(e => e.direction === 'RX'))

  const rebuildSeenEventIds = () => {
    seenEventIds.clear()
    for (const entry of logEntries.value) {
      if (entry.eventId) seenEventIds.add(entry.eventId)
    }
  }

  const scrollLogToBottom = (direction: 'TX' | 'RX') => {
    nextTick(() => {
      const container = direction === 'TX' ? txLogContainer.value : rxLogContainer.value
      if (container) container.scrollTop = container.scrollHeight
    })
  }

  let entryCounter = 0
  const addLog = (entry: LogEntry) => {
    if (isPaused.value) return
    if (entry.eventId && seenEventIds.has(entry.eventId)) return
    entryCounter++
    logEntries.value.push(entry)
    if (entry.eventId) seenEventIds.add(entry.eventId)
    if (logEntries.value.length > 1000) {
      logEntries.value = logEntries.value.slice(-800)
      rebuildSeenEventIds()
    }
    scrollLogToBottom(entry.direction)
  }

  /**
   * Prepend an older history snapshot (oldest → newest) ahead of already-received
   * live entries. Matching is by server event_id only; legacy data without an id
   * is never heuristically deduplicated.
   */
  const prependHistoryLogs = (entries: LogEntry[], expectedEpoch: number): boolean => {
    if (expectedEpoch !== logEpoch.value) return false
    const incoming: LogEntry[] = []
    for (const entry of entries) {
      if (entry.eventId && seenEventIds.has(entry.eventId)) continue
      if (entry.eventId) seenEventIds.add(entry.eventId)
      incoming.push(entry)
    }
    if (incoming.length === 0) return false
    logEntries.value = [...incoming, ...logEntries.value]
    if (logEntries.value.length > 1000) {
      logEntries.value = logEntries.value.slice(-800)
      rebuildSeenEventIds()
    }
    if (incoming.some(entry => entry.direction === 'RX')) scrollLogToBottom('RX')
    if (incoming.some(entry => entry.direction === 'TX')) scrollLogToBottom('TX')
    return true
  }

  const clearLog = () => {
    logEpoch.value++
    logEntries.value = []
    expandedEntries.value.clear()
    seenEventIds.clear()
  }

  const togglePause = () => { isPaused.value = !isPaused.value }

  const isExpanded = (panel: string, index: number): boolean => expandedEntries.value.has(`${panel}-${index}`)

  const toggleExpand = (panel: string, index: number) => {
    const key = `${panel}-${index}`
    if (expandedEntries.value.has(key)) expandedEntries.value.delete(key)
    else expandedEntries.value.add(key)
    expandedEntries.value = new Set(expandedEntries.value)
  }

  const exportLog = (channelId?: number) => {
    const lines = logEntries.value.map(e => {
      const dir = e.direction === 'TX' ? 'TX▼' : 'RX▲'
      const src = e.source === 'interactive' ? '[交互]' : e.source === 'manual' ? '[手动]' : ''
      const err = e.errorCode ? `[ERR:${e.errorCode}]` : ''
      const decode = e.decodeStatus === 'decode_failed' ? '[解析失败]' : ''
      const body = e.data ? e.data.replace(/(.{2})/g, '$1 ').trim() : (e.note || '空数据')
      return `[${e.time}] ${dir} [${getByteCount(e.data)}B] ${body} ${src}${err}${decode}`
    })
    const content = lines.join('\n')
    const blob = new Blob([content], { type: 'text/plain' })
    const url = URL.createObjectURL(blob)
    const a = document.createElement('a')
    a.href = url
    const ts = new Date().toISOString().replace(/[:.]/g, '-').substring(0, 19)
    a.download = `terminal_${channelId || 'all'}_${ts}.txt`
    a.click()
    URL.revokeObjectURL(url)
  }

  return {
    logEntries, txEntries, rxEntries, isPaused, addLog, prependHistoryLogs, logEpoch,
    clearLog, togglePause, isExpanded, toggleExpand, exportLog,
  }
}
