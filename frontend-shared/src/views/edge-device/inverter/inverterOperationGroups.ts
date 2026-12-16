import { Document } from '@element-plus/icons-vue'
import type { OperationGroupDef } from '@/views/edge-device/shared/deviceOperations/deviceOperationModel'

export const INVERTER_OP_GROUPS: OperationGroupDef[] = [
  {
    id: 'read',
    name: '读取信息',
    hint: '一次性读取，不改设备配置',
    icon: Document,
    ids: [
      'read_status', 'read_grid', 'read_output', 'read_battery', 'read_pv1', 'read_pv2',
      'read_temperature', 'read_energy', 'read_bms', 'read_eeprom', 'read_version',
    ],
  },
]
