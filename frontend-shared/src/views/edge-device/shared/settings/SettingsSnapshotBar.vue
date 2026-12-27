<template>
  <div class="dp-card dp-snapshot">
    <div class="snap-left">
      <span class="snap-dot" :class="{ ready: !!snapshotAt, error: phase === 'error' }" aria-hidden="true"></span>
      <template v-if="phase === 'reading'">
        <span class="snap-title">正在读取设备当前设置…</span>
        <span class="snap-meta">正在向设备发起读取请求</span>
      </template>
      <template v-else-if="snapshotAt">
        <span class="snap-title">设置已从设备读取</span>
        <span class="snap-meta">来源 {{ sourceLabel }} · 读取于 {{ snapshotAt }}</span>
        <span v-if="modeLabel" class="dp-tag info">当前运行模式：{{ modeLabel }}</span>
        <span v-if="factoryModeExited" class="dp-tag info">工厂模式已自动退出</span>
      </template>
      <template v-else>
        <span class="snap-title">{{ missingReadback ? '写入结果缺少设备回读' : '尚未读取设备设置' }}</span>
        <span v-if="errorText" class="snap-meta">{{ missingReadback ? '请查看下方原因后重新读取设备设置' : '读取失败，请查看下方原因后重试' }}</span>
      </template>
    </div>
    <div class="snap-right">
      <span class="snap-meta">{{ dirtyText }}</span>
      <button type="button" class="dp-btn sm" :disabled="reloadDisabled" @click="$emit('reload')">
        {{ phase === 'reading' ? '读取中…' : '重新读取' }}
      </button>
    </div>
    <div v-if="errorText" class="snap-error" role="alert">{{ errorText }}</div>
  </div>
</template>

<script setup lang="ts">
import { computed } from 'vue'

const props = defineProps<{
  phase: 'idle' | 'reading' | 'ready' | 'applying' | 'error'
  snapshotAt: string
  errorText: string
  sourceLabel: string
  modeLabel?: string
  factoryModeExited?: boolean
  missingReadback?: boolean
  changeCount: number
  reloadDisabled?: boolean
}>()

defineEmits<{ (e: 'reload'): void }>()

const dirtyText = computed(() => props.changeCount > 0 ? `已修改 ${props.changeCount} 项` : '尚未修改')
</script>

<style scoped>
.dp-snapshot {
  display: flex;
  align-items: center;
  gap: 14px;
  flex-wrap: wrap;
  padding: 12px 16px;
  margin-bottom: 14px;
}
.snap-left { display: flex; align-items: center; gap: 10px; min-width: 0; flex-wrap: wrap; }
.snap-dot { width: 8px; height: 8px; border-radius: 50%; background: var(--el-text-color-placeholder); flex: none; }
.snap-dot.ready { background: var(--el-color-success); }
.snap-dot.error { background: var(--el-color-danger); }
.snap-title { font-weight: 600; font-size: 13px; color: var(--dp-text); }
.snap-meta { font-size: 12px; color: var(--dp-text-3); }
.snap-right { margin-left: auto; display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
.snap-error {
  flex-basis: 100%;
  margin-top: 2px;
  padding: 8px 11px;
  border-radius: 7px;
  background: var(--el-color-danger-light-9);
  color: var(--el-color-danger);
  font-size: 12px;
  line-height: 18px;
}
@media (max-width: 900px) {
  .dp-snapshot { padding: 11px 12px; align-items: flex-start; gap: 8px; }
  .snap-right { margin-left: 0; width: 100%; }
}
</style>
