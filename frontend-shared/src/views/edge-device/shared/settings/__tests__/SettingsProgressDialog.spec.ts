import { describe, expect, it } from 'vitest'
import { mount } from '@vue/test-utils'
import SettingsProgressDialog from '../SettingsProgressDialog.vue'
import type { ApplyStep } from '../useDeviceSettings'

function mountDialog(steps: ApplyStep[], overrides: Record<string, unknown> = {}) {
  return mount(SettingsProgressDialog, {
    props: {
      visible: true,
      title: '写入失败，已自动回滚',
      subtitle: '成功 0 项，失败/未执行 1 项',
      steps,
      finished: true,
      allOk: false,
      ...overrides,
    } as any,
    global: { stubs: { teleport: true } },
  })
}

describe('SettingsProgressDialog 字段级结果', () => {
  it('在一个动作内展示字段级结果与整体摘要，而非把子步骤当第二个操作', () => {
    const wrapper = mountDialog([{
      actionId: 'set_battery_voltage_profile',
      name: '设置电池电压参数',
      detail: '恒压充电电压 58.4 V → 56.0 V；浮充充电电压 58.0 V → 54.0 V',
      status: 'failed',
      message: '子命令失败（设备拒绝/回读不一致）；已恢复原值',
      result: {
        outcome: 'rolled_back',
        outcomeText: '已回滚到原值',
        summary: '写入失败，已自动回滚到原值',
        rollback: 'complete',
        fields: [
          { param: 'charge_voltage', label: '恒压充电电压', outcome: 'rolled_back', outcomeText: '已回滚' },
          { param: 'float_voltage', label: '浮充充电电压', outcome: 'rolled_back', outcomeText: '已回滚' },
          { param: 'low_voltage', label: '低电锁机电压', outcome: 'unchanged', outcomeText: '未变更' },
        ],
      },
    }])
    expect(wrapper.findAll('.dp-progress-item')).toHaveLength(1)
    const text = wrapper.text()
    expect(text).toContain('设置电池电压参数')
    expect(text).toContain('恒压充电电压：已回滚')
    expect(text).toContain('浮充充电电压：已回滚')
    expect(text).toContain('低电锁机电压：未变更')
    expect(text).toContain('写入失败，已自动回滚到原值')
    expect(wrapper.find('.dp-progress-state').classes()).toContain('bad')
  })

  it('外部改动/未生效/被拒绝等字段结果也有可读文案', () => {
    const wrapper = mountDialog([{
      actionId: 'set_battery_voltage_profile',
      name: '设置电池电压参数',
      detail: '',
      status: 'failed',
      message: '写入失败',
      result: {
        outcome: 'partial',
        outcomeText: '部分字段未恢复原值',
        summary: '写入失败，部分字段未恢复原值',
        rollback: 'incomplete',
        fields: [
          { param: 'charge_voltage', label: '恒压充电电压', outcome: 'not_applied', outcomeText: '未生效' },
          { param: 'float_voltage', label: '浮充充电电压', outcome: 'external_changed', outcomeText: '外部改动' },
          { param: 'low_voltage', label: '低电锁机电压', outcome: 'rejected', outcomeText: '设备拒绝' },
        ],
      },
    }], { title: '写入失败，部分字段未恢复原值' })
    const text = wrapper.text()
    expect(text).toContain('恒压充电电压：未生效')
    expect(text).toContain('浮充充电电压：外部改动')
    expect(text).toContain('低电锁机电压：设备拒绝')
    expect(text).toContain('写入失败，部分字段未恢复原值')
  })

  it('处理中状态显示处理提示而不显示失败', () => {
    const wrapper = mountDialog([{
      actionId: 'set_battery_voltage_profile',
      name: '设置电池电压参数',
      detail: '',
      status: 'processing',
      message: '操作仍在处理中，请稍后重新读取设备设置或查看操作记录',
    }], { title: '操作仍在处理中', subtitle: '操作已提交，后端仍在处理', allOk: false })
    const state = wrapper.find('.dp-progress-state')
    expect(state.classes()).toContain('warn')
    expect(state.classes()).not.toContain('bad')
    expect(wrapper.find('.dp-spinner').exists()).toBe(true)
    expect(wrapper.text()).toContain('操作仍在处理中')
  })
})
