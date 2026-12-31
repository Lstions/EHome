/**
 * 认证/账户安全接口的统一错误文案映射（error_code → 用户可读中文）。
 * 服务端 message 仍作兜底（未知 error_code 时优先展示服务端原因）。
 */
const AUTH_ERROR_MESSAGES: Record<string, string> = {
  INVALID_PASSWORD: '当前密码不正确',
  MFA_ALREADY_ENABLED: '两步验证已经开启',
  MFA_NOT_ENABLED: '两步验证尚未开启',
  MFA_INVALID_CODE: '验证码错误，请检查后重试',
  MFA_CHALLENGE_EXPIRED: '验证已过期，请重新登录',
  MFA_CHALLENGE_LOCKED: '验证失败次数过多，请重新登录',
  MFA_SETUP_EXPIRED: '设置已过期，请重新开始',
  MFA_VERIFICATION_FAILED: '密码或验证码错误',
  SESSION_NOT_FOUND: '会话不存在或已被撤销',
  CSRF_ORIGIN_MISMATCH: '请求来源校验失败，请刷新页面后重试',
  CSRF_HEADER_MISSING: '请求缺少必要的安全请求头，请刷新页面后重试',
  RATE_LIMITED: '操作过于频繁，请稍后重试',
}

export function describeAuthError(error: unknown, fallback = '操作失败'): string {
  if (error && typeof error === 'object') {
    const candidate = error as { errorCode?: unknown; status?: unknown; message?: unknown }
    if (typeof candidate.errorCode === 'string' && AUTH_ERROR_MESSAGES[candidate.errorCode]) {
      return AUTH_ERROR_MESSAGES[candidate.errorCode]
    }
    if (candidate.status === 429) return AUTH_ERROR_MESSAGES.RATE_LIMITED
    if (typeof candidate.message === 'string' && candidate.message) return candidate.message
  }
  if (typeof error === 'string' && error) return error
  return fallback
}
