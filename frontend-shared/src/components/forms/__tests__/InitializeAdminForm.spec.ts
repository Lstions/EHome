import { describe, it, expect, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import InitializeAdminForm from '@/components/forms/InitializeAdminForm.vue'
import initializeSource from '@/components/forms/InitializeAdminForm.vue?raw'

vi.mock('@element-plus/icons-vue', () => ({
  Key: { name: 'Key', template: '<i />' },
  Lock: { name: 'Lock', template: '<i />' },
  Message: { name: 'Message', template: '<i />' },
  User: { name: 'User', template: '<i />' },
}))

describe('InitializeAdminForm（D-6 密码策略）', () => {
  it('页面提示与占位符同步为 12–72 字节、不得与用户名相同（不再出现「至少 8 位」）', () => {
    const wrapper = mount(InitializeAdminForm)
    expect(wrapper.text()).toContain('密码长度需为 12–72 字节，且不能与用户名相同。')
    expect(wrapper.text()).not.toContain('至少 8 位')
    const passwords = wrapper.findAll('input[type="password"]').map(i => (i.element as HTMLInputElement).placeholder)
    expect(passwords).toContain('请输入管理员密码')
  })

  it('校验与共享密码策略同源（validateNewPassword），不再使用 min: 8 规则', () => {
    expect(initializeSource).toContain('validateNewPassword')
    expect(initializeSource).not.toContain('min: 8')
  })
})
