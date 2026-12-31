import { describe, it, expect, beforeEach, vi } from 'vitest'
import {
  isKeepLogin,
  getRememberedUsername,
  persistLoginPreference,
  clearLoginPreference,
} from '@/utils/loginPreference'

/**
 * 「保持登录」偏好持久化契约（2026-12-31 鉴权增强）。
 *  ① 新 key `keep_login` 存勾选；首次读取兼容旧 key `login_remember_me` 并迁移一次
 *  ② 勾选时一并记住用户名（下次预填）；取消勾选必须连带清掉用户名（PII 不能残留）
 *  ③ 存储不可用（隐私模式）时不得抛错
 */
describe('登录偏好：保持登录', () => {
  beforeEach(() => {
    localStorage.clear()
  })

  it('默认：未保持、无用户名', () => {
    expect(isKeepLogin()).toBe(false)
    expect(getRememberedUsername()).toBe('')
  })

  it('勾选后写入新 key `keep_login` 并能读回勾选状态与用户名（相当于刷新页面后）', () => {
    persistLoginPreference(true, 'lstions')
    expect(localStorage.getItem('keep_login')).toBe('1')
    expect(isKeepLogin()).toBe(true)
    expect(getRememberedUsername()).toBe('lstions')
    // 不再写旧 key
    expect(localStorage.getItem('login_remember_me')).toBeNull()
  })

  it('取消勾选时连带清除用户名与旧 key（不残留 PII）', () => {
    localStorage.setItem('login_remember_me', '1')
    persistLoginPreference(true, 'lstions')
    expect(getRememberedUsername()).toBe('lstions')

    persistLoginPreference(false)
    expect(isKeepLogin()).toBe(false)
    expect(getRememberedUsername()).toBe('')
    expect(localStorage.getItem('keep_login')).toBeNull()
    expect(localStorage.getItem('login_remembered_username')).toBeNull()
    expect(localStorage.getItem('login_remember_me')).toBeNull()
  })

  it('勾选但未传用户名：保留勾选、不改动既有用户名', () => {
    persistLoginPreference(true, 'alice')
    persistLoginPreference(true)
    expect(isKeepLogin()).toBe(true)
    expect(getRememberedUsername()).toBe('alice')
  })

  it('clearLoginPreference 能单独清除（含旧 key）', () => {
    persistLoginPreference(true, 'bob')
    localStorage.setItem('login_remember_me', '1')
    clearLoginPreference()
    expect(isKeepLogin()).toBe(false)
    expect(getRememberedUsername()).toBe('')
    expect(localStorage.getItem('login_remember_me')).toBeNull()
  })

  describe('旧 key `login_remember_me` 兼容迁移', () => {
    it('旧 key=1 且新 key 缺失：迁移为 keep_login=1 并移除旧 key', () => {
      localStorage.setItem('login_remember_me', '1')
      expect(isKeepLogin()).toBe(true)
      expect(localStorage.getItem('keep_login')).toBe('1')
      expect(localStorage.getItem('login_remember_me')).toBeNull()
      // 再读一次走新 key
      expect(isKeepLogin()).toBe(true)
    })

    it('旧 key=0 或缺失：不视为保持登录', () => {
      localStorage.setItem('login_remember_me', '0')
      expect(isKeepLogin()).toBe(false)
      expect(localStorage.getItem('keep_login')).toBeNull()
      expect(localStorage.getItem('login_remember_me')).toBeNull()
    })

    it('新旧 key 并存时以新 key 为准并清理旧 key', () => {
      localStorage.setItem('keep_login', '0')
      localStorage.setItem('login_remember_me', '1')
      expect(isKeepLogin()).toBe(false)
      expect(localStorage.getItem('login_remember_me')).toBeNull()

      localStorage.setItem('keep_login', '1')
      localStorage.setItem('login_remember_me', '0')
      expect(isKeepLogin()).toBe(true)
      expect(localStorage.getItem('login_remember_me')).toBeNull()
    })
  })

  /**
   * 存储不可用（Safari 无痕 / 配额耗尽 / 被策略禁用）时，读写都必须静默降级。
   * 整块替换全局对象才能真实模拟"存储不可用"（见旧版说明）。
   */
  it('存储不可用（读写都抛错）时不崩溃、不写入', () => {
    localStorage.clear()
    vi.stubGlobal('localStorage', {
      getItem: () => { throw new Error('SecurityError') },
      setItem: () => { throw new Error('QuotaExceededError') },
      removeItem: () => { throw new Error('SecurityError') },
    })
    try {
      expect(() => persistLoginPreference(true, 'x')).not.toThrow()
      expect(() => isKeepLogin()).not.toThrow()
      expect(() => getRememberedUsername()).not.toThrow()
      expect(() => clearLoginPreference()).not.toThrow()
      expect(isKeepLogin()).toBe(false)
      expect(getRememberedUsername()).toBe('')
    } finally {
      vi.unstubAllGlobals()
    }
    // 恢复后仍能正常工作（降级不污染真实存储）
    expect(isKeepLogin()).toBe(false)
    persistLoginPreference(true, 'ok')
    expect(getRememberedUsername()).toBe('ok')
  })
})
