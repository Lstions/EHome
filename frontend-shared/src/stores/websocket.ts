import { defineStore } from 'pinia'
import { ref, computed } from 'vue'
import { logger } from '@/utils/logger'
import { basePrefix } from '@/utils/basePath'
import {
  authFailureReason as authFailureReasonState,
  authInvalidationNonce as authInvalidationNonceState,
  hasCachedUser,
  invalidateAuthSession,
  isAuthSessionInvalidated,
  sessionEpoch,
} from '@/utils/authSession'

export interface WebSocketMessage {
  type: string
  topic?: string
  payload?: {
    edge_device_id?: number
    /**
     * 同一 ID 的历史别名。后端 edge_device_status 事件同时发两个键
     * （consumers_heavy.go 的 BroadcastEvent），消费方历史上两种写法都有。
     * 这里补进类型只是为了让它可被类型化读取，不改变任何运行时行为。
     */
    device_id?: number
    edge_device_name?: string
    node_id?: number | string
    node_name?: string
    status?: string
    devices?: any[]
    data?: any
    sensors?: any
    collected_at?: string
    raw_hex?: string
    raw_data?: any
    progress?: number
    record_id?: number
    latency_ms?: number
    channel_id?: number
    uptime_seconds?: number
    channel_count?: number
    model?: string
    firmware?: string
    reason?: string

    /**
     * edge_devices_live 快照载荷（1Hz 状态快照，见 internal/livedevices）：
     * at = 快照生成时刻（RFC3339，UTC）；items = 逐设备 {id,status,last_data_at,data}。
     * 与逐帧事件不同，一次消息就表达"全体设备的当前状态"。
     */
    at?: string
    items?: Array<{
      id?: number
      status?: string
      last_data_at?: string | null
      data?: Record<string, number>
    }>
  }
  // Flat-format fields
  data?: any
  edge_device_id?: number
  timestamp?: number
}

type MessageHandler = (message: WebSocketMessage) => void
type ConnectionHandler = () => void

export const useWebSocketStore = defineStore('websocket', () => {
  const ws = ref<WebSocket | null>(null)
  const connected = ref(false)
  const reconnectTimer = ref<ReturnType<typeof setTimeout> | null>(null)
  const heartbeatTimer = ref<ReturnType<typeof setInterval> | null>(null)
  const manuallyClosed = ref(false)
  const messageHandlers = ref<Map<string, Set<MessageHandler>>>(new Map())
  const connectionHandlers = ref<Set<ConnectionHandler>>(new Set())
  // 指数退避重连：5s → 10s → 20s → 40s → 60s（上限60s）
  const reconnectAttempts = ref(0)
  const MAX_RECONNECT_DELAY = 60000
  const BASE_RECONNECT_DELAY = 5000

  const isConnected = computed(() => connected.value)

  // ── 会话失效状态（Cookie 会话 + 代际）────────────────────────
  // 会话令牌在 HttpOnly Cookie 中，前端不可见；失效判定统一收敛到 utils/authSession：
  //   · 权威失效证据（HTTP 401 / WS 握手探测 401/403）→ invalidateAuthSession()
  //   · 失效结论绑定到发生的会话代际（invalidatedEpoch === sessionEpoch），
  //     重新登录 / 登出推进代际后旧结论自动作废，无需比较任何 token 字面值。
  const sessionInvalidated = computed(() => isAuthSessionInvalidated())
  const authFailureReason = computed(() => authFailureReasonState.value)
  const authInvalidationNonce = computed(() => authInvalidationNonceState.value)

  // 登录态：存在非敏感用户缓存 **且** 当前会话代际未被权威判定失效。
  // 依赖 sessionEpoch 保证登录/登出/失效后重新求值（localStorage 本身不是响应式的）。
  const isAuthenticated = computed(() => {
    void sessionEpoch.value
    return hasCachedUser() && !isAuthSessionInvalidated()
  })

  const isCurrentSessionInvalidated = () => isAuthSessionInvalidated()

  /** 与 api/client.ts 的 401 分支同一条收敛路径（清本地会话 + 推进代际 + 广播） */
  const invalidateSession = (reason: 'session_expired' = 'session_expired', notify = true) => {
    const changed = invalidateAuthSession(reason, notify)
    if (changed) logger.warn('会话已失效（服务端拒绝该会话），已清除本地登录态')
    return changed
  }

  /** 与 api/client.ts 相同的 API 基址推导（VITE_API_BASE_URL 优先，否则跟随 VITE_BASE_PATH） */
  const apiUrl = (path: string) => {
    const absolute = import.meta.env.VITE_API_BASE_URL
    if (absolute) return `${String(absolute).replace(/\/+$/, '')}${path}`
    return `${basePrefix()}${path}`
  }

  /**
   * 权威判定「当前会话是否仍被服务端接受」。
   *
   * 为什么不能靠 WebSocket 自身：浏览器原生 WebSocket 的 error/close 事件
   * **不暴露 HTTP 状态码**（握手 401 与网络不可达在 JS 侧完全同形），
   * 因此必须另发一次带 Cookie 的 HTTP 请求来取得权威结论。
   *
   * 为什么不用 apiClient：其 401 分支会**硬跳转** location.assign('/login')。
   * 由 WS 触发的探测若走那条路，用户会在「正在重连」时被无提示弹回登录页；
   * 且拦截器会把 401 包成 ApiError，状态码要多绕一层。这里用原生 fetch：
   *   · credentials: 'include' —— 浏览器自动携带 HttpOnly 会话 Cookie（无任何 Authorization 头）
   *   · AbortSignal.timeout(4000) —— 探测自己不能拖住重连节奏
   *   · 任何网络层失败（catch / 非 2xx 非 401-403）一律返回 indeterminate，
   *     **绝不**升级为认证失效：网络抖动不能踢掉用户（这是本修复的红线）。
   */
  const probeSessionValidity = async (): Promise<'valid' | 'expired' | 'indeterminate'> => {
    let response: Response
    try {
      response = await fetch(apiUrl('/api/v1/account'), {
        method: 'GET',
        credentials: 'include',
        headers: { Accept: 'application/json', 'X-Requested-With': 'XMLHttpRequest' },
        // 跟随重定向（默认）**但**要求响应仍是 JSON：
        // 认证失败若被反代改写成 3xx 跳到登录页，跟随会拿到 200 的 HTML
        // 登录页 —— 只看 response.ok 会把它读成「会话有效」。宁可不判定。
        signal: AbortSignal.timeout(4000),
      })
    } catch {
      return 'indeterminate'
    }
    if (response.status === 401 || response.status === 403) return 'expired'
    if (!response.ok) return 'indeterminate'
    const contentType = response.headers.get('content-type') ?? ''
    return contentType.includes('application/json') ? 'valid' : 'indeterminate'
  }

  // 订阅消息
  const subscribe = (type: string, handler: MessageHandler) => {
    if (!messageHandlers.value.has(type)) {
      messageHandlers.value.set(type, new Set())
    }
    messageHandlers.value.get(type)!.add(handler)

    // 返回取消订阅函数
    return () => {
      messageHandlers.value.get(type)?.delete(handler)
    }
  }

  // 订阅连接状态变化
  const onConnected = (handler: ConnectionHandler) => {
    connectionHandlers.value.add(handler)
    // 如果已经连接，立即执行
    if (connected.value) {
      handler()
    }
    // 返回取消订阅函数
    return () => {
      connectionHandlers.value.delete(handler)
    }
  }

  // 处理接收到的消息
  const handleMessage = (message: WebSocketMessage) => {
    const handlers = messageHandlers.value.get(message.type)
    if (handlers) {
      handlers.forEach(handler => handler(message))
    }
    // 也通知订阅所有类型的处理器
    const allHandlers = messageHandlers.value.get('*')
    if (allHandlers) {
      allHandlers.forEach(handler => handler(message))
    }
  }

  // 连接 WebSocket（浏览器握手自动携带同源 HttpOnly Cookie，不再在 URL 中拼接 token）
  const connect = (expectedEpoch?: number, abandonPrevious = false) => {
    if (ws.value && (ws.value.readyState === WebSocket.OPEN || ws.value.readyState === WebSocket.CONNECTING)) {
      // 会话切换时先主动、静默地关掉旧连接再开新连接：旧连接的 onclose 会因
      // ws.value 已不是它而安静退出，避免旧连接反复踢掉新连接的抖动。
      if (abandonPrevious) {
        const stale = ws.value
        ws.value = null
        try { stale.close() } catch { /* 已关闭则忽略 */ }
      } else {
        return
      }
    }

    // 会话已切换：重连计数归零，新会话从头开始退避。
    // 刻意**不**在这里向外广播事件：换连接是异步的（新连接此时还在 CONNECTING），
    // 任何「再换一次」的消费方都会把刚建的连接又关掉，退化成无限重连风暴。
    if (abandonPrevious) reconnectAttempts.value = 0

    // Skip if not authenticated（含「本进程已判定当前会话失效」）
    if (!isAuthenticated.value) {
      logger.debug('WebSocket skipped: no valid session')
      return
    }

    // 只有确定要发起的连接才解除「手动关闭」，否则一次被会话状态挡下的
    // connect() 会顺手把整条重连链打开（disconnect() 之后又自己连回来）。
    manuallyClosed.value = false

    // 反代子路径部署（VITE_BASE_PATH）时，相对 WS 路径自动带前缀。
    // 仅对相对路径（/ 开头）加前缀；完整 URL（ws:// 等）保持原样，由用户显式指定。
    const wsBasePrefix = import.meta.env.VITE_BASE_PATH
      ? import.meta.env.VITE_BASE_PATH.replace(/\/+$/, '')
      : ''
    const rawWsUrl = import.meta.env.VITE_WS_URL || '/api/v1/ws'
    const wsUrl = rawWsUrl.startsWith('/')
      ? (wsBasePrefix ? `${wsBasePrefix}${rawWsUrl}` : rawWsUrl)
      : rawWsUrl
    let statusUrl: string

    // VITE_WS_URL 语义契约（唯一，二选一；收敛规范 §6 P0）：
    //   (a) 完整端点：以 ws:// 或 wss:// 开头 → 原样使用，绝不追加任何路径。
    //       注意 wss://host（无路径）同样按完整端点处理，不会补默认路径。
    //   (b) 相对路径：以 / 开头 → 拼 VITE_BASE_PATH 前缀后基于当前页面 origin 组装。
    // 两种语义互斥：完整端点不受 VITE_BASE_PATH 影响，相对路径才受其影响。
    if (wsUrl.startsWith('ws://') || wsUrl.startsWith('wss://')) {
      statusUrl = wsUrl
    } else {
      // Relative path — construct from current page origin
      const protocol = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
      statusUrl = `${protocol}//${window.location.host}${wsUrl}`
    }

    logger.debug('WebSocket 连接中', { url: statusUrl })
    // 本次连接建立时所处的会话代际。onclose 必须与它比较，否则会在
    // 「用户已重新登录/登出」之后，拿旧连接的关闭事件误杀新会话。
    const attemptEpoch = expectedEpoch ?? sessionEpoch.value
    // 置位表示「该 close 由我们主动放弃连接引起」（换会话 / 已判定失效），
    // 此时不再安排重连 —— 否则会退化成无意义的退避风暴。
    let abandoned = false

    ws.value = new WebSocket(statusUrl)

    // Capture the current WebSocket instance in a local variable.
    // This prevents closures (onclose/onerror/etc.) from accessing a different
    // instance if connect() is called again (e.g. reconnect) before the old
    // socket's events fire.
    const sock = ws.value

    // ⚠️ 陈旧连接守卫：任何回调都必须先确认自己仍是**当前**连接。
    // 旧连接（已被换掉/主动关闭）的 close 事件是异步到达的，可能落在新连接
    // open 之后。若不校验，它会无条件把共享的 connected 置回 false ——
    // 新连接明明活着、数据还在流，徽标却永久停在「离线」。
    const isCurrent = () => ws.value === sock

    sock.onopen = () => {
      if (!isCurrent()) return
      connected.value = true
      reconnectAttempts.value = 0  // 连接成功后重置退避计数
      logger.info('WebSocket 已连接')
      if (reconnectTimer.value) {
        clearTimeout(reconnectTimer.value)
        reconnectTimer.value = null
      }
      startHeartbeat()
      // 通知所有连接处理器
      connectionHandlers.value.forEach(handler => handler())
    }

    sock.onmessage = (event: MessageEvent) => {
      // 陈旧连接的消息不得重置心跳/驱动 UI：它已被取代，其数据可能来自
      // 旧会话下的订阅，混入当前会话会造成状态串台。
      if (!isCurrent()) return
      try {
        const message: WebSocketMessage = JSON.parse(event.data)
        handleMessage(message)
        resetHeartbeat()
      } catch (error) {
        logger.error('WebSocket 消息解析错误', { error: String(error) })
      }
    }

    sock.onerror = (event) => {
      if (!isCurrent()) return
      logger.error('WebSocket 错误', { event: String(event) })
      connected.value = false
    }

    sock.onclose = () => {
      // 陈旧连接：不碰 connected、不安排重连 —— 当前连接由它自己的事件负责。
      if (!isCurrent()) {
        logger.debug('WebSocket 陈旧连接的 close 事件已忽略（当前连接仍然有效）')
        return
      }
      connected.value = false
      logger.warn('WebSocket 已断开')

      if (manuallyClosed.value || abandoned) {
        return
      }

      // 当前会话已被权威判定失效（例如 HTTP 401 已收敛）：不再探测也不重连。
      if (isAuthSessionInvalidated()) {
        logger.info('WebSocket 关闭：当前会话已判定失效，停止重连')
        return
      }

      // ─ who-am-I（代际版）：本连接建立后会话代际已变化 ⇒ 用户已重新登录或登出，
      //   旧连接的关闭事件不属于新会话（绝不能拿旧事件误杀新会话），也不去探测。
      if (sessionEpoch.value !== attemptEpoch) {
        logger.info('WebSocket 关闭：会话代际已变化，交由新的会话状态处理，不重复探测')
        if (isAuthenticated.value) scheduleReconnect()
        return
      }

      // 仍处于同一会话代际且未被判定失效：连接失败可能是网络抖动，也可能是
      // 服务端已拒绝当前 Cookie 会话。必须另发一次权威 HTTP 探测（/account）
      // 来区分 —— 把网络抖动当认证失效会把正在正常使用的用户直接踢下线。
      if (reconnectTimer.value !== null) {
        clearTimeout(reconnectTimer.value)
        reconnectTimer.value = null
      }
      abandoned = true
      void probeSessionValidity().then((verdict) => {
        if (verdict === 'expired') {
          invalidateSession('session_expired')
        } else if (verdict === 'indeterminate') {
          // 网络抖动 / 探测超时 / 服务端 5xx：**不清理任何东西**，照常退避重连。
          abandoned = false
          scheduleReconnect()
        } else {
          // 会话有效却握不上手：属服务端/反代侧问题，同样保持重连。
          logger.warn('WebSocket 关闭但会话仍然有效，继续退避重连')
          abandoned = false
          scheduleReconnect()
        }
      })
    }
  }

  // 指数退避重连（原内联在 onclose，抽出为命名函数供探测后的两条分支复用）
  const scheduleReconnect = () => {
    // 指数退避重连。回调里显式复查 manuallyClosed：定时器期间用户可能已退出登录
    if (reconnectTimer.value === null) {
      const delay = Math.min(
        BASE_RECONNECT_DELAY * Math.pow(2, reconnectAttempts.value),
        MAX_RECONNECT_DELAY
      )
      reconnectAttempts.value++
      logger.info(`WebSocket 将在 ${delay / 1000}s 后重连（第 ${reconnectAttempts.value} 次）`)
      reconnectTimer.value = setTimeout(() => {
        reconnectTimer.value = null
        if (manuallyClosed.value) return
        connect()
      }, delay)
    }

    stopHeartbeat()
  }

  /**
   * 会话变更后的换连接（自愈面）。
   * 自身不做任何认证判定：新会话是否有效由服务端握手回答，
   * 判不判失效仍统一走 onclose 的 probeSessionValidity。
   */
  const reconnectWithFreshSession = () => {
    if (isAuthSessionInvalidated()) {
      logger.debug('WebSocket 换连接被拒绝：当前会话已判定失效')
      return
    }
    if (!isAuthenticated.value) {
      logger.debug('WebSocket 换连接被拒绝：当前无有效会话')
      return
    }
    if (ws.value && (ws.value.readyState === WebSocket.OPEN || ws.value.readyState === WebSocket.CONNECTING)) {
      logger.info('WebSocket 检测到会话变更，主动重连以使用新会话')
    }
    connect(undefined, true)
  }

  // 断开连接
  const disconnect = () => {
    manuallyClosed.value = true
    if (ws.value) {
      ws.value.close()
    }
    if (reconnectTimer.value) {
      clearTimeout(reconnectTimer.value)
      reconnectTimer.value = null
    }
    reconnectAttempts.value = 0
    stopHeartbeat()
  }

  // 发送消息
  const send = (data: any) => {
    if (ws.value && ws.value.readyState === WebSocket.OPEN) {
      const message = typeof data === 'string' ? data : JSON.stringify(data)
      ws.value.send(message)
    }
  }

  // 心跳 — 45s间隔，收到任何消息也重置（服务端活跃时不需要额外ping）
  const startHeartbeat = () => {
    if (heartbeatTimer.value) {
      clearInterval(heartbeatTimer.value)
    }
    heartbeatTimer.value = setInterval(() => {
      if (ws.value && ws.value.readyState === WebSocket.OPEN) {
        ws.value.send(JSON.stringify({ type: 'ping' }))
      }
    }, 45000)
  }

  const stopHeartbeat = () => {
    if (heartbeatTimer.value) {
      clearInterval(heartbeatTimer.value)
      heartbeatTimer.value = null
    }
  }

  const resetHeartbeat = () => {
    stopHeartbeat()
    startHeartbeat()
  }

  return {
    connected,
    isConnected,
    isAuthenticated,
    // ── 会话失效面（Cookie 会话 + 代际）──
    sessionInvalidated,
    isCurrentSessionInvalidated,
    authFailureReason,
    authInvalidationNonce,
    sessionEpoch: computed(() => sessionEpoch.value),
    invalidateSession,
    reconnectWithFreshSession,
    subscribe,
    onConnected,
    connect,
    disconnect,
    send
  }
})
