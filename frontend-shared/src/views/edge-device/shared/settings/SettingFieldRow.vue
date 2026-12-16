<template>
  <div class="dp-field-row" :class="{ disabled: !!field.disabledReason || locked, compact }">
    <div class="dp-field-info">
      <div class="dp-field-label">
        <span>{{ field.label }}</span>
        <span v-if="changed && !locked" class="dp-tag changed">未应用</span>
        <span v-if="showReadback" class="dp-tag info">可回读</span>
      </div>
      <template v-if="!compact">
        <div v-if="primaryDescription" class="dp-field-desc">{{ primaryDescription }}</div>
        <div v-if="secondaryHint" class="dp-field-hint">{{ secondaryHint }}</div>
      </template>
      <div v-if="specificDisabledReason" class="dp-field-hint warn">{{ specificDisabledReason }}，当前不可修改。</div>
      <div v-else-if="locked" class="dp-field-hint warn">正在处理中，暂不可修改。</div>
      <div v-if="changed && !compact && !locked" class="dp-changed-line">
        已修改：{{ formatSettingValue(field, field.draft) }}（原 {{ formatSettingValue(field, field.current) }}）
      </div>
      <div v-if="error" class="dp-field-error">{{ error }}</div>
    </div>
    <div class="dp-field-control">
      <SettingFieldControl
        :field="field"
        :disabled="!!field.disabledReason || locked"
        :compact="compact"
        @update="onUpdate"
      />
    </div>
  </div>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import { READ_REQUIRED_REASON, formatSettingValue, valuesEqual, type SettingFieldVM } from './settingsModel'
import SettingFieldControl from './SettingFieldControl.vue'

const props = defineProps<{
  field: SettingFieldVM
  error?: string
  locked?: boolean
  compact?: boolean
}>()

const emit = defineEmits<{
  (e: 'update', value: string | number | boolean | undefined): void
}>()

const changed = computed(() => !props.field.disabledReason && !valuesEqual(props.field.current, props.field.draft))
const showReadback = computed(() => props.field.action.definition.setting?.group === 'switch')
/** 通用「尚未读取」原因由页级读取条/提示条说明；字段行只展示字段自身特有的阻塞原因。 */
const specificDisabledReason = computed(() => {
  const reason = props.field.disabledReason
  return reason && reason !== READ_REQUIRED_REASON ? reason : ''
})
/**
 * 字段说明去重：部分写入动作把「整组说明」放在 field.description，把本字段的
 * 具体说明放在 hint（如电池电压三值）。两者都展示会重复一大段组说明，故：
 *   · 当 description 只是动作/组说明、而 hint 是本字段具体说明时，优先展示 hint；
 *   · 其余情况展示 description，hint 仅在确实不同且未被选为主说明时再补充。
 */
const primaryDescription = computed(() => {
  const { description, hint } = props.field
  const actionDescription = props.field.action.definition.description
  const descriptionIsGeneric = !!hint && hint !== description && (!description || description === actionDescription)
  return descriptionIsGeneric ? hint : description
})
const secondaryHint = computed(() => {
  const { description, hint } = props.field
  if (!hint || hint === description) return ''
  if (hint === primaryDescription.value) return ''
  if (hint === props.field.action.definition.description) return ''
  return hint
})

function onUpdate(value: string | number | boolean | undefined) {
  emit('update', value)
}
</script>
