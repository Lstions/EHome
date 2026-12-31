import { describe, it, expect, beforeEach, vi } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import type { Router } from 'vue-router'
import { ApiError } from '@/api/client'
import { beginAuthSession, resetAuthSessionState } from '@/utils/authSession'

/**
 * 导航守卫的会话有效性判定（Cookie 会话版，真的走**生产路由**）。
 *
 * 令牌在 HttpOnly Cookie 中，前端不可见；登录态 = 非敏感用户缓存 + 服务端探测/失效状态：
 *  · 冷启动/刷新后首次导航：带缓存用户时调用 /account 确认一次；
 *  · /account 401/403（或任意 API 401）→ 权威失效：清用户缓存、当前代际标记失效；
 *  · 失效态下 /login 必须放行（否则形成「踢回 /login → 又弹回 /dashboard」活锁）；
 *  · 重新登录（新会话代际）后 /login 恢复弹回 /dashboard。
 */

vi.mock('@/stores/routeProgress', () => ({
  useRouteProgress: () => ({ start: vi.fn(), done: vi.fn(), fail: vi.fn() }),
}))

const { mockAccount } = vi.hoisted(() => ({ mockAccount: vi.fn() }))
vi.mock('@/api/auth', () => ({
  authApi: {
    account: mockAccount,
    initialization: vi.fn().mockResolvedValue({ state: 'initialized' }),
    login: vi.fn(),
    login2fa: vi.fn(),
    logout: vi.fn(),
    logoutAll: vi.fn(),
  },
  isMfaChallenge: (response: any) => response?.mfa_required === true,
}))

import { useUserStore } from '@/stores/user'
import { useWebSocketStore } from '@/stores/websocket'

let router: Router

const account = { id: 1, username: 'admin', email: 'admin@example.com' }
const cacheUser = () => localStorage.setItem('user', JSON.stringify(account))

/** 导航并吞掉重定向/重复导航的 abort；返回最终落点 */
async function go(path: string) {
  await router.push(path).catch(() => {})
  await router.isReady()
  return router.currentRoute.value
}

/** 落到中性路由，保证下一次 push 一定是**真实导航**（守卫真的会跑） */
const neutral = () => go('/403')

describe('路由守卫：Cookie 会话有效性（生产路由）', () => {
  beforeEach(async () => {
    setActivePinia(createPinia())
    localStorage.clear()
    sessionStorage.clear()
    resetAuthSessionState()
    mockAccount.mockReset()
    mockAccount.mockResolvedValue(account)

    const mod = await import('@/router')
    router = mod.default
    await neutral()
  })

  it('无缓存用户时 /dashboard 落到 /login（不触发 /account 探测）', async () => {
    const route = await go('/dashboard')
    expect(route.path).toBe('/login')
    expect(route.query.redirect).toBe('/dashboard')
    expect(mockAccount).not.toHaveBeenCalled()
  })

  it('缓存用户首次导航用 /account 确认会话；有效时 /login 弹回 /dashboard', { timeout: 15000 }, async () => {
    cacheUser()
    setActivePinia(createPinia())
    const userStore = useUserStore()
    expect(userStore.isLoggedIn).toBe(true)
    expect(userStore.needsSessionProbe).toBe(true)

    const route = await go('/login')
    expect(mockAccount).toHaveBeenCalledTimes(1)
    expect(route.path).toBe('/dashboard')
    expect(userStore.sessionVerified).toBe(true)
  })

  it('缓存用户 + /account 有效时 /dashboard 可进入', { timeout: 15000 }, async () => {
    cacheUser()
    setActivePinia(createPinia())
    const route = await go('/dashboard')
    expect(route.path).toBe('/dashboard')
    expect(mockAccount).toHaveBeenCalledTimes(1)
  })

  it('缓存用户 + /account 返回 401：清会话并带着 session_expired 原因回 /login', async () => {
    cacheUser()
    setActivePinia(createPinia())
    mockAccount.mockRejectedValue(new ApiError('unauthorized', { status: 401 } as any))
    const userStore = useUserStore()

    const route = await go('/dashboard')
    expect(route.path).toBe('/login')
    expect(route.query.redirect).toBe('/dashboard')
    expect(route.query.reason).toBe('session_expired')
    expect(userStore.isLoggedIn).toBe(false)
    expect(userStore.userInfo).toBeNull()
    expect(localStorage.getItem('user')).toBeNull()
  })

  it('WS 探测权威判定失效后：/dashboard 落到 /login 且 /login 不再被弹回（活锁修复）', async () => {
    cacheUser()
    setActivePinia(createPinia())
    const userStore = useUserStore()
    const wsStore = useWebSocketStore()
    wsStore.invalidateSession()

    expect(userStore.isLoggedIn).toBe(false)
    expect((await go('/dashboard')).path).toBe('/login')

    // 从 /403 出发是真实导航：守卫必须真的放过 /login
    await neutral()
    expect((await go('/login')).path).toBe('/login')
    // 失效态不重复探测 /account
    expect(mockAccount).not.toHaveBeenCalled()
  })

  it('网络错误时 fail-open 保留缓存用户，且不会每次导航都重复探测', { timeout: 15000 }, async () => {
    cacheUser()
    setActivePinia(createPinia())
    mockAccount.mockRejectedValue(new TypeError('Failed to fetch'))
    const userStore = useUserStore()

    expect((await go('/dashboard')).path).toBe('/dashboard')
    expect(userStore.isLoggedIn).toBe(true)
    expect(mockAccount).toHaveBeenCalledTimes(1)

    await neutral()
    expect((await go('/dashboard')).path).toBe('/dashboard')
    expect(mockAccount).toHaveBeenCalledTimes(1)
  })

  it('重新登录（新会话代际）后 /login 恢复弹回 /dashboard', async () => {
    cacheUser()
    setActivePinia(createPinia())
    const userStore = useUserStore()
    const wsStore = useWebSocketStore()
    wsStore.invalidateSession()
    await neutral()
    expect((await go('/login')).path).toBe('/login')

    // 登录成功流程：写入用户缓存 + sessionVerified + 推进会话代际
    cacheUser()
    userStore.userInfo = account
    userStore.sessionVerified = true
    beginAuthSession()

    expect(wsStore.isCurrentSessionInvalidated()).toBe(false)
    await neutral()
    expect((await go('/login')).path).toBe('/dashboard')
  })
})
