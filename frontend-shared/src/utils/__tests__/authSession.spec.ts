import { describe, it, expect, beforeEach } from 'vitest'
import {
  authFailureReason,
  authInvalidationNonce,
  beginAuthSession,
  clearCachedUser,
  clearLocalAuthState,
  endAuthSession,
  getCachedUser,
  hasCachedUser,
  invalidateAuthSession,
  invalidatedEpoch,
  isAuthSessionInvalidated,
  resetAuthSessionState,
  saveCachedUser,
  sessionEpoch,
} from '@/utils/authSession'
import { clearSessionCaches, getSessionGeneration } from '@/utils/sessionCache'

describe('authSession 会话代际与失效状态', () => {
  beforeEach(() => {
    localStorage.clear()
    sessionStorage.clear()
    resetAuthSessionState()
  })

  it('初始未失效；没有缓存用户', () => {
    expect(isAuthSessionInvalidated()).toBe(false)
    expect(getCachedUser()).toBeNull()
    expect(hasCachedUser()).toBe(false)
  })

  it('saveCachedUser 只写 localStorage 的 user，并清理旧 token 残留与 sessionStorage 旧值', () => {
    localStorage.setItem('token', 'legacy-token')
    sessionStorage.setItem('token', 'legacy-session-token')
    sessionStorage.setItem('user', JSON.stringify({ id: 0, username: 'old' }))
    saveCachedUser({ id: 1, username: 'admin' })
    expect(getCachedUser()).toEqual({ id: 1, username: 'admin' })
    expect(localStorage.getItem('token')).toBeNull()
    expect(sessionStorage.getItem('token')).toBeNull()
    expect(sessionStorage.getItem('user')).toBeNull()
  })

  it('clearCachedUser 同时清理两个 storage 的 user', () => {
    localStorage.setItem('user', JSON.stringify({ id: 1 }))
    sessionStorage.setItem('user', JSON.stringify({ id: 2 }))
    clearCachedUser()
    expect(localStorage.getItem('user')).toBeNull()
    expect(sessionStorage.getItem('user')).toBeNull()
    expect(getCachedUser()).toBeNull()
  })

  it('beginAuthSession 推进代际并清除上一次失效结论', () => {
    const before = sessionEpoch.value
    beginAuthSession()
    expect(sessionEpoch.value).toBe(before + 1)
    expect(isAuthSessionInvalidated()).toBe(false)
    expect(invalidatedEpoch.value).toBeNull()
    expect(authFailureReason.value).toBeNull()
  })

  it('invalidateAuthSession：清本地状态、推进代际、记录失效原因并广播一次', () => {
    localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin' }))
    localStorage.setItem('token', 'legacy-token')
    sessionStorage.setItem('token', 'legacy-session-token')
    const generationBefore = getSessionGeneration()
    const nonceBefore = authInvalidationNonce.value
    const epochBefore = sessionEpoch.value

    expect(invalidateAuthSession()).toBe(true)
    expect(isAuthSessionInvalidated()).toBe(true)
    expect(sessionEpoch.value).toBe(epochBefore + 1)
    expect(invalidatedEpoch.value).toBe(sessionEpoch.value)
    expect(authFailureReason.value).toBe('session_expired')
    expect(authInvalidationNonce.value).toBe(nonceBefore + 1)
    expect(localStorage.getItem('user')).toBeNull()
    expect(localStorage.getItem('token')).toBeNull()
    expect(sessionStorage.getItem('token')).toBeNull()
    expect(getSessionGeneration()).toBeGreaterThan(generationBefore)
  })

  it('invalidateAuthSession 幂等：同一代际内重复调用不重复广播', () => {
    expect(invalidateAuthSession()).toBe(true)
    const nonce = authInvalidationNonce.value
    expect(invalidateAuthSession()).toBe(false)
    expect(authInvalidationNonce.value).toBe(nonce)
  })

  it('invalidateAuthSession(notify=false) 不广播但同样置失效', () => {
    const nonce = authInvalidationNonce.value
    expect(invalidateAuthSession('session_expired', false)).toBe(true)
    expect(isAuthSessionInvalidated()).toBe(true)
    expect(authInvalidationNonce.value).toBe(nonce)
  })

  it('重新登录（beginAuthSession）后旧代际失效结论自动作废', () => {
    invalidateAuthSession()
    expect(isAuthSessionInvalidated()).toBe(true)
    beginAuthSession()
    expect(isAuthSessionInvalidated()).toBe(false)
    expect(authFailureReason.value).toBeNull()
  })

  it('主动登出（endAuthSession）推进代际并清除失效标记', () => {
    invalidateAuthSession()
    const invalidated = sessionEpoch.value
    endAuthSession()
    expect(sessionEpoch.value).toBe(invalidated + 1)
    expect(isAuthSessionInvalidated()).toBe(false)
  })

  it('clearLocalAuthState 清理会话缓存、用户缓存与旧 token，但不起失效标记', () => {
    localStorage.setItem('user', JSON.stringify({ id: 1 }))
    localStorage.setItem('token', 'legacy-token')
    const generationBefore = getSessionGeneration()
    clearLocalAuthState()
    expect(localStorage.getItem('user')).toBeNull()
    expect(localStorage.getItem('token')).toBeNull()
    expect(getSessionGeneration()).toBeGreaterThan(generationBefore)
    expect(isAuthSessionInvalidated()).toBe(false)
  })

  it('clearSessionCaches 自身可独立推进会话缓存代际', () => {
    const before = getSessionGeneration()
    clearSessionCaches()
    expect(getSessionGeneration()).toBe(before + 1)
  })
})
