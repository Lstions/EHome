import { describe, it, expect } from 'vitest'
import { describeAuthError } from '@/utils/authErrorMessages'

describe('认证错误码文案映射', () => {
  it.each([
    ['INVALID_PASSWORD', '当前密码不正确'],
    ['MFA_ALREADY_ENABLED', '两步验证已经开启'],
    ['MFA_NOT_ENABLED', '两步验证尚未开启'],
    ['MFA_INVALID_CODE', '验证码错误，请检查后重试'],
    ['MFA_CHALLENGE_EXPIRED', '验证已过期，请重新登录'],
    ['MFA_CHALLENGE_LOCKED', '验证失败次数过多，请重新登录'],
    ['MFA_SETUP_EXPIRED', '设置已过期，请重新开始'],
    ['MFA_VERIFICATION_FAILED', '密码或验证码错误'],
    ['SESSION_NOT_FOUND', '会话不存在或已被撤销'],
    ['CSRF_ORIGIN_MISMATCH', '请求来源校验失败，请刷新页面后重试'],
    ['CSRF_HEADER_MISSING', '请求缺少必要的安全请求头，请刷新页面后重试'],
    ['RATE_LIMITED', '操作过于频繁，请稍后重试'],
  ])('%s → %s', (errorCode, expected) => {
    expect(describeAuthError({ errorCode })).toBe(expected)
  })

  it('未知 error_code 优先透传服务端 message', () => {
    expect(describeAuthError({ errorCode: 'SOMETHING_ELSE', message: '服务端说明' })).toBe('服务端说明')
  })

  it('429 且无 error_code 时给出限流文案；字符串/空值回退', () => {
    expect(describeAuthError({ status: 429 })).toContain('频繁')
    expect(describeAuthError('网络错误')).toBe('网络错误')
    expect(describeAuthError(null, '兜底')).toBe('兜底')
  })
})
