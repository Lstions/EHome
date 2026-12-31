import { describe, it, expect } from 'vitest'
import {
  PASSWORD_MAX_BYTES,
  PASSWORD_MIN_BYTES,
  passwordByteLength,
  validateNewPassword,
} from '@/utils/passwordPolicy'

describe('新密码策略（D-6：12–72 字节、不得与用户名相同）', () => {
  it('常量：12 / 72 字节', () => {
    expect(PASSWORD_MIN_BYTES).toBe(12)
    expect(PASSWORD_MAX_BYTES).toBe(72)
  })

  it('byteLength 按 UTF-8 字节计数（中文 3 字节）', () => {
    expect(passwordByteLength('abc')).toBe(3)
    expect(passwordByteLength('密码密码')).toBe(12)
  })

  it('通过：12–72 字节且不等于用户名', () => {
    expect(validateNewPassword('strong-password-123', 'admin')).toBeNull()
    expect(validateNewPassword('123456789012', 'admin')).toBeNull()
    expect(validateNewPassword('a'.repeat(72), 'admin')).toBeNull()
  })

  it('拒绝：不足 12 字节（含多字节字符）', () => {
    expect(validateNewPassword('short', 'admin')).toContain('12')
    expect(validateNewPassword('密码密', 'admin')).toContain('12') // 9 字节（多字节字符按字节计数）
  })

  it('恰好 12 字节中文通过', () => {
    expect(validateNewPassword('密码密码', 'admin')).toBeNull()
  })

  it('拒绝：超过 72 字节', () => {
    expect(validateNewPassword('a'.repeat(73), 'admin')).toContain('72')
  })

  it('拒绝：与用户名相同（用户名去首尾空格比较）', () => {
    expect(validateNewPassword('administrator', ' administrator ')).toContain('用户名')
    expect(validateNewPassword('administrator', undefined)).toBeNull()
  })
})
