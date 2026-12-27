import { describe, expect, it } from 'vitest'
import type { ActionDefinition, DeviceOperation, OperationResultDetail } from '../deviceOperation'

describe('deviceOperation 契约类型', () => {
  it('ActionDefinition.execution_shape 接受 coordinated_sequence', () => {
    const definition: ActionDefinition = {
      id: 'set_battery_voltage_profile',
      version: 2,
      name: '设置电池电压参数',
      description: '设置恒压/浮充/低电锁机电压',
      device_type: 'techfine_inverter',
      semantics: 'set',
      execution_shape: 'coordinated_sequence',
      transport: 'channel_cmd_v2',
    }
    expect(definition.execution_shape).toBe('coordinated_sequence')
  })

  it('DeviceOperation.result_detail 为可选字段并支持完整形状', () => {
    const detail: OperationResultDetail = {
      outcome: 'rolled_back',
      message: '子命令失败；已恢复原值',
      fields: [
        { param: 'charge_voltage', outcome: 'rolled_back' },
        { param: 'float_voltage', outcome: 'rolled_back' },
        { param: 'low_voltage', outcome: 'unchanged' },
      ],
      rollback: 'complete',
      readback: [
        { name: 'eeprom_charge_voltage', value: 58.4, unit: 'V' },
        { name: 'eeprom_float_voltage', value: 58.0, unit: 'V' },
        { name: 'eeprom_low_voltage', value: 44.0, unit: 'V' },
      ],
    }
    const operation: DeviceOperation = {
      command_id: 'cmd-1',
      edge_device_id: 7,
      node_id: 'DD84',
      action_id: 'set_battery_voltage_profile',
      action_version: 2,
      status: 'FAILED',
      result_detail: detail,
      created_at: '2026-12-27T10:00:00Z',
      updated_at: '2026-12-27T10:00:00Z',
    }
    const legacy: DeviceOperation = { ...operation }
    delete legacy.result_detail
    expect(operation.result_detail?.fields?.[0].outcome).toBe('rolled_back')
    expect(legacy.result_detail).toBeUndefined()
  })
})
