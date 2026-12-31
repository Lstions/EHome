<template>
  <el-dialog
    v-model="dialogVisible"
    width="min(640px, calc(100vw - 32px))"
    :show-close="false"
    class="command-palette-dialog"
    aria-label="快速跳转"
    @close="handleDialogClose"
    @closed="handleDialogClosed"
  >
    <div class="command-palette" @keydown="handleKeydown">
      <div class="palette-input">
        <el-input
          ref="inputRef"
          :model-value="query"
          placeholder="搜索页面、动作、节点、设备…"
          aria-label="搜索关键词"
          size="large"
          clearable
          @update:model-value="setQuery"
        />
      </div>

      <div class="palette-results" role="listbox" aria-label="搜索候选">
        <section v-for="group in visibleGroups" :key="group.key" class="palette-group" :data-group="group.key">
          <div class="palette-group-label">{{ group.label }}</div>
          <div
            v-for="entry in group.entries"
            :key="entry.item.id"
            class="palette-item"
            :class="{ 'is-active': entry.index === activeIndex }"
            :aria-selected="entry.index === activeIndex"
            :data-item-id="entry.item.id"
            role="option"
          >
            <button
              type="button"
              class="item-main"
              @mouseenter="activeIndex = entry.index"
              @click="runItem(entry.item, false)"
            >
              <span class="item-title">{{ entry.item.title }}</span>
              <span v-if="entry.item.subtitle" class="item-subtitle">{{ entry.item.subtitle }}</span>
            </button>
            <span v-if="entry.item.badge" class="item-badge">{{ entry.item.badge }}</span>
            <!-- 次级动作与主按钮是兄弟节点，不能嵌套 button；@click.stop 避免触发主跳转 -->
            <button
              v-if="entry.item.secondaryTo"
              type="button"
              class="item-secondary"
              @click.stop="runItem(entry.item, true)"
            >
              {{ secondaryLabelOf(entry.item) }}
            </button>
          </div>
          <div v-if="loading && isRemoteGroup(group.key)" class="group-loading">搜索中…</div>
        </section>
        <div v-if="flatItems.length === 0 && !loading" class="palette-empty">未找到匹配项，可换关键词试试</div>
      </div>

      <div class="palette-footer">
        <span class="hint"><kbd>↑</kbd><kbd>↓</kbd> 选择</span>
        <span class="hint"><kbd>Enter</kbd> 打开</span>
        <span class="hint"><kbd>Alt+Enter</kbd> 详情</span>
        <span class="hint"><kbd>Esc</kbd> 关闭</span>
      </div>
    </div>
  </el-dialog>
</template>

<script setup lang="ts">
import { computed, onUnmounted, ref, watch } from 'vue'
import { useRouter } from 'vue-router'
import type { SearchItem, SearchProvider } from '@/search'
import { createDefaultSearchProviders } from '@/search'
import { useCommandPalette } from '@/composables/useCommandPalette'

const props = defineProps<{
  modelValue: boolean
  /** 允许测试或调用方注入自定义 providers；缺省走默认四源 */
  providers?: SearchProvider[]
}>()

const emit = defineEmits<{
  (e: 'update:modelValue', value: boolean): void
}>()

const router = useRouter()
const inputRef = ref<{ focus?: () => void; $el?: HTMLElement } | null>(null)

const {
  query,
  loading,
  activeIndex,
  groups,
  flatItems,
  isRemoteGroup,
  openPalette,
  closePalette,
  restoreFocus,
  setQuery,
  moveActive,
  executeItem,
} = useCommandPalette({
  providers: props.providers ?? createDefaultSearchProviders(),
  navigate: to => router.push(to),
})

const dialogVisible = computed({
  get: () => props.modelValue,
  set: (v: boolean) => emit('update:modelValue', v),
})

const secondaryLabelOf = (item: SearchItem) => item.secondaryLabel || '详情'

// visibleGroups 给每项算好它在 flatItems 中的全局下标，键盘高亮与 DOM 顺序严格一致；
// 空分组只在「远程分组搜索中」保留标题以展示轻量 loading 文案。
const visibleGroups = computed(() => {
  let offset = 0
  return groups.value
    .map(g => {
      const start = offset
      offset += g.items.length
      return {
        key: g.key,
        label: g.label,
        entries: g.items.map((item, i) => ({ item, index: start + i })),
      }
    })
    .filter(g => g.entries.length > 0 || (loading.value && isRemoteGroup(g.key)))
})

const focusInput = () => {
  const inst = inputRef.value
  if (!inst) return
  if (typeof inst.focus === 'function') inst.focus()
  else if (inst.$el instanceof HTMLInputElement) inst.$el.focus()
  else inst.$el?.querySelector('input')?.focus()
}

// ElDialog 内部 FocusTrap 会在多层 nextTick 后把焦点抢回容器 div，nextTick 聚焦会输给它；
// 放到下一个绘制帧（rAF）执行可稳定落在输入框上，且在测试 stub 环境同样生效。
let focusRaf: number | null = null
const cancelPendingFocus = () => {
  if (focusRaf !== null) {
    cancelAnimationFrame(focusRaf)
    focusRaf = null
  }
}

watch(
  () => props.modelValue,
  (v, prev) => {
    cancelPendingFocus()
    if (v) {
      openPalette()
      focusRaf = requestAnimationFrame(() => {
        focusRaf = null
        if (props.modelValue) focusInput()
      })
    } else if (prev) {
      closePalette()
    }
  },
  { immediate: true },
)

onUnmounted(cancelPendingFocus)

const closeAndNotify = () => {
  closePalette()
  // 避免多条关闭路径重复 emit update:modelValue(false) 触发外部副作用
  if (props.modelValue) emit('update:modelValue', false)
}

const runItem = (item: SearchItem, useSecondary: boolean) => {
  // 先通知父组件关闭弹窗，再执行跳转，保证 FocusTrap 释放后由 @closed 归还焦点
  if (props.modelValue) emit('update:modelValue', false)
  void executeItem(item, useSecondary)
}

const handleDialogClose = () => {
  closeAndNotify()
}

const handleDialogClosed = () => {
  restoreFocus()
}

const handleKeydown = (e: KeyboardEvent) => {
  if (e.key === 'ArrowDown') {
    e.preventDefault()
    moveActive(1)
  } else if (e.key === 'ArrowUp') {
    e.preventDefault()
    moveActive(-1)
  } else if (e.key === 'Enter') {
    // 组词确认回车（含 keyCode 229）不拦截、不跳转，保证中文候选正常上屏
    if (e.isComposing || e.keyCode === 229) return
    // 焦点在行内原生按钮上时交给按钮原生 click，避免 preventDefault 后错跳当前高亮项
    const target = e.target as HTMLElement | null
    if (target?.closest('button.item-main, button.item-secondary')) return
    e.preventDefault()
    const current = flatItems.value[activeIndex.value]
    if (current) void runItem(current, Boolean(e.altKey && current.secondaryTo))
  } else if (e.key === 'Escape') {
    e.preventDefault()
    // 拦截冒泡，关闭只走这一处 emit；el-dialog 外部路径关闭同样收敛到 closeAndNotify
    e.stopPropagation()
    closeAndNotify()
  }
}
</script>

<style scoped>
.command-palette {
  display: flex;
  flex-direction: column;
  gap: 10px;
}

/* 只约束内部候选区高度并内部滚动，不覆盖全局 .el-dialog 的 margin / max-height 契约 */
.palette-results {
  max-height: 50vh;
  overflow-y: auto;
  padding: 4px 0;
}

.palette-group + .palette-group {
  margin-top: 8px;
}

.palette-group-label {
  padding: 4px 10px;
  font-size: 12px;
  color: var(--el-text-color-secondary);
}

.palette-item {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 2px 6px;
  border-radius: 8px;
}

.palette-item.is-active {
  background: var(--el-color-primary-light-9);
}

.item-main {
  flex: 1 1 auto;
  min-width: 0;
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 2px;
  padding: 8px 10px;
  border: 0;
  border-radius: 6px;
  background: transparent;
  color: var(--el-text-color-primary);
  font: inherit;
  text-align: left;
  cursor: pointer;
}

.item-main:focus-visible,
.item-secondary:focus-visible {
  outline: 2px solid var(--el-color-primary);
  outline-offset: 1px;
}

.item-title {
  font-size: 14px;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  max-width: 100%;
}

.item-subtitle {
  font-size: 12px;
  color: var(--el-text-color-secondary);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  max-width: 100%;
}

.item-badge {
  flex-shrink: 0;
  padding: 1px 6px;
  font-size: 11px;
  border-radius: 4px;
  background: var(--el-fill-color-light);
  color: var(--el-text-color-secondary);
}

.item-secondary {
  flex-shrink: 0;
  margin-right: 4px;
  padding: 4px 10px;
  border: 1px solid var(--border-color, var(--el-border-color));
  border-radius: 6px;
  background: var(--el-bg-color-overlay);
  color: var(--el-text-color-regular);
  font: inherit;
  font-size: 12px;
  cursor: pointer;
}

.item-secondary:hover {
  border-color: var(--el-color-primary);
  color: var(--el-color-primary);
}

.group-loading,
.palette-empty {
  padding: 8px 10px;
  font-size: 12px;
  color: var(--el-text-color-secondary);
}

.palette-footer {
  display: flex;
  flex-wrap: wrap;
  gap: 14px;
  padding-top: 8px;
  border-top: 1px solid var(--border-color, var(--el-border-color-lighter));
  font-size: 12px;
  color: var(--el-text-color-secondary);
}

.palette-footer .hint {
  display: inline-flex;
  align-items: center;
  gap: 4px;
}

.palette-footer kbd {
  padding: 1px 5px;
  font-family: inherit;
  font-size: 11px;
  border: 1px solid var(--border-color, var(--el-border-color));
  border-radius: 4px;
  background: var(--el-fill-color-light);
}
</style>
