import type { Ref } from 'vue'
import type { DeviceOperation } from '@/api/deviceOperation'
import { useDeviceOperations } from '@/views/edge-device/shared/deviceOperations/useDeviceOperations'
import { OP_GROUP_DEFS, toOp } from './bmsOperationModel'

export interface BmsOperationsDeps {
  deviceId: Ref<number>
  isMobileViewport: Ref<boolean>
  dispatch: (actionId: string, params: Record<string, unknown>, requiresConfirmation: boolean) => Promise<boolean>
  clearError: () => void
  lastError: Ref<string>
  /** set_mos_policy 回执转交（MOS 域的实例在页面里后创建，故用回调而不是直接引用） */
  onMosReceipt: (op: DeviceOperation) => void
  followCommand?: (commandId: string) => void
}

export function useBmsOperations(deps: BmsOperationsDeps) {
  return useDeviceOperations({
    deviceId: deps.deviceId,
    isMobileViewport: deps.isMobileViewport,
    dispatch: deps.dispatch,
    clearError: deps.clearError,
    lastError: deps.lastError,
    followCommand: deps.followCommand,
    groupDefs: OP_GROUP_DEFS,
    toOp,
    includeAction: (action) => !action.definition.setting,
    interceptActionIds: ['set_mos_policy'],
    onIntercept: deps.onMosReceipt,
    defaultOpenGroups: ['runtime'],
    historyTypeLabel: (actionId) => (actionId === 'set_mos_policy' ? 'MOS 直控' : '受控操作'),
  })
}
