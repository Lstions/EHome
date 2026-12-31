import { describe, it, expect, beforeEach, vi } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { ApiError } from '@/api/client'
import {
  isAuthSessionInvalidated,
  resetAuthSessionState,
  sessionEpoch,
} from '@/utils/authSession'
import { isKeepLogin, getRememberedUsername } from '@/utils/loginPreference'

const { mockClearSessionCaches, mockLogin, mockLogin2fa, mockLogout, mockLogoutAll, mockAccount } = vi.hoisted(() => ({
  mockClearSessionCaches: vi.fn(),
  mockLogin: vi.fn(),
  mockLogin2fa: vi.fn(),
  mockLogout: vi.fn(),
  mockLogoutAll: vi.fn(),
  mockAccount: vi.fn(),
}))

vi.mock('@/utils/sessionCache', () => ({ clearSessionCaches: mockClearSessionCaches }))

// Mock auth API（isMfaChallenge 保持与真实实现一致的分支判定）
vi.mock('@/api/auth', () => ({
  authApi: {
    login: mockLogin,
    login2fa: mockLogin2fa,
    logout: mockLogout,
    logoutAll: mockLogoutAll,
    account: mockAccount,
  },
  isMfaChallenge: (response: any) => response?.mfa_required === true,
}))

import { useUserStore } from '../user'

const account = { id: 1, username: 'admin', email: 'admin@example.com' }
const authenticated = (overrides: Record<string, unknown> = {}) => ({
  token: 'jwt-token',
  user: account,
  session: { kind: 'keep_login', trusted: false, expires_at: '2027-01-30T08:00:00Z' },
  ...overrides,
})

describe('user store（Cookie 会话，无 token 存储）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
    sessionStorage.clear()
    resetAuthSessionState()
    vi.clearAllMocks()
  })

  describe('初始 state', () => {
    it('没有缓存用户时默认未登录，且 store 不包含 token 字段', () => {
      const store = useUserStore()
      expect(store.isLoggedIn).toBe(false)
      expect(store.userInfo).toBeNull()
      expect((store as any).token).toBeUndefined()
      expect(store.needsSessionProbe).toBe(false)
    })

    it('从 localStorage 的非敏感用户缓存恢复登录态（Cookie 由浏览器自动携带）', () => {
      localStorage.setItem('user', JSON.stringify(account))
      setActivePinia(createPinia())
      const store = useUserStore()
      expect(store.isLoggedIn).toBe(true)
      expect(store.userInfo?.username).toBe('admin')
      // 冷启动尚未经服务端确认：首次导航会用 /account 探测一次
      expect(store.needsSessionProbe).toBe(true)
    })
  })

  describe('login action', () => {
    it('登录成功：不落 token，只持久化非敏感用户缓存与保持登录偏好', async () => {
      mockLogin.mockResolvedValue(authenticated())
      const store = useUserStore()
      const result = await store.login('admin', 'correct-pass', true)

      expect(mockLogin).toHaveBeenCalledWith({ username: 'admin', password: 'correct-pass', keepLogin: true })
      expect(result).toEqual({ mfaRequired: false, expiresIn: 0 })
      expect(store.isLoggedIn).toBe(true)
      expect(store.userInfo?.username).toBe('admin')
      expect(store.sessionVerified).toBe(true)
      expect(store.needsSessionProbe).toBe(false)
      expect(store.mfaChallenge).toBeNull()
      expect(sessionEpoch.value).toBeGreaterThan(0)

      // 关键安全不变量：任何 storage 都不出现 token
      expect(localStorage.getItem('token')).toBeNull()
      expect(sessionStorage.getItem('token')).toBeNull()
      expect(localStorage.getItem('user')).toBe(JSON.stringify(account))
      expect(isKeepLogin()).toBe(true)
      expect(getRememberedUsername()).toBe('admin')
    })

    it('未勾选保持登录时清理旧偏好（含记住的用户名）', async () => {
      localStorage.setItem('keep_login', '1')
      localStorage.setItem('login_remembered_username', 'old-user')
      mockLogin.mockResolvedValue(authenticated({ session: { kind: 'standard', trusted: false, expires_at: '2027-01-01T00:00:00Z' } }))
      const store = useUserStore()
      await store.login('admin', 'pass', false)
      expect(isKeepLogin()).toBe(false)
      expect(getRememberedUsername()).toBe('')
      expect(localStorage.getItem('keep_login')).toBeNull()
    })

    it('2FA 挑战：进入内存态验证步骤，认证完整成功前不落用户缓存/偏好', async () => {
      mockLogin.mockResolvedValue({ mfa_required: true, mfa_token: 'challenge-1', expires_in: 300 })
      const store = useUserStore()
      const result = await store.login('admin', 'pass', true)

      expect(result).toEqual({ mfaRequired: true, expiresIn: 300 })
      expect(store.isLoggedIn).toBe(false)
      expect(store.userInfo).toBeNull()
      expect(store.mfaChallenge).toMatchObject({ mfaToken: 'challenge-1', keepLogin: true, username: 'admin' })
      expect(localStorage.getItem('user')).toBeNull()
      expect(localStorage.getItem('keep_login')).toBeNull()
      expect(getRememberedUsername()).toBe('')

      // 2FA 验证成功后才建立会话：authApi.login2fa 带 mfa_token+code，仍不落 token
      mockLogin2fa.mockResolvedValue(authenticated({ session: { kind: 'trusted', trusted: true, expires_at: null } }))
      await store.verifyMfa('123456')
      expect(mockLogin2fa).toHaveBeenCalledWith('challenge-1', '123456')
      expect(store.isLoggedIn).toBe(true)
      expect(store.userInfo?.username).toBe('admin')
      expect(store.mfaChallenge).toBeNull()
      expect(localStorage.getItem('token')).toBeNull()
      expect(isKeepLogin()).toBe(true)
      expect(getRememberedUsername()).toBe('admin')
    })

    it('verifyMfa：没有挑战时以 MFA_CHALLENGE_EXPIRED 拒绝', async () => {
      const store = useUserStore()
      await expect(store.verifyMfa('123456')).rejects.toMatchObject({ errorCode: 'MFA_CHALLENGE_EXPIRED' })
    })

    it('verifyMfa：挑战过期/锁定时清除本地挑战', async () => {
      mockLogin.mockResolvedValue({ mfa_required: true, mfa_token: 'challenge-1', expires_in: 300 })
      mockLogin2fa.mockRejectedValue(new ApiError('expired', undefined, 'MFA_CHALLENGE_EXPIRED'))
      const store = useUserStore()
      await store.login('admin', 'pass', true)
      await expect(store.verifyMfa('123456')).rejects.toMatchObject({ errorCode: 'MFA_CHALLENGE_EXPIRED' })
      expect(store.mfaChallenge).toBeNull()
      expect(store.isLoggedIn).toBe(false)
    })

    it('cancelMfa 清除内存中的 2FA 挑战', async () => {
      mockLogin.mockResolvedValue({ mfa_required: true, mfa_token: 'challenge-1', expires_in: 300 })
      const store = useUserStore()
      await store.login('admin', 'pass', true)
      store.cancelMfa()
      expect(store.mfaChallenge).toBeNull()
    })

    it('登录失败抛出错误且不改变登录态', async () => {
      mockLogin.mockRejectedValue(new Error('401'))
      const store = useUserStore()
      await expect(store.login('u', 'wrong', false)).rejects.toThrow('401')
      expect(store.isLoggedIn).toBe(false)
      expect(store.userInfo).toBeNull()
      expect(localStorage.getItem('user')).toBeNull()
    })
  })

  describe('logout action', () => {
    it('先撤销服务端当前会话，再清理本地状态（偏好保留）', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      localStorage.setItem('keep_login', '1')
      localStorage.setItem('login_remembered_username', 'admin')
      localStorage.setItem('token', 'legacy-token')
      mockLogout.mockResolvedValue(undefined)
      const store = useUserStore()
      await store.logout()
      expect(mockLogout).toHaveBeenCalledOnce()
      expect(store.userInfo).toBeNull()
      expect(store.isLoggedIn).toBe(false)
      expect(localStorage.getItem('user')).toBeNull()
      expect(localStorage.getItem('token')).toBeNull()
      expect(mockClearSessionCaches).toHaveBeenCalledOnce()
      expect(isAuthSessionInvalidated()).toBe(false)
      // 主动登出 ≠ 取消「保持登录」偏好
      expect(isKeepLogin()).toBe(true)
      expect(getRememberedUsername()).toBe('admin')
    })

    it('服务端撤销失败时仍清理本地会话', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      mockLogout.mockRejectedValue(new Error('network'))
      const store = useUserStore()
      await store.logout()
      expect(store.isLoggedIn).toBe(false)
      expect(localStorage.getItem('user')).toBeNull()
    })

    it('未登录/已失效时不调用服务端 logout', async () => {
      const store = useUserStore()
      await store.logout()
      expect(mockLogout).not.toHaveBeenCalled()
    })
  })

  describe('logoutAll action', () => {
    it('退出全部设备：调用 /account/logout-all 并清理本地会话', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      mockLogoutAll.mockResolvedValue(undefined)
      const store = useUserStore()
      await store.logoutAll()
      expect(mockLogoutAll).toHaveBeenCalledOnce()
      expect(store.isLoggedIn).toBe(false)
      expect(store.userInfo).toBeNull()
      expect(localStorage.getItem('user')).toBeNull()
      expect(mockClearSessionCaches).toHaveBeenCalledOnce()
    })
  })

  describe('ensureSession（冷启动 /account 探测）', () => {
    it('缓存用户在首次导航时用 /account 确认会话，仅探测一次', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      mockAccount.mockResolvedValue({ ...account, email: 'fresh@example.com' })
      const store = useUserStore()
      expect(store.needsSessionProbe).toBe(true)
      await expect(store.ensureSession()).resolves.toBe(true)
      expect(mockAccount).toHaveBeenCalledTimes(1)
      expect(store.sessionVerified).toBe(true)
      expect(store.isLoggedIn).toBe(true)
      expect(store.needsSessionProbe).toBe(false)
      expect(localStorage.getItem('user')).toContain('fresh@example.com')
      await store.ensureSession()
      expect(mockAccount).toHaveBeenCalledTimes(1)
    })

    it('/account 返回 401/403 时收敛失效并清除缓存用户', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      mockAccount.mockRejectedValue(new ApiError('unauthorized', { status: 401 } as any))
      const store = useUserStore()
      await expect(store.ensureSession()).resolves.toBe(false)
      expect(isAuthSessionInvalidated()).toBe(true)
      expect(store.userInfo).toBeNull()
      expect(store.isLoggedIn).toBe(false)
      expect(localStorage.getItem('user')).toBeNull()
      expect(mockClearSessionCaches).toHaveBeenCalled()
    })

    it('网络/5xx 错误时 fail-open 保留缓存用户，且不重复探测', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      mockAccount.mockRejectedValue(new TypeError('Failed to fetch'))
      const store = useUserStore()
      await expect(store.ensureSession()).resolves.toBe(true)
      expect(store.isLoggedIn).toBe(true)
      expect(isAuthSessionInvalidated()).toBe(false)
      expect(localStorage.getItem('user')).not.toBeNull()
      await store.ensureSession()
      expect(mockAccount).toHaveBeenCalledTimes(1)
    })

    it('没有缓存用户时不发 /account 探测', async () => {
      const store = useUserStore()
      await expect(store.ensureSession()).resolves.toBe(false)
      expect(mockAccount).not.toHaveBeenCalled()
    })
  })

  describe('refreshAccount / clearLocalSession', () => {
    it('refreshAccount 更新并持久化用户缓存', async () => {
      localStorage.setItem('user', JSON.stringify(account))
      mockAccount.mockResolvedValue({ ...account, email: 'new@example.com' })
      const store = useUserStore()
      await store.refreshAccount()
      expect(store.userInfo?.email).toBe('new@example.com')
      expect(localStorage.getItem('user')).toContain('new@example.com')
    })

    it('clearLocalSession 只清理本地会话态、不调用服务端', () => {
      localStorage.setItem('user', JSON.stringify(account))
      const store = useUserStore()
      store.clearLocalSession()
      expect(mockLogout).not.toHaveBeenCalled()
      expect(store.isLoggedIn).toBe(false)
      expect(store.userInfo).toBeNull()
      expect(store.sessionVerified).toBe(false)
      expect(localStorage.getItem('user')).toBeNull()
    })
  })
})
