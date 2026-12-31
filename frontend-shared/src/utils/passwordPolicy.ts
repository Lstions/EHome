/**
 * 统一新密码策略（方案 D-6，2026-12-31）：
 *   · 新设置/修改的密码为 UTF-8 12–72 字节（bcrypt 72 字节上限）
 *   · 不得与用户名相同（去除首尾空格后比较）
 * 登录不应用该策略校验（存量短密码仍可登录）。
 */
export const PASSWORD_MIN_BYTES = 12
export const PASSWORD_MAX_BYTES = 72

export function passwordByteLength(value: string): number {
  return new TextEncoder().encode(value).length
}

/** 返回第一条策略错误文案；通过校验返回 null */
export function validateNewPassword(value: string, username?: string): string | null {
  const bytes = passwordByteLength(value)
  if (bytes < PASSWORD_MIN_BYTES) return `密码至少需要 ${PASSWORD_MIN_BYTES} 字节`
  if (bytes > PASSWORD_MAX_BYTES) return `密码最多 ${PASSWORD_MAX_BYTES} 字节`
  const trimmedUsername = (username ?? '').trim()
  if (trimmedUsername && value === trimmedUsername) return '密码不能与用户名相同'
  return null
}
