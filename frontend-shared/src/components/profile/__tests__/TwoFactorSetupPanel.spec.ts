import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { nextTick } from 'vue'
import TwoFactorSetupPanel from '@/components/profile/TwoFactorSetupPanel.vue'

const { mockStatus, mockSetup, mockEnable, mockDisable, mockRegenerate, mockSuccess, mockError } = vi.hoisted(() => ({
  mockStatus: vi.fn(),
  mockSetup: vi.fn(),
  mockEnable: vi.fn(),
  mockDisable: vi.fn(),
  mockRegenerate: vi.fn(),
  mockSuccess: vi.fn(),
  mockError: vi.fn(),
}))

vi.mock('@/api/auth', () => ({
  authApi: {
    mfaStatus: mockStatus,
    mfaSetup: mockSetup,
    mfaEnable: mockEnable,
    mfaDisable: mockDisable,
    mfaRegenerateRecoveryCodes: mockRegenerate,
  },
}))
vi.mock('@/utils/feedback', () => ({
  default: { success: mockSuccess, error: mockError, handleError: vi.fn() },
}))
vi.mock('@/utils/otpauthQr', () => ({
  renderOtpauthQrDataUrl: vi.fn(() => 'data:image/gif;base64,QR'),
}))

const disabledStatus = { enabled: false, confirmed_at: null, recovery_codes_remaining: 0 }
const enabledStatus = { enabled: true, confirmed_at: '2026-12-31T08:00:00Z', recovery_codes_remaining: 8 }
const setupResult = {
  secret: 'JBSWY3DPEHPK3PXP',
  otpauth_uri: 'otpauth://totp/EHomeSystem:admin?secret=JBSWY3DPEHPK3PXP',
  expires_at: '2026-12-31T08:10:00Z',
}

describe('TwoFactorSetupPanel.vue', () => {
  beforeEach(() => {
    vi.clearAllMocks()
  })

  it('未开启状态：展示开启入口；密码 → 二维码/手动密钥 → 验证码 → 一次性恢复码 → 确认已保存', async () => {
    mockStatus.mockResolvedValueOnce(disabledStatus).mockResolvedValueOnce({ ...enabledStatus, recovery_codes_remaining: 10 })
    mockSetup.mockResolvedValue(setupResult)
    mockEnable.mockResolvedValue(['AAAAA-BBBBB', 'CCCCC-DDDDD'])

    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    expect(wrapper.text()).toContain('未开启')
    await wrapper.find('[data-testid="2fa-enable-open"]').trigger('click')
    await nextTick()

    // 步骤 1：当前密码
    await wrapper.find('[data-testid="2fa-setup-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-setup-next"]').trigger('click')
    await flushPromises()
    expect(mockSetup).toHaveBeenCalledWith('current-password-1')

    // 步骤 2：二维码 + 手动密钥 + 验证码确认
    expect(wrapper.find('[data-testid="2fa-qr"]').exists()).toBe(true)
    expect(wrapper.find('[data-testid="2fa-qr"]').attributes('src')).toBe('data:image/gif;base64,QR')
    expect(wrapper.find('[data-testid="2fa-secret"]').text()).toBe('JBSWY3DPEHPK3PXP')
    expect(wrapper.text()).toContain('otpauth://totp/EHomeSystem:admin?secret=JBSWY3DPEHPK3PXP')

    await wrapper.find('[data-testid="2fa-enable-code"]').setValue('123456')
    await wrapper.find('[data-testid="2fa-enable-submit"]').trigger('click')
    await flushPromises()
    expect(mockEnable).toHaveBeenCalledWith('123456')

    // 步骤 3：恢复码仅展示一次，未确认已保存前不能完成
    expect(wrapper.find('[data-testid="recovery-codes"]').exists()).toBe(true)
    expect(wrapper.text()).toContain('AAAAA-BBBBB')
    expect(wrapper.text()).toContain('CCCCC-DDDDD')
    const confirmBefore = wrapper.find('[data-testid="recovery-confirm"]').element as HTMLButtonElement
    expect(confirmBefore.disabled).toBe(true)
    await wrapper.find('[data-testid="recovery-codes"]').element.ownerDocument!.querySelectorAll('input[type="checkbox"]')
    const checkbox = wrapper.find('input[type="checkbox"]')
    expect(checkbox.exists()).toBe(true)
    await checkbox.setValue(true)
    await nextTick()
    const confirmAfter = wrapper.find('[data-testid="recovery-confirm"]').element as HTMLButtonElement
    expect(confirmAfter.disabled).toBe(false)
    await wrapper.find('[data-testid="recovery-confirm"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-testid="recovery-codes"]').exists()).toBe(false)
    expect(mockStatus).toHaveBeenCalledTimes(2)
    expect(wrapper.text()).toContain('已开启')
    expect(wrapper.emitted('changed')).toHaveLength(1)
  })

  it('开启向导：密码为空 / 验证码格式错误时给出内联错误且不发请求', async () => {
    mockStatus.mockResolvedValue(disabledStatus)
    mockSetup.mockResolvedValue(setupResult)
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    await wrapper.find('[data-testid="2fa-enable-open"]').trigger('click')
    await nextTick()

    await wrapper.find('[data-testid="2fa-setup-next"]').trigger('click')
    await nextTick()
    expect(wrapper.text()).toContain('请输入当前密码')
    expect(mockSetup).not.toHaveBeenCalled()

    await wrapper.find('[data-testid="2fa-setup-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-setup-next"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-testid="2fa-enable-code"]').setValue('abc')
    await wrapper.find('[data-testid="2fa-enable-submit"]').trigger('click')
    await nextTick()
    expect(wrapper.text()).toContain('请输入身份验证器中的 6 位数字验证码')
    expect(mockEnable).not.toHaveBeenCalled()
  })

  it('开启确认失败：MFA_INVALID_CODE 显示内联错误并停留在验证码步骤', async () => {
    mockStatus.mockResolvedValue(disabledStatus)
    mockSetup.mockResolvedValue(setupResult)
    mockEnable.mockRejectedValue(Object.assign(new Error('bad code'), { errorCode: 'MFA_INVALID_CODE' }))
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    await wrapper.find('[data-testid="2fa-enable-open"]').trigger('click')
    await nextTick()
    await wrapper.find('[data-testid="2fa-setup-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-setup-next"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-testid="2fa-enable-code"]').setValue('123456')
    await wrapper.find('[data-testid="2fa-enable-submit"]').trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain('验证码错误，请检查后重试')
    expect(wrapper.find('[data-testid="2fa-enable-code"]').exists()).toBe(true)
    expect(mockStatus).toHaveBeenCalledTimes(1)
  })

  it('开启确认失败：MFA_SETUP_EXPIRED 引导重新输入密码开始设置', async () => {
    mockStatus.mockResolvedValue(disabledStatus)
    mockSetup.mockResolvedValue(setupResult)
    mockEnable.mockRejectedValue(Object.assign(new Error('expired'), { errorCode: 'MFA_SETUP_EXPIRED' }))
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    await wrapper.find('[data-testid="2fa-enable-open"]').trigger('click')
    await nextTick()
    await wrapper.find('[data-testid="2fa-setup-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-setup-next"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-testid="2fa-enable-code"]').setValue('123456')
    await wrapper.find('[data-testid="2fa-enable-submit"]').trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain('设置已过期，请重新输入密码开始设置。')
    expect(wrapper.find('[data-testid="2fa-setup-password"]').exists()).toBe(true)
  })

  it('已开启状态：展示开启时间与恢复码剩余数；关闭需密码 + 验证码并刷新状态/通知父组件', async () => {
    mockStatus.mockResolvedValueOnce(enabledStatus).mockResolvedValueOnce({ ...disabledStatus })
    mockDisable.mockResolvedValue(undefined)
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    expect(wrapper.text()).toContain('已开启')
    expect(wrapper.find('[data-testid="recovery-codes-remaining"]').text()).toBe('8')

    await wrapper.find('[data-testid="2fa-disable-open"]').trigger('click')
    await nextTick()
    await wrapper.find('[data-testid="2fa-disable-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-disable-code"]').setValue('123456')
    await wrapper.find('[data-testid="2fa-disable-submit"]').trigger('click')
    await flushPromises()

    expect(mockDisable).toHaveBeenCalledWith({ password: 'current-password-1', code: '123456' })
    expect(mockSuccess).toHaveBeenCalledWith('两步验证已关闭')
    expect(mockStatus).toHaveBeenCalledTimes(2)
    expect(wrapper.emitted('changed')).toHaveLength(1)
    expect(wrapper.text()).toContain('未开启')
  })

  it('关闭失败：MFA_VERIFICATION_FAILED 显示内联错误且不提示成功', async () => {
    mockStatus.mockResolvedValue(enabledStatus)
    mockDisable.mockRejectedValue(Object.assign(new Error('bad'), { errorCode: 'MFA_VERIFICATION_FAILED' }))
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    await wrapper.find('[data-testid="2fa-disable-open"]').trigger('click')
    await nextTick()
    await wrapper.find('[data-testid="2fa-disable-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-disable-code"]').setValue('123456')
    await wrapper.find('[data-testid="2fa-disable-submit"]').trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain('密码或验证码错误')
    expect(mockSuccess).not.toHaveBeenCalled()
    expect(wrapper.emitted('changed')).toBeUndefined()
  })

  it('重新生成恢复码：密码 + TOTP → 展示新恢复码 → 确认后刷新', async () => {
    mockStatus.mockResolvedValue(enabledStatus)
    mockRegenerate.mockResolvedValue(['NEW00-11111', 'NEW00-22222'])
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    await wrapper.find('[data-testid="2fa-regenerate-open"]').trigger('click')
    await nextTick()
    await wrapper.find('[data-testid="2fa-regenerate-password"]').setValue('current-password-1')
    await wrapper.find('[data-testid="2fa-regenerate-code"]').setValue('654321')
    await wrapper.find('[data-testid="2fa-regenerate-submit"]').trigger('click')
    await flushPromises()
    expect(mockRegenerate).toHaveBeenCalledWith({ password: 'current-password-1', code: '654321' })
    expect(wrapper.find('[data-testid="recovery-codes"]').exists()).toBe(true)
    expect(wrapper.text()).toContain('NEW00-11111')
    await wrapper.find('input[type="checkbox"]').setValue(true)
    await nextTick()
    await wrapper.find('[data-testid="recovery-confirm"]').trigger('click')
    await flushPromises()
    expect(mockStatus).toHaveBeenCalledTimes(2)
    expect(wrapper.emitted('changed')).toHaveLength(1)
  })

  it('状态读取失败：显示错误与重试入口，重试成功后恢复', async () => {
    mockStatus.mockRejectedValueOnce(Object.assign(new Error('服务不可用'), { status: 500 }))
    mockStatus.mockResolvedValueOnce(disabledStatus)
    const wrapper = mount(TwoFactorSetupPanel)
    await flushPromises()
    expect(wrapper.text()).toContain('服务不可用')
    const retry = wrapper.findAll('button').find(b => b.text().includes('重试'))
    expect(retry).toBeDefined()
    await retry!.trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain('未开启')
  })
})
