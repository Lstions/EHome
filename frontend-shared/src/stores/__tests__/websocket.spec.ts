import { describe, it, expect, beforeEach, vi } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { useWebSocketStore } from '../websocket'
import { beginAuthSession, resetAuthSessionState } from '@/utils/authSession'

// Mock logger to avoid noise
vi.mock('@/utils/logger', () => ({
  logger: {
    debug: vi.fn(),
    info: vi.fn(),
    warn: vi.fn(),
    error: vi.fn(),
  },
}))

vi.stubEnv('VITE_WS_URL', '/api/v1/ws')

// Mock WebSocket
class MockWebSocket {
  static instances: MockWebSocket[] = []
  static OPEN = 1
  static CONNECTING = 0
  static CLOSING = 2
  static CLOSED = 3

  readyState = MockWebSocket.CONNECTING
  onopen: (() => void) | null = null
  onmessage: ((event: { data: string }) => void) | null = null
  onerror: ((event: any) => void) | null = null
  onclose: (() => void) | null = null
  url: string

  constructor(url: string) {
    this.url = url
    this.readyState = MockWebSocket.CONNECTING
    MockWebSocket.instances.push(this)
  }

  close() {
    this.readyState = MockWebSocket.CLOSED
    this.onclose?.()
  }

  send(_data: string) {
    // mock send
  }

  // Test helpers
  simulateOpen() {
    this.readyState = MockWebSocket.OPEN
    this.onopen?.()
  }

  simulateMessage(data: any) {
    this.onmessage?.({ data: JSON.stringify(data) })
  }

  simulateError() {
    this.onerror?.(new Event('error'))
  }

  simulateClose() {
    this.readyState = MockWebSocket.CLOSED
    this.onclose?.()
  }
}

vi.stubGlobal('WebSocket', MockWebSocket)

/** 模拟已登录：非敏感用户缓存（Cookie 会话本身由浏览器自动携带） */
const loginSession = () => {
  localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin', email: 'admin@example.com' }))
}

describe('useWebSocketStore（Cookie 会话 + sessionEpoch）', () => {
  let store: ReturnType<typeof useWebSocketStore>

  beforeEach(() => {
    setActivePinia(createPinia())
    resetAuthSessionState()
    MockWebSocket.instances = []
    localStorage.clear()
    sessionStorage.clear()
    vi.clearAllTimers()
    vi.stubEnv('VITE_WS_URL', '/api/v1/ws')
    vi.stubEnv('VITE_BASE_PATH', '')
    store = useWebSocketStore()
  })

  // ── Connection state ──────────────────────────────

  it('starts disconnected', () => {
    expect(store.isConnected).toBe(false)
    expect(store.connected).toBe(false)
  })

  it('isAuthenticated returns false when no cached user', () => {
    expect(store.isAuthenticated).toBe(false)
  })

  it('isAuthenticated returns true when cached user exists (Cookie session)', () => {
    loginSession()
    expect(store.isAuthenticated).toBe(true)
  })

  it('不再暴露 getToken（令牌仅存在于 HttpOnly Cookie）', () => {
    expect('getToken' in store).toBe(false)
  })

  it('invalidateSession 清除缓存用户并置会话失效；重新登录（新代际）后恢复', () => {
    loginSession()
    expect(store.isAuthenticated).toBe(true)
    store.invalidateSession()
    expect(store.sessionInvalidated).toBe(true)
    expect(store.isCurrentSessionInvalidated()).toBe(true)
    expect(store.isAuthenticated).toBe(false)
    expect(localStorage.getItem('user')).toBeNull()

    loginSession()
    beginAuthSession()
    expect(store.sessionInvalidated).toBe(false)
    expect(store.isAuthenticated).toBe(true)
  })

  // ── Connect ───────────────────────────────────────

  it('connect does nothing without session', () => {
    store.connect()
    expect(MockWebSocket.instances.length).toBe(0)
  })

  it('connect creates WebSocket when session exists — URL 不带 token query，浏览器自动带 Cookie', () => {
    localStorage.setItem('token', 'legacy-token-should-not-leak')
    loginSession()
    store.connect()
    expect(MockWebSocket.instances.length).toBe(1)
    expect(MockWebSocket.instances[0].url).toBe(`ws://${window.location.host}/api/v1/ws`)
    expect(MockWebSocket.instances[0].url).not.toContain('token')
  })

  it('connect does not create duplicate when already connected', () => {
    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    store.connect() // should not create new
    expect(MockWebSocket.instances.length).toBe(1)
  })

  // ── 子路径前缀部署（VITE_BASE_PATH）──────────────────

  it('connect 相对 WS 路径自动带 VITE_BASE_PATH 前缀（无 token query）', () => {
    vi.stubEnv('VITE_BASE_PATH', '/ehome-dev/')
    loginSession()
    store.connect()
    expect(MockWebSocket.instances.length).toBe(1)
    expect(MockWebSocket.instances[0].url).toBe(`ws://${window.location.host}/ehome-dev/api/v1/ws`)
    vi.unstubAllEnvs()
  })

  it('connect 无 VITE_BASE_PATH 时 WS 路径不带前缀', () => {
    vi.stubEnv('VITE_BASE_PATH', '')
    loginSession()
    store.connect()
    expect(MockWebSocket.instances.length).toBe(1)
    expect(MockWebSocket.instances[0].url).toBe(`ws://${window.location.host}/api/v1/ws`)
    vi.unstubAllEnvs()
  })

  it('connect VITE_WS_URL 为完整端点时不加前缀、不追加路径、不拼 token', () => {
    vi.stubEnv('VITE_WS_URL', 'wss://example.com/ws')
    vi.stubEnv('VITE_BASE_PATH', '/ehome-dev/')
    loginSession()
    store.connect()
    expect(MockWebSocket.instances.length).toBe(1)
    expect(MockWebSocket.instances[0].url).toBe('wss://example.com/ws')
    expect(MockWebSocket.instances[0].url).not.toContain('/ehome-dev')
    expect(MockWebSocket.instances[0].url).not.toContain('/api/v1/ws')
    vi.unstubAllEnvs()
  })

  // ── VITE_WS_URL × VITE_BASE_PATH 输入矩阵（规范 §6 P0 回归）──────
  describe('VITE_WS_URL 输入矩阵（new WebSocket URL 逐字符全等）', () => {
    const origin = `ws://${window.location.host}`

    it.each([
      ['相对路径 + 根部署', '/api/v1/ws', '', `${origin}/api/v1/ws`],
      ['相对路径 + 子路径部署', '/api/v1/ws', '/ehome-dev/', `${origin}/ehome-dev/api/v1/ws`],
      ['完整端点（含路径）+ 根部署', 'wss://host/api/v1/ws', '', 'wss://host/api/v1/ws'],
      ['完整端点（无路径）+ 根部署', 'wss://host', '', 'wss://host'],
      ['完整端点 + 子路径前缀（不受影响）', 'wss://example.com/ws', '/ehome-dev/', 'wss://example.com/ws'],
    ])('%s', (_label, wsUrl, basePath, expected) => {
      vi.stubEnv('VITE_WS_URL', wsUrl)
      vi.stubEnv('VITE_BASE_PATH', basePath)
      loginSession()
      store.connect()
      expect(MockWebSocket.instances.length).toBe(1)
      expect(MockWebSocket.instances[0].url).toBe(expected)
      vi.unstubAllEnvs()
    })
  })

  it('connected becomes true on open', () => {
    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    expect(store.connected).toBe(true)
    expect(store.isConnected).toBe(true)
  })

  it('connected becomes false on close', () => {
    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    expect(store.connected).toBe(true)
    ws.simulateClose()
    expect(store.connected).toBe(false)
  })

  // ── 陈旧连接的迟到事件不得污染当前连接 ────────────────
  it('陈旧连接的 close 不得把新连接标记为离线', () => {
    loginSession()
    store.connect()
    const stale = MockWebSocket.instances[0]
    stale.simulateOpen()

    stale.readyState = MockWebSocket.CONNECTING
    store.connect(undefined, true)
    const fresh = MockWebSocket.instances[1]
    expect(fresh).toBeDefined()
    fresh.simulateOpen()
    expect(store.connected).toBe(true)

    // 旧连接的 close 迟到 —— 必须被忽略
    stale.simulateClose()
    expect(store.connected).toBe(true)
    expect(store.isConnected).toBe(true)
  })

  it('陈旧连接的 error 不得把新连接标记为离线', () => {
    loginSession()
    store.connect()
    const stale = MockWebSocket.instances[0]
    stale.simulateOpen()
    stale.readyState = MockWebSocket.CONNECTING
    store.connect(undefined, true)
    const fresh = MockWebSocket.instances[1]
    fresh.simulateOpen()
    expect(store.connected).toBe(true)

    stale.simulateError()
    expect(store.connected).toBe(true)
  })

  it('陈旧连接的消息不得驱动当前会话', () => {
    loginSession()
    store.connect()
    const stale = MockWebSocket.instances[0]
    stale.simulateOpen()
    stale.readyState = MockWebSocket.CONNECTING
    store.connect(undefined, true)
    const fresh = MockWebSocket.instances[1]
    fresh.simulateOpen()

    const handler = vi.fn()
    store.subscribe('data_update', handler)

    stale.simulateMessage({ type: 'data_update', payload: { from: 'stale' } })
    expect(handler).not.toHaveBeenCalled()

    fresh.simulateMessage({ type: 'data_update', payload: { from: 'fresh' } })
    expect(handler).toHaveBeenCalledTimes(1)
  })

  it('当前连接的 close 仍应正常置为离线（守卫不得过度拦截）', () => {
    loginSession()
    store.connect()
    const only = MockWebSocket.instances[0]
    only.simulateOpen()
    expect(store.connected).toBe(true)
    only.simulateClose()
    expect(store.connected).toBe(false)
  })

  // ── Subscribe / handleMessage ─────────────────────

  it('subscribe receives messages of matching type', () => {
    const handler = vi.fn()
    const unsub = store.subscribe('data_update', handler)

    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    ws.simulateMessage({ type: 'data_update', payload: { device_id: 1 } })

    expect(handler).toHaveBeenCalledTimes(1)
    expect(handler).toHaveBeenCalledWith(expect.objectContaining({
      type: 'data_update',
      payload: expect.objectContaining({ device_id: 1 }),
    }))
    unsub()
  })

  it('subscribe does not receive messages of different type', () => {
    const handler = vi.fn()
    store.subscribe('data_update', handler)

    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    ws.simulateMessage({ type: 'status_report', payload: {} })

    expect(handler).not.toHaveBeenCalled()
  })

  it('subscribe wildcard "*" receives all messages', () => {
    const handler = vi.fn()
    store.subscribe('*', handler)

    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    ws.simulateMessage({ type: 'data_update', payload: {} })
    ws.simulateMessage({ type: 'node_status', payload: {} })

    expect(handler).toHaveBeenCalledTimes(2)
  })

  it('unsubscribe stops receiving messages', () => {
    const handler = vi.fn()
    const unsub = store.subscribe('data_update', handler)

    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    ws.simulateMessage({ type: 'data_update', payload: {} })
    expect(handler).toHaveBeenCalledTimes(1)

    unsub()
    ws.simulateMessage({ type: 'data_update', payload: {} })
    expect(handler).toHaveBeenCalledTimes(1) // still 1, not 2
  })

  // ── onConnected ───────────────────────────────────

  it('onConnected handler fires immediately if already connected', () => {
    loginSession()
    store.connect()
    MockWebSocket.instances[0].simulateOpen()

    const handler = vi.fn()
    store.onConnected(handler)
    expect(handler).toHaveBeenCalledTimes(1)
  })

  it('onConnected handler does not fire when not connected', () => {
    const handler = vi.fn()
    store.onConnected(handler)
    expect(handler).not.toHaveBeenCalled()
  })

  // ── Disconnect ────────────────────────────────────

  it('disconnect closes WebSocket and sets connected=false', () => {
    loginSession()
    store.connect()
    const ws = MockWebSocket.instances[0]
    ws.simulateOpen()
    expect(store.connected).toBe(true)

    store.disconnect()
    expect(store.connected).toBe(false)
  })

  // ── Send ───────────────────────────────────────────

  it('send does nothing when not connected', () => {
    expect(() => store.send({ type: 'ping' })).not.toThrow()
  })
})
