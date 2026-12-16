<template>
  <div class="group-tabs dp-card" role="tablist" aria-label="设置分组">
    <button
      v-for="group in groups"
      :key="group.id"
      type="button"
      class="group-tab"
      :class="{ active: group.id === modelValue }"
      role="tab"
      :aria-selected="group.id === modelValue"
      @click="$emit('update:modelValue', group.id)"
    >
      <svg v-if="iconPaths[group.id]" class="group-ico" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">
        <path v-for="(d, i) in iconPaths[group.id]" :key="i" :d="d" />
      </svg>
      <span>{{ group.label }}</span>
      <span class="group-count">{{ group.fields.length + group.actions.length }}</span>
    </button>
  </div>
</template>

<script setup lang="ts">
import type { SettingGroupVM } from './settingsModel'

defineProps<{
  groups: SettingGroupVM[]
  modelValue: string
}>()

defineEmits<{ (e: 'update:modelValue', value: string): void }>()

/**
 * 分组图标（只给逆变器的四个分组；BMS 分组按设计稿不显示图标）。
 * 图形来自设计稿 index.html 的内联 SVG。
 */
const iconPaths: Record<string, string[]> = {
  output: ['M13 2 4 14h6l-1 8 9-12h-6l1-8Z'],
  battery: ['M2 7h17v10H2z', 'M22 10v4', 'M6 12h6'],
  switch: ['M9 5h6a7 7 0 0 1 0 14H9a7 7 0 0 1 0-14Z', 'M8 9.5a2.5 2.5 0 1 0 0 5 2.5 2.5 0 1 0 0-5Z'],
  maintenance: ['M14.7 6.3a4 4 0 0 0-5.4 5.4L3 18l3 3 6.3-6.3a4 4 0 0 0 5.4-5.4l-2.5 2.5-2.4-.6-.6-2.4 2.5-2.5Z'],
}
</script>

<style scoped>
.group-tabs {
  display: flex;
  gap: 2px;
  padding: 0 8px;
  margin-bottom: 12px;
  overflow-x: auto;
  scrollbar-width: none;
}
.group-tabs::-webkit-scrollbar { display: none; }
.group-tab {
  height: 46px;
  padding: 0 12px;
  border: 0;
  background: transparent;
  color: var(--el-text-color-regular);
  display: inline-flex;
  align-items: center;
  gap: 7px;
  font-size: 13px;
  font-weight: 500;
  white-space: nowrap;
  position: relative;
  cursor: pointer;
}
.group-tab:hover { color: var(--el-color-primary); }
.group-tab.active { color: var(--el-color-primary); }
.group-tab::after {
  content: "";
  position: absolute;
  left: 8px;
  right: 8px;
  bottom: -1px;
  height: 2px;
  border-radius: 2px;
  background: var(--el-color-primary);
  opacity: 0;
  transform: scaleX(.55);
  transition: opacity .18s, transform .22s;
}
.group-tab.active::after { opacity: 1; transform: scaleX(1); }
.group-ico { width: 16px; height: 16px; flex: none; }
.group-count {
  height: 18px;
  min-width: 18px;
  padding: 0 5px;
  border-radius: 9px;
  background: var(--el-fill-color-light);
  color: var(--dp-text-3);
  font-size: 11px;
  display: inline-flex;
  align-items: center;
  justify-content: center;
}
.group-tab.active .group-count { background: var(--el-color-primary-light-9); color: var(--el-color-primary); }
</style>
