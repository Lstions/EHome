<template>
  <div class="device-settings">
    <SettingsSnapshotBar
      :phase="phase"
      :snapshot-at="snapshotAt"
      :error-text="readError"
      :source-label="sourceLabel"
      :mode-label="currentMode"
      :factory-mode-exited="factoryModeExited"
      :missing-readback="snapshotMissingReadback"
      :change-count="changes.length"
      :reload-disabled="busy"
      @reload="requestReload"
    />

    <div class="settings-layout" :class="{ 'no-side': !showSideInfo }">
      <div class="settings-main">
        <template v-if="groups.length">
          <SettingsGroupTabs :groups="groups" v-model="activeGroup" />
          <div v-if="!snapshotAt && !readError" class="dp-info-banner group-banner">
            <span>正在读取设备当前设置，读取完成后才能修改。</span>
          </div>
          <div v-else-if="readError && !snapshotAt" class="dp-info-banner warn group-banner">
            <span v-if="snapshotMissingReadback">写入结果缺少设备回读，旧快照已作废，字段暂不可修改；请重新读取设备设置。</span>
            <span v-else>读取设备当前设置失败，字段暂不可修改；请先处理上方原因并重新读取。</span>
          </div>

          <template v-if="currentGroup">
            <template v-if="blockMode">
              <div v-if="groupBanner && activeBlocks.length > 1" class="dp-info-banner group-banner">
                <span>{{ groupBanner }}</span>
              </div>
              <section
                v-for="block in activeBlocks"
                :key="block.action.definition.id"
                class="dp-card dp-block-card"
              >
                <div class="dp-section-head">
                  <div>
                    <h3>{{ block.title }}</h3>
                    <div class="dp-section-desc">{{ block.description }}</div>
                  </div>
                  <span class="dp-section-chip">{{ block.action.definition.id }}</span>
                </div>
                <div v-if="block.banner" class="dp-info-banner"><span>{{ block.banner }}</span></div>
                <div class="dp-param-grid">
                  <SettingFieldRow
                    v-for="field in block.fields"
                    :key="field.key"
                    :field="field"
                    :error="errors[field.key]"
                    :locked="fieldLocked"
                    compact
                    @update="(value) => setField(field.key, value)"
                  />
                </div>
              </section>
            </template>

            <section v-else class="dp-card active-card">
              <div class="dp-section-head">
                <div>
                  <h3>{{ currentGroup.label }}</h3>
                  <div class="dp-section-desc">{{ groupDescription }}</div>
                </div>
                <span v-if="batteryChip && currentGroup.id === 'battery'" class="dp-section-chip">{{ batteryChip }}</span>
              </div>
              <div v-if="groupBanner" class="dp-info-banner"><span>{{ groupBanner }}</span></div>
              <SettingFieldRow
                v-for="field in currentGroup.fields"
                :key="field.key"
                :field="field"
                :error="errors[field.key]"
                :locked="fieldLocked"
                @update="(value) => setField(field.key, value)"
              />
              <div
                v-for="item in maintenanceActions"
                :key="item.action.definition.id"
                class="dp-field-row maintenance-row"
                :class="{ disabled: !!item.disabledReason || fieldLocked }"
              >
                <div class="dp-field-info">
                  <div class="dp-field-label">
                    <span>{{ item.action.definition.name }}</span>
                    <span v-if="item.riskText" class="dp-tag danger">{{ item.riskText }}</span>
                  </div>
                  <div class="dp-field-desc">{{ item.action.definition.description }}</div>
                  <div v-if="item.disabledReason" class="dp-field-hint warn">暂不可用：{{ item.disabledReason }}</div>
                </div>
                <div class="dp-field-control">
                  <button
                    type="button"
                    class="dp-btn"
                    :class="{ danger: item.tone === 'danger' }"
                    :disabled="!!item.disabledReason || fieldLocked"
                    @click="requestMaintenance(item.action)"
                  >
                    <span v-if="runningAction === item.action.definition.id" class="dp-spinner" aria-hidden="true"></span>
                    {{ item.buttonText }}
                  </button>
                </div>
              </div>
            </section>
          </template>
        </template>

        <section v-else class="dp-card dp-empty-card">
          <template v-if="phase === 'reading'">正在读取设备当前设置…</template>
          <template v-else-if="phase === 'error'">未能读取设备设置，请先处理上方错误后重试。</template>
          <template v-else>暂无可配置的设置项</template>
        </section>

        <div v-if="hasSwitchGroup" class="dp-unsupported-note">
          <svg class="dp-lock-ico" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">
            <rect x="4" y="11" width="16" height="10" rx="2"></rect>
            <path d="M8 11V8a4 4 0 0 1 8 0v3"></path>
          </svg>
          <div>
            <b>另有 3 项开关暂不开放：</b>自动返回首页、状态切换提示音、故障信息保存。协议没有提供这三项的当前状态回读，避免在页面上展示无法核对的开关，当前版本不提供操作入口。
          </div>
        </div>
      </div>

      <SettingsSideInfo
        v-if="showSideInfo"
        :source-full-label="sourceFullLabel"
        :snapshot-at="snapshotAt"
        :mode-label="currentMode"
        :battery-system-full="batterySystemFull"
        :write-mode-label="writeModeLabel"
        :history="history"
      />
    </div>

    <SettingsApplyBar
      :visible="changes.length > 0"
      :count="changes.length"
      :summary="applySummary"
      :busy="busy"
      :apply-disabled="!canApply"
      @discard="discardDraft"
      @apply="requestApply"
    />

    <SettingsConfirmDialog
      :visible="confirm.visible"
      :title="confirm.title"
      :subtitle="confirm.subtitle"
      :items="confirm.items"
      :warning="confirm.warning"
      :confirm-text="confirm.confirmText"
      @confirm="handleConfirm"
      @cancel="confirm.visible = false"
    />

    <SettingsProgressDialog
      :visible="progress.visible"
      :title="progressTitle"
      :subtitle="progressSubtitle"
      :steps="progressSteps"
      :warning="progressWarning"
      :finished="progress.finished"
      :all-ok="progress.allOk"
      @close="progress.visible = false"
    />
  </div>
</template>

<script setup lang="ts">
import { computed, reactive, ref, watch } from 'vue'
import type { EffectiveAction } from '@/api/deviceOperation'
import { useDeviceOperationStore } from '@/stores/deviceOperation'
import { feedback } from '@/utils/feedback'
import { applyProgressCopy, useDeviceSettings, type ApplyStep } from './settings/useDeviceSettings'
import SettingsSnapshotBar from './settings/SettingsSnapshotBar.vue'
import SettingsGroupTabs from './settings/SettingsGroupTabs.vue'
import SettingFieldRow from './settings/SettingFieldRow.vue'
import SettingsApplyBar from './settings/SettingsApplyBar.vue'
import SettingsConfirmDialog from './settings/SettingsConfirmDialog.vue'
import SettingsProgressDialog from './settings/SettingsProgressDialog.vue'
import SettingsSideInfo from './settings/SettingsSideInfo.vue'
import {
  SETTING_BLOCK_GROUPS,
  SETTING_GROUP_BANNERS,
  SETTING_GROUP_DESCRIPTIONS,
  formatSettingValue,
  readSourceLabel,
  type SettingFieldVM,
} from './settings/settingsModel'

const props = withDefaults(defineProps<{
  deviceId: number
  showSideInfo?: boolean
  currentMode?: string
  packVoltage?: number | null
}>(), {
  showSideInfo: true,
  currentMode: '',
  packVoltage: null,
})

const {
  phase,
  readError,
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
  load,
  setField,
  discard,
  apply,
  runAction,
} = useDeviceSettings(computed(() => props.deviceId))

const store = useDeviceOperationStore()
const catalog = computed<EffectiveAction[]>(() => store.catalogs.get(props.deviceId) ?? [])

const activeGroup = ref('')
watch(groups, (list) => {
  if (!list.length) {
    activeGroup.value = ''
    return
  }
  if (!list.some((group) => group.id === activeGroup.value)) activeGroup.value = list[0].id
}, { immediate: true })

const currentGroup = computed(() => groups.value.find((group) => group.id === activeGroup.value))
const groupDescription = computed(() => currentGroup.value ? SETTING_GROUP_DESCRIPTIONS[currentGroup.value.id] || '' : '')
const groupBanner = computed(() => currentGroup.value ? SETTING_GROUP_BANNERS[currentGroup.value.id] || '' : '')
const hasSwitchGroup = computed(() => groups.value.some((group) => group.id === 'switch'))
const blockMode = computed(() => SETTING_BLOCK_GROUPS.has(activeGroup.value) && (currentGroup.value?.fields.length ?? 0) > 0)

const activeBlocks = computed(() => {
  const group = currentGroup.value
  if (!group || !blockMode.value) return []
  const byAction = new Map<string, { action: EffectiveAction; fields: SettingFieldVM[] }>()
  for (const field of group.fields) {
    const id = field.action.definition.id
    const entry = byAction.get(id)
    if (entry) entry.fields.push(field)
    else byAction.set(id, { action: field.action, fields: [field] })
  }
  const blocks = [...byAction.values()]
  return blocks.map(({ action, fields }) => ({
    action,
    fields,
    title: blocks.length === 1 ? group.label : action.definition.name,
    description: blocks.length === 1 ? groupDescription.value : action.definition.description || '',
    banner: blocks.length === 1 ? groupBanner.value : '',
  }))
})

const MAINTENANCE_BUTTON_LABELS: Record<string, string> = {
  power_on: '执行',
  reset_system: '复位',
  clear_energy: '清除',
  sync_clock: '同步',
}
/** 维护动作按设计稿固定顺序：开机 / 系统复位 / 清除发电量 / 同步时钟。 */
const MAINTENANCE_ORDER: Record<string, number> = {
  power_on: 0,
  reset_system: 1,
  clear_energy: 2,
  sync_clock: 3,
}
const maintenanceActions = computed(() => (currentGroup.value?.actions ?? [])
  .slice()
  .sort((a, b) => (MAINTENANCE_ORDER[a.action.definition.id] ?? 99) - (MAINTENANCE_ORDER[b.action.definition.id] ?? 99))
  .map((item) => {
  const action = item.action
  const danger = action.definition.semantics === 'reset'
  return {
    action,
    buttonText: MAINTENANCE_BUTTON_LABELS[action.definition.id] || '执行',
    tone: danger ? 'danger' : 'normal',
    riskText: danger ? (action.definition.risk_reason || '高风险') : '',
    disabledReason: item.disabledReason,
  }
}))

const sourceLabel = computed(() => readSourceLabel(readActionId.value))
const sourceFullLabel = computed(() => readActionId.value === 'read_eeprom' ? 'HEEP1（设置查询）' : sourceLabel.value)
const factoryModeExited = computed(() => {
  if (!snapshotAt.value || readError.value) return false
  return readActionIds.value.some((id) => ['read_protection_parameters', 'read_system_parameters', 'read_sn'].includes(id))
})

const batterySystem = computed(() => {
  const voltage = props.packVoltage
  if (typeof voltage !== 'number' || !Number.isFinite(voltage)) return ''
  if (voltage >= 10 && voltage < 16) return '12 V'
  if (voltage >= 20 && voltage < 30) return '24 V'
  if (voltage >= 36 && voltage < 60) return '48 V'
  return ''
})
const batteryChip = computed(() => batterySystem.value ? `电池系统 ${batterySystem.value}` : '')
const batterySystemFull = computed(() => batterySystem.value ? `${batterySystem.value}（自动识别）` : '')
const writeModeLabel = computed(() => groups.value.some((group) => SETTING_BLOCK_GROUPS.has(group.id))
  ? '整块写入 · 写后回读'
  : '逐项写入 · 写后回读')

const busy = computed(() => phase.value === 'reading' || phase.value === 'applying' || !!runningAction.value)
const fieldLocked = computed(() => phase.value === 'reading' || phase.value === 'applying' || !!runningAction.value)

const applySummary = computed(() => {
  const items = changes.value.slice(0, 2).map((field) =>
    `${field.label} ${formatSettingValue(field, field.current)} → ${formatSettingValue(field, field.draft)}`)
  const summary = items.join('；') + (changes.value.length > 2 ? ' 等' : '')
  const errorCount = Object.keys(errors.value).length
  return errorCount ? `有 ${errorCount} 项需要修正：${summary}` : summary
})

function formatSideTime(iso?: string): string {
  if (!iso) return '—'
  const date = new Date(iso)
  if (Number.isNaN(date.getTime())) return '—'
  const pad = (value: number) => String(value).padStart(2, '0')
  const now = new Date()
  const time = `${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`
  const sameDay = date.getFullYear() === now.getFullYear() && date.getMonth() === now.getMonth() && date.getDate() === now.getDate()
  if (sameDay) return time
  const yesterday = new Date(now)
  yesterday.setDate(now.getDate() - 1)
  const isYesterday = date.getFullYear() === yesterday.getFullYear() && date.getMonth() === yesterday.getMonth() && date.getDate() === yesterday.getDate()
  if (isYesterday) return `昨天 ${pad(date.getHours())}:${pad(date.getMinutes())}`
  return `${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}`
}

const history = computed(() => {
  const ops = store.histories.get(props.deviceId) ?? []
  return ops.slice(0, 5).map((op) => {
    const definition = catalog.value.find((item) => item.definition.id === op.action_id)
    const name = definition?.definition.name || op.action_id
    const ok = op.status === 'SUCCEEDED'
    const result = ok ? '成功'
      : op.status === 'FAILED' ? '失败'
        : op.status === 'CANCELLED' ? '已取消'
          : op.status === 'UNKNOWN' ? '结果未知' : '进行中'
    return {
      id: op.command_id,
      time: formatSideTime(op.completed_at || op.updated_at || op.created_at),
      name,
      result,
      ok,
    }
  })
})

type ConfirmMode = 'apply' | 'maintenance' | 'reload'
const confirm = reactive({
  visible: false,
  mode: 'apply' as ConfirmMode,
  title: '',
  subtitle: '',
  items: [] as Array<{ name: string; from?: string; to?: string; tag?: string; tagTone?: 'risk' | 'danger' }>,
  warning: '',
  confirmText: '确认应用',
})
const pendingMaintenance = ref<EffectiveAction | null>(null)

const progress = reactive({
  visible: false,
  mode: 'apply' as 'apply' | 'maintenance',
  finished: false,
  allOk: false,
  maintenanceName: '',
})
const maintenanceStep = ref<ApplyStep | null>(null)
const progressSteps = computed<ApplyStep[]>(() => progress.mode === 'maintenance'
  ? (maintenanceStep.value ? [maintenanceStep.value] : [])
  : applySteps.value)

const applyCopy = computed(() => applyProgressCopy(applySteps.value, progress.finished, progress.allOk))
const maintenanceProcessing = computed(() => progress.mode === 'maintenance'
  && progress.finished
  && progressSteps.value.some((item) => item.status === 'processing'))

const progressTitle = computed(() => {
  if (progress.mode === 'apply') return applyCopy.value.title
  if (!progress.finished) return `正在执行：${progress.maintenanceName}`
  if (maintenanceProcessing.value) return '操作仍在处理中'
  return progress.allOk ? '操作已完成' : '操作未成功'
})
const progressSubtitle = computed(() => {
  if (progress.mode === 'apply') return applyCopy.value.subtitle
  if (!progress.finished) return '等待设备响应'
  if (maintenanceProcessing.value) return '操作已提交，仍在处理中，请稍后查看操作记录'
  return progress.allOk ? '操作结果已写入操作记录' : '失败原因已记录，请核对设备状态'
})
const progressWarning = computed(() => progress.mode === 'apply'
  ? applyCopy.value.warning
  : '')

const RISKY_CONFIRM_ACTIONS = new Set(['set_work_mode', 'set_battery_type', 'set_battery_voltage_profile'])

function needsConfirmTag(field: SettingFieldVM): boolean {
  const id = field.action.definition.id
  if (RISKY_CONFIRM_ACTIONS.has(id)) return true
  if (id === 'set_bms_control') return field.draft === false
  return false
}

function requestApply() {
  if (!canApply.value) {
    if (Object.keys(errors.value).length > 0) feedback.warning('请先修正输入错误')
    return
  }
  confirm.items = changes.value.map((field) => ({
    name: field.label,
    from: formatSettingValue(field, field.current),
    to: formatSettingValue(field, field.draft),
    tag: needsConfirmTag(field) ? '需确认' : undefined,
  }))
  confirm.mode = 'apply'
  confirm.title = '确认应用修改'
  confirm.subtitle = `将修改以下 ${confirm.items.length} 项设置，并通过回读确认设备已生效`
  confirm.warning = '设备会逐项写入设置并回读校验；编排动作失败时后端会自动回滚其已写入字段，已成功的其它动作不会因后续失败而回滚。确认前请核对新旧值。'
  confirm.confirmText = '确认应用'
  pendingMaintenance.value = null
  confirm.visible = true
}

function requestMaintenance(action: EffectiveAction) {
  const danger = action.definition.semantics === 'reset'
  confirm.items = [{
    name: action.definition.name,
    tag: danger ? (action.definition.risk_reason || '高风险') : '需确认',
    tagTone: danger ? 'danger' : 'risk',
  }]
  confirm.mode = 'maintenance'
  confirm.title = `确认${action.definition.name}`
  confirm.subtitle = '该操作会影响设备当前运行状态'
  confirm.warning = action.definition.description || ''
  confirm.confirmText = '确认执行'
  pendingMaintenance.value = action
  confirm.visible = true
}

function requestReload() {
  if (busy.value) return
  // 快照失效时字段被禁用，changes 可能为空但草稿仍在；必须按草稿存在弹确认，不能静默丢弃。
  if (changes.value.length === 0 && !hasDraft.value) {
    discard()
    void load()
    return
  }
  confirm.mode = 'reload'
  confirm.title = '重新读取'
  confirm.subtitle = ''
  confirm.items = []
  confirm.warning = '重新读取会放弃尚未应用的修改，是否继续？'
  confirm.confirmText = '重新读取'
  pendingMaintenance.value = null
  confirm.visible = true
}

async function handleConfirm() {
  const mode = confirm.mode
  confirm.visible = false
  if (mode === 'reload') {
    discard()
    await load()
    return
  }
  if (mode === 'apply') {
    progress.mode = 'apply'
    progress.finished = false
    progress.allOk = false
    progress.visible = true
    const ok = await apply()
    progress.finished = true
    progress.allOk = ok
    return
  }
  if (mode === 'maintenance') {
    const action = pendingMaintenance.value
    pendingMaintenance.value = null
    if (!action) return
    maintenanceStep.value = {
      actionId: action.definition.id,
      name: action.definition.name,
      detail: '',
      status: 'running',
      message: '正在执行…',
    }
    progress.mode = 'maintenance'
    progress.maintenanceName = action.definition.name
    progress.finished = false
    progress.allOk = false
    progress.visible = true
    const ok = await runAction(action.definition.id, false)
    if (maintenanceStep.value) {
      if (lastActionStatus.value === 'processing') {
        maintenanceStep.value.status = 'processing'
        maintenanceStep.value.message = lastActionMessage.value || '仍在处理中，请稍后查看操作记录'
      } else {
        maintenanceStep.value.status = ok ? 'success' : 'failed'
        maintenanceStep.value.message = ok ? '已完成' : (lastActionError.value || '执行失败')
      }
    }
    progress.finished = true
    progress.allOk = ok
    if (ok) feedback.success(`「${action.definition.name}」已执行并通过回读校验`)
  }
}

function discardDraft() {
  discard()
  feedback.info('已放弃未应用的修改')
}
</script>

<style scoped>
.device-settings { font-size: 13px; line-height: 20px; }
.settings-layout {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 292px;
  gap: 16px;
  align-items: start;
  min-width: 0;
}
.settings-layout.no-side { grid-template-columns: minmax(0, 1fr); }
.settings-main { min-width: 0; }
.group-banner { margin: 0 0 12px; }
.dp-unsupported-note { margin-bottom: 6px; }
.dp-empty-card { padding: 28px 18px; text-align: center; color: var(--dp-text-3); font-size: 13px; }
.dp-unsupported-note b { color: var(--dp-text-2); }
.maintenance-row .dp-spinner { margin-right: 2px; }
@media (max-width: 900px) {
  .settings-layout { grid-template-columns: 1fr; }
}
</style>
