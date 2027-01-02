import { describe, it, expect } from 'vitest'
import { sensorNameMap, sensorUnitMap } from '@/utils/sensor'

describe('sensor.ts BMS mappings', () => {
  const bmsKeys = [
    'total_voltage', 'rsoc', 'remaining_capacity', 'protection_status', 'fet_status',
    'temperature_1', 'temperature_2', 'temperature_3', 'cell_voltage_max', 'cell_voltage_min',
  ]

  it('all BMS keys exist in sensorNameMap', () => {
    for (const key of bmsKeys) {
      expect(sensorNameMap).toHaveProperty(key)
      expect(typeof sensorNameMap[key]).toBe('string')
      expect(sensorNameMap[key].length).toBeGreaterThan(0)
    }
  })

  it('all BMS keys exist in sensorUnitMap', () => {
    for (const key of bmsKeys) {
      expect(sensorUnitMap).toHaveProperty(key)
      expect(typeof sensorUnitMap[key]).toBe('string')
    }
  })

  it('total_voltage has correct name and unit', () => {
    expect(sensorNameMap.total_voltage).toBe('总电压')
    expect(sensorUnitMap.total_voltage).toBe('V')
  })

  it('rsoc has correct name and unit', () => {
    expect(sensorNameMap.rsoc).toBe('SOC')
    expect(sensorUnitMap.rsoc).toBe('%')
  })

  it('remaining_capacity has correct name and unit', () => {
    expect(sensorNameMap.remaining_capacity).toBe('剩余容量')
    expect(sensorUnitMap.remaining_capacity).toBe('Ah')
  })

  it('fet_status has correct name and empty unit', () => {
    expect(sensorNameMap.fet_status).toBe('MOS状态')
    expect(sensorUnitMap.fet_status).toBe('')
  })

  it('cell_voltage_max/min have correct names and units', () => {
    expect(sensorNameMap.cell_voltage_max).toBe('最高单体电压')
    expect(sensorUnitMap.cell_voltage_max).toBe('V')
    expect(sensorNameMap.cell_voltage_min).toBe('最低单体电压')
    expect(sensorUnitMap.cell_voltage_min).toBe('V')
  })

  it('temperature_1/2/3 have correct names and units', () => {
    expect(sensorNameMap.temperature_1).toBe('温度1')
    expect(sensorUnitMap.temperature_1).toBe('°C')
    expect(sensorNameMap.temperature_2).toBe('温度2')
    expect(sensorUnitMap.temperature_2).toBe('°C')
    expect(sensorNameMap.temperature_3).toBe('温度3')
    expect(sensorUnitMap.temperature_3).toBe('°C')
  })

  it('protection_status has correct name', () => {
    expect(sensorNameMap.protection_status).toBe('保护状态')
  })

  it('current (shared with non-BMS) still exists with correct values', () => {
    expect(sensorNameMap.current).toBe('电流')
    expect(sensorUnitMap.current).toBe('A')
  })
})

describe('sensor.ts Techfine 扩展读数映射（2027-01-02）', () => {
  it('covers new H-series sensors', () => {
    expect(sensorNameMap.grid_loss_voltage_high).toBe('市电丢失电压高点')
    expect(sensorUnitMap.grid_loss_voltage_high).toBe('V')
    expect(sensorNameMap.output_inductor_current).toBe('电感电流')
    expect(sensorUnitMap.output_inductor_current).toBe('A')
    expect(sensorNameMap.eeprom_grid_tie_current).toBe('并网电流（单位待确认）')
    expect(sensorNameMap.eeprom2_balance_voltage).toBe('电池均衡电压')
    expect(sensorUnitMap.eeprom2_balance_voltage).toBe('V')
    expect(sensorNameMap.bms2_remaining_capacity).toBe('BMS 剩余容量')
    expect(sensorUnitMap.bms2_remaining_capacity).toBe('Ah')
    expect(sensorNameMap.machine_type).toContain('QPRTL 机型族')
    expect(sensorNameMap.protocol_type).toBe('协议/机型标识')
  })

  it('covers PI30 sensors with readable labels and units', () => {
    expect(sensorNameMap.pi30_grid_voltage).toBe('市电电压')
    expect(sensorUnitMap.pi30_grid_voltage).toBe('V')
    expect(sensorNameMap.pi30_output_active_power).toBe('输出有功功率')
    expect(sensorUnitMap.pi30_output_active_power).toBe('W')
    expect(sensorNameMap.pi30_inverter_temp).toBe('逆变器散热器温度')
    expect(sensorUnitMap.pi30_inverter_temp).toBe('°C')
    expect(sensorNameMap.pi30_flag_solar_feed_to_grid).toContain('光伏馈网')
    expect(sensorNameMap.pi30_mchgcr_allowed_currents).toContain('允许的最大充电电流列表')
  })
})
