import { describe, expect, it } from 'vitest'
import type { EffectiveAction } from '@/api/deviceOperation'
import { buildActionParams, buildSettingGroups, fieldsWithChanges, validateCrossField, valuesEqual } from '../settingsModel'

function action(partial: Partial<EffectiveAction['definition']>): EffectiveAction {
  return {
    available: true,
    definition: {
      id: 'set_work_mode',
      version: 1,
      name: '设置工作模式',
      description: '工作模式',
      device_type: 'techfine_inverter',
      semantics: 'set',
      transport: 'channel_cmd_v2',
      input_schema: { properties: { mode: { type: 'string', enum: ['UTI', 'SUB'] } }, required: ['mode'] },
      setting: { group: 'output', read_action: 'read_eeprom', fields: [{ param: 'mode', label: '工作模式', readback_sensor: 'eeprom_work_mode', options: [{ value: 'UTI', label: '市电优先' }, { value: 'SUB', label: '太阳能优先' }] }] },
      ...partial,
    },
  } as unknown as EffectiveAction
}

describe('settingsModel', () => {
  it('按 SettingSpec 分组并解析快照当前值', () => {
    const groups = buildSettingGroups([action({})], { eeprom_work_mode: { name: 'eeprom_work_mode', value: 1, string_value: 'SUB' } } as never, {}, true)
    expect(groups).toHaveLength(1)
    expect(groups[0].label).toBe('输出设置')
    expect(groups[0].fields[0].current).toBe('SUB')
    expect(groups[0].fields[0].disabledReason).toBe('')
  })

  it('动作不可用时给出禁用原因且不计为变更', () => {
    const unavailable = { ...action({}), available: false, reason: '待真机抓包验证' } as unknown as EffectiveAction
    const groups = buildSettingGroups([unavailable], { eeprom_work_mode: { name: 'eeprom_work_mode', value: 0, string_value: 'UTI' } } as never, { 'set_work_mode:mode': 'SUB' }, true)
    expect(groups[0].fields[0].disabledReason).toBe('待真机抓包验证')
    expect(fieldsWithChanges(groups)).toHaveLength(0)
  })

  it('恒压 <= 浮充时给出跨字段错误并阻止应用', () => {
    const profile = action({
      id: 'set_battery_voltage_profile',
      input_schema: { properties: { charge_voltage: { type: 'number', minimum: 12, maximum: 62 }, float_voltage: { type: 'number', minimum: 12, maximum: 62 } }, required: ['charge_voltage', 'float_voltage'] },
      setting: { group: 'battery', read_action: 'read_eeprom', fields: [{ param: 'charge_voltage', label: '恒压充电电压', readback_sensor: 'eeprom_charge_voltage' }, { param: 'float_voltage', label: '浮充充电电压', readback_sensor: 'eeprom_float_voltage' }] },
    })
    const snapshot = { eeprom_charge_voltage: { name: 'eeprom_charge_voltage', value: 56.4 }, eeprom_float_voltage: { name: 'eeprom_float_voltage', value: 54 } } as never
    const groups = buildSettingGroups([profile], snapshot, { 'set_battery_voltage_profile:charge_voltage': 54 }, true)
    const errors = validateCrossField(groups)
    expect(Object.keys(errors).length).toBe(2)
    expect(fieldsWithChanges(groups)).toHaveLength(1)
  })

  it('按 input_schema 组装动作参数并区分类型', () => {
    const current = action({})
    const groups = buildSettingGroups([current], { eeprom_work_mode: { name: 'eeprom_work_mode', value: 1, string_value: 'SUB' } } as never, {}, true)
    const fields = groups[0].fields
    expect(buildActionParams(current, fields, {})).toEqual({ mode: 'SUB' })
    expect(buildActionParams(current, fields, { 'set_work_mode:mode': 'UTI' })).toEqual({ mode: 'UTI' })
  })

  it('数值比较允许同值字符串和数字相等', () => {
    expect(valuesEqual(230, '230')).toBe(true)
    expect(valuesEqual(230, 231)).toBe(false)
  })
})

describe('settingsModel 扩展', () => {
  it('无字段动作进入 actions 列表（维护动作按钮）', () => {
    const maintenance = {
      available: true,
      definition: {
        id: 'reset_system', version: 1, name: '系统复位', description: '发 PF 复位', device_type: 'techfine_inverter',
        semantics: 'reset', risk_level: 'elevated', requires_confirmation: true, transport: 'channel_cmd_v2',
        input_schema: { properties: {}, required: [] }, setting: { group: 'maintenance', fields: [] },
      },
    } as unknown as EffectiveAction
    const groups = buildSettingGroups([maintenance], {}, {}, true)
    expect(groups).toHaveLength(1)
    expect(groups[0].label).toBe('维护操作')
    expect(groups[0].actions).toHaveLength(1)
    expect(groups[0].actions[0].label).toBe('系统复位')
  })

  it('按 scale/offset 把回读物理值换算回写入参数', () => {
    const current = action({
      id: 'write_protection_parameters',
      input_schema: { properties: { chg_oc_protect: { type: 'integer', minimum: 0, maximum: 32676 } }, required: ['chg_oc_protect'] },
      setting: { group: 'protection', read_action: 'read_protection_parameters', fields: [{ param: 'chg_oc_protect', label: '充电过流保护', unit: 'A', precision: 2, scale: 0.01, readback_sensor: 'chg_oc_protect' }] },
    })
    const snapshot = { chg_oc_protect: { name: 'chg_oc_protect', value: 20, unit: 'A' } } as never
    const groups = buildSettingGroups([current], snapshot, { 'write_protection_parameters:chg_oc_protect': 25 }, true)
    expect(groups[0].fields[0].current).toBe(20)
    expect(buildActionParams(current, groups[0].fields, { 'write_protection_parameters:chg_oc_protect': 25 })).toEqual({ chg_oc_protect: 2500 })
  })
})
