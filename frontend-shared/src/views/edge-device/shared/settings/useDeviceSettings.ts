import { computed, ref, watch, type Ref } from 'vue'
import { deviceOperationApi, newIdempotencyKey, type DeviceOperation, type EffectiveAction, type VerifiedSensorValue } from '@/api/deviceOperation'
import { useDeviceOperationStore } from '@/stores/deviceOperation'
import { extractErrorMessage, feedback } from '@/utils/feedback'
import { operationFailureText } from '../deviceOperations/deviceOperationModel'
import {
  buildActionParams,
  buildSettingGroups,
  fieldsWithChanges,
  formatSettingValue,
  validateCrossField,
  type SettingFieldVM,
} from './settingsModel'

const TERMINAL_STATUSES = new Set(['SUCCEEDED', 'FAILED', 'UNKNOWN', 'CANCELLED'])

export type ApplyStepStatus = 'pending' | 'running' | 'success' | 'failed' | 'skipped'
export interface ApplyStep {
  actionId: string
  name: string
  detail: string
  status: ApplyStepStatus
  message: string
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

  async function waitOperation(commandId: string, timeoutMs = 15000): Promise<DeviceOperation | null> {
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
      await sleep(300)
    }
    return latest
  }

  async function runConfirmedAction(action: EffectiveAction, params: Record<string, unknown>, askBeforeRun: boolean): Promise<boolean> {
    if (!action.available) {
      lastActionError.value = action.reason || action.definition.availability_reason || '当前动作不可用'
      feedback.error(lastActionError.value)
      return false
    }
    const needsConfirmation = action.definition.requires_confirmation !== false
    if (askBeforeRun && needsConfirmation) {
      const ok = await feedback.confirm(`确认执行「${action.definition.name}」？\n${action.definition.description || ''}`, { title: '确认操作', confirmText: '确认执行' })
      if (!ok) {
        lastActionError.value = '已取消'
        return false
      }
    }
    let token = ''
    if (needsConfirmation) {
      const grant = await store.confirm(deviceId.value, action.definition.id, params, '')
      token = grant.token
    }
    const execution = await store.create(deviceId.value, action.definition.id, params, token, '', newIdempotencyKey())
    const finalOperation = await waitOperation(execution.command_id)
    if (!finalOperation || finalOperation.status !== 'SUCCEEDED') {
      lastActionError.value = finalOperation ? operationFailureText(finalOperation) : '写入未确认成功，请核对设备当前状态'
      feedback.error(lastActionError.value)
      return false
    }
    if (finalOperation.verified_result?.length) {
      const next = { ...snapshot.value }
      for (const item of finalOperation.verified_result) next[item.name] = item
      snapshot.value = next
    }
    snapshotAt.value = new Date().toLocaleTimeString('zh-CN', { hour12: false })
    return true
  }

  async function readSnapshot() {
    if (phase.value === 'reading') return
    phase.value = 'reading'
    readError.value = ''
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
        const ok = await runConfirmedAction(action, params, false)
        if (!ok) {
          if (step) {
            step.status = 'failed'
            step.message = lastActionError.value || '写入未确认成功'
          }
          for (const item of applySteps.value) {
            if (item.status === 'pending') {
              item.status = 'skipped'
              item.message = '未执行'
            }
          }
          phase.value = 'ready'
          return false
        }
        if (step) {
          step.status = 'success'
          step.message = '已回读一致'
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
    const action = catalog.value.find((item) => item.definition.id === actionId)
    if (!action) {
      lastActionError.value = '动作目录中没有该操作'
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
      return await runConfirmedAction(action, {}, askBeforeRun)
    } catch (error) {
      lastActionError.value = extractErrorMessage(error, '执行操作失败')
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
    applySteps,
    lastActionError,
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
