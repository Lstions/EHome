import type { ActionParameter, EffectiveAction, SettingFieldSpec, VerifiedSensorValue } from '@/api/deviceOperation'

export interface SettingFieldVM {
  action: EffectiveAction
  key: string
  param: string
  label: string
  description: string
  hint: string
  unit: string
  precision: number
  type: string
  enumValues: string[]
  options: Array<{ value: string; label: string; description?: string }>
  readbackName: string
  current: string | number | boolean | undefined
  draft: string | number | boolean | undefined
  disabledReason: string
  error: string
  minimum?: number
  maximum?: number
  scale: number
  offset: number
}

export interface SettingActionVM {
  key: string
  action: EffectiveAction
  label: string
  description: string
  disabledReason: string
}

export interface SettingGroupVM {
  id: string
  label: string
  fields: SettingFieldVM[]
  actions: SettingActionVM[]
}

export const SETTING_GROUP_ORDER = ['output', 'battery', 'switch', 'maintenance', 'protection', 'system', 'identity']
export const SETTING_GROUP_LABELS: Record<string, string> = {
  output: '输出设置',
  battery: '电池设置',
  switch: '开关控制',
  maintenance: '维护操作',
  protection: '保护参数',
  system: '系统参数',
  identity: '标定与标识',
}

/** 设计稿（index.html / bms.html）中每个分组的说明与提示条。 */
export const SETTING_GROUP_DESCRIPTIONS: Record<string, string> = {
  output: '输出电压、频率与工作模式；修改会影响接入负载。',
  battery: '充电电流、电池类型与充电电压；电池类型为自定义时可修改电压。',
  switch: '可回读的设备行为开关，修改后以设备回读状态为准。',
  maintenance: '会改变设备当前运行状态的操作；执行前需要确认，并会记录到操作历史。',
  protection: '写入时整块提交并通过回读校验；读取需要短暂进入工厂模式。',
  system: '整块写入系统参数并通过回读校验；读取需要短暂进入工厂模式。',
  identity: '内阻表、自定义属性与 SN 按块读取并写入回读。',
}

export const SETTING_GROUP_BANNERS: Record<string, string> = {
  battery: '电池类型为「自定义」时才可修改恒压、浮充与低电锁机电压；AGM / FLD 的充电电压由设备固定。',
  switch: '以下开关的当前状态来自设备 HEEP1 回读；修改后逐项写入并回读校验。',
  protection: '读取当前值使用「读取保护参数」；写入后设备回读校验，未一致则判失败。修改任一项后，整块保护参数一起提交。',
  system: '读取当前值使用「读取系统参数」；修改任一项后，整块系统参数一起提交。',
  identity: '按块读取与写入；修改任一项后，对应整块在应用中一起提交。',
}

/** BMS 的整块写入分组：字段以紧凑两列网格呈现，整体提交。 */
export const SETTING_BLOCK_GROUPS = new Set(['protection', 'system', 'identity'])

/** 尚未读取当前设置时的字段禁用原因（页级统一提示，不在每个字段下重复展开）。 */
export const READ_REQUIRED_REASON = '读取当前设置后才能修改'

/** 将读动作 ID 映射为设计稿读取条上的可读来源名。 */
export function readSourceLabel(readActionId: string): string {
  const labels: Record<string, string> = {
    read_eeprom: 'HEEP1',
    read_protection_parameters: '保护参数',
    read_system_parameters: '系统参数',
    read_internal_resistance: '内阻表',
    read_custom_attributes: '自定义属性',
    read_sn: 'SN',
  }
  return readActionId
    .split(' / ')
    .map((id) => labels[id] || id)
    .join(' / ')
}

export function settingGroupLabel(group: string): string {
  return SETTING_GROUP_LABELS[group] || group
}

export function snapshotValue(snapshot: Record<string, VerifiedSensorValue>, name: string): string | number | boolean | undefined {
  const sensor = snapshot[name]
  if (!sensor) return undefined
  if (sensor.string_value !== undefined && sensor.string_value !== '') return sensor.string_value
  return sensor.value
}

export function normalizeFieldValue(parameter: ActionParameter | undefined, raw: string | number | boolean | undefined): string | number | boolean | undefined {
  if (raw === undefined) return undefined
  if (!parameter) return raw
  if (parameter.type === 'boolean') return typeof raw === 'boolean' ? raw : raw === 1 || raw === '1' || raw === 'true'
  if (parameter.type === 'integer' || parameter.type === 'number') {
    const parsed = typeof raw === 'number' ? raw : Number(raw)
    return Number.isFinite(parsed) ? parsed : undefined
  }
  return String(raw)
}

export function valuesEqual(a: unknown, b: unknown): boolean {
  if (a === b) return true
  if (a === undefined || b === undefined || a === null || b === null) return false
  if (typeof a === 'number' || typeof b === 'number') {
    const left = Number(a)
    const right = Number(b)
    return Number.isFinite(left) && Number.isFinite(right) && Math.abs(left - right) < 1e-6
  }
  return String(a) === String(b)
}

export function fieldKey(actionId: string, param: string): string {
  return `${actionId}:${param}`
}

function conditionReason(fieldSpec: SettingFieldSpec, snapshot: Record<string, VerifiedSensorValue>): string {
  const condition = fieldSpec.enabled_when
  if (!condition) return ''
  const actual = snapshotValue(snapshot, condition.readback_sensor)
  if (actual !== undefined && String(actual) === condition.equals) return ''
  if (condition.readback_sensor === 'eeprom_battery_type' && condition.equals === 'USER') return '需先把电池类型设为自定义'
  return `需满足 ${condition.readback_sensor} = ${condition.equals} 才可修改`
}

function ensureGroup(map: Map<string, SettingGroupVM>, id: string): SettingGroupVM {
  let group = map.get(id)
  if (!group) {
    group = { id, label: settingGroupLabel(id), fields: [], actions: [] }
    map.set(id, group)
  }
  return group
}

export function buildSettingGroups(
  actions: EffectiveAction[],
  snapshot: Record<string, VerifiedSensorValue>,
  draft: Record<string, string | number | boolean | undefined>,
  readReady: boolean,
): SettingGroupVM[] {
  const byGroup = new Map<string, SettingGroupVM>()
  for (const action of actions) {
    const spec = action.definition.setting
    if (!spec) continue
    const group = ensureGroup(byGroup, spec.group)
    const properties = action.definition.input_schema?.properties ?? {}
    const required = action.definition.input_schema?.required ?? []
    // 维护动作没有字段（后端 JSON 里可能是 null 或缺失）；这里必须按空数组处理。
    const fields = spec.fields ?? []
    if (fields.length === 0) {
      group.actions.push({
        key: action.definition.id,
        action,
        label: action.definition.name,
        description: action.definition.description || '',
        disabledReason: action.available ? '' : (action.reason || action.definition.availability_reason || '当前不可用'),
      })
      continue
    }
    for (const fieldSpec of fields) {
      const parameter = properties[fieldSpec.param]
      if (!parameter) continue
      const key = fieldKey(action.definition.id, fieldSpec.param)
      const readbackName = fieldSpec.readback_sensor || fieldSpec.param
      const scale = fieldSpec.scale && fieldSpec.scale > 0 ? fieldSpec.scale : 1
      const offset = fieldSpec.offset ?? 0
      const current = normalizeFieldValue(parameter, snapshotValue(snapshot, readbackName))
      const draftValue = draft[key] === undefined ? current : normalizeFieldValue(parameter, draft[key])
      const enumValues = parameter.enum ?? []
      const options = fieldSpec.options?.length
        ? fieldSpec.options
        : enumValues.map((value) => ({ value, label: value }))
      let disabledReason = ''
      if (!action.available) disabledReason = action.reason || action.definition.availability_reason || '当前不可用'
      else if (!readReady) disabledReason = READ_REQUIRED_REASON
      if (!disabledReason) disabledReason = conditionReason(fieldSpec, snapshot)
      const minimum = parameter.minimum !== undefined ? parameter.minimum * scale + offset : undefined
      const maximum = parameter.maximum !== undefined ? parameter.maximum * scale + offset : undefined
      let error = ''
      if (!disabledReason) {
        if (parameter.type === 'integer' || parameter.type === 'number') {
          if (draftValue === undefined || typeof draftValue !== 'number' || !Number.isFinite(draftValue)) error = '请输入数值'
          else if (minimum !== undefined && draftValue < minimum - 1e-9) error = `不能小于 ${Number(minimum.toFixed(6))}`
          else if (maximum !== undefined && draftValue > maximum + 1e-9) error = `不能大于 ${Number(maximum.toFixed(6))}`
        } else if (parameter.type === 'string') {
          if (required.includes(fieldSpec.param) && (draftValue === undefined || String(draftValue) === '')) error = '请输入内容'
        } else if (parameter.type === 'boolean') {
          if (required.includes(fieldSpec.param) && draftValue === undefined) error = '请选择'
        }
      }
      group.fields.push({
        action,
        key,
        param: fieldSpec.param,
        label: fieldSpec.label || fieldSpec.param,
        description: fieldSpec.description || action.definition.description || '',
        hint: fieldSpec.hint || '',
        unit: fieldSpec.unit || '',
        precision: fieldSpec.precision || 0,
        type: parameter.type,
        enumValues,
        options,
        readbackName,
        current,
        draft: draftValue,
        disabledReason,
        error,
        minimum,
        maximum,
        scale,
        offset,
      })
    }
  }
  return [...byGroup.values()]
    .filter((group) => group.fields.length > 0 || group.actions.length > 0)
    .sort((a, b) => groupRank(a.id) - groupRank(b.id))
}

function groupRank(group: string): number {
  const index = SETTING_GROUP_ORDER.indexOf(group)
  return index >= 0 ? index : SETTING_GROUP_ORDER.length
}

export function fieldsWithChanges(groups: SettingGroupVM[]): SettingFieldVM[] {
  return groups.flatMap((group) => group.fields).filter((field) => !valuesEqual(field.current, field.draft) && !field.disabledReason)
}

export function validateCrossField(groups: SettingGroupVM[]): Record<string, string> {
  const errors: Record<string, string> = {}
  for (const group of groups) {
    const byParam = new Map(group.fields.map((field) => [field.param, field]))
    const charge = byParam.get('charge_voltage')
    const floatField = byParam.get('float_voltage')
    if (charge && floatField && typeof charge.draft === 'number' && typeof floatField.draft === 'number') {
      if (charge.draft <= floatField.draft) {
        errors[charge.key] = '恒压充电电压必须大于浮充充电电压'
        errors[floatField.key] = '浮充充电电压必须低于恒压充电电压'
      }
    }
  }
  return errors
}

export function buildActionParams(
  action: EffectiveAction,
  fields: SettingFieldVM[],
  draft: Record<string, string | number | boolean | undefined>,
): Record<string, unknown> {
  const properties = action.definition.input_schema?.properties ?? {}
  const required = action.definition.input_schema?.required ?? []
  const params: Record<string, unknown> = {}
  for (const [param, parameter] of Object.entries(properties)) {
    const field = fields.find((item) => item.param === param)
    if (!field) continue
    const raw = draft[field.key] === undefined ? field.current : draft[field.key]
    if (raw === undefined || raw === null || raw === '') {
      if (required.includes(param)) throw new Error(`缺少参数 ${field.label}`)
      continue
    }
    if (parameter.type === 'boolean') params[param] = Boolean(raw)
    else if (parameter.type === 'integer' || parameter.type === 'number') {
      const physical = Number(raw)
      if (!Number.isFinite(physical)) throw new Error(`参数 ${field.label} 不是数值`)
      const converted = (physical - field.offset) / field.scale
      params[param] = parameter.type === 'integer' ? Math.round(converted) : converted
    } else params[param] = String(raw)
  }
  return params
}

export function formatSettingValue(field: SettingFieldVM, value: string | number | boolean | undefined): string {
  if (value === undefined) return '—'
  if (field.type === 'boolean') return value ? '开启' : '关闭'
  const option = field.options.find((item) => item.value === String(value))
  if (option) return option.label
  const display = typeof value === 'number' ? value.toFixed(field.precision) : value
  return `${display}${field.unit ? ' ' + field.unit : ''}`
}
