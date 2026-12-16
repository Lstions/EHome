<template>
  <!-- 温度探头：内容驱动卡，与 MOS/保护等卡同属流式（auto-fill 列数） -->
  <section class="row temp-row">
    <div class="card temp-card">
      <div class="card-head">
        <div class="card-head-main">
          <span class="card-title">温度探头</span>
          <span class="card-hint">{{ realtimeLoading ? '加载中…' : temps.length + ' 路探头' }} · 阈值 &gt;45℃ 偏高 · &gt;60℃ 过高</span>
        </div>
      </div>
      <div class="temp-list">
        <div v-for="t in temps" :key="t.index" class="temp-item">
          <span class="temp-label">探头{{ t.index }}</span>
          <span class="temp-value" :class="'is-' + t.level">{{ t.value.toFixed(1) }} ℃</span>
          <small class="temp-state" :class="'is-' + t.level">{{ t.text }}</small>
        </div>
        <div v-if="!temps.length" class="stream-empty">{{ realtimeLoading ? '正在加载温度数据…' : realtimeError ? '温度数据加载失败' : '暂无温度数据' }}</div>
      </div>
    </div>
  </section>
</template>

<script setup lang="ts">
/**
 * 温度探头卡（自包含片段）。
 *
 * 边界：只渲染页面 useBmsRealtime 已经算好的 temps（每路探头的值/等级/结论词），
 * 本组件不含取数逻辑 —— 阈值（>45 偏高 / >60 过高）属于**展示口径**，
 * 与页面上「温度趋势」卡共用同一组阈值语义，但趋势图在 diag/TempTrendCard.vue。
 *
 * 空态文案三态与页面其它卡一致：加载中 / 加载失败 / 确实没有数据（fail-open，不能藏）。
 */
interface TempProbe { index: number; value: number; level: 'success' | 'warning' | 'danger'; text: string }

defineProps<{
  temps: TempProbe[]
  realtimeLoading: boolean
  realtimeError: boolean
}>()
</script>

<style scoped>
/* ══════════ 温度 ══════════ */
.row.temp-row                { gap: 14px; margin-bottom: 14px; }
.temp-row > .temp-card         { flex: 1 1 100%; }   /* 与 .op-groups 同宽，内部 auto-fill 决定列数 */
/* 设计稿 .temp-grid：4 列（窄屏 2 列），小卡 soft 底 + 7px 圆角 */
.temp-list { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 8px; }
.temp-list > .stream-empty { grid-column: 1 / -1; }
.temp-item { display: flex; align-items: center; gap: 6px; padding: 9px 10px; background: var(--el-fill-color-lighter); border-radius: 7px; font-size: 12px; min-width: 0; }
.temp-label { font-size: 12px; color: var(--el-text-color-regular); white-space: nowrap; }
.temp-value { margin-left: auto; font-size: 15px; font-weight: 600; white-space: nowrap; }
.temp-value.is-success { color: var(--el-color-success); }
.temp-value.is-warning { color: var(--el-color-warning); }
.temp-value.is-danger { color: var(--el-color-danger); }
.temp-state { font-size: 10px; color: var(--el-text-color-secondary); white-space: nowrap; }
.temp-state.is-warning { color: var(--el-color-warning); }
.temp-state.is-danger { color: var(--el-color-danger); }

@media (max-width: 768px) {
  /* ── 温度探头：240 → ≈170px ──
     设计稿 860 档为 2 列；数值与状态同排，行高 44px（触摸目标不变）。 */
  .temp-card > .card-head { margin-bottom: 6px; }
  .temp-list { grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 6px; }
  .temp-item { padding: 6px 8px; gap: 6px; }
  .temp-label { font-size: 11px; }
  .temp-value { font-size: 15px; }
  .temp-state { font-size: 10px; }
  .temp-card { flex: 1 1 100%; min-width: 0; }
}
</style>

<style scoped src="./bmsDetail.shared.css"></style>
