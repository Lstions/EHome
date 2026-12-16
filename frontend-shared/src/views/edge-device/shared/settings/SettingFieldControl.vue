<template>
  <div class="control-inner" :class="{ compact }">
    <template v-if="isEnum">
      <div v-if="hasOptionDesc" class="dp-opt-cards" role="group" :aria-label="field.label">
        <button
          v-for="option in field.options"
          :key="option.value"
          type="button"
          class="dp-opt-card"
          :class="{ active: String(field.draft ?? '') === option.value }"
          :disabled="disabled"
          :title="option.description || option.label"
          @click="emitValue(option.value)"
        >
          <b>{{ option.label }}</b>
          <span v-if="option.description">{{ option.description }}</span>
        </button>
      </div>
      <div v-else class="dp-seg" role="group" :aria-label="field.label">
        <button
          v-for="option in field.options"
          :key="option.value"
          type="button"
          class="dp-seg-btn"
          :class="{ active: String(field.draft ?? '') === option.value }"
          :disabled="disabled"
          @click="emitValue(option.value)"
        >{{ option.label }}</button>
      </div>
    </template>

    <template v-else-if="field.type === 'boolean'">
      <div class="dp-switch-wrap">
        <label class="dp-switch">
          <input
            type="checkbox"
            :checked="Boolean(field.draft)"
            :disabled="disabled"
            :aria-label="field.label"
            @change="onToggle"
          />
          <span class="dp-switch-track"></span>
        </label>
        <span class="dp-switch-state">{{ field.draft ? '开启' : '关闭' }}</span>
      </div>
    </template>

    <template v-else-if="isNumeric">
      <div class="num-wrap" :class="{ compact }">
        <div v-if="compact" class="dp-compact-num">
          <input
            class="dp-input compact"
            type="number"
            :value="inputValue"
            :step="stepValue"
            :disabled="disabled"
            :aria-label="field.label"
            @input="onNumberInput"
          />
          <span class="dp-unit">{{ field.unit }}</span>
        </div>
        <template v-else>
          <div class="dp-num-field">
            <button type="button" class="dp-num-btn" :disabled="disabled" :aria-label="`减少${field.label}`" @click="step(-1)">−</button>
            <input
              type="number"
              :value="inputValue"
              :min="field.minimum"
              :max="field.maximum"
              :step="stepValue"
              :disabled="disabled"
              :aria-label="field.label"
              @input="onNumberInput"
            />
            <span v-if="field.unit" class="dp-unit">{{ field.unit }}</span>
            <button type="button" class="dp-num-btn" :disabled="disabled" :aria-label="`增加${field.label}`" @click="step(1)">+</button>
          </div>
          <div v-if="rangeText" class="dp-range-hint">{{ rangeText }}</div>
        </template>
      </div>
    </template>

    <template v-else>
      <input
        class="dp-input"
        :class="{ compact }"
        type="text"
        :value="field.draft === undefined ? '' : String(field.draft)"
        :disabled="disabled"
        :aria-label="field.label"
        @input="onTextInput"
      />
    </template>
  </div>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import type { SettingFieldVM } from './settingsModel'

const props = defineProps<{
  field: SettingFieldVM
  disabled?: boolean
  compact?: boolean
}>()

const emit = defineEmits<{
  (e: 'update', value: string | number | boolean | undefined): void
}>()

const isNumeric = computed(() => props.field.type === 'integer' || props.field.type === 'number')
const isEnum = computed(() => props.field.enumValues.length > 0 && props.field.options.length > 0)
const hasOptionDesc = computed(() => props.field.options.some((option) => !!option.description))
const stepValue = computed(() => {
  const precision = Math.max(0, props.field.precision || 0)
  return Number((10 ** -precision).toFixed(precision))
})
const inputValue = computed(() => {
  const value = props.field.draft
  if (value === undefined || value === null) return ''
  return String(value)
})
const rangeText = computed(() => {
  if (props.field.minimum === undefined && props.field.maximum === undefined) return ''
  const p = Math.max(0, props.field.precision || 0)
  const min = props.field.minimum === undefined ? '' : Number(props.field.minimum.toFixed(p))
  const max = props.field.maximum === undefined ? '' : Number(props.field.maximum.toFixed(p))
  return `范围 ${min} – ${max} ${props.field.unit || ''}`.trim()
})

function emitValue(value: string | number | boolean | undefined) {
  if (props.disabled) return
  emit('update', value)
}
function onToggle(event: Event) {
  emitValue((event.target as HTMLInputElement).checked)
}
function onNumberInput(event: Event) {
  const raw = (event.target as HTMLInputElement).value
  if (raw === '') {
    emitValue(undefined)
    return
  }
  const parsed = Number(raw)
  emitValue(Number.isFinite(parsed) ? parsed : undefined)
}
function onTextInput(event: Event) {
  emitValue((event.target as HTMLInputElement).value)
}
function step(direction: number) {
  const draft = props.field.draft
  const current = props.field.current
  let base = typeof draft === 'number' && Number.isFinite(draft)
    ? draft
    : typeof current === 'number' && Number.isFinite(current)
      ? current
      : props.field.minimum ?? 0
  let next = base + direction * stepValue.value
  if (props.field.minimum !== undefined) next = Math.max(props.field.minimum, next)
  if (props.field.maximum !== undefined) next = Math.min(props.field.maximum, next)
  next = Number(next.toFixed(Math.max(0, props.field.precision || 0)))
  emitValue(next)
}
</script>

<style scoped>
.control-inner { min-width: 0; max-width: 100%; }
.control-inner.compact { width: 100%; }
.num-wrap { display: flex; flex-direction: column; align-items: flex-end; }
.num-wrap.compact { align-items: flex-end; }
.dp-compact-num { display: flex; align-items: center; gap: 6px; }
.dp-compact-num .dp-input { width: 120px; text-align: right; height: 32px; padding: 0 8px; }
.num-wrap input[type='number']::-webkit-inner-spin-button,
.num-wrap input[type='number']::-webkit-outer-spin-button { -webkit-appearance: none; margin: 0; }
.num-wrap input[type='number'] { -moz-appearance: textfield; appearance: textfield; }
.dp-num-field input { width: 72px; }
@media (max-width: 900px) {
  .num-wrap { align-items: flex-start; }
  .dp-compact-num .dp-input { width: 100px; }
}
</style>
