import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import LoginForm from '@/components/forms/LoginForm.vue'
import loginFormSource from '@/components/forms/LoginForm.vue?raw'

vi.mock('@element-plus/icons-vue', () => ({
  User: { name: 'User', template: '<i />' },
  Lock: { name: 'Lock', template: '<i />' },
}))

describe('LoginForm（保持登录 + 仅必填校验）', () => {
  beforeEach(() => {
    localStorage.clear()
  })

  it('文案：保持登录 + 勾选后 30 天内无需重新登录', () => {
    const wrapper = mount(LoginForm)
    expect(wrapper.text()).toContain('保持登录')
    expect(wrapper.text()).toContain('勾选后 30 天内无需重新登录')
    expect(wrapper.text()).not.toContain('记住我')
  })

  it('从偏好读取勾选状态与已记住用户名（keep_login 新 key）', () => {
    localStorage.setItem('keep_login', '1')
    localStorage.setItem('login_remembered_username', 'lstions')
    const wrapper = mount(LoginForm)
    const inputs = wrapper.findAll('input')
    expect((inputs[0].element as HTMLInputElement).value).toBe('lstions')
    const checkbox = wrapper.find('input[type="checkbox"]').element as HTMLInputElement
    expect(checkbox.checked).toBe(true)
  })

  it('兼容旧 key login_remember_me 的一次性迁移', () => {
    localStorage.setItem('login_remember_me', '1')
    const wrapper = mount(LoginForm)
    expect((wrapper.find('input[type="checkbox"]').element as HTMLInputElement).checked).toBe(true)
    expect(localStorage.getItem('keep_login')).toBe('1')
    expect(localStorage.getItem('login_remember_me')).toBeNull()
  })

  it('登录校验只保留必填：密码规则不再包含 min 6', () => {
    expect(loginFormSource).not.toContain('min: 6')
    expect(loginFormSource).not.toContain('密码长度至少6位')
  })
})
