import { defineStore } from 'pinia'
import { authApi, isMfaChallenge, type AuthenticatedLoginResponse } from '@/api/auth'
import { ApiError } from '@/api/client'
import { clearAttempts, recordFailedAttempt } from '@/utils/loginLockout'
import { persistLoginPreference } from '@/utils/loginPreference'
import {
  beginAuthSession,
  clearLocalAuthState,
  endAuthSession,
  getCachedUser,
  invalidateAuthSession,
  isAuthSessionInvalidated,
  saveCachedUser,
  sessionEpoch,
} from '@/utils/authSession'

export interface UserInfo {
  id: number
  username: string
  email: string
  enabled?: boolean
}

/** 2FA 登录挑战（仅内存，不落任何 storage；刷新即回到密码步骤） */
export interface MfaChallenge {
  mfaToken: string
  expiresAt: number
  keepLogin: boolean
  username: string
}

export interface LoginResult {
  mfaRequired: boolean
  expiresIn: number
}

function isUnauthorizedError(error: unknown): boolean {
  const candidate = error as { status?: unknown; response?: { status?: unknown } } | null
  const status = Number(candidate?.status ?? candidate?.response?.status)
  return status === 401 || status === 403
}

export const useUserStore = defineStore('user', {
  state: () => ({
    // 只缓存非敏感用户信息（id/username/email），不含令牌；首屏据此渲染，随后由 /account 探测确认
    userInfo: getCachedUser<UserInfo>(),
    // 本页面生命周期内是否已得到服务端 /account 确认（登录成功也直接置位）
    sessionVerified: false,
    // 本页面是否已尝试过冷启动会话探测（避免每次导航都打 /account）
    sessionProbeAttempted: false,
    mfaChallenge: null as MfaChallenge | null,
  }),
  getters: {
    // 登录态由非敏感用户缓存 + 「当前会话未被权威判定失效」共同驱动；Cookie 本身对 JS 不可见
    isLoggedIn: (state) => !!state.userInfo && !isAuthSessionInvalidated(),
    // 冷启动/刷新后首次导航时用 /account 向服务端确认会话（仅一次）
    needsSessionProbe: (state) =>
      !!state.userInfo && !state.sessionVerified && !state.sessionProbeAttempted && !isAuthSessionInvalidated(),
    // 会话代际（供 MainLayout watch 新登录后重建 WebSocket 连接）
    sessionEpoch: () => sessionEpoch.value,
  },
  actions: {
    applyAuthenticatedSession(response: AuthenticatedLoginResponse, username: string, keepLogin: boolean) {
      this.userInfo = response.user as UserInfo
      saveCachedUser(this.userInfo)
      // 令牌在 HttpOnly Cookie 中，response.token 不持久化、不落任何 storage
      beginAuthSession()
      this.sessionVerified = true
      this.sessionProbeAttempted = true
      this.mfaChallenge = null
      // 表单意愿（保持登录 + 用户名）在**认证完整成功**后才落盘
      persistLoginPreference(keepLogin, username)
      clearAttempts()
    },

    async login(username: string, password: string, keepLogin = false): Promise<LoginResult> {
      const response = await authApi.login({ username, password, keepLogin })
      if (isMfaChallenge(response)) {
        // 2FA 步骤状态只存内存：同一页面内进入验证码步骤，不写 storage
        this.mfaChallenge = {
          mfaToken: response.mfa_token,
          expiresAt: Date.now() + response.expires_in * 1000,
          keepLogin,
          username,
        }
        return { mfaRequired: true, expiresIn: response.expires_in }
      }
      this.applyAuthenticatedSession(response, username, keepLogin)
      return { mfaRequired: false, expiresIn: 0 }
    },

    /** 提交 2FA 验证码（6 位 TOTP 或恢复码）；成功即建立可信长期会话（Cookie） */
    async verifyMfa(code: string): Promise<void> {
      const challenge = this.mfaChallenge
      if (!challenge) {
        throw new ApiError('验证会话已失效，请重新输入用户名和密码登录', undefined, 'MFA_CHALLENGE_EXPIRED')
      }
      try {
        const response = await authApi.login2fa(challenge.mfaToken, code)
        this.applyAuthenticatedSession(response, challenge.username, challenge.keepLogin)
      } catch (error) {
        const errorCode = (error as { errorCode?: string } | null)?.errorCode
        if (errorCode === 'MFA_CHALLENGE_EXPIRED' || errorCode === 'MFA_CHALLENGE_LOCKED') {
          this.mfaChallenge = null
        }
        throw error
      }
    },

    cancelMfa() {
      this.mfaChallenge = null
    },

    /** 冷启动/刷新后向服务端确认当前 Cookie 会话（/account）；网络异常时保留缓存用户（fail-open） */
    async ensureSession(): Promise<boolean> {
      if (isAuthSessionInvalidated()) return false
      if (this.sessionVerified) return true
      if (this.sessionProbeAttempted) return this.isLoggedIn
      this.sessionProbeAttempted = true
      if (!this.userInfo) return false
      try {
        const account = await authApi.account()
        this.userInfo = account as UserInfo
        saveCachedUser(this.userInfo)
        this.sessionVerified = true
        return true
      } catch (error) {
        if (isUnauthorizedError(error)) {
          invalidateAuthSession('session_expired')
          this.userInfo = null
          this.sessionVerified = false
          return false
        }
        // 网络不可达 / 5xx：不把离线误判为失效，沿用缓存用户打开壳；后续请求 401 再收敛
        return this.isLoggedIn
      }
    },

    async refreshAccount() {
      this.userInfo = await authApi.account() as UserInfo
      saveCachedUser(this.userInfo)
      this.sessionVerified = true
      this.sessionProbeAttempted = true
    },

    recordLoginFailure() {
      return recordFailedAttempt()
    },

    /** 仅清理本地会话态，不调用服务端（改密成功/当前会话被撤销后使用） */
    clearLocalSession() {
      clearLocalAuthState()
      endAuthSession()
      this.userInfo = null
      this.sessionVerified = false
      this.sessionProbeAttempted = false
      this.mfaChallenge = null
    },

    async logout() {
      try {
        if (this.isLoggedIn) await authApi.logout()
      } catch {
        // 网络/服务端失败不得把浏览器困在过期本地会话里；本地清理在 finally 兜底
      } finally {
        this.clearLocalSession()
        // ⚠ 刻意**不**清除 keep-login 偏好与已记住用户名：
        // 「主动登出」表达的是这次不想继续，而不是「以后别再保持登录」。
      }
    },

    /** 退出全部设备：服务端撤销所有会话后清理本地会话态 */
    async logoutAll() {
      await authApi.logoutAll()
      this.clearLocalSession()
    },
  },
})
