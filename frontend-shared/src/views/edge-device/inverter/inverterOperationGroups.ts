import { Document } from '@element-plus/icons-vue'
import type { OperationGroupDef } from '@/views/edge-device/shared/deviceOperations/deviceOperationModel'

export const INVERTER_OP_GROUPS: OperationGroupDef[] = [
  {
    id: 'read',
    name: '读取信息',
    hint: '一次性读取，不改设备配置',
    icon: Document,
    // 与 backend techfineCommands + techfinePi30Commands 的只读动作全集对齐（2027-01-02：29 条）。
    // 未列入的动作会被 useDeviceOperations 归入「其他操作」而不是消失。
    ids: [
      'read_status', 'read_grid', 'read_output', 'read_battery', 'read_pv1', 'read_pv2',
      'read_temperature', 'read_energy', 'read_bms', 'read_eeprom', 'read_version',
      // H 系列追加
      'read_protocol_type', 'read_power_info', 'read_eeprom2', 'read_bms2',
      // PI30 只读（14 条）
      'read_pi30_protocol_id', 'read_pi30_model', 'read_pi30_firmware', 'read_pi30_firmware2',
      'read_pi30_mode', 'read_pi30_warnings', 'read_pi30_status', 'read_pi30_ratings',
      'read_pi30_flags', 'read_pi30_beqi', 'read_pi30_charge_currents',
      'read_pi30_utility_charge_currents', 'read_pi30_device_id', 'read_pi30_serial_number',
    ],
  },
]
