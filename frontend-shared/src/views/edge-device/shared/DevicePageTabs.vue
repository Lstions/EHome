<template>
  <div class="dp-tabbar dp-card" role="tablist" :aria-label="ariaLabel">
    <button
      v-for="tab in tabs"
      :key="tab.id"
      type="button"
      class="dp-tab"
      :class="{ active: tab.id === modelValue }"
      role="tab"
      :aria-selected="tab.id === modelValue"
      @click="select(tab.id)"
    >{{ tab.label }}</button>
  </div>
</template>

<script setup lang="ts">
/**
 * 设备详情页二级页签（运行总览 / 参数设置）。
 * 视觉来自设计稿的 tabs card：白底卡片 + 蓝色下划线滑动态。
 */
type TabId = 'overview' | 'settings'

withDefaults(defineProps<{
  modelValue: TabId
  tabs?: Array<{ id: TabId; label: string }>
  ariaLabel?: string
}>(), {
  tabs: () => [
    { id: 'overview', label: '运行总览' },
    { id: 'settings', label: '参数设置' },
  ],
  ariaLabel: '设备页面',
})

const emit = defineEmits<{
  (e: 'update:modelValue', value: TabId): void
}>()

function select(id: TabId) {
  emit('update:modelValue', id)
}
</script>

<style scoped>
.dp-tabbar {
  display: flex;
  gap: 2px;
  padding: 0 8px;
  margin-bottom: 14px;
  overflow-x: auto;
  scrollbar-width: none;
}
.dp-tabbar::-webkit-scrollbar { display: none; }
.dp-tab {
  height: 46px;
  padding: 0 14px;
  border: 0;
  background: transparent;
  color: var(--el-text-color-regular);
  font-size: 13px;
  font-weight: 500;
  position: relative;
  white-space: nowrap;
  cursor: pointer;
}
.dp-tab:hover { color: var(--el-color-primary); }
.dp-tab.active { color: var(--el-color-primary); }
.dp-tab::after {
  content: "";
  position: absolute;
  left: 10px;
  right: 10px;
  bottom: -1px;
  height: 2px;
  border-radius: 2px;
  background: var(--el-color-primary);
  opacity: 0;
  transform: scaleX(.55);
  transition: opacity .18s, transform .22s;
}
.dp-tab.active::after { opacity: 1; transform: scaleX(1); }
</style>
