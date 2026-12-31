import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import Profile from '../Profile.vue'
import profileSource from '../Profile.vue?raw'

// Mock vue-router
vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
}))

const {
  mockLogout,
  mockClearLocalSession,
  mockChangePassword,
  mockMfaStatus,
  mockMfaSetup,
  mockMfaEnable,
  mockMfaDisable,
  mockMfaRegenerate,
  mockSessions,
  mockRevokeSession,
  mockFeedbackSuccess,
  mockFeedbackHandleError,
} = vi.hoisted(() => ({
  mockLogout: vi.fn(() => Promise.resolve()),
  mockClearLocalSession: vi.fn(),
  mockChangePassword: vi.fn(() => Promise.resolve()),
  mockMfaStatus: vi.fn(),
  mockMfaSetup: vi.fn(),
  mockMfaEnable: vi.fn(),
  mockMfaDisable: vi.fn(),
  mockMfaRegenerate: vi.fn(),
  mockSessions: vi.fn(),
  mockRevokeSession: vi.fn(),
  mockFeedbackSuccess: vi.fn(),
  mockFeedbackHandleError: vi.fn(),
}))

vi.mock('@/stores/user', () => ({
  useUserStore: () => ({
    userInfo: { id: 1, username: 'testadmin', email: 'admin@test.com', role: 'admin' },
    isLoggedIn: true,
    logout: mockLogout,
    clearLocalSession: mockClearLocalSession,
  }),
}))

vi.mock('@/api/auth', () => ({
  authApi: {
    changePassword: mockChangePassword,
    mfaStatus: mockMfaStatus,
    mfaSetup: mockMfaSetup,
    mfaEnable: mockMfaEnable,
    mfaDisable: mockMfaDisable,
    mfaRegenerateRecoveryCodes: mockMfaRegenerate,
    sessions: mockSessions,
    revokeSession: mockRevokeSession,
  },
}))

vi.mock('@/utils/feedback', () => ({
  default: {
    success: mockFeedbackSuccess,
    handleError: mockFeedbackHandleError,
    error: vi.fn(),
    info: vi.fn(),
    warning: vi.fn(),
    confirmDanger: vi.fn().mockResolvedValue(false),
  },
}))

vi.mock('@/composables/useResponsive', () => ({
  useResponsive: () => ({
    width: { value: 1440 },
    isMobile: { value: false },
    isTablet: { value: false },
    isDesktop: { value: true },
  }),
}))

vi.mock('@element-plus/icons-vue', () => ({
  UserFilled: { name: 'UserFilled', template: '<i />' },
  ArrowLeft: { name: 'ArrowLeft', template: '<i />' },
}))

describe('Profile.vue', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    sessionStorage.clear()
    mockMfaStatus.mockResolvedValue({ enabled: false, confirmed_at: null, recovery_codes_remaining: 0 })
    mockSessions.mockResolvedValue([])
  })

  it('renders the profile-page container', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.find('.profile-page').exists()).toBe(true)
  })

  it('renders PageHeader with title "个人设置"', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.find('.page-header').exists()).toBe(true)
    expect(wrapper.find('.page-header h2').text()).toContain('个人设置')
  })

  it('displays user info from store', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.text()).toContain('testadmin')
    expect(wrapper.text()).toContain('admin@test.com')
  })

  it('renders the fixed system administrator identity', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.text()).toContain('系统管理员')
  })

  it('renders password form fields with empty values', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    const inputs = wrapper.findAll('input')
    expect(inputs.length).toBeGreaterThanOrEqual(3)
    inputs.forEach(input => {
      expect((input.element as HTMLInputElement).value).toBe('')
    })
  })

  it('renders submit and reset buttons', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    const buttons = wrapper.findAll('.el-button')
    const texts = buttons.map(b => b.text())
    expect(texts.some(t => t.includes('提交'))).toBe(true)
    expect(texts.some(t => t.includes('重置'))).toBe(true)
  })

  it('renders user info card section', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.find('.info-card').exists()).toBe(true)
  })

  it('does not call changePassword on mount', async () => {
    mount(Profile)
    await flushPromises()
    expect(mockChangePassword).not.toHaveBeenCalled()
  })

  it('renders account security sections: 2FA panel + login devices, loading both APIs', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.text()).toContain('两步验证（2FA）')
    expect(wrapper.text()).toContain('登录设备')
    expect(mockMfaStatus).toHaveBeenCalledTimes(1)
    expect(mockSessions).toHaveBeenCalledTimes(1)
  })

  it('密码修改提示与 D-6 策略一致：12–72 字节、不得与用户名或当前密码相同', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    expect(wrapper.text()).toContain('密码长度需为 12–72 字节，且不能与用户名或当前密码相同')
    // 提示统一走共享密码策略，避免与初始化/后端策略漂移
    expect(profileSource).toContain('validateNewPassword')
  })

  // ── C-ops 审计回归钉（2026-10-21）──────────────────────────────────────
  it('C-ops：新密码 placeholder 不再与 form-tip 规则说明重复', async () => {
    const wrapper = mount(Profile)
    await flushPromises()
    const placeholders = wrapper.findAll('input').map(i => (i.element as HTMLInputElement).placeholder)
    expect(placeholders).toContain('请输入新密码')
    expect(placeholders, 'placeholder 与 form-tip 文案重复').not.toContain('至少 8 位字符')
    // 规则说明仍完整保留在 form-tip 里（不能把提示也删了）
    expect(wrapper.text()).toContain('密码长度需为 12–72 字节，且不能与用户名或当前密码相同')
  })

  it('C-ops：窄屏横向内距交还 main（与其它页对齐），桌面两卡等高', () => {
    expect(profileSource).toMatch(/@media \(max-width: 768px\)[\s\S]*?\.profile-page \{\s*padding: 0 0 16px;/)
    expect(profileSource, '仍保留叠加在 main 之上的 12px 横向内距').not.toContain('padding: 0 12px 16px')
    expect(profileSource).toMatch(/\.profile-page :deep\(\.el-col\) \{\s*display: flex;/)
    expect(profileSource).toMatch(/\.profile-page :deep\(\.el-col > \.el-card\) \{[^}]*flex: 1 1 auto/)
  })
})
