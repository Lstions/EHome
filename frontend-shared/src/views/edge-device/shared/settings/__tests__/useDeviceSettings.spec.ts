import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { ref } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { flushPromises } from '@vue/test-utils'
import { deviceOperationApi, type DeviceOperation, type EffectiveAction } from '@/api/deviceOperation'
import { FINAL_FAILED_FALLBACK, PARTIAL_OUTCOME_SUMMARY, operationOutcomeSummary } from '../../deviceOperations/deviceOperationModel'
import {
  applyProgressCopy,
  DEFAULT_OPERATION_WAIT_TIMEOUT_MS,
  FAILURE_NO_READBACK_MESSAGE,
  ORCHESTRATED_OPERATION_WAIT_TIMEOUT_MS,
  PROCESSING_MESSAGE,
  useDeviceSettings,
  type ApplyStep,
} from '../useDeviceSettings'

const feedbackMocks = vi.hoisted(() => ({
  success: vi.fn(),
  error: vi.fn(),
  warning: vi.fn(),
  info: vi.fn(),
  confirm: vi.fn(),
}))

vi.mock('@/utils/feedback', () => ({
  extractErrorMessage: (error: unknown, fallback = '操作失败') => (error instanceof Error ? error.message : (typeof error === 'string' ? error : fallback)),
  feedback: feedbackMocks,
}))

const BASELINE_VERIFIED = [
  { name: 'eeprom_charge_voltage', value: 58.4, unit: 'V' },
  { name: 'eeprom_float_voltage', value: 58.0, unit: 'V' },
  { name: 'eeprom_low_voltage', value: 44.0, unit: 'V' },
  { name: 'eeprom_work_mode', value: 1, string_value: 'UTI' },
]

const CATALOG = [
  {
    available: true,
    definition: {
      id: 'read_eeprom', version: 1, name: '读取 EEPROM 设置', description: '', device_type: 'techfine_inverter',
      semantics: 'read', transport: 'channel_cmd_v2', input_schema: { properties: {}, required: [] },
    },
  },
  {
    available: true,
    definition: {
      id: 'set_work_mode', version: 1, name: '设置工作模式', description: '',
      device_type: 'techfine_inverter', semantics: 'set', requires_confirmation: true, transport: 'channel_cmd_v2',
      input_schema: { properties: { mode: { type: 'string', enum: ['UTI', 'SUB'] } }, required: ['mode'] },
      setting: {
        group: 'output',
        read_action: 'read_eeprom',
        fields: [{ param: 'mode', label: '工作模式', readback_sensor: 'eeprom_work_mode' }],
      },
    },
  },
  {
    available: true,
    definition: {
      id: 'set_battery_voltage_profile', version: 2, name: '设置电池电压参数', description: '',
      device_type: 'techfine_inverter', semantics: 'set', execution_shape: 'coordinated_sequence',
      requires_confirmation: true, transport: 'channel_cmd_v2',
      input_schema: {
        properties: {
          charge_voltage: { type: 'number', minimum: 12, maximum: 62 },
          float_voltage: { type: 'number', minimum: 12, maximum: 62 },
          low_voltage: { type: 'number', minimum: 10.5, maximum: 50 },
        },
        required: ['charge_voltage', 'float_voltage', 'low_voltage'],
      },
      setting: {
        group: 'battery',
        read_action: 'read_eeprom',
        fields: [
          { param: 'charge_voltage', label: '恒压充电电压', readback_sensor: 'eeprom_charge_voltage' },
          { param: 'float_voltage', label: '浮充充电电压', readback_sensor: 'eeprom_float_voltage' },
          { param: 'low_voltage', label: '低电锁机电压', readback_sensor: 'eeprom_low_voltage' },
        ],
      },
    },
  },
] as unknown as EffectiveAction[]

function makeOp(overrides: Partial<DeviceOperation> = {}): DeviceOperation {
  return {
    command_id: 'cmd-1',
    edge_device_id: 7,
    node_id: 'node-1',
    action_id: 'set_battery_voltage_profile',
    action_version: 2,
    status: 'QUEUED',
    created_at: '2026-12-27T10:00:00Z',
    updated_at: '2026-12-27T10:00:00Z',
    ...overrides,
  }
}

let currentWriteGet: (commandId: string) => Promise<DeviceOperation>

beforeEach(() => {
  setActivePinia(createPinia())
  vi.clearAllMocks()
  feedbackMocks.confirm.mockResolvedValue(true)
  currentWriteGet = async (commandId) => {
    throw new Error(`write poll not configured: ${commandId}`)
  }
})

afterEach(() => {
  vi.useRealTimers()
  vi.restoreAllMocks()
})

async function setupSettings() {
  vi.spyOn(deviceOperationApi, 'actions').mockResolvedValue(CATALOG)
  vi.spyOn(deviceOperationApi, 'list').mockResolvedValue([])
  vi.spyOn(deviceOperationApi, 'confirm').mockResolvedValue({ token: 'token', expires_at: '2030-01-01T00:00:00Z' })
  vi.spyOn(deviceOperationApi, 'create').mockImplementation(async (_id, actionId) => {
    const commandId = actionId === 'read_eeprom' ? 'read-1' : 'write-1'
    return makeOp({ command_id: commandId, action_id: actionId, action_version: actionId === 'read_eeprom' ? 1 : 2 })
  })
  vi.spyOn(deviceOperationApi, 'get').mockImplementation(async (commandId) => {
    if (commandId === 'read-1') {
      return makeOp({ command_id: 'read-1', action_id: 'read_eeprom', action_version: 1, status: 'SUCCEEDED', verified_result: BASELINE_VERIFIED })
    }
    return currentWriteGet(commandId)
  })
  const settings = useDeviceSettings(ref(7))
  await flushPromises()
  expect(settings.phase.value).toBe('ready')
  settings.setField('set_battery_voltage_profile:charge_voltage', 56)
  settings.setField('set_battery_voltage_profile:float_voltage', 54)
  expect(settings.changes.value).toHaveLength(2)
  return settings
}

describe('useDeviceSettings 编排结果与等待策略', () => {
  it('失败时用 result_detail.readback 更新快照、展示字段级结果并保留草稿', async () => {
    currentWriteGet = async () => makeOp({
      command_id: 'write-1',
      status: 'FAILED',
      final_reason: 'final_failed',
      failure_detail: '设备拒绝写入；自动回滚未完全恢复',
      result_detail: {
        outcome: 'partial',
        message: '设备拒绝写入；自动回滚未完全恢复',
        fields: [
          { param: 'charge_voltage', outcome: 'rollback_failed' },
          { param: 'float_voltage', outcome: 'rolled_back' },
          { param: 'low_voltage', outcome: 'unchanged' },
        ],
        rollback: 'incomplete',
        readback: [
          { name: 'eeprom_charge_voltage', value: 58.0, unit: 'V' },
          { name: 'eeprom_float_voltage', value: 57.9, unit: 'V' },
          { name: 'eeprom_low_voltage', value: 44.0, unit: 'V' },
        ],
      },
    })
    const settings = await setupSettings()
    const ok = await settings.apply()
    expect(ok).toBe(false)
    expect(settings.snapshot.value.eeprom_charge_voltage?.value).toBe(58.0)
    expect(settings.snapshot.value.eeprom_float_voltage?.value).toBe(57.9)
    expect(settings.snapshotAt.value).not.toBe('')
    expect(settings.readError.value).toBe('')
    expect(settings.snapshotMissingReadback.value).toBe(false)
    // 草稿保留：失败后用户仍可在当前真实回读基础上修正重试。
    const fields = settings.groups.value.flatMap((group) => group.fields)
    expect(fields.find((field) => field.param === 'charge_voltage')?.draft).toBe(56)
    expect(fields.find((field) => field.param === 'float_voltage')?.draft).toBe(54)
    const step = settings.applySteps.value[0]
    expect(step.status).toBe('failed')
    expect(step.message).toBe('设备拒绝写入；自动回滚未完全恢复')
    expect(step.result?.outcome).toBe('partial')
    expect(step.result?.summary).toBe('写入失败，部分字段未恢复原值')
    expect(step.result?.fields.map((field) => `${field.label}:${field.outcomeText}`)).toEqual([
      '恒压充电电压:回滚失败',
      '浮充充电电压:已回滚',
      '低电锁机电压:未变更',
    ])
    expect(feedbackMocks.error).toHaveBeenCalledWith('设备拒绝写入；自动回滚未完全恢复')
  })

  it('失败且无 readback 时作废旧快照并提示重新读取，仍保留草稿', async () => {
    currentWriteGet = async () => makeOp({
      command_id: 'write-1',
      status: 'UNKNOWN',
      final_reason: 'timeout_unknown',
      failure_detail: '最终回读不可用',
      result_detail: { outcome: 'unknown', message: '最终回读不可用', fields: [], rollback: 'none' },
    })
    const settings = await setupSettings()
    const ok = await settings.apply()
    expect(ok).toBe(false)
    expect(settings.snapshot.value).toEqual({})
    expect(settings.snapshotAt.value).toBe('')
    expect(settings.readError.value).toBe(FAILURE_NO_READBACK_MESSAGE)
    expect(settings.snapshotMissingReadback.value).toBe(true)
    expect(settings.hasDraft.value).toBe(true)
    const fields = settings.groups.value.flatMap((group) => group.fields)
    expect(fields.find((field) => field.param === 'charge_voltage')?.draft).toBe(56)
    expect(settings.applySteps.value[0].status).toBe('failed')
    expect(settings.applySteps.value[0].result?.summary).toBe('结果未知，请核对设备当前值')
  })

  it('兼容旧响应 result_detail 为 {} 或缺失', async () => {
    currentWriteGet = async () => makeOp({
      command_id: 'write-1',
      status: 'FAILED',
      final_reason: 'final_failed',
      result_detail: {},
    })
    const settings = await setupSettings()
    const ok = await settings.apply()
    expect(ok).toBe(false)
    expect(settings.applySteps.value[0].status).toBe('failed')
    expect(settings.applySteps.value[0].result).toBeUndefined()
    expect(settings.lastActionError.value).toBe(FINAL_FAILED_FALLBACK)
    expect(settings.snapshot.value).toEqual({})
  })

  it('普通动作失败且无 result_detail 时保留快照与草稿，可继续重试', async () => {
    currentWriteGet = async () => makeOp({
      command_id: 'write-1',
      action_id: 'set_work_mode',
      action_version: 1,
      status: 'FAILED',
      final_reason: 'final_failed',
      result_detail: {},
    })
    const settings = await setupSettings()
    settings.discard()
    settings.setField('set_work_mode:mode', 'SUB')
    expect(settings.changes.value).toHaveLength(1)
    const ok = await settings.apply()
    expect(ok).toBe(false)
    // 旧行为：普通动作失败不清空快照，不写读取失败提示，草稿保留可重试。
    expect(settings.snapshot.value.eeprom_charge_voltage?.value).toBe(58.4)
    expect(settings.snapshot.value.eeprom_work_mode?.string_value).toBe('UTI')
    expect(settings.snapshotAt.value).not.toBe('')
    expect(settings.readError.value).toBe('')
    expect(settings.snapshotMissingReadback.value).toBe(false)
    const fields = settings.groups.value.flatMap((group) => group.fields)
    expect(fields.find((field) => field.param === 'mode')?.draft).toBe('SUB')
    expect(settings.changes.value).toHaveLength(1)
    expect(settings.canApply.value).toBe(true)
    expect(settings.lastActionError.value).toBe(FINAL_FAILED_FALLBACK)

    currentWriteGet = async () => makeOp({
      command_id: 'write-1',
      action_id: 'set_work_mode',
      action_version: 1,
      status: 'SUCCEEDED',
      verified_result: [{ name: 'eeprom_work_mode', value: 1, string_value: 'SUB' }],
    })
    const retry = await settings.apply()
    expect(retry).toBe(true)
    expect(settings.snapshot.value.eeprom_work_mode?.string_value).toBe('SUB')
    expect(settings.changes.value).toHaveLength(0)
  })

  it('成功时保持原逻辑：verified_result 更新快照并清理对应草稿', async () => {
    currentWriteGet = async () => makeOp({
      command_id: 'write-1',
      status: 'SUCCEEDED',
      final_reason: 'final_succeeded',
      verified_result: [
        { name: 'eeprom_charge_voltage', value: 56.0, unit: 'V' },
        { name: 'eeprom_float_voltage', value: 54.0, unit: 'V' },
        { name: 'eeprom_low_voltage', value: 44.0, unit: 'V' },
      ],
      result_detail: {
        outcome: 'succeeded',
        fields: [
          { param: 'charge_voltage', outcome: 'applied' },
          { param: 'float_voltage', outcome: 'applied' },
          { param: 'low_voltage', outcome: 'unchanged' },
        ],
        rollback: 'none',
      },
    })
    const settings = await setupSettings()
    const ok = await settings.apply()
    expect(ok).toBe(true)
    expect(settings.snapshot.value.eeprom_charge_voltage?.value).toBe(56.0)
    expect(settings.snapshot.value.eeprom_float_voltage?.value).toBe(54.0)
    expect(settings.changes.value).toHaveLength(0)
    expect(settings.applySteps.value[0].status).toBe('success')
    expect(settings.applySteps.value[0].result?.fields.map((field) => field.outcomeText)).toEqual(['已应用', '已应用', '未变更'])
    expect(feedbackMocks.success).toHaveBeenCalledWith('修改已生效并通过回读校验')
  })

  it('编排动作超过 15s 仍在处理时不误报失败，60s 后仍未终态显示处理中', async () => {
    const settings = await setupSettings()
    vi.useFakeTimers()
    currentWriteGet = async () => makeOp({ command_id: 'write-1', status: 'VERIFYING' })
    let settled = false
    const pending = settings.apply().then((ok) => {
      settled = true
      return ok
    })
    await vi.advanceTimersByTimeAsync(DEFAULT_OPERATION_WAIT_TIMEOUT_MS + 300)
    expect(settled).toBe(false)
    expect(settings.applySteps.value[0].status).toBe('running')
    expect(feedbackMocks.error).not.toHaveBeenCalled()
    await vi.advanceTimersByTimeAsync(ORCHESTRATED_OPERATION_WAIT_TIMEOUT_MS - DEFAULT_OPERATION_WAIT_TIMEOUT_MS + 1000)
    const ok = await pending
    expect(ok).toBe(false)
    const step = settings.applySteps.value[0]
    expect(step.status).toBe('processing')
    expect(step.message).toBe(PROCESSING_MESSAGE)
    expect(feedbackMocks.error).not.toHaveBeenCalled()
    expect(feedbackMocks.info).toHaveBeenCalledWith(PROCESSING_MESSAGE)
    // 处理中不判失败，也不丢弃用户草稿。
    expect(settings.snapshot.value.eeprom_charge_voltage?.value).toBe(58.4)
    const fields = settings.groups.value.flatMap((group) => group.fields)
    expect(fields.find((field) => field.param === 'charge_voltage')?.draft).toBe(56)
  })

  it('编排动作在 15s 之后完成仍按成功处理', async () => {
    const settings = await setupSettings()
    vi.useFakeTimers()
    let polls = 0
    currentWriteGet = async () => {
      polls += 1
      if (polls > 60) {
        return makeOp({
          command_id: 'write-1',
          status: 'SUCCEEDED',
          verified_result: [
            { name: 'eeprom_charge_voltage', value: 56.0, unit: 'V' },
            { name: 'eeprom_float_voltage', value: 54.0, unit: 'V' },
            { name: 'eeprom_low_voltage', value: 44.0, unit: 'V' },
          ],
        })
      }
      return makeOp({ command_id: 'write-1', status: 'VERIFYING' })
    }
    const pending = settings.apply()
    await vi.advanceTimersByTimeAsync(20000)
    const ok = await pending
    expect(ok).toBe(true)
    expect(settings.applySteps.value[0].status).toBe('success')
    expect(settings.snapshot.value.eeprom_charge_voltage?.value).toBe(56.0)
    expect(settings.changes.value).toHaveLength(0)
    expect(feedbackMocks.error).not.toHaveBeenCalled()
  })
})

function step(overrides: Partial<ApplyStep> = {}): ApplyStep {
  return {
    actionId: 'set_battery_voltage_profile',
    name: '设置电池电压参数',
    detail: '恒压充电电压 58.4 V → 56.0 V',
    status: 'failed',
    message: '失败',
    ...overrides,
  }
}

describe('applyProgressCopy', () => {
  it('回滚/部分/未知/处理中给出对应标题、摘要与提示，不只报动作计数', () => {
    const rolledBack = applyProgressCopy([step({
      result: { outcome: 'rolled_back', outcomeText: '已回滚到原值', summary: '写入失败，已自动回滚到原值', rollback: 'complete', fields: [] },
    })], true, false)
    expect(rolledBack.title).toBe('写入失败，已自动回滚')
    expect(rolledBack.subtitle).toContain('成功 0 项，失败/未执行 1 项')
    expect(rolledBack.subtitle).toContain('设置电池电压参数：写入失败，已自动回滚到原值')
    expect(rolledBack.warning).toContain('自动回滚')

    const partial = applyProgressCopy([step({
      result: { outcome: 'partial', outcomeText: '部分字段未恢复原值', summary: '写入失败，部分字段未恢复原值', rollback: 'incomplete', fields: [] },
    })], true, false)
    expect(partial.title).toBe('写入失败，部分字段未恢复原值')
    expect(partial.title).toBe(operationOutcomeSummary({ outcome: 'partial' }))
    expect(PARTIAL_OUTCOME_SUMMARY).toBe('写入失败，部分字段未恢复原值')
    expect(partial.warning).toContain('未能由后端自动恢复')

    const unknown = applyProgressCopy([step({
      result: { outcome: 'unknown', outcomeText: '结果未知', summary: '结果未知，请核对设备当前值', rollback: 'none', fields: [] },
    })], true, false)
    expect(unknown.title).toBe('写入结果未知')
    expect(unknown.warning).toContain('未能确认设备最终状态')

    const processing = applyProgressCopy([step({ status: 'processing', result: undefined })], true, false)
    expect(processing.title).toBe('操作仍在处理中')
    expect(processing.subtitle).toContain('仍在处理')
    expect(processing.warning).toContain('请勿重复提交')
  })

  it('进行中与全部成功保持原有文案结构', () => {
    const running = applyProgressCopy([step({ status: 'running', result: undefined })], false, false)
    expect(running.title).toBe('正在应用修改')
    expect(running.warning).toContain('编排动作失败时后端会自动回滚')
    const done = applyProgressCopy([step({ status: 'success' })], true, true)
    expect(done.title).toBe('修改已生效')
    expect(done.subtitle).toBe('设备已回读确认，共 1 项全部成功')
    expect(done.warning).toBe('')
  })
})
