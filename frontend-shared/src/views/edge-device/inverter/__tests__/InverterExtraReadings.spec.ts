import { describe, expect, it } from 'vitest'
import { mount } from '@vue/test-utils'
import InverterExtraReadings from '../InverterExtraReadings.vue'

function mountCard(latestData: Record<string, any> | null) {
  return mount(InverterExtraReadings, { props: { latestData } })
}

describe('InverterExtraReadings', () => {
  it('renders nothing when no extended readings exist', () => {
    expect(mountCard(null).find('.inverter-extra-readings').exists()).toBe(false)
    expect(mountCard({ grid_voltage: 230, work_mode: 2 }).find('.inverter-extra-readings').exists()).toBe(false)
  })

  it('shows new H-series readings with Chinese labels and units', () => {
    const wrapper = mountCard({
      machine_type: 2,
      rated_inverter_power: 6200,
      output_dc_component: 0.1,
      grid_loss_voltage_high: 280,
      eeprom_grid_tie_function: 1,
      eeprom2_mains_return_voltage: 58.4,
      bms2_remaining_capacity: 120,
    })
    const text = wrapper.text()
    expect(text).toContain('设备与能力')
    expect(text).toContain('QPRTL 机型')
    expect(wrapper.findAll('.extra-item')[0].text()).toContain('B')
    expect(text).toContain('额定逆变器功率')
    expect(text).toContain('6200')
    expect(text).toContain('输出直流分量')
    expect(text).toContain('市电丢失电压高点')
    expect(text).toContain('并网功能')
    expect(text).toContain('开启')
    expect(text).toContain('返回市电模式电压（充电恢复电压）')
    expect(text).toContain('58.4')
    expect(text).toContain('BMS 剩余容量')
    expect(text).toContain('120')
  })

  it('shows PI30 status and BEQI groups only when those fields arrive', () => {
    const wrapper = mountCard({
      pi30_grid_voltage: 231.2,
      pi30_output_active_power: 356,
      pi30_battery_capacity: 87,
      pi30_alarm_active: 0,
      pi30_beqi_active: 1,
    })
    const text = wrapper.text()
    expect(text).toContain('PI30 实时状态')
    expect(text).toContain('市电电压')
    // formatReadingValue 对 ≥100 的数值取整（与现有读数卡片一致）
    expect(text).toContain('231')
    expect(text).toContain('输出有功功率')
    expect(text).toContain('356')
    expect(text).toContain('PI30 存在告警')
    expect(text).toContain('关闭')
    expect(text).toContain('PI30 电池均衡（QBEQI）')
    expect(text).toContain('电池均衡进行中')
    expect(text).toContain('开启')
    expect(text).not.toContain('第二组设置（HEEP2）')
  })
})
