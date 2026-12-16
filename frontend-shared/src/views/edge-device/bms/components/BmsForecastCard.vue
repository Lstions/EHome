<template>
  <!--
    电量预测卡（2026-12-01）。

    位置：紧跟顶部四张指标卡 —— 用户看完"SOC 还剩 71%"，下一句想问的就是"那还能用多久"。

    渲染契约（四态，与页面其余卡片一致）：
      loading  → 骨架，不显示任何数字；
      error    → 错误条 + 重试，**不显示 0**；
      empty    → 明确"暂无法预测"+ 服务端给的原因（如"电量过低""数据已过期"）；
      data     → 时长 + 目标时刻 + 区间。

    ⚠ 绝不能把 available=false 的 hours=0 拿去格式化：那会渲染成"不足 1 分钟"，
    与"无法预测"是完全相反的意思。所以下面每个分支都先判 available。
  -->
  <section class="row">
    <div class="card forecast-card">
      <div class="card-head">
        <div class="card-head-main">
          <span class="card-title">电量预测</span>
          <span class="card-hint">按最近负载外推 · 每分钟更新</span>
        </div>
        <div v-if="tag && data?.available && !atTarget" class="head-right">
          <el-tag :type="tag.type" size="small" effect="plain">{{ tag.text }}</el-tag>
        </div>
      </div>

      <!-- 首屏骨架：只在还没有任何数据时出现，避免刷新时闪烁 -->
      <div v-if="loading && !data" class="forecast-skeleton">
        <el-skeleton :rows="1" animated />
      </div>

      <el-alert v-else-if="error" type="error" :closable="false" show-icon>
        <template #title>电量预测获取失败</template>
        <div class="alert-detail">
          {{ error }}
          <el-button size="small" text type="primary" @click="refresh">重试</el-button>
        </div>
      </el-alert>

      <div v-else-if="!online" class="forecast-empty">
        <span class="forecast-empty-main">设备离线</span>
        <span class="forecast-empty-reason">设备重新上报后会自动恢复</span>
      </div>

      <div v-else-if="data && !data.available" class="forecast-empty">
        <span class="forecast-empty-main">暂无法预测</span>
        <span class="forecast-empty-reason">{{ data.reason || '当前工况不足以推算' }}</span>
      </div>

      <!-- 已达目标：不能走下面的时长格式化，否则 hours=0 会渲染成「不足 1 分钟」。 -->
      <div v-else-if="atTarget" class="forecast-body">
        <div class="forecast-main">
          <span class="forecast-label forecast-reached">{{ reached }}</span>
        </div>
        <p v-if="reachedText" class="card-footnote forecast-range">{{ reachedText }}</p>
      </div>

      <div v-else-if="data" class="forecast-body">
        <div class="forecast-main">
          <span class="forecast-label">{{ title }}</span>
          <span class="forecast-value">{{ duration }}</span>
          <span v-if="targetText" class="forecast-target">
            约 {{ targetTime }} {{ targetText }}
          </span>
        </div>
        <p v-if="rangeText" class="card-footnote forecast-range">
          波动区间 <b>{{ rangeText }}</b>
          <template v-if="data.confidence === 'low'"> —— 预测跨度较长，实际受用电变化影响较大</template>
        </p>
        <p v-else-if="data.confidence === 'low'" class="card-footnote forecast-range">
          预测跨度较长，实际受用电变化影响较大，仅供参考
        </p>
      </div>

      <div v-else class="forecast-empty">
        <span class="forecast-empty-main">暂无数据</span>
      </div>
    </div>
  </section>
</template>

<script setup lang="ts">
import { computed, toRef } from 'vue'
import { useEnergyForecast } from '@/composables/useEnergyForecast'
import {
  confidenceLabel,
  forecastTitle,
  formatDuration,
  formatRange,
  formatTargetTime,
  reachedHint,
  reachedLabel,
  targetLabel,
} from '../forecastFormat'

const props = defineProps<{
  /** 边缘设备 id；为 null 时不取数（设备尚未加载完成）。 */
  deviceId: number | null
  /** 设备是否在线。离线时不出值 —— 离线设备的历史预测没有意义。 */
  online: boolean
}>()

// 把 deviceId 与 online 都交给组合式函数：离线时停止轮询，恢复在线立即刷新。
const { data, loading, error, refresh } = useEnergyForecast(
  toRef(props, 'deviceId'),
  toRef(props, 'online'),
)

/**
 * 已达目标：后端在剩余电量 <= 目标时返回 available=true、hours=0、
 * reason="已达目标电量"。**必须单独分支渲染** —— 走通用格式化会显示
 * "不足 1 分钟"，而实际语义是"已经降到了目标电量"。
 *
 * 判据同时要求 reason 非空：hours 被后端保留 2 位小数，真·还剩十几秒时
 * 也会变成 0.00，那种情况 reason 为空、不应说成"已到达"。用后端透传的
 * reason 作为权威信号，不靠前端猜。
 */
const atTarget = computed(
  () => !!data.value?.available && (data.value?.hours ?? 0) <= 0 && !!data.value?.reason,
)
const reached = computed(() =>
  data.value ? reachedLabel(data.value.mode) : '',
)
const reachedText = computed(() =>
  data.value ? reachedHint(data.value.mode, data.value.target_soc) : '',
)

const title = computed(() => (data.value ? forecastTitle(data.value.mode) : ''))
const duration = computed(() =>
  data.value ? formatDuration(data.value.hours, data.value.confidence) : '—',
)
const targetTime = computed(() => (data.value ? formatTargetTime(data.value.target_at) : '—'))
const targetText = computed(() =>
  data.value ? targetLabel(data.value.mode, data.value.target_soc) : '',
)
const rangeText = computed(() =>
  data.value
    ? formatRange(data.value.low_hours, data.value.high_hours, data.value.confidence)
    : '',
)
const tag = computed(() => (data.value ? confidenceLabel(data.value.confidence) : null))
</script>

<style scoped>
.row { gap: 14px; margin-bottom: 14px; }
.forecast-card {
  width: 100%;
}
.card-head :deep(.el-tag) {
  height: 22px;
  padding: 0 9px;
  border-radius: 11px;
  font-size: 12px;
}

.forecast-skeleton {
  padding: 4px 0;
}

.forecast-body {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px 16px;
  flex-wrap: wrap;
}

.forecast-main {
  display: flex;
  align-items: baseline;
  gap: 10px;
  flex-wrap: wrap;
}

.forecast-label {
  font-size: 12px;
  line-height: 18px;
  color: var(--el-text-color-secondary);
}

/* 「已达目标」是结论而不是推算值，字重抬高，但不用成功色 —— 放电到达目标
   意味着电量低，绿色会读成"状态良好"。 */
.forecast-reached {
  font-size: 16px;
  font-weight: 600;
  color: var(--el-text-color-primary);
}

/* 主数值：设计稿 .forecast-value 22px/600/30px —— 作为独立卡片的结论值呈现。 */
.forecast-value {
  font-size: 22px;
  font-weight: 600;
  line-height: 30px;
  color: var(--el-text-color-primary);
  font-variant-numeric: tabular-nums;
}

.forecast-target {
  font-size: 12px;
  color: var(--el-text-color-secondary);
}

.forecast-range {
  margin: 0;
  font-size: 12px;
  line-height: 18px;
  color: var(--el-text-color-secondary);
}

.forecast-empty {
  display: flex;
  flex-direction: column;
  gap: 4px;
  padding: 6px 0;
}

.forecast-empty-main {
  font-size: 14px;
  font-weight: 600;
  color: var(--el-text-color-regular);
}

.forecast-empty-reason {
  font-size: 12px;
  color: var(--el-text-color-secondary);
  line-height: 1.6;
}

@media (max-width: 768px) {
  .forecast-range { text-align: left; }
  .forecast-value {
    font-size: 20px;
  }
}
</style>

<!--
  页面族公共基座（卡片背景/边框/内距、.card-head / .card-title / .card-hint /
  .card-footnote、窄屏内距）必须由**本组件自己**引入：父页面的 scoped 样式
  只作用到子组件根节点，打不进组件内部 DOM。少了这一行，卡片会"散"在页面
  背景上（视觉验证实测：无边框、无内距、标题与数值挤成一行）。
  约定：本文件必须放在最后一个 style 块，保证层叠顺序与拆分前一致。
-->
<style scoped src="./bmsDetail.shared.css"></style>
