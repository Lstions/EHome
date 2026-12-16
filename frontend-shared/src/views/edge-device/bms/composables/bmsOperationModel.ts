import { Timer, Operation, SetUp, Tools, Document } from '@element-plus/icons-vue'
import type { EffectiveAction } from '@/api/deviceOperation'
import { toOp as genericToOp, type OpDef, type OperationGroupDef } from '@/views/edge-device/shared/deviceOperations/deviceOperationModel'

export {
  FINAL_FAILED_FALLBACK,
  OPERATION_UI,
  TERMINAL,
  finalFailureText,
  formatOperationStamp,
  readableFinalReason,
  resultTag,
  resultText,
  stateDot,
  verifiedSummary,
  type HistoryResult,
  type HistoryRow,
  type OpDef,
  type OpGroup,
  type OpPhase,
  type OpState,
  type OperationTagType,
} from '@/views/edge-device/shared/deviceOperations/deviceOperationModel'

/** BMS 分组只是展示层归属（目录本身不含分组），成员按 action id 归属；未列出的归入「其他操作」。 */
export const OP_GROUP_DEFS: OperationGroupDef[] = [
  {
    id: 'read', name: '读取信息', hint: '一次性读取，不改设备配置', icon: Document,
    ids: ['read_basic_info', 'read_cell_voltage', 'read_hardware_version', 'read_comprehensive', 'read_protection_count', 'read_custom_attributes', 'read_test_mos_status'],
  },
  {
    id: 'diag', name: '诊断与测试', hint: '不写入参数，用于现场排障', icon: Tools,
    ids: ['find_car', 'test_charge_mos', 'test_discharge_mos'],
  },
  {
    id: 'runtime', name: '运行控制', hint: '直接影响设备当前运行状态', icon: Operation,
    ids: ['set_mos_policy', 'force_balance', 'clear_alarm', 'auto_test_edv', 'bms_restart'],
  },
  {
    id: 'param', name: '参数与标定', hint: '读取 / 写入厂内参数，需进厂模式', icon: SetUp,
    ids: ['read_protection_parameters', 'read_system_parameters', 'write_protection_parameters', 'write_system_parameters', 'write_custom_attributes', 'write_internal_resistance', 'write_sn'],
  },
  {
    id: 'timer', name: '时间与上报设置', hint: '改变设备行为参数', icon: Timer,
    ids: ['set_static_correction_time', 'set_report_interval', 'set_charge_time_window', 'set_discharge_time_limit'],
  },
]

export function toOp(action: EffectiveAction): OpDef {
  return genericToOp(action, ['set_mos_policy'])
}
