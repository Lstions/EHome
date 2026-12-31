import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { useWebSocketStore } from '../websocket'
import { beginAuthSession, endAuthSession, resetAuthSessionState } from '@/utils/authSession'

/**
 * WS 握手 401 的会话自愈门禁（Cookie 会话 + 代际版）。
 *
 * 浏览器原生 WebSocket 的 error/close 不暴露 HTTP 状态码，因此关闭后必须另发一次
 * 带 Cookie 的权威 HTTP 探测（/api/v1/account，credentials: include）区分「会话被拒」
 * 与「网络抖动」。
 *
 * ⚠️ 红线：网络抖动 / 探测超时 / 5xx **绝不能**被当成认证失效 —— 那会把正在正常
 * 使用的用户直接踢下线。
 */

vi.mock('@/utils/logger', () => ({
  logger: { debug: vi.fn(), info: vi.fn(), warn: vi.fn(), error: vi.fn() },
}))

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
  closedByClient = false
  url: string

  constructor(url: string) {
    this.url = url
    MockWebSocket.instances.push(this)
  }

  close() {
    this.closedByClient = true
    this.readyState = MockWebSocket.CLOSED
    this.onclose?.()
  }

  send(_data: string) {}

  simulateClose() {
    this.readyState = MockWebSocket.CLOSED
    this.onclose?.()
  }

  simulateOpen() {
    this.readyState = MockWebSocket.OPEN
    this.onopen?.()
  }
}

vi.stubGlobal('WebSocket', MockWebSocket)

/** 探测响应的可控桩；默认「网络不可达」，每条用例按需覆盖 */
const fetchMock = vi.fn()
vi.stubGlobal('fetch', fetchMock)

const jsonResponse = (status: number, body: unknown = { code: status, message: '', data: null }) =>
  new Response(JSON.stringify(body), { status, headers: { 'content-type': 'application/json' } })

const flush = async () => {
  for (let i = 0; i < 10; i++) await Promise.resolve()
}

const loginSession = () => {
  localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin', email: 'admin@example.com' }))
}

describe('WS 会话自愈（Cookie 会话 + sessionEpoch）', () => {
  let store: ReturnType<typeof useWebSocketStore>

  beforeEach(() => {
    setActivePinia(createPinia())
    resetAuthSessionState()
    MockWebSocket.instances = []
    localStorage.clear()
    sessionStorage.clear()
    fetchMock.mockReset()
    fetchMock.mockRejectedValue(new TypeError('Failed to fetch')) // 默认：网络不可达
    vi.stubEnv('VITE_WS_URL', '/api/v1/ws')
    vi.stubEnv('VITE_BASE_PATH', '')
    store = useWebSocketStore()
  })

  afterEach(() => {
    vi.unstubAllEnvs()
  })

  const connectWith = () => {
    loginSession()
    store.connect()
    return MockWebSocket.instances[MockWebSocket.instances.length - 1]
  }

  // ── 主路径：401 → 清本地会话 → 失效 ──────────────────────

  it('B1：探测到 401 时清除缓存用户与旧 token 残留，并置当前会话失效', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401, { code: 401, message: 'invalid session' }))
    localStorage.setItem('token', 'legacy-token')
    sessionStorage.setItem('token', 'legacy-session-token')
    const sock = connectWith()
    const nonceBefore = store.authInvalidationNonce
    sock.simulateClose()
    await flush()

    expect(localStorage.getItem('user')).toBeNull()
    expect(localStorage.getItem('token')).toBeNull()
    expect(sessionStorage.getItem('token')).toBeNull()
    expect(store.sessionInvalidated).toBe(true)
    expect(store.isCurrentSessionInvalidated()).toBe(true)
    expect(store.isAuthenticated).toBe(false)
    expect(store.authFailureReason).toBe('session_expired')
    expect(store.authInvalidationNonce).toBe(nonceBefore + 1)
  })

  it('B1：403 同样判定为会话被拒', async () => {
    fetchMock.mockResolvedValue(jsonResponse(403, { code: 403, message: 'forbidden' }))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    expect(store.sessionInvalidated).toBe(true)
    expect(localStorage.getItem('user')).toBeNull()
  })

  it('B1：探测用 credentials: include 的 /api/v1/account（Cookie 自动携带，无 Authorization 头）', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401))
    const sock = connectWith()
    sock.simulateClose()
    await flush()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    const [url, init] = fetchMock.mock.calls[0]
    expect(url).toBe('/api/v1/account')
    expect((init as RequestInit).method).toBe('GET')
    expect((init as RequestInit).credentials).toBe('include')
    const headers = (init as RequestInit).headers as Record<string, string>
    expect(headers.Accept).toBe('application/json')
    expect(headers.Authorization).toBeUndefined()
  })

  it('B1：失效后不再安排重连（connect() 早退，退避必须停）', async () => {
    vi.useFakeTimers()
    try {
      fetchMock.mockResolvedValue(jsonResponse(401))
      const sock = connectWith()
      sock.simulateClose()
      await vi.advanceTimersByTimeAsync(0)
      const instancesAfterClose = MockWebSocket.instances.length

      await vi.advanceTimersByTimeAsync(200000)
      expect(MockWebSocket.instances.length).toBe(instancesAfterClose)
      expect(localStorage.getItem('user')).toBeNull()
      expect(store.isAuthenticated).toBe(false)
    } finally {
      vi.useRealTimers()
    }
  })

  it('B1：会话失效后再调 connect() 不再发起连接', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    const before = MockWebSocket.instances.length

    store.connect()
    expect(MockWebSocket.instances.length).toBe(before)
    expect(store.isAuthenticated).toBe(false)
  })

  it('B1：失效是幂等的（同一会话代际内重复触发只广播一次）', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    const nonce = store.authInvalidationNonce

    store.invalidateSession()
    store.invalidateSession()
    expect(store.authInvalidationNonce).toBe(nonce)
  })

  it('已被裁定失效的会话连接再次关闭 ⇒ 直接收敛，不再重复探测', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    expect(store.sessionInvalidated).toBe(true)
    fetchMock.mockClear()

    sock.simulateClose()
    await flush()
    expect(fetchMock).not.toHaveBeenCalled()
  })

  // ── 红线：网络问题绝不能被判成认证失效 ───────────────────

  it('红线：探测网络不可达时**保留**缓存用户、不置失效、照常退避重连', async () => {
    vi.useFakeTimers()
    try {
      fetchMock.mockRejectedValue(new TypeError('Failed to fetch'))
      const sock = connectWith()
      sock.simulateClose()
      await vi.advanceTimersByTimeAsync(0)

      expect(store.sessionInvalidated).toBe(false)
      expect(store.isCurrentSessionInvalidated()).toBe(false)
      expect(store.isAuthenticated).toBe(true)
      expect(localStorage.getItem('user')).not.toBeNull()

      // 5s 后重连：网络抖动的正确处置是重试，不是踢人
      await vi.advanceTimersByTimeAsync(5100)
      expect(MockWebSocket.instances.length).toBe(2)
    } finally {
      vi.useRealTimers()
    }
  })

  it('红线：服务端 5xx 时保留缓存用户，不判失效', async () => {
    fetchMock.mockResolvedValue(jsonResponse(503, { code: 503, message: 'unavailable' }))
    const sock = connectWith()
    sock.simulateClose()
    await flush()

    expect(store.sessionInvalidated).toBe(false)
    expect(localStorage.getItem('user')).not.toBeNull()
  })

  it('红线：探测抛超时（AbortError/TimeoutError）时保留缓存用户', async () => {
    fetchMock.mockRejectedValue(Object.assign(new Error('timeout'), { name: 'TimeoutError' }))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    expect(store.sessionInvalidated).toBe(false)
    expect(localStorage.getItem('user')).not.toBeNull()
  })

  it('红线：会话有效（200 JSON）时保留缓存用户并继续重连', async () => {
    vi.useFakeTimers()
    try {
      fetchMock.mockResolvedValue(jsonResponse(200, { code: 200, message: 'ok', data: { id: 1 } }))
      const sock = connectWith()
      sock.simulateClose()
      await vi.advanceTimersByTimeAsync(0)
      expect(store.sessionInvalidated).toBe(false)
      expect(localStorage.getItem('user')).not.toBeNull()

      await vi.advanceTimersByTimeAsync(5100)
      expect(MockWebSocket.instances.length).toBe(2)
    } finally {
      vi.useRealTimers()
    }
  })

  it('红线：探测拿到 200 但内容是 HTML（反代把 401 改写成登录页）时**不**判有效、也不判失效', async () => {
    fetchMock.mockResolvedValue(
      new Response('<!doctype html><html>login</html>', { status: 200, headers: { 'content-type': 'text/html' } }),
    )
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    expect(store.sessionInvalidated).toBe(false)
    expect(localStorage.getItem('user')).not.toBeNull()
  })

  // ── who-am-I（代际版）：别拿旧连接的关闭事件误杀新会话 ───────

  it('红线：关闭时会话代际已变化（重新登录）⇒ 不探测旧连接、不误杀新会话', async () => {
    const sock = connectWith()
    // 用户重新登录：会话代际推进（登录成功流程 saveCachedUser + beginAuthSession）
    loginSession()
    beginAuthSession()
    sock.simulateClose()
    await flush()

    expect(fetchMock).not.toHaveBeenCalled()
    expect(localStorage.getItem('user')).not.toBeNull()
    expect(store.sessionInvalidated).toBe(false)
  })

  it('红线：关闭时用户已主动登出（代际推进 + 缓存清理）⇒ 不探测、不误报失效', async () => {
    const sock = connectWith()
    localStorage.removeItem('user')
    endAuthSession()
    sock.simulateClose()
    await flush()

    expect(fetchMock).not.toHaveBeenCalled()
    expect(store.sessionInvalidated).toBe(false)
    expect(store.isAuthenticated).toBe(false)
  })

  // ── B2：重新登录后必须恢复 ─────────────────────────────

  it('B2：重新登录（新会话代际）后，失效结论立刻作废、可重建连接且 URL 不带 token', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    expect(store.isAuthenticated).toBe(false)

    // 登录成功：恢复缓存用户并推进会话代际，MainLayout 触发换连接
    loginSession()
    beginAuthSession()
    store.reconnectWithFreshSession()

    expect(store.isCurrentSessionInvalidated()).toBe(false)
    expect(store.sessionInvalidated).toBe(false)
    expect(store.isAuthenticated).toBe(true)
    expect(MockWebSocket.instances.length).toBe(2)
    expect(MockWebSocket.instances[1].url).toBe(`ws://${window.location.host}/api/v1/ws`)
    expect(MockWebSocket.instances[1].url).not.toContain('token')
  })

  it('B2：会话失效时 reconnectWithFreshSession 被拒绝（不建连接）', async () => {
    fetchMock.mockResolvedValue(jsonResponse(401))
    const sock = connectWith()
    sock.simulateClose()
    await flush()
    const before = MockWebSocket.instances.length
    store.reconnectWithFreshSession()
    expect(MockWebSocket.instances.length).toBe(before)
  })

  it('B2：未失效且缓存用户存在时 isAuthenticated 为 true（不误伤正常会话）', () => {
    loginSession()
    expect(store.isAuthenticated).toBe(true)
    expect(store.isCurrentSessionInvalidated()).toBe(false)
  })

  // ── 换连接的既有行为不得回归 ───────────────────────────

  it('用手动退出后的 connect() 不得因早退而偷偷打开重连链', () => {
    loginSession()
    store.connect()
    store.disconnect()
    const before = MockWebSocket.instances.length
    store.connect()
    expect(MockWebSocket.instances.length).toBe(before + 1)
  })

  it('红线：连续换会话不会引发重连风暴（每个新会话只建一条连接，URL 无 token）', () => {
    loginSession()
    store.connect()
    for (let i = 1; i <= 5; i++) {
      beginAuthSession()
      store.reconnectWithFreshSession()
    }
    expect(MockWebSocket.instances.length).toBe(6)
    expect(MockWebSocket.instances[5].url).not.toContain('token')
  })

  it('红线：换连接后不得再被自己触发一次（store 无「连接已变更」自反馈事件）', () => {
    loginSession()
    store.connect()
    const before = MockWebSocket.instances.length
    beginAuthSession()
    store.reconnectWithFreshSession()
    expect(MockWebSocket.instances.length).toBe(before + 1)
    return Promise.resolve().then(() => Promise.resolve()).then(() => {
      expect(MockWebSocket.instances.length).toBe(before + 1)
    })
  })

  it('换连接：旧连接处于 CONNECTING 时被静默放弃，新连接使用当前 Cookie 会话', () => {
    loginSession()
    store.connect()
    const first = MockWebSocket.instances[0]
    expect(first.readyState).toBe(MockWebSocket.CONNECTING)

    beginAuthSession()
    store.reconnectWithFreshSession()

    expect(MockWebSocket.instances.length).toBe(2)
    expect(first.closedByClient).toBe(true)
    expect(MockWebSocket.instances[1].url).toBe(`ws://${window.location.host}/api/v1/ws`)
  })
})
