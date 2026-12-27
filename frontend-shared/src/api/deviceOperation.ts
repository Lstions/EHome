import client, { type ApiEnvelope } from './client'

export type OperationStatus = 'QUEUED' | 'DISPATCHED' | 'DEVICE_ACCEPTED' | 'VERIFYING' | 'SUCCEEDED' | 'FAILED' | 'UNKNOWN' | 'CANCELLED'
export interface ActionParameter { type: 'string' | 'boolean' | 'integer' | 'number'; minimum?: number; maximum?: number; min_length?: number; max_length?: number; enum?: string[] }
export interface ActionParameterSchema { properties?: Record<string, ActionParameter>; required?: string[] }
export interface SettingCondition { readback_sensor: string; equals: string }
export interface SettingOption { value: string; label: string; description?: string }
export interface SettingFieldSpec {
  param: string
  label?: string
  description?: string
  readback_sensor?: string
  unit?: string
  precision?: number
  hint?: string
  scale?: number
  offset?: number
  options?: SettingOption[]
  enabled_when?: SettingCondition
}
export interface SettingSpec {
  group: string
  read_action?: string
  fields: SettingFieldSpec[]
}
// RiskLevel 是后端下发的**2 级系统契约** (deviceaction.RiskLevel)。前端只做样式映射，
// 不得再持有任何 4 级字面量（low/medium/high/critical）—— 那是驱动的出厂方言，
// 由后端在 Register 期归一化。防漂移门禁见 __tests__/riskLiteralGate.spec.ts。
export type RiskLevel = 'normal' | 'elevated'
export type ActionExposure = 'automation' | 'diagnostic' | 'configuration'
export interface ActionPreset { id: string; label: string; description?: string; params: Record<string, unknown> }
export interface ActionDefinition { id: string; version: number; name: string; description: string; device_type: string; semantics: string; risk_reason?: string; risk_level?: RiskLevel; requires_confirmation?: boolean; exposure?: ActionExposure; presets?: ActionPreset[]; setting?: SettingSpec; execution_shape?: 'single' | 'bounded_sequence' | 'coordinated_sequence'; verification?: 'none' | 'ack' | 'readback' | 'observation'; at_most_once?: boolean; max_steps?: number; availability_code?: string; availability_reason?: string; transport: 'channel_cmd_v2'; input_schema?: ActionParameterSchema }
export interface EffectiveAction { definition: ActionDefinition; available: boolean; reason?: string; reason_code?: string; configurable?: boolean; runtime_reason?: string; runtime_reason_code?: string }
export interface VerifiedSensorValue { name: string; value: number; unit?: string; string_value?: string }
export interface ConfirmationGrant { token: string; expires_at: string }
export type ManualResolutionOutcome = 'CONFIRMED_SUCCEEDED' | 'CONFIRMED_FAILED' | 'ACKNOWLEDGED_UNKNOWN'
export interface ManualResolution { outcome: ManualResolutionOutcome; reason: string; resolved_by: number; resolved_at: string }
/** 编排动作的整体结果；字段级结果与安全回读（不含原始帧）。 */
export type OperationOutcome = 'succeeded' | 'rolled_back' | 'partial' | 'failed' | 'unknown'
export type OperationFieldOutcome = 'applied' | 'unchanged' | 'rejected' | 'not_applied' | 'rolled_back' | 'rollback_failed' | 'external_changed' | 'unknown'
export type OperationRollbackStatus = 'none' | 'complete' | 'incomplete'
export interface OperationFieldResult { param: string; outcome: OperationFieldOutcome }
export interface OperationResultDetail {
  outcome?: OperationOutcome
  message?: string
  fields?: OperationFieldResult[]
  rollback?: OperationRollbackStatus
  readback?: VerifiedSensorValue[]
}
export interface DeviceOperation {
  command_id: string
  edge_device_id: number
  node_id: string
  action_id: string
  action_version: number
  status: OperationStatus
  final_reason?: string
  failure_detail?: string
  verified_result?: VerifiedSensorValue[]
  /** 旧后端不返回或返回 {}，展示层必须按可选处理 */
  result_detail?: OperationResultDetail
  manual_resolution?: ManualResolution
  created_at: string
  updated_at: string
  completed_at?: string
}
const unwrap = <T>(response: ApiEnvelope<T>): T => response.data
export function newIdempotencyKey(): string {
  const cryptoApi = globalThis.crypto as (Crypto & { randomUUID?: () => string }) | undefined
  if (cryptoApi?.randomUUID) return cryptoApi.randomUUID()
  const bytes = new Uint8Array(16)
  if (cryptoApi?.getRandomValues) cryptoApi.getRandomValues(bytes)
  else for (let i = 0; i < bytes.length; i++) bytes[i] = Math.floor(Math.random() * 256)
  bytes[6] = (bytes[6] & 0x0f) | 0x40; bytes[8] = (bytes[8] & 0x3f) | 0x80
  const hex = [...bytes].map(value => value.toString(16).padStart(2, '0')).join('')
  return `${hex.slice(0, 8)}-${hex.slice(8, 12)}-${hex.slice(12, 16)}-${hex.slice(16, 20)}-${hex.slice(20)}`
}
export const deviceOperationApi = {
  actions: async (id: number, purpose?: ActionExposure) => {
    const query = purpose ? `?purpose=${purpose}` : ''
    return unwrap<EffectiveAction[]>(await client.get<unknown, ApiEnvelope<EffectiveAction[]>>(`/api/v1/edge-devices/${id}/actions${query}`))
  },
  list: async (id: number) => unwrap<DeviceOperation[]>(await client.get<unknown, ApiEnvelope<DeviceOperation[]>>(`/api/v1/edge-devices/${id}/operations`)),
  /**
   * 按 command_id 查单次执行（handler_device_operation.go:113 `GET /device-operations/:execution_id`）。
   *
   * 为什么需要它：自动化事件表只持久化 command_id（不带设备定位信息），
   * 用户点那个 ID 时唯一能回答"这条命令后来怎么样"的入口就是本端点。
   * 404 表示执行记录不存在（可能已被保留期清理）—— 调用方必须显式告知用户，
   * 不得静默当成"没有数据"（本仓 F18 的 console.log 占位就是这么错的）。
   */
  get: async (commandId: string) => unwrap<DeviceOperation>(await client.get<unknown, ApiEnvelope<DeviceOperation>>(`/api/v1/device-operations/${encodeURIComponent(commandId)}`)),
  async create(id: number, actionId: string, params: Record<string, unknown> = {}, confirmationToken = '', reason = '', idempotencyKey = newIdempotencyKey()): Promise<DeviceOperation> {
    const request = () => client.post<unknown, ApiEnvelope<{ execution: DeviceOperation }>>(`/api/v1/edge-devices/${id}/operations`, { action_id: actionId, params, confirmation_token: confirmationToken, reason }, { headers: { 'Idempotency-Key': idempotencyKey } })
    try {
      return unwrap<{ execution: DeviceOperation }>(await request()).execution
    } catch (error: any) {
      // A lost HTTP response is ambiguous: the transaction may already have
      // reached Outbox. Retry the exact same intent/key once; never mint a
      // second physical operation for a transport-level timeout.
      if (!error?.response) return unwrap<{ execution: DeviceOperation }>(await request()).execution
      throw error
    }
  },
  confirm: async (id: number, actionId: string, params: Record<string, unknown>, reason: string) => unwrap<ConfirmationGrant>(await client.post<unknown, ApiEnvelope<ConfirmationGrant>>(`/api/v1/edge-devices/${id}/actions/${actionId}/confirm`, { params, reason })),
  resolve: async (commandId: string, outcome: ManualResolutionOutcome, reason: string) => unwrap<DeviceOperation>(await client.post<unknown, ApiEnvelope<DeviceOperation>>(`/api/v1/device-operations/${commandId}/resolve`, { outcome, reason })),
}
