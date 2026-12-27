import { beforeEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import DeviceSettingsPanel from '../../DeviceSettingsPanel.vue'
import { FAILURE_NO_READBACK_MESSAGE } from '../useDeviceSettings'

const feedbackMocks = vi.hoisted(() => ({
  success: vi.fn(),
  error: vi.fn(),
  warning: vi.fn(),
  info: vi.fn(),
  confirm: vi.fn(),
}))

vi.mock('@/utils/feedback', () => ({
  extractErrorMessage: (error: unknown, fallback = '操作失败') => (error instanceof Error ? error.message : (typeof error === 'string' ? error : fallback)),
  feedback: feedbackMocks,
}))

let mockState: any

vi.mock('@/views/edge-device/shared/settings/useDeviceSettings', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/views/edge-device/shared/settings/useDeviceSettings')>()
  return { ...actual, useDeviceSettings: () => mockState }
})

const changedField = {
  action: { definition: { id: 'set_battery_voltage_profile', name: '设置电池电压参数', description: '' } },
  key: 'set_battery_voltage_profile:charge_voltage',
  param: 'charge_voltage',
  label: '恒压充电电压',
  type: 'number',
  unit: 'V',
  precision: 1,
  options: [],
  current: 58.4,
  draft: 56.0,
}

const rolledBackStep = {
  actionId: 'set_battery_voltage_profile',
  name: '设置电池电压参数',
  detail: '恒压充电电压 58.4 V → 56.0 V',
  status: 'failed' as const,
  message: '子命令失败（设备拒绝/回读不一致）；已恢复原值',
  result: {
    outcome: 'rolled_back' as const,
    outcomeText: '已回滚到原值',
    summary: '写入失败，已自动回滚到原值',
    rollback: 'complete' as const,
    fields: [
      { param: 'charge_voltage', label: '恒压充电电压', outcome: 'rolled_back' as const, outcomeText: '已回滚' },
      { param: 'float_voltage', label: '浮充充电电压', outcome: 'rolled_back' as const, outcomeText: '已回滚' },
    ],
  },
}

const applyMock = vi.fn(async () => false)

beforeEach(() => {
  setActivePinia(createPinia())
  vi.clearAllMocks()
  applyMock.mockResolvedValue(false)
  mockState = {
    phase: ref('ready'),
    readError: ref(''),
    snapshotAt: ref('12:00:00'),
    snapshotMissingReadback: ref(false),
    hasDraft: ref(false),
    applySteps: ref([rolledBackStep]),
    lastActionError: ref('子命令失败（设备拒绝/回读不一致）；已恢复原值'),
    lastActionStatus: ref('failed'),
    lastActionMessage: ref('子命令失败（设备拒绝/回读不一致）；已恢复原值'),
    groups: ref([]),
    changes: ref([changedField]),
    errors: ref({}),
    canApply: ref(true),
    readActionId: ref('read_eeprom'),
    readActionIds: ref(['read_eeprom']),
    runningAction: ref(''),
    load: vi.fn(),
    setField: vi.fn(),
    discard: vi.fn(),
    apply: applyMock,
    runAction: vi.fn(async () => true),
  }
})

describe('DeviceSettingsPanel 进度与结果展示', () => {
  it('应用失败后进度弹窗展示回滚标题/提示与字段级结果，仍只提交一个动作', async () => {
    const wrapper = mount(DeviceSettingsPanel, {
      props: { deviceId: 7, showSideInfo: false },
      global: { stubs: { teleport: true } },
    })
    await flushPromises()
    const applyButton = wrapper.findAll('button').find((button) => button.text() === '应用修改')
    expect(applyButton).toBeTruthy()
    await applyButton!.trigger('click')
    const confirmButton = wrapper.findAll('button').find((button) => button.text() === '确认应用')
    expect(confirmButton).toBeTruthy()
    await confirmButton!.trigger('click')
    await flushPromises()
    expect(applyMock).toHaveBeenCalledTimes(1)
    const text = wrapper.text()
    expect(text).toContain('写入失败，已自动回滚')
    expect(text).toContain('成功 0 项，失败/未执行 1 项')
    expect(text).toContain('设置电池电压参数：写入失败，已自动回滚到原值')
    expect(text).toContain('失败动作已由后端自动回滚到原值')
    expect(text).toContain('恒压充电电压：已回滚')
    expect(text).toContain('浮充充电电压：已回滚')
    expect(wrapper.findAll('.dp-progress-item')).toHaveLength(1)
  })

  it('处理中状态展示处理中标题与提示，不显示失败标题', async () => {
    mockState.applySteps = ref([{
      actionId: 'set_battery_voltage_profile',
      name: '设置电池电压参数',
      detail: '恒压充电电压 58.4 V → 56.0 V',
      status: 'processing',
      message: '操作仍在处理中，请稍后重新读取设备设置或查看操作记录',
    }])
    const wrapper = mount(DeviceSettingsPanel, {
      props: { deviceId: 7, showSideInfo: false },
      global: { stubs: { teleport: true } },
    })
    await flushPromises()
    await wrapper.findAll('button').find((button) => button.text() === '应用修改')!.trigger('click')
    await wrapper.findAll('button').find((button) => button.text() === '确认应用')!.trigger('click')
    await flushPromises()
    const text = wrapper.text()
    expect(text).toContain('操作仍在处理中')
    expect(text).toContain('后端仍在处理')
    expect(text).not.toContain('应用未完全成功')
    expect(text).toContain('请勿重复提交')
  })

  it('写入结果缺少回读导致快照作废时，重新读取先弹确认且不静默丢弃草稿', async () => {
    const discard = vi.fn()
    const load = vi.fn(async () => {})
    mockState = {
      ...mockState,
      phase: ref('ready'),
      readError: ref(FAILURE_NO_READBACK_MESSAGE),
      snapshotAt: ref(''),
      snapshotMissingReadback: ref(true),
      groups: ref([{ id: 'battery', label: '电池设置', fields: [], actions: [] }]),
      changes: ref([]),
      hasDraft: ref(true),
      canApply: ref(false),
      applySteps: ref([]),
      discard,
      load,
    }
    const wrapper = mount(DeviceSettingsPanel, {
      props: { deviceId: 7, showSideInfo: false },
      global: { stubs: { teleport: true } },
    })
    await flushPromises()
    const text = wrapper.text()
    expect(text).toContain('写入结果缺少设备回读')
    expect(text).toContain(FAILURE_NO_READBACK_MESSAGE)
    expect(text).toContain('写入结果缺少设备回读，旧快照已作废')
    expect(text).not.toContain('读取设备当前设置失败')

    const reloadButton = wrapper.find('.dp-snapshot .snap-right button')
    expect(reloadButton.exists()).toBe(true)
    await reloadButton.trigger('click')
    await flushPromises()
    // 有草稿时必须先弹确认，不能直接 discard/load。
    expect(discard).not.toHaveBeenCalled()
    expect(load).not.toHaveBeenCalled()
    const modal = wrapper.find('.confirm-modal')
    expect(modal.exists()).toBe(true)
    expect(modal.text()).toContain('重新读取')
    expect(modal.text()).toContain('放弃')

    await modal.find('.dp-modal-foot button.primary').trigger('click')
    await flushPromises()
    expect(discard).toHaveBeenCalledTimes(1)
    expect(load).toHaveBeenCalledTimes(1)
  })
})
