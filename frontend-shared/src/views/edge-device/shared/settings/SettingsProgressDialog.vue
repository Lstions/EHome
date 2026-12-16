<template>
  <Teleport to="body">
    <div v-if="visible" class="dp-modal-mask" role="presentation">
      <div class="dp-modal progress-modal" role="dialog" aria-modal="true" aria-labelledby="dp-progress-title">
        <div class="dp-modal-head">
          <div>
            <h3 id="dp-progress-title">{{ title }}</h3>
            <p v-if="subtitle">{{ subtitle }}</p>
          </div>
        </div>
        <div class="dp-modal-body">
          <div class="dp-progress-list">
            <div v-for="step in steps" :key="step.actionId" class="dp-progress-item">
              <span v-if="step.status === 'running'" class="dp-spinner" aria-hidden="true"></span>
              <span v-else-if="step.status === 'success'" class="dp-check" aria-hidden="true">✓</span>
              <span v-else-if="step.status === 'failed'" class="dp-check bad" aria-hidden="true">×</span>
              <span v-else class="dp-step-pending" aria-hidden="true">{{ step.status === 'skipped' ? '–' : '·' }}</span>
              <span class="dp-progress-name">
                <span class="step-name">{{ step.name }}</span>
                <span v-if="step.detail" class="step-detail">{{ step.detail }}</span>
              </span>
              <span class="dp-progress-state" :class="{ ok: step.status === 'success', bad: step.status === 'failed' }">{{ step.message }}</span>
            </div>
          </div>
          <div v-if="showWarning" class="dp-warn-box">{{ warning }}</div>
        </div>
        <div class="dp-modal-foot">
          <button v-if="finished" type="button" class="dp-btn primary" @click="emit('close')">{{ doneText || '完成' }}</button>
        </div>
      </div>
    </div>
  </Teleport>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import type { ApplyStep } from './useDeviceSettings'

const props = withDefaults(defineProps<{
  visible: boolean
  title: string
  subtitle?: string
  steps: ApplyStep[]
  warning?: string
  finished?: boolean
  allOk?: boolean
  doneText?: string
}>(), {
  subtitle: '',
  warning: '',
  finished: false,
  allOk: false,
  doneText: '完成',
})

const emit = defineEmits<{ (e: 'close'): void }>()

const showWarning = computed(() => !!props.warning && !(props.finished && props.allOk))
</script>

<style scoped>
.progress-modal { width: min(580px, 100%); }
.dp-progress-list { display: flex; flex-direction: column; }
.progress-item { align-items: flex-start; }
.step-name { display: block; }
.step-detail { display: block; margin-top: 2px; font-size: 11px; color: var(--el-text-color-secondary); line-height: 16px; }
.dp-step-pending {
  width: 16px; height: 16px; border-radius: 50%; background: var(--el-fill-color-light);
  color: var(--el-text-color-placeholder); display: inline-flex; align-items: center; justify-content: center;
  font-size: 12px; flex: none;
}
</style>
