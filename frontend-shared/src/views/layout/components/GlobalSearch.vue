<template>
  <button type="button" class="global-search" aria-label="快速跳转" @click="emit('open')">
    <el-icon class="search-icon"><Search /></el-icon>
    <span class="global-search-placeholder">快速跳转 / 搜索设备、节点…</span>
    <kbd class="search-kbd">{{ isMac ? '⌘K' : 'Ctrl K' }}</kbd>
  </button>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import { Search } from '@element-plus/icons-vue'

const emit = defineEmits<{ (e: 'open'): void }>()

// 平台检测：Mac 显示 ⌘K，其它平台显示 Ctrl K
const isMac = computed(() => /Mac/i.test(navigator.platform || navigator.userAgent))
</script>

<style scoped>
/* 顶栏搜索触发器：原生 button 自带键盘可达，样式做完整 UA 复位与变量配色 */
.global-search {
  display: flex;
  align-items: center;
  gap: 8px;
  width: 100%;
  height: 36px;
  padding: 0 12px;
  border: 1px solid transparent;
  border-radius: 20px;
  background: var(--el-fill-color-light);
  color: var(--el-text-color-regular);
  font: inherit;
  font-size: 13px;
  cursor: pointer;
  transition: border-color 0.2s, background 0.2s, box-shadow 0.2s;
}

.global-search:hover {
  border-color: var(--el-color-primary);
  background: var(--bg-color-overlay, var(--el-bg-color-overlay));
}

.global-search:focus-visible {
  outline: none;
  border-color: var(--el-color-primary);
  box-shadow: 0 0 0 3px color-mix(in srgb, var(--el-color-primary) 15%, transparent);
}

.search-icon {
  flex-shrink: 0;
  color: var(--el-text-color-secondary);
}

.global-search-placeholder {
  flex: 1 1 auto;
  min-width: 0;
  overflow: hidden;
  text-align: left;
  white-space: nowrap;
  text-overflow: ellipsis;
  color: var(--el-text-color-secondary);
}

.search-kbd {
  flex-shrink: 0;
  display: inline-block;
  padding: 2px 6px;
  font-size: 11px;
  font-family: inherit;
  line-height: 1.2;
  background: var(--bg-color-overlay, var(--el-bg-color-overlay));
  border: 1px solid var(--border-color, var(--el-border-color));
  border-radius: 4px;
  color: var(--el-text-color-secondary);
}
</style>
