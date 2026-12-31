import { ref } from 'vue'
import { clearSessionCaches } from '@/utils/sessionCache'

/**
 * 浏览器会话状态（Cookie 会话，不再存储任何 token）。
 *
 * 设计要点：
 *  · 令牌只存在于 HttpOnly Cookie，前端不可见；登录态由「非敏感用户缓存 + 服务端 /account 探测 / 401」驱动。
 *  · `sessionEpoch` 是会话代际：登录成功、登出、401、WS 认证失效时自增。
 *    旧代际上得出的失效结论自动作废（等价于旧实现的「失效只针对某个具体 token」），
 *    因此重新登录后无需手工清理旧失效标记。
 *  · `invalidatedEpoch` 记录被权威判定失效时所处的代际；`isAuthSessionInvalidated()` 只在
 *    当前代际仍等于该代际时为 true。
 */
export type AuthFailureReason = 'session_expired'

const CACHED_USER_KEY = 'user'
const LEGACY_TOKEN_KEY = 'token'

function safeGet(key: string): string | null {
  try {
    return localStorage.getItem(key)
  } catch {
    return null
  }
}

function safeSet(key: string, value: string): void {
  try {
    localStorage.setItem(key, value)
  } catch {
    /* 存储不可用（隐私模式/配额满）时静默降级：会话最终由服务端 Cookie 决定 */
  }
}

function safeRemove(storage: 'local' | 'session', key: string): void {
  try {
    const target = storage === 'local' ? localStorage : sessionStorage
    target.removeItem(key)
  } catch {
    /* 同上 */
  }
}

/** 会话代际：登录、登出、401、WS 401 时自增 */
export const sessionEpoch = ref(0)
/** 被权威判定失效时所处的会话代际；null 表示当前代际未被判定失效 */
export const invalidatedEpoch = ref<number | null>(null)
/** 失效原因：'session_expired' = 服务端已判定当前会话无效 */
export const authFailureReason = ref<AuthFailureReason | null>(null)
/** 每次失效自增：消费方（MainLayout）据它弹一次性提示，避免重复弹窗 */
export const authInvalidationNonce = ref(0)

export function isAuthSessionInvalidated(): boolean {
  return invalidatedEpoch.value !== null && invalidatedEpoch.value === sessionEpoch.value
}

/** 读取非敏感用户缓存（仅用于首屏渲染与登录态展示，不作为授权依据） */
export function getCachedUser<T = unknown>(): T | null {
  const raw = safeGet(CACHED_USER_KEY)
  if (!raw) return null
  try {
    return JSON.parse(raw) as T
  } catch {
    return null
  }
}

export function hasCachedUser(): boolean {
  return getCachedUser() !== null
}

function removeLegacyTokenStorage(): void {
  // 旧版本把 JWT 落在 localStorage/sessionStorage；升级后不再读取，但主动清理残留
  safeRemove('local', LEGACY_TOKEN_KEY)
  safeRemove('session', LEGACY_TOKEN_KEY)
}

export function saveCachedUser(user: unknown): void {
  safeSet(CACHED_USER_KEY, JSON.stringify(user))
  safeRemove('session', CACHED_USER_KEY)
  removeLegacyTokenStorage()
}

export function clearCachedUser(): void {
  safeRemove('local', CACHED_USER_KEY)
  safeRemove('session', CACHED_USER_KEY)
}

/** 本地登录态清理：会话级 store 缓存 + 用户缓存 + 旧版本残留 token */
export function clearLocalAuthState(): void {
  clearSessionCaches()
  clearCachedUser()
  removeLegacyTokenStorage()
}

/** 登录成功 / 2FA 验证成功：进入新会话代际，上一次的失效结论自动作废 */
export function beginAuthSession(): void {
  sessionEpoch.value++
  invalidatedEpoch.value = null
  authFailureReason.value = null
}

/** 主动登出：推进代际并清除失效标记（主动登出不是「登录失效」） */
export function endAuthSession(): void {
  sessionEpoch.value++
  invalidatedEpoch.value = null
  authFailureReason.value = null
}

/**
 * 权威判定当前会话失效（HTTP 401 / WS 握手探测 401）。
 * 幂等：同一会话代际只清理并广播一次；返回本次调用是否真正生效。
 */
export function invalidateAuthSession(reason: AuthFailureReason = 'session_expired', notify = true): boolean {
  if (isAuthSessionInvalidated()) return false
  clearLocalAuthState()
  sessionEpoch.value++
  invalidatedEpoch.value = sessionEpoch.value
  authFailureReason.value = reason
  if (notify) authInvalidationNonce.value++
  return true
}

/** 仅测试使用：重置模块级会话状态，避免用例间相互污染 */
export function resetAuthSessionState(): void {
  sessionEpoch.value = 0
  invalidatedEpoch.value = null
  authFailureReason.value = null
  authInvalidationNonce.value = 0
}
