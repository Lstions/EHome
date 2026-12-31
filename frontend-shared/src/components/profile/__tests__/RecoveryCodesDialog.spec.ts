import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import { nextTick } from 'vue'
import RecoveryCodesDialog from '@/components/profile/RecoveryCodesDialog.vue'

const { mockSuccess, mockError } = vi.hoisted(() => ({
  mockSuccess: vi.fn(),
  mockError: vi.fn(),
}))
vi.mock('@/utils/feedback', () => ({
  default: { success: mockSuccess, error: mockError },
}))

describe('RecoveryCodesDialog.vue', () => {
  beforeEach(() => {
    vi.clearAllMocks()
  })

  it('展示恢复码；未勾选「我已保存」前不能完成；确认后 emit confirmed 并关闭', async () => {
    const wrapper = mount(RecoveryCodesDialog, {
      props: { modelValue: true, codes: ['AAAAA-BBBBB', 'CCCCC-DDDDD'] },
    })
    expect(wrapper.text()).toContain('AAAAA-BBBBB')
    expect(wrapper.text()).toContain('CCCCC-DDDDD')
    expect(wrapper.text()).toContain('仅显示一次')
    const confirm = () => wrapper.find('[data-testid="recovery-confirm"]').element as HTMLButtonElement
    expect(confirm().disabled).toBe(true)

    await wrapper.find('input[type="checkbox"]').setValue(true)
    await nextTick()
    expect(confirm().disabled).toBe(false)
    await wrapper.find('[data-testid="recovery-confirm"]').trigger('click')
    expect(wrapper.emitted('confirmed')).toHaveLength(1)
    expect(wrapper.emitted('update:modelValue')).toEqual([[false]])
  })

  it('modelValue=false 时不渲染内容', () => {
    const wrapper = mount(RecoveryCodesDialog, {
      props: { modelValue: false, codes: ['AAAAA-BBBBB'] },
    })
    expect(wrapper.find('[data-testid="recovery-codes"]').exists()).toBe(false)
  })

  it('重新打开时重置「已保存」勾选状态', async () => {
    const wrapper = mount(RecoveryCodesDialog, {
      props: { modelValue: true, codes: ['AAAAA-BBBBB'] },
    })
    await wrapper.find('input[type="checkbox"]').setValue(true)
    await nextTick()
    await wrapper.setProps({ modelValue: false })
    await wrapper.setProps({ modelValue: true })
    await nextTick()
    const confirm = wrapper.find('[data-testid="recovery-confirm"]').element as HTMLButtonElement
    expect(confirm.disabled).toBe(true)
  })

  it('复制全部恢复码：写入剪贴板并提示成功', async () => {
    const writeText = vi.fn().mockResolvedValue(undefined)
    vi.stubGlobal('navigator', { clipboard: { writeText } })
    try {
      const wrapper = mount(RecoveryCodesDialog, {
        props: { modelValue: true, codes: ['AAAAA-BBBBB', 'CCCCC-DDDDD'] },
      })
      await wrapper.find('[data-testid="recovery-copy"]').trigger('click')
      await Promise.resolve()
      expect(writeText).toHaveBeenCalledWith('AAAAA-BBBBB\nCCCCC-DDDDD')
      expect(mockSuccess).toHaveBeenCalled()
    } finally {
      vi.unstubAllGlobals()
    }
  })
})
