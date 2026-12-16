<template>
  <Teleport to="body">
    <div v-if="visible" class="dp-apply-bar" role="region" aria-label="应用修改">
      <div class="dp-apply-summary">
        <b>已修改 {{ count }} 项</b>
        <span class="sum-txt">{{ summary }}</span>
      </div>
      <div class="dp-apply-actions">
        <button type="button" class="dp-btn" :disabled="busy" @click="$emit('discard')">放弃修改</button>
        <button type="button" class="dp-btn primary" :disabled="applyDisabled" @click="$emit('apply')">应用修改</button>
      </div>
    </div>
  </Teleport>
</template>

<script setup lang="ts">
defineProps<{
  visible: boolean
  count: number
  summary: string
  busy?: boolean
  applyDisabled?: boolean
}>()

defineEmits<{
  (e: 'discard'): void
  (e: 'apply'): void
}>()
</script>
