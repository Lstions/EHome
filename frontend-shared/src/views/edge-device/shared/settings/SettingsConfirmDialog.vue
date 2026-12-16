<template>
  <Teleport to="body">
    <div v-if="visible" class="dp-modal-mask" role="presentation" @click.self="emit('cancel')">
      <div class="dp-modal confirm-modal" role="dialog" aria-modal="true" aria-labelledby="dp-confirm-title">
        <div class="dp-modal-head">
          <div>
            <h3 id="dp-confirm-title">{{ title }}</h3>
            <p v-if="subtitle">{{ subtitle }}</p>
          </div>
          <button type="button" class="dp-btn sm text" @click="emit('cancel')">关闭</button>
        </div>
        <div class="dp-modal-body">
          <div v-if="items.length" class="dp-change-list">
            <div v-for="(item, index) in items" :key="index" class="dp-change-item">
              <span class="dp-change-name">{{ item.name }}</span>
              <div class="dp-change-values">
                <template v-if="item.from !== undefined || item.to !== undefined">
                  <span v-if="item.from !== undefined" class="dp-old">{{ item.from }}</span>
                  <span v-if="item.from !== undefined && item.to !== undefined" class="dp-arrow">→</span>
                  <span v-if="item.to !== undefined" class="dp-new">{{ item.to }}</span>
                </template>
                <span v-if="item.tag" class="dp-tag" :class="item.tagTone || 'risk'">{{ item.tag }}</span>
              </div>
            </div>
          </div>
          <div v-if="warning" class="dp-warn-box">{{ warning }}</div>
        </div>
        <div class="dp-modal-foot">
          <button type="button" class="dp-btn" @click="emit('cancel')">{{ cancelText || '取消' }}</button>
          <button type="button" class="dp-btn primary" @click="emit('confirm')">{{ confirmText || '确认应用' }}</button>
        </div>
      </div>
    </div>
  </Teleport>
</template>

<script setup lang="ts">
withDefaults(defineProps<{
  visible: boolean
  title: string
  subtitle?: string
  items?: Array<{ name: string; from?: string; to?: string; tag?: string; tagTone?: 'risk' | 'danger' }>
  warning?: string
  confirmText?: string
  cancelText?: string
}>(), {
  subtitle: '',
  items: () => [],
  warning: '',
  confirmText: '确认应用',
  cancelText: '取消',
})

const emit = defineEmits<{
  (e: 'confirm'): void
  (e: 'cancel'): void
}>()
</script>

<style scoped>
.confirm-modal { width: min(580px, 100%); }
</style>
