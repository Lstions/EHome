import { computed, ref, watch, type Ref } from 'vue'
import { deviceOperationApi, newIdempotencyKey, type DeviceOperation, type EffectiveAction, type OperationOutcome, type VerifiedSensorValue } from '@/api/deviceOperation'
import { useDeviceOperationStore } from '@/stores/deviceOperation'
import { extractErrorMessage, feedback } from '@/utils/feedback'
import { PARTIAL_OUTCOME_SUMMARY, buildOperationResultView, operationFailureText, type OperationResultView } from '../deviceOperations/deviceOperationModel'
import {
  buildActionParams,
  buildSettingGroups,
  fieldsWithChanges,
  formatSettingValue,
  validateCrossField,
  type SettingFieldVM,
} from './settingsModel'

const TERMINAL_STATUSES = new Set(['SUCCEEDED', 'FAILED', 'UNKNOWN', 'CANCELLED'])

/** 普通动作等待上限（与原行为一致）。 */
export const DEFAULT_OPERATION_WAIT_TIMEOUT_MS = 15000
/** 编排动作由后端逐子命令执行，等待上限放宽到 60s；超时仍非终态只提示处理中，不判失败。 */
export const ORCHESTRATED_OPERATION_WAIT_TIMEOUT_MS = 60000
const WAIT_POLL_INTERVAL_MS = 300
export const PROCESSING_MESSAGE = '操作仍在处理中，请稍后重新读取设备设置或查看操作记录'
export const PROCESSING_UNCONFIRMED_MESSAGE = '操作已提交，结果尚未确认，请稍后重新读取设备设置或查看操作记录'
export const FAILURE_NO_READBACK_MESSAGE = '写入结果缺少设备回读，无法确认当前值；请重新读取设备设置后再操作'

export type ApplyStepStatus = 'pending' | 'running' | 'success' | 'failed' | 'skipped' | 'processing'
export interface ApplyStep {
  actionId: string
  name: string
  detail: string
  status: ApplyStepStatus
  message: string
  /** 编排动作的字段级结果；旧后端无 result_detail 时为空。 */
  result?: OperationResultView
}

export type ActionRunStatus = 'success' | 'failed' | 'processing'

export interface ApplyProgressCopy {
  title: string
  subtitle: string
  warning: string
}

/** 应用进度弹窗的标题/摘要/提示：失败时给出回滚/部分/未知等具体结果，不再只报动作计数。 */
export function applyProgressCopy(steps: ApplyStep[], finished: boolean, allOk: boolean): ApplyProgressCopy {
  if (!finished) {
    return {
      title: '正在应用修改',
      subtitle: '逐项写入并回读校验设备设置',
      warning: '写入过程中请保持设备在线。动作会逐项写入并回读；编排动作失败时后端会自动回滚其已写入字段，已成功的其它动作不会因后续失败而回滚。',
    }
  }
  if (steps.some((step) => step.status === 'processing')) {
    return {
      title: '操作仍在处理中',
      subtitle: '操作已提交，后端仍在处理；请稍后重新读取设备设置或查看操作记录',
      warning: '请勿重复提交；待处理完成后重新读取设备设置，核对当前值。',
    }
  }
  if (allOk) {
    return {
      title: '修改已生效',
      subtitle: `设备已回读确认，共 ${steps.length} 项全部成功`,
      warning: '',
    }
  }
  const outcomes = steps
    .map((step) => step.result?.outcome)
    .filter((outcome): outcome is OperationOutcome => !!outcome && outcome !== 'succeeded')
  const summaries = steps
    .filter((step) => step.status !== 'success' && step.result?.summary)
    .map((step) => `${step.name}：${step.result!.summary}`)
  const uniqueSummaries = [...new Set(summaries)]
  const okCount = steps.filter((step) => step.status === 'success').length
  const badCount = steps.filter((step) => step.status === 'failed' || step.status === 'skipped').length
  let title = '应用未完全成功'
  let warning = '未成功项保留草稿，请核对设备当前值后重试。'
  if (outcomes.includes('partial')) {
    title = PARTIAL_OUTCOME_SUMMARY
    warning = '部分字段未能由后端自动恢复，请以设备当前回读为准并核对设置。'
  } else if (outcomes.includes('unknown')) {
    title = '写入结果未知'
    warning = '后端未能确认设备最终状态，请重新读取设备设置核对。'
  } else if (outcomes.includes('rolled_back')) {
    title = '写入失败，已自动回滚'
    warning = '失败动作已由后端自动回滚到原值；未成功项保留草稿，可修正后重试。'
  } else if (outcomes.includes('failed')) {
    title = '写入失败，未生效'
  }
  const subtitle = [`成功 ${okCount} 项，失败/未执行 ${badCount} 项`, ...uniqueSummaries, '未成功项保留草稿']
  return { title, subtitle: subtitle.join('；'), warning }
}

function sleep(ms: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, ms))
}

export function useDeviceSettings(deviceId: Ref<number>) {
  const store = useDeviceOperationStore()
  const phase = ref<'idle' | 'reading' | 'ready' | 'applying' | 'error'>('idle')
  const readError = ref('')
  const snapshot = ref<Record<string, VerifiedSensorValue>>({})
  const snapshotAt = ref('')
  const draft = ref<Record<string, string | number | boolean | undefined>>({})
  const runningAction = ref('')
  const applySteps = ref<ApplyStep[]>([])
  const lastActionError = ref('')
  const lastActionStatus = ref<'idle' | ActionRunStatus>('idle')
  const lastActionMessage = ref('')
  /** 编排动作失败且缺少安全回读时，旧快照被作废；用于区分“读取失败”与“写入结果缺少回读”的提示。 */
  const snapshotMissingReadback = ref(false)

  const catalog = computed<EffectiveAction[]>(() => store.catalogs.get(deviceId.value) ?? [])
  // 维护动作里有 set（开机/校时）也有 reset（复位/清除发电量），两者都带 SettingSpec。
  const settingActions = computed(() => catalog.value.filter((action) => action.definition.setting && (action.definition.semantics === 'set' || action.definition.semantics === 'reset')))
  const readActionIds = computed<string[]>(() => {
    const ids = new Set<string>()
    for (const action of settingActions.value) {
      const spec = action.definition.setting
      if (!spec) continue
      const fields = spec.fields ?? []
      if (fields.length === 0) continue
      let readId = spec.read_action
      if (!readId && action.definition.id.startsWith('write_')) readId = 'read_' + action.definition.id.slice('write_'.length)
      if (readId) ids.add(readId)
    }
    if (!ids.size) ids.add('read_eeprom')
    return [...ids]
  })
  const readActionId = computed(() => readActionIds.value.join(' / '))
  const readReady = computed(() => snapshotAt.value !== '')
  const hasDraft = computed(() => Object.values(draft.value).some((value) => value !== undefined))
  const groups = computed(() => buildSettingGroups(settingActions.value, snapshot.value, draft.value, readReady.value))
  const changes = computed(() => fieldsWithChanges(groups.value))
  const errors = computed<Record<string, string>>(() => {
    const out: Record<string, string> = {}
    for (const group of groups.value) {
      for (const field of group.fields) {
        if (field.error) out[field.key] = field.error
      }
    }
    Object.assign(out, validateCrossField(groups.value))
    return out
  })
  const canApply = computed(() => changes.value.length > 0 && Object.keys(errors.value).length === 0 && phase.value !== 'applying' && phase.value !== 'reading' && !runningAction.value)

  function nowStamp(): string {
    return new Date().toLocaleTimeString('zh-CN', { hour12: false })
  }

  function mergeSnapshotValues(values: VerifiedSensorValue[]): void {
    const next = { ...snapshot.value }
    for (const item of values) next[item.name] = item
    snapshot.value = next
  }

  function fieldLabelResolver(action: EffectiveAction): (param: string) => string {
    const fields = action.definition.setting?.fields ?? []
    return (param: string) => fields.find((field) => field.param === param)?.label || param
  }

  /**
   * 失败后同步真实设备值：有安全回读就更新快照；只有编排动作在结果明确缺少回读时作废旧快照。
   * 普通/维护动作失败保留旧快照与草稿，面板仍可修正后重试（旧行为）。草稿始终保留。
   */
  function syncSnapshotAfterFailure(operation: DeviceOperation | null, coordinated: boolean): void {
    const readback = operation?.result_detail?.readback
    if (Array.isArray(readback) && readback.length > 0) {
      mergeSnapshotValues(readback)
      snapshotAt.value = nowStamp()
      readError.value = ''
      snapshotMissingReadback.value = false
      return
    }
    if (!coordinated) return
    snapshot.value = {}
    snapshotAt.value = ''
    readError.value = FAILURE_NO_READBACK_MESSAGE
    snapshotMissingReadback.value = true
  }

  async function waitOperation(commandId: string, timeoutMs = DEFAULT_OPERATION_WAIT_TIMEOUT_MS): Promise<DeviceOperation | null> {
    const deadline = Date.now() + timeoutMs
    let latest: DeviceOperation | null = null
    while (Date.now() <= deadline) {
      try {
        latest = await deviceOperationApi.get(commandId)
      } catch {
        return latest
      }
      if (TERMINAL_STATUSES.has(latest.status)) {
        // Keep the shared history (operation sidebar / overview history) in sync
        // with the terminal state; the WS push may be unavailable in some
        // deployments while REST polling still succeeds.
        store.apply(latest)
        return latest
      }
      await sleep(WAIT_POLL_INTERVAL_MS)
    }
    return latest
  }

  interface ConfirmedActionOutcome {
    status: ActionRunStatus
    message: string
    operation: DeviceOperation | null
    result: OperationResultView | null
  }

  function settleAction(outcome: ConfirmedActionOutcome): ConfirmedActionOutcome {
    lastActionStatus.value = outcome.status
    lastActionMessage.value = outcome.message
    return outcome
  }

  async function runConfirmedAction(action: EffectiveAction, params: Record<string, unknown>, askBeforeRun: boolean): Promise<ConfirmedActionOutcome> {
    if (!action.available) {
      lastActionError.value = action.reason || action.definition.availability_reason || '当前动作不可用'
      feedback.error(lastActionError.value)
      return settleAction({ status: 'failed', message: lastActionError.value, operation: null, result: null })
    }
    const needsConfirmation = action.definition.requires_confirmation !== false
    if (askBeforeRun && needsConfirmation) {
      const ok = await feedback.confirm(`确认执行「${action.definition.name}」？\n${action.definition.description || ''}`, { title: '确认操作', confirmText: '确认执行' })
      if (!ok) {
        lastActionError.value = '已取消'
        return settleAction({ status: 'failed', message: '已取消', operation: null, result: null })
      }
    }
    let token = ''
    if (needsConfirmation) {
      const grant = await store.confirm(deviceId.value, action.definition.id, params, '')
      token = grant.token
    }
    const execution = await store.create(deviceId.value, action.definition.id, params, token, '', newIdempotencyKey())
    const coordinated = action.definition.execution_shape === 'coordinated_sequence'
    const finalOperation = await waitOperation(
      execution.command_id,
      coordinated ? ORCHESTRATED_OPERATION_WAIT_TIMEOUT_MS : DEFAULT_OPERATION_WAIT_TIMEOUT_MS,
    )
    const result = buildOperationResultView(finalOperation?.result_detail, fieldLabelResolver(action))
    if (!finalOperation) {
      if (coordinated) {
        return settleAction({ status: 'processing', message: PROCESSING_UNCONFIRMED_MESSAGE, operation: null, result })
      }
      lastActionError.value = '写入未确认成功，请核对设备当前状态'
      feedback.error(lastActionError.value)
      return settleAction({ status: 'failed', message: lastActionError.value, operation: null, result })
    }
    if (finalOperation.status === 'SUCCEEDED') {
      if (finalOperation.verified_result?.length) mergeSnapshotValues(finalOperation.verified_result)
      snapshotAt.value = nowStamp()
      snapshotMissingReadback.value = false
      return settleAction({ status: 'success', message: '已回读一致', operation: finalOperation, result })
    }
    if (!TERMINAL_STATUSES.has(finalOperation.status) && coordinated) {
      // 编排动作仍在后端处理：不把等待超时当成写入失败。
      return settleAction({ status: 'processing', message: PROCESSING_MESSAGE, operation: finalOperation, result })
    }
    lastActionError.value = operationFailureText(finalOperation)
    feedback.error(lastActionError.value)
    syncSnapshotAfterFailure(finalOperation, coordinated)
    return settleAction({ status: 'failed', message: lastActionError.value, operation: finalOperation, result })
  }

  async function readSnapshot() {
    if (phase.value === 'reading') return
    phase.value = 'reading'
    readError.value = ''
    snapshotMissingReadback.value = false
    // 读取开始即作废旧快照：读取失败时不能继续把旧值当当前设置展示。
    snapshot.value = {}
    snapshotAt.value = ''
    draft.value = {}
    const merged: Record<string, VerifiedSensorValue> = {}
    const failures: string[] = []
    let succeeded = 0
    for (const readId of readActionIds.value) {
      const action = catalog.value.find((item) => item.definition.id === readId)
      if (!action) {
        failures.push(`${readId}：动作目录中没有该读取动作`)
        continue
      }
      if (!action.available) {
        failures.push(`${readId}：${action.reason || action.definition.availability_reason || '读取当前设置暂不可用'}`)
        continue
      }
      try {
        let token = ''
        if (action.definition.requires_confirmation === true) {
          const grant = await store.confirm(deviceId.value, readId, {}, '')
          token = grant.token
        }
        const execution = await store.create(deviceId.value, readId, {}, token, '', newIdempotencyKey())
        const finalOperation = await waitOperation(execution.command_id)
        if (!finalOperation || finalOperation.status !== 'SUCCEEDED') {
          failures.push(`${readId}：${finalOperation ? operationFailureText(finalOperation) : '读取未成功'}`)
          continue
        }
        for (const item of finalOperation.verified_result ?? []) merged[item.name] = item
        succeeded++
      } catch (error) {
        failures.push(`${readId}：${extractErrorMessage(error, '读取当前设置失败')}`)
      }
    }
    snapshot.value = merged
    draft.value = {}
    readError.value = failures.join('；')
    if (succeeded > 0) {
      snapshotAt.value = new Date().toLocaleTimeString('zh-CN', { hour12: false })
      phase.value = 'ready'
    } else {
      phase.value = 'error'
    }
  }

  async function load() {
    try {
      await store.refresh(deviceId.value)
    } catch (error) {
      snapshot.value = {}
      snapshotAt.value = ''
      draft.value = {}
      snapshotMissingReadback.value = false
      readError.value = extractErrorMessage(error, '加载动作目录失败')
      phase.value = 'error'
      return
    }
    await readSnapshot()
  }

  function setField(key: string, value: string | number | boolean | undefined) {
    draft.value = { ...draft.value, [key]: value }
  }

  function discard() {
    draft.value = {}
  }

  function actionFields(action: EffectiveAction): SettingFieldVM[] {
    return groups.value.flatMap((group) => group.fields).filter((field) => field.action.definition.id === action.definition.id)
  }

  async function apply(): Promise<boolean> {
    if (!canApply.value) {
      if (Object.keys(errors.value).length > 0) feedback.warning('请先修正输入错误')
      return false
    }
    // 在**开始时**冻结本次要写入的动作集合：后续动作成功后快照会刷新，
    // 某些字段可能因此解除禁用（例如把电池类型改为自定义后电压三值变为可编辑）。
    // 如果边写边重新计算 changes，会把用户没改过的字段（甚至被控件钳位的值）
    // 一起写进设备。只执行点击“应用修改”那一刻真实存在的变更。
    const pending = new Map<string, { action: EffectiveAction; changed: SettingFieldVM[] }>()
    for (const field of changes.value) {
      const id = field.action.definition.id
      const entry = pending.get(id)
      if (entry) entry.changed.push(field)
      else pending.set(id, { action: field.action, changed: [field] })
    }
    const actionRank = (id: string): number => {
      // 电池类型必须先于电压三值写入（电压三值的可编辑性依赖电池类型=USER）。
      if (id === 'set_battery_type') return 0
      if (id === 'set_battery_voltage_profile') return 1
      return 2
    }
    const targets = [...pending.values()].sort((a, b) => actionRank(a.action.definition.id) - actionRank(b.action.definition.id))
    applySteps.value = targets.map(({ action, changed }) => ({
      actionId: action.definition.id,
      name: action.definition.name,
      detail: changed
        .map((field) => `${field.label} ${formatSettingValue(field, field.current)} → ${formatSettingValue(field, field.draft)}`)
        .join('；'),
      status: 'pending',
      message: '等待写入',
    }))
    lastActionError.value = ''
    lastActionStatus.value = 'idle'
    lastActionMessage.value = ''
    phase.value = 'applying'
    try {
      for (const { action, changed } of targets) {
        const step = applySteps.value.find((item) => item.actionId === action.definition.id)
        if (step) {
          step.status = 'running'
          step.message = '正在写入…'
        }
        const fields = actionFields(action)
        const params = buildActionParams(action, fields, draft.value)
        const outcome = await runConfirmedAction(action, params, false)
        if (outcome.status !== 'success') {
          if (step) {
            step.status = outcome.status === 'processing' ? 'processing' : 'failed'
            step.message = outcome.message || (outcome.status === 'processing' ? PROCESSING_MESSAGE : '写入未确认成功')
            if (outcome.result) step.result = outcome.result
          }
          for (const item of applySteps.value) {
            if (item.status === 'pending') {
              item.status = 'skipped'
              item.message = '未执行'
            }
          }
          phase.value = 'ready'
          if (outcome.status === 'processing') feedback.info(outcome.message)
          return false
        }
        if (step) {
          step.status = 'success'
          step.message = '已回读一致'
          if (outcome.result) step.result = outcome.result
        }
        const nextDraft = { ...draft.value }
        for (const field of changed) delete nextDraft[field.key]
        draft.value = nextDraft
      }
      phase.value = 'ready'
      feedback.success('修改已生效并通过回读校验')
      return true
    } catch (error) {
      const message = extractErrorMessage(error, '应用修改失败')
      lastActionError.value = message
      lastActionStatus.value = 'failed'
      lastActionMessage.value = message
      const running = applySteps.value.find((item) => item.status === 'running')
        ?? applySteps.value.find((item) => item.status === 'pending')
      if (running) {
        running.status = 'failed'
        running.message = message
      }
      for (const item of applySteps.value) {
        if (item.status === 'pending') {
          item.status = 'skipped'
          item.message = '未执行'
        }
      }
      phase.value = 'ready'
      feedback.error(message)
      return false
    }
  }

  async function runAction(actionId: string, askBeforeRun = true): Promise<boolean> {
    if (runningAction.value) return false
    lastActionError.value = ''
    lastActionStatus.value = 'idle'
    lastActionMessage.value = ''
    const action = catalog.value.find((item) => item.definition.id === actionId)
    if (!action) {
      lastActionError.value = '动作目录中没有该操作'
      lastActionStatus.value = 'failed'
      lastActionMessage.value = lastActionError.value
      feedback.error(lastActionError.value)
      return false
    }
    const required = action.definition.input_schema?.required ?? []
    if (required.length > 0) {
      feedback.warning('该操作需要参数，请通过对应表单填写')
      return false
    }
    runningAction.value = actionId
    try {
      const outcome = await runConfirmedAction(action, {}, askBeforeRun)
      return outcome.status === 'success'
    } catch (error) {
      lastActionError.value = extractErrorMessage(error, '执行操作失败')
      lastActionStatus.value = 'failed'
      lastActionMessage.value = lastActionError.value
      feedback.error(lastActionError.value)
      return false
    } finally {
      runningAction.value = ''
    }
  }

  watch(deviceId, () => { void load() }, { immediate: true })

  return {
    phase,
    readError,
    snapshot,
    snapshotAt,
    snapshotMissingReadback,
    hasDraft,
    applySteps,
    lastActionError,
    lastActionStatus,
    lastActionMessage,
    groups,
    changes,
    errors,
    canApply,
    readActionId,
    readActionIds,
    runningAction,
    readSnapshot,
    load,
    setField,
    discard,
    apply,
    runAction,
  }
}
