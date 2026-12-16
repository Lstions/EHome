import { computed, reactive, ref, watch } from 'vue'
import type { Ref } from 'vue'
import { Operation } from '@element-plus/icons-vue'
import { useDeviceOperationStore } from '@/stores/deviceOperation'
import { deviceOperationApi, type DeviceOperation, type EffectiveAction } from '@/api/deviceOperation'
import { feedback, extractErrorMessage } from '@/utils/feedback'
import {
  FINAL_FAILED_FALLBACK,
  OPERATION_UI,
  operationFailureText,
  formatOperationStamp,
  readableFinalReason,
  toOp as genericToOp,
  verifiedSummary,
  type HistoryRow,
  type OpDef,
  type OpGroup,
  type OpPhase,
  type OpState,
  type OperationGroupDef,
} from './deviceOperationModel'

export interface DeviceOperationsDeps {
  deviceId: Ref<number>
  isMobileViewport: Ref<boolean>
  dispatch: (actionId: string, params: Record<string, unknown>, requiresConfirmation: boolean) => Promise<boolean>
  clearError: () => void
  lastError: Ref<string>
  /** 页面自有的操作分组定义；未列出的动作归入「其他操作」。 */
  groupDefs: OperationGroupDef[]
  /** 目录中不进入受控操作列表的动作（如带 SettingSpec 的参数设置动作）。 */
  includeAction?: (action: EffectiveAction) => boolean
  /** 把动作转成展示模型；默认不做 movedTo 映射。 */
  toOp?: (action: EffectiveAction) => OpDef
  /** 由页面其他区域接管的动作：回执转交 onIntercept，不写本域状态。 */
  interceptActionIds?: string[]
  onIntercept?: (op: DeviceOperation) => void
  /** 桌面端默认展开的分组 id。 */
  defaultOpenGroups?: string[]
  /** 操作历史里的类型标签；默认「受控操作」。 */
  historyTypeLabel?: (actionId: string) => string
  followCommand?: (commandId: string) => void
}

export function useDeviceOperations(deps: DeviceOperationsDeps) {
  const {
    deviceId, isMobileViewport, dispatch, clearError, lastError, groupDefs,
    includeAction, toOp, interceptActionIds, onIntercept, defaultOpenGroups, historyTypeLabel, followCommand,
  } = deps

  const opStore = useDeviceOperationStore()
  const historyOps = computed<DeviceOperation[]>(() => opStore.histories.get(deviceId.value) ?? [])
  const catalog = computed<EffectiveAction[]>(() => opStore.catalogs.get(deviceId.value) ?? [])
  const filteredCatalog = computed<EffectiveAction[]>(() => (includeAction ? catalog.value.filter(includeAction) : catalog.value))
  const toOpFn = toOp ?? ((action: EffectiveAction) => genericToOp(action))

  const opGroups = computed<OpGroup[]>(() => {
    if (!filteredCatalog.value.length) return []
    const byId = new Map(filteredCatalog.value.map((a) => [a.definition.id, a]))
    const claimed = new Set<string>()
    const groups: OpGroup[] = []
    for (const g of groupDefs) {
      const ops = g.ids
        .map((id) => byId.get(id))
        .filter((a): a is EffectiveAction => !!a)
        .map(toOpFn)
      if (!ops.length) continue
      for (const o of ops) claimed.add(o.id)
      groups.push({ id: g.id, name: g.name, hint: g.hint, icon: g.icon, ops })
    }
    const rest = filteredCatalog.value.filter((a) => !claimed.has(a.definition.id)).map(toOpFn)
    if (rest.length) groups.push({ id: 'other', name: '其他操作', hint: '目录中未归类的操作', icon: Operation, ops: rest })
    return groups
  })
  const totalOps = computed(() => filteredCatalog.value.length)
  const openGroups = reactive<Record<string, boolean>>({})
  for (const id of defaultOpenGroups ?? ['runtime']) openGroups[id] = !isMobileViewport.value
  function toggleGroup(id: string) {
    openGroups[id] = !openGroups[id]
  }
  function riskCount(g: OpGroup): number {
    return g.ops.filter((o) => o.risky).length
  }
  function catalogName(actionId: string): string {
    const hit = catalog.value.find((a) => a.definition.id === actionId)
    return hit?.definition.name || actionId
  }

  const opStates = reactive<Record<string, OpState>>({})
  watch(catalog, (list) => {
    for (const a of list) {
      if (!opStates[a.definition.id]) opStates[a.definition.id] = { phase: 'idle', text: '', reason: '' }
    }
  }, { immediate: true })
  function opState(id: string): OpState {
    const existing = opStates[id]
    if (existing) return existing
    const created: OpState = { phase: 'idle', text: '', reason: '' }
    opStates[id] = created
    return created
  }
  function setPhase(id: string, phase: OpPhase, text: string) {
    const st = opState(id)
    st.phase = phase
    st.text = text
  }
  function opBusy(id: string): boolean {
    const p = opState(id).phase
    return p === 'sent' || p === 'running' || p === 'verifying'
  }

  const notified = new Set<string>()
  function notifyOnce(op: DeviceOperation, fn: () => void) {
    const key = op.command_id + ':' + op.status
    if (notified.has(key)) return
    notified.add(key)
    fn()
  }

  let activeCommandId = ''

  function applyOperationToUi(op: DeviceOperation) {
    if (interceptActionIds?.includes(op.action_id)) {
      onIntercept?.(op)
      return
    }
    const ui = OPERATION_UI[op.status]
    const st = opState(op.action_id)
    if (op.status === 'SUCCEEDED') {
      setPhase(op.action_id, 'success', '成功')
      st.reason = ''
    } else if (op.status === 'FAILED') {
      setPhase(op.action_id, 'failed', '失败')
      st.reason = operationFailureText(op)
    } else if (op.status === 'UNKNOWN') {
      setPhase(op.action_id, 'unknown', '结果未知')
      st.reason = '观察类操作无法以 ACK 判定成功；请等待设备重新上线后在设备详情页确认。'
    } else if (op.status === 'CANCELLED') {
      setPhase(op.action_id, 'cancelled', '已取消')
      st.reason = '操作已取消'
    } else {
      setPhase(op.action_id, ui.phase, ui.text)
    }
    notifyOnce(op, () => {
      const name = catalogName(op.action_id)
      if (op.status === 'SUCCEEDED') feedback.success('「' + name + '」执行成功')
      else if (op.status === 'FAILED') {
        const reason = operationFailureText(op)
        feedback.error('「' + name + '」' + (reason === FINAL_FAILED_FALLBACK ? reason : '失败：' + reason))
      }
      else if (op.status === 'UNKNOWN') feedback.warning('「' + name + '」结果未知：请等待设备重新上线')
    })
  }

  function trackCommand(actionId: string) {
    const op = historyOps.value.find((o) => o.action_id === actionId)
    if (!op) return
    activeCommandId = op.command_id
    applyOperationToUi(op)
    followCommand?.(activeCommandId)
  }
  watch(historyOps, (list) => {
    if (!activeCommandId) return
    const op = list.find((o) => o.command_id === activeCommandId)
    if (op) applyOperationToUi(op)
  })

  const opFormVisible = ref(false)
  const opFormTarget = ref<OpDef | null>(null)

  function onOpClick(op: OpDef) {
    if (op.movedTo || !op.available) return
    if (op.needsParams) {
      opFormTarget.value = op
      opFormPrefill.value = null
      opFormVisible.value = true
      return
    }
    void runOp(op)
  }

  function submitOpForm(params: Record<string, unknown>) {
    const op = opFormTarget.value
    opFormVisible.value = false
    if (!op) return
    void runOp(op, params)
  }

  const opFormReading = ref(false)
  const opFormPrefill = ref<Record<string, unknown> | null>(null)

  function readActionFor(writeId: string): string {
    if (!writeId.startsWith('write_')) return ''
    const candidate = 'read_' + writeId.slice('write_'.length)
    const hit = catalog.value.find((a) => a.definition.id === candidate && a.available)
    return hit ? candidate : ''
  }

  const opFormCanRead = computed(() => !!opFormTarget.value && !!readActionFor(opFormTarget.value.id))

  async function waitReadResult(readId: string): Promise<Record<string, unknown> | null> {
    for (let i = 0; i < 20; i++) {
      await new Promise((r) => setTimeout(r, 1000))
      const list = await deviceOperationApi.list(deviceId.value)
      const op = list.find((o) => o.action_id === readId)
      if (!op) continue
      if (['QUEUED', 'DISPATCHED', 'DEVICE_ACCEPTED', 'VERIFYING'].includes(op.status)) continue
      if (op.status !== 'SUCCEEDED') return null
      const out: Record<string, unknown> = {}
      for (const v of op.verified_result ?? []) {
        if (v.string_value !== undefined && v.string_value !== '') out[v.name] = v.string_value
        else out[v.name] = v.value
      }
      return Object.keys(out).length ? out : null
    }
    return null
  }

  async function readOpFormValues() {
    const op = opFormTarget.value
    if (!op || opFormReading.value) return
    const readId = readActionFor(op.id)
    if (!readId) return
    opFormReading.value = true
    opFormPrefill.value = null
    clearError()
    try {
      const readAction = catalog.value.find((a) => a.definition.id === readId)
      const ok = await dispatch(readId, {}, readAction?.definition.requires_confirmation === true)
      if (!ok) {
        feedback.error('读取现有值失败：' + (lastError.value || '未知原因'))
        return
      }
      const values = await waitReadResult(readId)
      if (!values) {
        feedback.error('已下发读取，但未取回可用值（设备未响应或读取被拒）')
        return
      }
      opFormPrefill.value = values
      feedback.success('已读取设备现有值，共 ' + Object.keys(values).length + ' 项，可直接修改后提交')
    } catch (e) {
      feedback.error('读取现有值失败：' + String(e))
    } finally {
      opFormReading.value = false
    }
  }

  async function runOp(op: OpDef, params: Record<string, unknown> = {}) {
    if (op.movedTo || !op.available) return
    const st = opState(op.id)
    st.reason = ''
    clearError()
    if (op.risky || op.requiresConfirmation) {
      const ok = await feedback.confirmDanger(
        '确认执行「' + op.name + '」？该操作会影响设备运行参数，执行后自动回读校验。',
        { title: '受控操作 · ' + op.name, confirmText: '确认执行', cancelText: '取消' },
      )
      if (!ok) return
    }
    setPhase(op.id, 'sent', '已发送')
    const ok = await dispatch(op.id, params, op.requiresConfirmation)
    if (ok) {
      trackCommand(op.id)
    } else {
      markFailed(op.id, lastError.value || '操作未能提交')
      feedback.error('「' + op.name + '」未能提交：' + (lastError.value || '未知原因'))
    }
  }

  const historyRows = computed<HistoryRow[]>(() => {
    const ordered = [...historyOps.value].sort((a, b) => {
      const ta = Date.parse(a.updated_at || a.completed_at || a.created_at || '')
      const tb = Date.parse(b.updated_at || b.completed_at || b.created_at || '')
      return (Number.isNaN(tb) ? 0 : tb) - (Number.isNaN(ta) ? 0 : ta)
    })
    return ordered.slice(0, 30).map((op) => {
      const detail = op.manual_resolution?.reason || op.failure_detail || readableFinalReason(op.final_reason) || verifiedSummary(op)
      return {
        id: op.command_id,
        time: formatOperationStamp(op.manual_resolution?.resolved_at || op.completed_at || op.updated_at || op.created_at),
        type: historyTypeLabel ? historyTypeLabel(op.action_id) : '受控操作',
        content: catalogName(op.action_id) + (detail ? ' — ' + detail : ''),
        result: op.status === 'SUCCEEDED' ? 'success' : op.status === 'FAILED' ? 'failed' : op.status === 'CANCELLED' ? 'cancelled' : 'unknown',
      }
    })
  })
  const historyCollapseSummary = computed(() => '最近 ' + historyRows.value.length + ' 条')

  const catalogReady = ref(false)
  const catalogError = ref('')
  const catalogLoading = computed(() => !catalogReady.value)
  async function loadOperations() {
    catalogReady.value = false
    catalogError.value = ''
    try {
      await opStore.refresh(deviceId.value)
    } catch (e) {
      catalogError.value = extractErrorMessage(e, '受控操作目录加载失败')
    } finally {
      catalogReady.value = true
    }
  }

  function markSent(id: string) {
    setPhase(id, 'sent', '已发送')
  }
  function markFailed(id: string, message: string) {
    const st = opState(id)
    setPhase(id, 'failed', '失败')
    st.reason = message
  }
  function markCancelled(id: string, message: string) {
    const st = opState(id)
    setPhase(id, 'cancelled', '已取消')
    st.reason = message
  }

  function resetOperations() {
    activeCommandId = ''
    Object.keys(opStates).forEach((k) => {
      opStates[k] = { phase: 'idle', text: '', reason: '' }
    })
  }

  return {
    opGroups,
    totalOps,
    openGroups,
    toggleGroup,
    riskCount,
    opState,
    opBusy,
    trackCommand,
    historyRows,
    historyCollapseSummary,
    opFormVisible,
    opFormTarget,
    opFormCanRead,
    opFormReading,
    opFormPrefill,
    onOpClick,
    submitOpForm,
    readOpFormValues,
    runOp,
    setPhase,
    markSent,
    markFailed,
    markCancelled,
    catalogError,
    catalogLoading,
    loadOperations,
    resetOperations,
  }
}
