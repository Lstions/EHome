import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'

const { mockReplace, mockPush } = vi.hoisted(() => ({ mockReplace: vi.fn(), mockPush: vi.fn() }))

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: mockPush, replace: mockReplace }),
  useRoute: () => ({ path: '/login', query: { reason: 'session_expired', redirect: '/dashboard' } }),
}))
vi.mock('@/api/auth', () => ({
  authApi: { initialization: vi.fn().mockResolvedValue({ state: 'initialized' }) },
}))
vi.mock('@/stores/user', () => ({
  useUserStore: () => ({ login: vi.fn(), verifyMfa: vi.fn(), cancelMfa: vi.fn(), recordLoginFailure: vi.fn() }),
}))
vi.mock('@/utils/loginLockout', () => ({
  getRemainingLockSeconds: vi.fn(() => 0),
  recordFailedAttempt: vi.fn(() => ({ locked: false, attempts: 1, remainingSeconds: 0 })),
  clearAttempts: vi.fn(),
}))
vi.mock('@/components/forms/LoginForm.vue', () => ({
  default: { name: 'LoginForm', template: '<div data-testid="login-form" />', props: ['disabled'], emits: ['success', 'error'] },
}))
vi.mock('@/components/forms/InitializeAdminForm.vue', () => ({
  default: { name: 'InitializeAdminForm', template: '<div />' },
}))
vi.mock('@/utils/prefetch', () => ({
  prefetchMainLayout: vi.fn().mockResolvedValue({}),
  prefetchDashboard: vi.fn().mockResolvedValue({}),
}))

import Login from '@/views/auth/Login.vue'

describe('Login 会话过期原因提示（Cookie 会话语义）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('reason=session_expired 时展示「保持登录 30 天 / 2FA 可信设备一直保持登录」说明，并移除 URL 中的 reason（保留 redirect）', async () => {
    const wrapper = mount(Login)
    await flushPromises()
    expect(wrapper.text()).toContain('登录状态已过期')
    expect(wrapper.text()).toContain('保持登录')
    expect(wrapper.text()).toContain('30 天')
    expect(wrapper.text()).toContain('2FA')
    expect(wrapper.text()).not.toContain('7 天')
    expect(mockReplace).toHaveBeenCalledWith({ path: '/login', query: { redirect: '/dashboard' } })
  })
})
