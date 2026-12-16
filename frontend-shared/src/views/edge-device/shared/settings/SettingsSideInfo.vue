<template>
  <aside class="settings-side">
    <div class="dp-card dp-side-card">
      <h4 class="dp-side-title">读取信息</h4>
      <div class="dp-kv"><span class="k">回读来源</span><span class="v">{{ sourceFullLabel || '—' }}</span></div>
      <div class="dp-kv"><span class="k">最近读取</span><span class="v">{{ snapshotAt || '—' }}</span></div>
      <div class="dp-kv"><span class="k">运行模式</span><span class="v">{{ modeLabel || '—' }}</span></div>
      <div class="dp-kv"><span class="k">电池系统</span><span class="v">{{ batterySystemFull || '—' }}</span></div>
      <div class="dp-kv"><span class="k">修改方式</span><span class="v">{{ writeModeLabel }}</span></div>
    </div>
    <div class="dp-card dp-side-card">
      <h4 class="dp-side-title">操作记录 <span class="side-meta">最近 5 条</span></h4>
      <div v-if="history.length" class="dp-history">
        <div v-for="item in history" :key="item.id" class="dp-hist-item">
          <span class="dp-hist-time">{{ item.time }}</span>
          <div class="dp-hist-body">
            <div class="dp-hist-name">{{ item.name }}</div>
            <div class="dp-hist-res" :class="{ bad: !item.ok }">{{ item.result }}</div>
          </div>
        </div>
      </div>
      <div v-else class="side-empty">暂无操作记录</div>
    </div>
  </aside>
</template>

<script setup lang="ts">
interface SideHistoryItem {
  id: string
  time: string
  name: string
  result: string
  ok: boolean
}

defineProps<{
  sourceFullLabel: string
  snapshotAt: string
  modeLabel?: string
  batterySystemFull?: string
  writeModeLabel: string
  history: SideHistoryItem[]
}>()
</script>

<style scoped>
.settings-side { display: flex; flex-direction: column; gap: 14px; position: sticky; top: 12px; min-width: 0; }
.side-meta { font-size: 12px; color: var(--dp-text-3); font-weight: 400; }
.side-empty { font-size: 12px; color: var(--dp-text-3); padding: 4px 0; }
@media (max-width: 900px) {
  .settings-side { position: static; order: 2; }
}
</style>
