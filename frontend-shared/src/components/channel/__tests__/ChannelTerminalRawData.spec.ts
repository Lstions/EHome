import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import ChannelTerminal from '../ChannelTerminal.vue'
import { channelApi, type Channel, type TerminalHistoryEntry } from '@/api/channel'

const wsState = vi.hoisted(() => ({
  handlers: new Map<string, Set<(message: any) => void>>(),
  connected: false,
  send: null as any,
}))

vi.mock('@/api/channel', () => ({
  channelApi: {
    getList: vi.fn().mockResolvedValue([]),
    terminalWrite: vi.fn(),
    terminalHistory: vi.fn().mockResolvedValue([]),
  },
}))

vi.mock('@/stores/websocket', () => {
  const send = vi.fn()
  wsState.send = send
  return {
    useWebSocketStore: () => ({
      get connected() { return wsState.connected },
      connect: vi.fn(),
      send,
      subscribe: (type: string, handler: (message: any) => void) => {
        if (!wsState.handlers.has(type)) wsState.handlers.set(type, new Set())
        wsState.handlers.get(type)!.add(handler)
        return () => { wsState.handlers.get(type)?.delete(handler) }
      },
    }),
  }
})

vi.mock('@/utils/logger', () => ({
  logger: { error: vi.fn(), info: vi.fn(), warn: vi.fn(), debug: vi.fn() },
}))

const api = channelApi as unknown as {
  getList: ReturnType<typeof vi.fn>
  terminalWrite: ReturnType<typeof vi.fn>
  terminalHistory: ReturnType<typeof vi.fn>
}

const mkChannel = (id: number): Channel => ({
  id,
  node_id: 'TESTNODE001',
  name: `ch-${id}`,
  hardware_type: 'UART',
  hardware_id: 'UART0',
  bus_config: '000000002580',
  config: {},
})

function deferred<T>() {
  let resolve!: (value: T) => void
  const promise = new Promise<T>((r) => { resolve = r })
  return { promise, resolve }
}

function emitChannelData(payload: Record<string, unknown>) {
  for (const handler of wsState.handlers.get('channel_data') ?? []) {
    handler({ type: 'channel_data', payload })
  }
}

const mounted: VueWrapper[] = []
async function mountTerminal(props: Record<string, unknown>) {
  const wrapper = mount(ChannelTerminal, {
    props: { collectorId: 1, ...props },
    global: { plugins: [createPinia()] },
    attachTo: document.body,
  })
  mounted.push(wrapper)
  await flushPromises()
  return wrapper
}

const rxRows = (wrapper: VueWrapper) => wrapper.findAll('.rx-panel .panel-entry')

beforeEach(() => {
  vi.clearAllMocks()
  wsState.handlers.clear()
  wsState.connected = false
  api.getList.mockResolvedValue([])
  api.terminalWrite.mockResolvedValue({ success: true })
  api.terminalHistory.mockResolvedValue([])
  setActivePinia(createPinia())
})

afterEach(() => {
  while (mounted.length) mounted.pop()!.unmount()
})

describe('ChannelTerminal raw history and live data', () => {
  it('loads retained history on selection and renders failure/error/empty entries', async () => {
    api.terminalHistory.mockResolvedValueOnce([
      { timestamp: '2026-12-27T09:00:00.000+08:00', direction: 'rx', data_hex: '49a2ea13', event_id: 'evt-fail', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'decode_failed' },
      { timestamp: '2026-12-27T09:00:01.000+08:00', direction: 'rx', data_hex: 'a55a', event_id: 'evt-parsed', error_code: 0, request_id: 7, edge_device_id: 0, decode_status: 'parsed' },
      { timestamp: '2026-12-27T09:00:02.000+08:00', direction: 'rx', data_hex: '', event_id: 'evt-empty-err', error_code: 12, request_id: 0, edge_device_id: 5, decode_status: 'rejected' },
      { timestamp: '2026-12-27T09:00:03.000+08:00', direction: 'rx', data_hex: '', event_id: 'evt-silent', error_code: 0, request_id: 0, edge_device_id: 0, decode_status: 'raw' },
    ])
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    expect(api.terminalHistory).toHaveBeenCalledWith(101, 256)

    const rows = rxRows(wrapper)
    expect(rows).toHaveLength(3)
    expect(rows[0].text()).toContain('49 a2 ea 13')
    expect(rows[0].text()).toContain('[解析失败]')
    expect(rows[1].text()).toContain('a5 5a')
    expect(rows[1].text()).toContain('[交互]')
    expect(rows[2].text()).toContain('空数据')
    expect(rows[2].text()).toContain('[ERR:12]')
    expect(wrapper.find('.rx-panel').text()).not.toContain('evt-silent')
  })

  it('prepends older history and deduplicates overlap with live frames by event_id', async () => {
    const history = deferred<TerminalHistoryEntry[]>()
    api.terminalHistory.mockReturnValueOnce(history.promise)
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    expect(api.terminalHistory).toHaveBeenCalledWith(101, 256)

    emitChannelData({ channel_id: 101, raw_hex: 'a55a', event_id: 'evt-live-1', error_code: 0, request_id: 7, edge_device_id: 0, decode_status: 'parsed' })
    emitChannelData({ channel_id: 101, raw_hex: '0102', event_id: 'evt-live-2', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'decode_failed' })
    // Duplicate live delivery of the same event_id is ignored as well.
    emitChannelData({ channel_id: 101, raw_hex: 'a55a', event_id: 'evt-live-1', error_code: 0, request_id: 7, edge_device_id: 0, decode_status: 'parsed' })
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(2)

    history.resolve([
      { timestamp: '2026-12-27T09:00:00.000+08:00', direction: 'rx', data_hex: 'aaaa', event_id: 'evt-hist-old', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' },
      { timestamp: '2026-12-27T09:00:01.000+08:00', direction: 'rx', data_hex: 'bbbb', event_id: 'evt-hist-older', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' },
      { timestamp: '2026-12-27T09:00:02.000+08:00', direction: 'rx', data_hex: 'a55a', event_id: 'evt-live-1', error_code: 0, request_id: 7, edge_device_id: 0, decode_status: 'parsed' },
    ])
    await flushPromises()

    const rows = rxRows(wrapper)
    expect(rows).toHaveLength(4)
    expect(rows[0].text()).toContain('aa aa')
    expect(rows[1].text()).toContain('bb bb')
    expect(rows[2].text()).toContain('a5 5a')
    expect(rows[3].text()).toContain('01 02')
    expect(rows[3].text()).toContain('[解析失败]')
    expect(rows.filter(row => row.text().includes('a5 5a'))).toHaveLength(1)
  })

  it('renders live failure, rejected and empty raw events with a separate note', async () => {
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    emitChannelData({ channel_id: 101, raw_hex: '49a2ea13', event_id: 'evt-live-fail', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'decode_failed' })
    emitChannelData({ channel_id: 101, raw_hex: 'ff', event_id: 'evt-live-err-raw', error_code: 7, request_id: 0, edge_device_id: 5, decode_status: 'rejected' })
    emitChannelData({ channel_id: 101, raw_hex: '', event_id: 'evt-live-empty-err', error_code: 12, request_id: 0, edge_device_id: 5, decode_status: 'rejected' })
    emitChannelData({ channel_id: 101, raw_hex: '', event_id: 'evt-live-cmd-err', error_code: 3, request_id: 9, decode_status: 'rejected' })
    emitChannelData({ channel_id: 101, raw_hex: '', event_id: 'evt-live-cmd-ack', error_code: 0, request_id: 10, decode_status: 'rejected' })
    emitChannelData({ channel_id: 101, raw_hex: '', event_id: 'evt-live-silent', error_code: 0, request_id: 0, edge_device_id: 0, decode_status: 'raw' })
    await flushPromises()

    const rows = rxRows(wrapper)
    expect(rows).toHaveLength(5)
    expect(rows[0].text()).toContain('[解析失败]')
    expect(rows[0].text()).toContain('49 a2 ea 13')
    expect(rows[1].text()).toContain('ff')
    expect(rows[1].text()).toContain('[ERR:7]')
    expect(rows[2].text()).toContain('空数据')
    expect(rows[2].text()).toContain('[ERR:12]')
    expect(rows[3].text()).toContain('无响应')
    expect(rows[3].text()).toContain('[ERR:3]')
    expect(rows[4].text()).toContain('✓ 确认')
    expect(rows[3].find('.entry-data').text()).toBe('无响应')
    expect(rows[4].find('.entry-data').text()).toBe('✓ 确认')
  })

  it('invalidates an in-flight history response on channel switch and filters old-channel live frames', async () => {
    const first = deferred<TerminalHistoryEntry[]>()
    const second = deferred<TerminalHistoryEntry[]>()
    api.terminalHistory.mockReturnValueOnce(first.promise).mockReturnValueOnce(second.promise)
    const wrapper = await mountTerminal({ channels: [mkChannel(101), mkChannel(102)], initialChannelId: 101 })
    expect(api.terminalHistory).toHaveBeenNthCalledWith(1, 101, 256)

    await wrapper.find('select.el-select').setValue('102')
    await flushPromises()
    expect(api.terminalHistory).toHaveBeenNthCalledWith(2, 102, 256)

    first.resolve([
      { timestamp: '2026-12-27T09:00:00.000+08:00', direction: 'rx', data_hex: 'dead', event_id: 'evt-stale', error_code: 0, request_id: 0, edge_device_id: 5 },
    ])
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(0)

    emitChannelData({ channel_id: 101, raw_hex: '1111', event_id: 'evt-old-channel', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' })
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(0)

    second.resolve([
      { timestamp: '2026-12-27T09:00:03.000+08:00', direction: 'rx', data_hex: 'cafe', event_id: 'evt-new-channel', error_code: 0, request_id: 0, edge_device_id: 6, decode_status: 'parsed' },
    ])
    await flushPromises()
    const rows = rxRows(wrapper)
    expect(rows).toHaveLength(1)
    expect(rows[0].text()).toContain('ca fe')
  })

  it('invalidates in-flight history after manual clear and does not refill cleared logs', async () => {
    const history = deferred<TerminalHistoryEntry[]>()
    api.terminalHistory.mockReturnValueOnce(history.promise)
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    emitChannelData({ channel_id: 101, raw_hex: '0102', event_id: 'evt-live', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' })
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(1)

    await wrapper.find('button[aria-label="清空终端日志"]').trigger('click')
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(0)

    history.resolve([
      { timestamp: '2026-12-27T09:00:00.000+08:00', direction: 'rx', data_hex: 'dead', event_id: 'evt-inflight', error_code: 0, request_id: 0, edge_device_id: 5 },
    ])
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(0)
  })

  it('keeps live terminal working when history fails (410/network)', async () => {
    api.terminalHistory.mockRejectedValueOnce(Object.assign(new Error('Gone'), { status: 410 }))
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    emitChannelData({ channel_id: 101, raw_hex: 'abcd', event_id: 'evt-live-after-410', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' })
    await flushPromises()
    const rows = rxRows(wrapper)
    expect(rows).toHaveLength(1)
    expect(rows[0].text()).toContain('ab cd')
  })

  it('does not heuristically deduplicate legacy frames without event_id', async () => {
    const history = deferred<TerminalHistoryEntry[]>()
    api.terminalHistory.mockReturnValueOnce(history.promise)
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    emitChannelData({ channel_id: 101, raw_hex: 'a55a', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' })
    emitChannelData({ channel_id: 101, raw_hex: 'a55a', error_code: 0, request_id: 0, edge_device_id: 5, decode_status: 'parsed' })
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(2)

    history.resolve([
      { timestamp: '2026-12-27T09:00:00.000+08:00', direction: 'rx', data_hex: 'a55a' },
      { timestamp: '2026-12-27T09:00:01.000+08:00', direction: 'rx', data_hex: 'a55a' },
    ])
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(4)
  })

  it('invalidates history when collector/node device changes', async () => {
    const history = deferred<TerminalHistoryEntry[]>()
    api.terminalHistory.mockReturnValueOnce(history.promise)
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    await wrapper.setProps({ collectorId: 2, nodeDeviceId: 'NODE002' })
    await flushPromises()
    history.resolve([
      { timestamp: '2026-12-27T09:00:00.000+08:00', direction: 'rx', data_hex: 'dead', event_id: 'evt-stale-collector', error_code: 0, request_id: 0, edge_device_id: 5 },
    ])
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(0)
  })

  it('keeps optimistic TX local log and suppresses matching RX echo within 200ms', async () => {
    wsState.connected = true
    const wrapper = await mountTerminal({ channels: [mkChannel(101)], initialChannelId: 101 })
    const input = wrapper.find('.terminal-input input')
    await input.setValue('A55A')
    await wrapper.find('.terminal-input .el-button--primary').trigger('click')
    await flushPromises()
    expect(wsState.send).toHaveBeenCalledWith({
      type: 'send',
      payload: { device_id: 'TESTNODE001', channel_id: 101, data_hex: 'A55A' },
    })
    expect(wrapper.findAll('.tx-panel .panel-entry')).toHaveLength(1)

    emitChannelData({ channel_id: 101, raw_hex: 'A55A', event_id: 'evt-echo', error_code: 0, request_id: 9, edge_device_id: 0, decode_status: 'parsed' })
    await flushPromises()
    expect(rxRows(wrapper)).toHaveLength(0)
  })
})
