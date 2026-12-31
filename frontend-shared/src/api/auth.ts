import client, { type ApiEnvelope } from './client'

export interface LoginRequest {
  username: string
  password: string
  keepLogin?: boolean
}

export interface InitializeRequest {
  credential: string
  username: string
  password: string
  email?: string
}

export interface AccountInfo {
  id: number
  username: string
  email: string
  enabled?: boolean
}

export type SessionKind = 'standard' | 'keep_login' | 'trusted'

export interface LoginSessionInfo {
  kind: SessionKind
  trusted: boolean
  expires_at: string | null
}

export interface AuthenticatedLoginResponse {
  token: string
  user: AccountInfo
  session: LoginSessionInfo
}

export interface MfaChallengeResponse {
  mfa_required: true
  mfa_token: string
  expires_in: number
}

export type LoginResponse = AuthenticatedLoginResponse | MfaChallengeResponse

/** 登录响应的 2FA 挑战分支判定（服务端以 mfa_required 区分） */
export function isMfaChallenge(response: LoginResponse): response is MfaChallengeResponse {
  return (response as MfaChallengeResponse).mfa_required === true
}

export interface LoginSessionItem {
  id: string
  current: boolean
  kind: string
  login_method: string
  ip: string
  user_agent: string
  created_at: string
  last_seen_at: string
  expires_at: string | null
}

export interface MfaStatus {
  enabled: boolean
  confirmed_at: string | null
  recovery_codes_remaining: number
}

export interface MfaSetupResult {
  secret: string
  otpauth_uri: string
  expires_at: string
}

export interface MfaVerifyRequest {
  password: string
  code: string
}

export type AuthState = 'uninitialized' | 'initialized' | 'migration_required' | 'disabled'

export const authApi = {
  async initialization(): Promise<{ state: AuthState }> {
    const response = await client.get<unknown, ApiEnvelope<{ state: AuthState }>>('/api/v1/auth/initialization')
    return response.data
  },

  async login(data: LoginRequest): Promise<LoginResponse> {
    const response = await client.post<unknown, ApiEnvelope<LoginResponse>>('/api/v1/auth/login', data)
    return response.data
  },

  async login2fa(mfaToken: string, code: string): Promise<AuthenticatedLoginResponse> {
    const response = await client.post<unknown, ApiEnvelope<AuthenticatedLoginResponse>>(
      '/api/v1/auth/login/2fa',
      { mfa_token: mfaToken, code }
    )
    return response.data
  },

  async initialize(data: InitializeRequest): Promise<void> {
    await client.post('/api/v1/auth/initialize', data)
  },

  /** 仅退出当前会话（其它设备保持登录） */
  async logout(): Promise<void> {
    await client.post('/api/v1/auth/logout', {})
  },

  /** 退出全部设备并撤销所有会话 */
  async logoutAll(): Promise<void> {
    await client.post('/api/v1/account/logout-all', {})
  },

  async account(): Promise<AccountInfo> {
    const response = await client.get<unknown, ApiEnvelope<AccountInfo>>('/api/v1/account')
    return response.data
  },

  async changePassword(data: { old_password: string; new_password: string }): Promise<void> {
    await client.post('/api/v1/account/password', data)
  },

  async sessions(): Promise<LoginSessionItem[]> {
    const response = await client.get<unknown, ApiEnvelope<{ items: LoginSessionItem[] }>>('/api/v1/account/sessions')
    return response.data?.items ?? []
  },

  async revokeSession(id: string): Promise<void> {
    await client.delete(`/api/v1/account/sessions/${encodeURIComponent(id)}`)
  },

  async mfaStatus(): Promise<MfaStatus> {
    const response = await client.get<unknown, ApiEnvelope<MfaStatus>>('/api/v1/account/2fa')
    return response.data
  },

  async mfaSetup(password: string): Promise<MfaSetupResult> {
    const response = await client.post<unknown, ApiEnvelope<MfaSetupResult>>('/api/v1/account/2fa/setup', { password })
    return response.data
  },

  async mfaEnable(code: string): Promise<string[]> {
    const response = await client.post<unknown, ApiEnvelope<{ recovery_codes: string[] }>>('/api/v1/account/2fa/enable', { code })
    return response.data?.recovery_codes ?? []
  },

  async mfaDisable(data: MfaVerifyRequest): Promise<void> {
    await client.post('/api/v1/account/2fa/disable', data)
  },

  async mfaRegenerateRecoveryCodes(data: MfaVerifyRequest): Promise<string[]> {
    const response = await client.post<unknown, ApiEnvelope<{ recovery_codes: string[] }>>(
      '/api/v1/account/2fa/recovery-codes/regenerate',
      data
    )
    return response.data?.recovery_codes ?? []
  },

  // 2026-11-15 用户裁定：危险操作只保留二次点击确认，不再要求输入账户密码；
  // 故原「重新验证身份」接口包装已删除（后端也不再下发 recent_auth_required）。
  // 2026-12-31 鉴权增强：令牌改由 HttpOnly Cookie 承载，不再提供客户端 getToken()。
}
