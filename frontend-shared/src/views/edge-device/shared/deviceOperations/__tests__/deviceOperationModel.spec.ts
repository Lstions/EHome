import { describe, expect, it } from 'vitest'
import type { OperationResultDetail } from '@/api/deviceOperation'
import {
  FINAL_FAILED_FALLBACK,
  buildOperationResultView,
  fieldOutcomeText,
  operationFailureText,
  operationOutcomeSummary,
  operationOutcomeText,
} from '../deviceOperationModel'

const rolledBackDetail: OperationResultDetail = {
  outcome: 'rolled_back',
  message: '子命令失败（设备拒绝/回读不一致）；已恢复原值',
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

describe('deviceOperationModel 编排结果展示', () => {
  it('字段结果与整体结果映射为可读文案', () => {
    expect(fieldOutcomeText('applied')).toBe('已应用')
    expect(fieldOutcomeText('unchanged')).toBe('未变更')
    expect(fieldOutcomeText('rejected')).toBe('设备拒绝')
    expect(fieldOutcomeText('not_applied')).toBe('未生效')
    expect(fieldOutcomeText('rolled_back')).toBe('已回滚')
    expect(fieldOutcomeText('rollback_failed')).toBe('回滚失败')
    expect(fieldOutcomeText('external_changed')).toBe('外部改动')
    expect(fieldOutcomeText('unknown')).toBe('结果未知')
    expect(fieldOutcomeText(undefined)).toBe('结果未知')
    expect(operationOutcomeText('succeeded')).toBe('已生效')
    expect(operationOutcomeText('rolled_back')).toBe('已回滚到原值')
    expect(operationOutcomeText('partial')).toBe('部分字段未恢复原值')
    expect(operationOutcomeText('failed')).toBe('未生效')
    expect(operationOutcomeText('unknown')).toBe('结果未知')
  })

  it('构建字段级视图并用 SettingSpec 标签解析字段名', () => {
    const labels: Record<string, string> = {
      charge_voltage: '恒压充电电压',
      float_voltage: '浮充充电电压',
      low_voltage: '低电锁机电压',
    }
    const view = buildOperationResultView(rolledBackDetail, (param) => labels[param] || param)
    expect(view).not.toBeNull()
    expect(view?.outcome).toBe('rolled_back')
    expect(view?.summary).toBe('写入失败，已自动回滚到原值')
    expect(view?.rollback).toBe('complete')
    expect(view?.fields).toEqual([
      { param: 'charge_voltage', label: '恒压充电电压', outcome: 'rolled_back', outcomeText: '已回滚' },
      { param: 'float_voltage', label: '浮充充电电压', outcome: 'rolled_back', outcomeText: '已回滚' },
      { param: 'low_voltage', label: '低电锁机电压', outcome: 'unchanged', outcomeText: '未变更' },
    ])
  })

  it('partial/unknown/failed 及回滚未完成给出对应摘要', () => {
    expect(operationOutcomeSummary({ outcome: 'rolled_back', rollback: 'incomplete' })).toBe('写入失败，自动回滚未完成')
    expect(operationOutcomeSummary({ outcome: 'partial' })).toBe('写入失败，部分字段未恢复原值')
    expect(operationOutcomeSummary({ outcome: 'failed' })).toBe('写入失败，未生效')
    expect(operationOutcomeSummary({ outcome: 'unknown' })).toBe('结果未知，请核对设备当前值')
    expect(operationOutcomeSummary({ outcome: 'succeeded' })).toBe('已生效')
    expect(operationOutcomeSummary({})).toBe('')
  })

  it('兼容缺少 result_detail 与返回 {} 的旧响应', () => {
    expect(buildOperationResultView(undefined)).toBeNull()
    expect(buildOperationResultView(null)).toBeNull()
    expect(buildOperationResultView({})).toBeNull()
  })

  it('operationFailureText 优先 failure_detail，其次 result_detail.message/摘要，最后兜底文案', () => {
    expect(operationFailureText({ final_reason: 'final_failed', failure_detail: '设备 NAK', result_detail: rolledBackDetail })).toBe('设备 NAK')
    expect(operationFailureText({ final_reason: 'final_failed', result_detail: rolledBackDetail })).toBe(rolledBackDetail.message)
    expect(operationFailureText({
      final_reason: 'final_failed',
      result_detail: { outcome: 'rolled_back', rollback: 'complete' },
    })).toBe('写入失败，已自动回滚到原值')
    expect(operationFailureText({ final_reason: 'final_failed', result_detail: {} })).toBe(FINAL_FAILED_FALLBACK)
    expect(operationFailureText({ final_reason: 'final_failed' })).toBe(FINAL_FAILED_FALLBACK)
  })
})
