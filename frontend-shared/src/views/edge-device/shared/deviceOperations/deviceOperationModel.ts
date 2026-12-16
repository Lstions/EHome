import type { Component } from 'vue'
import type { ActionDefinition, DeviceOperation, EffectiveAction, OperationStatus } from '@/api/deviceOperation'

export interface OpDef {
  id: string
  name: string
  note: string
  risky: boolean
  requiresConfirmation: boolean
  available: boolean
  reason: string
  needsParams: boolean
  movedTo: boolean
  definition: ActionDefinition
}
export interface OpGroup { id: string; name: string; hint: string; icon: Component; ops: OpDef[] }
export type OpPhase = 'idle' | 'sent' | 'running' | 'verifying' | 'success' | 'failed' | 'unknown' | 'cancelled'
export interface OpState { phase: OpPhase; text: string; reason: string }

/** 分组只是展示层归属（目录本身不含分组），成员按 action id 归属；未列出的归入「其他操作」。 */
export interface OperationGroupDef {
  id: string
  name: string
  hint: string
  icon: Component
  ids: string[]
}

export function toOp(action: EffectiveAction, movedToIds: string[] = []): OpDef {
  const def = action.definition
  const properties = Object.keys(def.input_schema?.properties ?? {})
  return {
    id: def.id,
    name: def.name,
    note: def.description || '',
    risky: def.risk_level === 'elevated',
    requiresConfirmation: def.requires_confirmation === true,
    available: action.available,
    reason: action.reason || '',
    needsParams: properties.length > 0,
    movedTo: movedToIds.includes(def.id),
    definition: def,
  }
}

/** 执行状态 → 中文（不暴露 QUEUED/VERIFYING 等内部枚举）。 */
export const OPERATION_UI: Record<OperationStatus, { phase: OpPhase; text: string }> = {
  QUEUED: { phase: 'sent', text: '已发送' },
  DISPATCHED: { phase: 'running', text: '已下发' },
  DEVICE_ACCEPTED: { phase: 'running', text: '设备已收到' },
  VERIFYING: { phase: 'verifying', text: '校验中' },
  SUCCEEDED: { phase: 'success', text: '成功' },
  FAILED: { phase: 'failed', text: '失败' },
  UNKNOWN: { phase: 'unknown', text: '结果未知' },
  CANCELLED: { phase: 'cancelled', text: '已取消' },
}

export const TERMINAL: OperationStatus[] = ['SUCCEEDED', 'FAILED', 'UNKNOWN', 'CANCELLED']

export function stateDot(phase: OpPhase): string {
  switch (phase) {
    case 'success': return 'dot-green'
    case 'failed': return 'dot-red'
    case 'unknown': return 'dot-orange'
    case 'cancelled': return 'dot-orange'
    default: return 'dot-blue'
  }
}

export type HistoryResult = 'success' | 'failed' | 'unknown' | 'cancelled'
export interface HistoryRow { id: string; time: string; type: string; content: string; result: HistoryResult }
export type OperationTagType = 'success' | 'danger' | 'warning' | 'info' | 'primary'

/**
 * 终态失败、但服务端没有给出可读原因时的中性兜底文案。
 * 不得写成「设备未接受 / 回读校验不一致」：节点固件对批处理可能已经执行写步骤。
 */
export const FINAL_FAILED_FALLBACK = '未确认执行成功（可能已生效，请核对当前状态）'

/** 后端 reason 里会出现 final_succeeded / final_failed 这类内部令牌，转成中文或交给回读摘要。 */
export function readableFinalReason(reason?: string): string {
  if (!reason) return ''
  if (reason === 'final_failed') return FINAL_FAILED_FALLBACK
  if (reason === 'final_succeeded') return ''
  return reason
}

export function finalFailureText(reason?: string): string {
  return readableFinalReason(reason) || FINAL_FAILED_FALLBACK
}

/** 失败原因优先用后端从终态事件还原的具体说明（设备 NAK / 回读不一致等）。 */
export function operationFailureText(op: Pick<DeviceOperation, 'final_reason' | 'failure_detail'>): string {
  const detail = (op.failure_detail || '').trim()
  if (detail) return detail
  return finalFailureText(op.final_reason)
}

export function verifiedSummary(op: DeviceOperation): string {
  return (op.verified_result ?? [])
    .filter((v) => !v.name.endsWith('_ack'))
    .slice(0, 3)
    .map((v) => v.name + '=' + (v.string_value || v.value) + (v.unit || ''))
    .join(', ')
}

export function resultTag(result: HistoryResult): OperationTagType {
  return result === 'success' ? 'success' : result === 'failed' ? 'danger' : result === 'cancelled' ? 'info' : 'warning'
}
export function resultText(result: HistoryResult): string {
  return result === 'success' ? '成功' : result === 'failed' ? '失败' : result === 'cancelled' ? '已取消' : '结果未知'
}

export function formatOperationStamp(iso?: string | null): string {
  if (!iso) return '—'
  const date = new Date(iso)
  if (Number.isNaN(date.getTime())) return '—'
  const pad2 = (value: number) => String(value).padStart(2, '0')
  return date.getFullYear() + '-' + pad2(date.getMonth() + 1) + '-' + pad2(date.getDate()) + ' '
    + pad2(date.getHours()) + ':' + pad2(date.getMinutes()) + ':' + pad2(date.getSeconds())
}
