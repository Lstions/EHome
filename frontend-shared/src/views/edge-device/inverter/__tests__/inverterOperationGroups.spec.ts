import { describe, expect, it } from 'vitest'
import { INVERTER_OP_GROUPS } from '../inverterOperationGroups'

describe('INVERTER_OP_GROUPS', () => {
  it('lists all 29 Techfine read actions in the readable group', () => {
    const read = INVERTER_OP_GROUPS.find((g) => g.id === 'read')
    expect(read).toBeTruthy()
    const ids = read!.ids
    expect(ids).toHaveLength(29)
    expect(new Set(ids).size).toBe(29)
    expect(ids).toEqual(expect.arrayContaining([
      'read_status', 'read_grid', 'read_output', 'read_battery', 'read_pv1', 'read_pv2',
      'read_temperature', 'read_energy', 'read_bms', 'read_eeprom', 'read_version',
      'read_protocol_type', 'read_power_info', 'read_eeprom2', 'read_bms2',
      'read_pi30_protocol_id', 'read_pi30_model', 'read_pi30_firmware', 'read_pi30_firmware2',
      'read_pi30_mode', 'read_pi30_warnings', 'read_pi30_status', 'read_pi30_ratings',
      'read_pi30_flags', 'read_pi30_beqi', 'read_pi30_charge_currents',
      'read_pi30_utility_charge_currents', 'read_pi30_device_id', 'read_pi30_serial_number',
    ]))
  })
})
