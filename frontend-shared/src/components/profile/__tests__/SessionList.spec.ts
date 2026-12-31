import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import SessionList from '@/components/profile/SessionList.vue'

const { mockSessions, mockRevoke, mockClearLocalSession, mockLogoutAll, mockPush, mockConfirm, mockSuccess, mockHandleError } = vi.hoisted(() => ({
  mockSessions: vi.fn(),
  mockRevoke: vi.fn(),
  mockClearLocalSession: vi.fn(),
  mockLogoutAll: vi.fn(),
  mockPush: vi.fn(),
  mockConfirm: vi.fn(),
  mockSuccess: vi.fn(),
  mockHandleError: vi.fn(),
}))

vi.mock('@/api/auth', () => ({
  authApi: { sessions: mockSessions, revokeSession: mockRevoke },
}))
vi.mock('@/stores/user', () => ({
  useUserStore: () => ({
    clearLocalSession: mockClearLocalSession,
    logoutAll: mockLogoutAll,
  }),
}))
vi.mock('vue-router', () => ({
  useRouter: () => ({ push: mockPush }),
}))
vi.mock('@/utils/feedback', () => ({
  default: {
    confirmDanger: mockConfirm,
    success: mockSuccess,
    handleError: mockHandleError,
    error: vi.fn(),
    info: vi.fn(),
    warning: vi.fn(),
  },
}))

const currentSession = {
  id: 's-current', current: true, kind: 'trusted', login_method: 'password_2fa',
  ip: '192.168.1.10', user_agent: 'Chrome/120', created_at: '2026-12-30T08:00:00Z',
  last_seen_at: '2026-12-31T08:00:00Z', expires_at: null,
}
const otherSession = {
  id: 's-other', current: false, kind: 'keep_login', login_method: 'password',
  ip: '10.0.0.2', user_agent: 'Firefox/121', created_at: '2026-12-01T08:00:00Z',
  last_seen_at: '2026-12-02T08:00:00Z', expires_at: '2027-01-30T08:00:00Z',
}

describe('SessionList.vue（登录设备管理）', () => {
  beforeEach(() => {
    vi.clearAllMocks()
    mockSessions.mockResolvedValue([currentSession, otherSession])
    mockRevoke.mockResolvedValue(undefined)
    mockLogoutAll.mockResolvedValue(undefined)
    mockConfirm.mockResolvedValue(true)
  })

  it('渲染设备列表：当前设备标记、类型/登录方式标签、IP、时间、有效期（null=长期有效）', async () => {
    const wrapper = mount(SessionList)
    await flushPromises()
    expect(wrapper.findAll('.session-item')).toHaveLength(2)
    expect(wrapper.find('[data-session-id="s-current"]').text()).toContain('当前设备')
    expect(wrapper.find('[data-session-id="s-current"]').text()).toContain('2FA 可信设备')
    expect(wrapper.find('[data-session-id="s-current"]').text()).toContain('密码 + 两步验证')
    expect(wrapper.find('[data-session-id="s-current"]').text()).toContain('192.168.1.10')
    expect(wrapper.find('[data-session-id="s-current"]').text()).toContain('长期有效')
    expect(wrapper.find('[data-session-id="s-other"]').text()).toContain('保持登录（30 天）')
    expect(wrapper.find('[data-session-id="s-other"]').text()).toContain('密码登录')
    expect(wrapper.find('[data-session-id="s-other"]').text()).toContain('10.0.0.2')
    expect(wrapper.find('[data-session-id="s-other"]').text()).not.toContain('长期有效')
  })

  it('撤销非当前设备：确认后调用 DELETE 并刷新列表', async () => {
    mockSessions.mockResolvedValueOnce([currentSession, otherSession]).mockResolvedValueOnce([currentSession])
    const wrapper = mount(SessionList)
    await flushPromises()
    await wrapper.find('[data-session-id="s-other"] .session-revoke').trigger('click')
    await flushPromises()
    expect(mockConfirm).toHaveBeenCalledOnce()
    expect(mockRevoke).toHaveBeenCalledWith('s-other')
    expect(mockSuccess).toHaveBeenCalledWith('已撤销该设备的登录')
    expect(mockSessions).toHaveBeenCalledTimes(2)
    expect(wrapper.findAll('.session-item')).toHaveLength(1)
    expect(mockClearLocalSession).not.toHaveBeenCalled()
  })

  it('退出当前设备：撤销当前会话后清本地会话并跳登录页', async () => {
    const wrapper = mount(SessionList)
    await flushPromises()
    await wrapper.find('[data-session-id="s-current"] .session-revoke').trigger('click')
    await flushPromises()
    expect(mockConfirm).toHaveBeenCalledOnce()
    expect(mockRevoke).toHaveBeenCalledWith('s-current')
    expect(mockClearLocalSession).toHaveBeenCalledOnce()
    expect(mockPush).toHaveBeenCalledWith('/login')
  })

  it('取消确认时不发撤销请求', async () => {
    mockConfirm.mockResolvedValue(false)
    const wrapper = mount(SessionList)
    await flushPromises()
    await wrapper.find('[data-session-id="s-other"] .session-revoke').trigger('click')
    await flushPromises()
    expect(mockRevoke).not.toHaveBeenCalled()
  })

  it('退出全部设备：确认后调用 logoutAll 并跳登录页', async () => {
    const wrapper = mount(SessionList)
    await flushPromises()
    await wrapper.find('[data-testid="logout-all"]').trigger('click')
    await flushPromises()
    expect(mockConfirm).toHaveBeenCalledOnce()
    expect(mockLogoutAll).toHaveBeenCalledOnce()
    expect(mockSuccess).toHaveBeenCalledWith('已退出全部设备')
    expect(mockPush).toHaveBeenCalledWith('/login')
  })

  it('加载失败：显示错误与重试按钮', async () => {
    mockSessions.mockRejectedValueOnce(Object.assign(new Error('load failed'), { status: 500 }))
    mockSessions.mockResolvedValueOnce([currentSession])
    const wrapper = mount(SessionList)
    await flushPromises()
    expect(wrapper.text()).toContain('load failed')
    const retry = wrapper.findAll('button').find(b => b.text().includes('重试'))
    expect(retry).toBeDefined()
    await retry!.trigger('click')
    await flushPromises()
    expect(wrapper.findAll('.session-item')).toHaveLength(1)
  })
})
