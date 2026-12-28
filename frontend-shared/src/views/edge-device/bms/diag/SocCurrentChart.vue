<!--
  SOC 与电流双轴图（diag #9）—— 一张 ECharts 实例、单绘图区、左右两根 Y 轴。

  ── 为什么是左右双轴而不是上下双区 ───────────────────────────────────────────
  · 左轴（position:left）：专属 SOC（%），蓝色刻度与蓝色曲线一一对应；
  · 右轴（position:right）：专属电流（A），正绿负红刻度 + 0A 实线锚定充放方向；
  · 两侧刻度物理隔离，共用底部一根时间轴，同一时刻的 SOC 与电流上下对照。
  早先的上下双区在 120px 画布里把电流区压到 22.6px，且一次尖刺就把量程拉到 ±80A，
  常态充放电贴成一条线；改回单区双轴后绘图区完整保留，右轴也终于有了位置。

  ── 几何（168px 画布）────────────────────────────────────────────────────────
  grid：left 34 / right 34 / top 10 / bottom 20 → 绘图区高 138px；
  左右各 3 个刻度（中心距 69px），窄屏 393px 视口下左右刻度相隔 325px 不会互压。

  ── 工程约束（踩过的坑）────────────────────────────────────────────────────
    · 只注册用到的模块（tree-shaking）：core + Canvas + Line + Grid/Tooltip +
      MarkLine（零线）+ AxisPointer；
    · 颜色全部走 CSS 变量，并监听 documentElement 的 class/data-theme 重建 option；
    · **不要把 computed ref / 响应式数组直接塞进 option** —— ECharts 6 会深度 clone
      这份 option，遇到 Vue 的 reactive proxy 会递归到爆栈。这里一律先 .map() 成
      普通数组/数字再进 option。
-->
<template>
  <div ref="chartRef" class="soc-current-chart" :style="{ height: height }"></div>
</template>

<script setup lang="ts">
import { onMounted, onUnmounted, ref, watch } from 'vue'
import * as echarts from 'echarts/core'
import { CanvasRenderer } from 'echarts/renderers'
import { LineChart as LineChartSeries } from 'echarts/charts'
import {
  GridComponent,
  TooltipComponent,
  MarkLineComponent,
  AxisPointerComponent,
} from 'echarts/components'
import type { EChartsCoreOption } from 'echarts/core'
import {
  currentAxisRange,
  directionOf,
  formatAmpereAxis,
  formatSignedAmpere,
  socAxisRange,
  trimNumber,
  type Pair,
} from './socCurrentFormat'

// 缺一个都会「静默失效」：markLine 不画零线、axisPointer 不显示十字线。
echarts.use([
  CanvasRenderer,
  LineChartSeries,
  GridComponent,
  TooltipComponent,
  MarkLineComponent,
  AxisPointerComponent,
])

interface ChartPoint {
  time: string | number
  value: number
}

const props = withDefaults(defineProps<{
  /** SOC 点位（%），空数组表示这半区没有数据 */
  soc: ChartPoint[]
  /** 电流点位（A），空数组表示这半区没有数据 */
  current: ChartPoint[]
  /** 画布高度；几何按 168px 标定（grid 固定，不再随高度压缩） */
  height?: string
  /**
   * X 轴最大刻度间隔（毫秒）。页面级时间窗可切 1h / 24h / 7d，
   * 固定 6h 在 7d 窗会给出 ~29 个刻度（虽有 hideOverlap 兜底，但不该靠兜底）。
   * 由卡片按窗口传：1h→15min，24h→6h，7d→24h。
   */
  xMaxIntervalMs?: number
}>(), {
  height: '168px',
})

/* ── 主题：全部取自 CSS 变量（与 LineChart.vue 的 cssToken 同写法）────────── */
const cssToken = (name: string, fallback: string) =>
  getComputedStyle(document.documentElement).getPropertyValue(name).trim() || fallback

const readTheme = () => ({
  text: cssToken('--text-color-primary', '#303133'),
  regular: cssToken('--text-color-regular', '#606266'),
  border: cssToken('--border-color', '#e8eaec'),
  split: cssToken('--border-color-light', '#ebeef5'),
  overlay: cssToken('--bg-color-overlay', '#ffffff'),
  primary: cssToken('--color-primary', '#409eff'),
  success: cssToken('--color-success', '#67c23a'),
  danger: cssToken('--color-danger', '#f56c6c'),
  zero: cssToken('--text-color-secondary', '#909399'),
})

/**
 * 给 CSS 变量里的颜色加透明度。
 * 为什么不用 `color + '33'`（LineChart 的写法）：那只在色值是 6 位十六进制时成立，
 * 一旦主题把变量改成 rgb()（或 element-plus 的 var() 链），拼出来就是非法颜色，
 * ECharts 会把面积画成黑色/透明 —— 是「换主题才坏」的隐性回归。
 */
function withAlpha(color: string, alpha: number): string {
  const c = color.trim()
  let r = NaN
  let g = NaN
  let b = NaN
  const hex = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i.exec(c)
  if (hex) {
    const hexBody = hex[1].length === 3
      ? hex[1].split('').map((ch) => ch + ch).join('')
      : hex[1]
    r = Number.parseInt(hexBody.slice(0, 2), 16)
    g = Number.parseInt(hexBody.slice(2, 4), 16)
    b = Number.parseInt(hexBody.slice(4, 6), 16)
  } else {
    const rgb = /^rgba?\(([^)]+)\)$/i.exec(c)
    if (!rgb) return c
    const parts = rgb[1].split(',').map((s) => Number.parseFloat(s.trim()))
    if (parts.length < 3) return c
    r = parts[0]
    g = parts[1]
    b = parts[2]
  }
  if (![r, g, b].every((n) => Number.isFinite(n))) return c
  return `rgba(${r}, ${g}, ${b}, ${alpha})`
}

/* ── 几何：单绘图区左右双轴，固定像素（168px 画布 → 绘图区高 138px）────────── */
/** X 轴最大刻度间隔（轴级 maxInterval，毫秒）：24h 窗按 6 小时一档 */
const X_MAX_INTERVAL_MS = 6 * 3600 * 1000
const GRID = { left: 34, right: 34, top: 10, bottom: 20 } as const

/* ── 数据整形（全部产出普通数组，绝不把响应式对象塞进 option）────────────── */
function toPairs(list: ChartPoint[] | undefined): Pair[] {
  const out: Pair[] = []
  for (const point of list ?? []) {
    if (!point) continue
    const ts = new Date(point.time).getTime()
    const value = Number(point.value)
    if (!Number.isFinite(ts) || !Number.isFinite(value)) continue
    out.push([ts, value])
  }
  return out.sort((a, b) => a[0] - b[0])
}

/** 正/负拆分：每个时间点各自保留自己那一侧，另一侧留 null 占位。 */
function splitBySign(points: Pair[]): {
  positive: Array<[number, number | null]>
  negative: Array<[number, number | null]>
} {
  const positive: Array<[number, number | null]> = []
  const negative: Array<[number, number | null]> = []
  for (let i = 0; i < points.length; i += 1) {
    const [ts, value] = points[i]
    positive.push([ts, value >= 0 ? value : null])
    negative.push([ts, value <= 0 ? value : null])
    const next = points[i + 1]
    if (!next) continue
    const [nextTs, nextValue] = next
    // 过零点插值：不补这一个点，两块面积会在零线附近裂开一条缝，
    // 读不出「电流在哪一刻换向」——而那正是这张图最该说清楚的事。
    if ((value > 0 && nextValue < 0) || (value < 0 && nextValue > 0)) {
      const ratio = value / (value - nextValue)
      const crossTs = ts + (nextTs - ts) * ratio
      positive.push([crossTs, 0])
      negative.push([crossTs, 0])
    }
  }
  return { positive, negative }
}

/** 所有点位的时间跨度（两区取并集：共享 X 轴必须同一时间窗，否则对不齐） */
function timeExtent(...groups: Pair[][]): [number, number] | null {
  let min = Number.POSITIVE_INFINITY
  let max = Number.NEGATIVE_INFINITY
  for (const group of groups) {
    for (const [ts] of group) {
      if (ts < min) min = ts
      if (ts > max) max = ts
    }
  }
  return Number.isFinite(min) && Number.isFinite(max) && max > min ? [min, max] : null
}

const pad2 = (n: number) => String(n).padStart(2, '0')
const formatTimeOfDay = (ts: number): string => {
  const d = new Date(ts)
  return `${pad2(d.getHours())}:${pad2(d.getMinutes())}`
}
const formatDateTime = (ts: number): string => {
  const d = new Date(ts)
  return `${pad2(d.getMonth() + 1)}/${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}`
}

/** 二分找最近时间点：tooltip 在任一区悬停时，另一区的读数也要能一起显示 */
function nearestValue(points: Pair[], ts: number): number | null {
  if (!points.length) return null
  let low = 0
  let high = points.length - 1
  while (low < high) {
    const mid = (low + high) >> 1
    if (points[mid][0] < ts) low = mid + 1
    else high = mid
  }
  let best = points[low]
  const prev = points[low - 1]
  if (prev && Math.abs(prev[0] - ts) < Math.abs(best[0] - ts)) best = prev
  return best ? best[1] : null
}

const dot = (color: string) =>
  `<span style="display:inline-block;width:7px;height:7px;border-radius:50%;background:${color};margin-right:6px;vertical-align:1px"></span>`

/* ── 组件实例 ─────────────────────────────────────────────────────────────── */
const chartRef = ref<HTMLElement>()
let chartInstance: echarts.ECharts | null = null
let resizeObserver: ResizeObserver | null = null
let themeObserver: MutationObserver | null = null
/** 上一次渲染时的「窄屏」判定：跨过阈值要换 animation，需要重建 option */
let lastNarrow: boolean | null = null

const isNarrow = (width: number): boolean => width > 0 && width < 520

const buildOption = (): EChartsCoreOption => {
  const theme = readTheme()
  const width = chartRef.value?.clientWidth ?? 0
  const narrow = isNarrow(width)

  const socPairs = toPairs(props.soc)
  const currentPairs = toPairs(props.current)
  const socRange = socAxisRange(socPairs)
  const currentRange = currentAxisRange(currentPairs)
  // 右轴按 P90 量程显示：超出 ±M 的瞬时尖刺贴边截断，tooltip 仍用原始 currentPairs 显示真实值
  const currentMax = currentRange.max
  const visibleCurrentPairs: Pair[] = currentPairs.map(([ts, value]) => [
    ts,
    Math.max(-currentMax, Math.min(currentMax, value)),
  ])
  const split = splitBySign(visibleCurrentPairs)
  const extent = timeExtent(socPairs, currentPairs)
  const daySpan = extent ? extent[1] - extent[0] : 0
  const tickFormatter = (ts: number) =>
    daySpan > 2 * 86400000 ? formatDateTime(ts) : formatTimeOfDay(ts)

  const axisPointerLabel = { fontSize: 10, color: theme.overlay, backgroundColor: theme.regular }

  const series: Record<string, unknown>[] = []
  if (socPairs.length > 0) {
    series.push({
      name: '剩余电量',
      type: 'line' as const,
      xAxisIndex: 0,
      yAxisIndex: 0,
      data: socPairs,
      smooth: 0.15,
      showSymbol: false,
      sampling: 'lttb' as const,
      connectNulls: false,
      lineStyle: { width: 1.8, color: theme.primary },
      itemStyle: { color: theme.primary },
      z: 3,
      areaStyle: {
        // 主色渐变（上浓下淡，不抢零线与电流面积）
        color: new echarts.graphic.LinearGradient(0, 0, 0, 1, [
          { offset: 0, color: withAlpha(theme.primary, 0.18) },
          { offset: 1, color: withAlpha(theme.primary, 0.02) },
        ]),
      },
    })
  }

  if (currentPairs.length > 0) {
    let hasPositive = false
    let hasNegative = false
    for (const [, value] of currentPairs) {
      if (value > 0) hasPositive = true
      if (value < 0) hasNegative = true
    }
    const zeroLine = {
      silent: true,
      symbol: 'none' as const,
      animation: false,
      lineStyle: { color: theme.zero, width: 1.2, type: 'solid' as const },
      label: { show: false },
      data: [{ yAxis: 0 }],
    }
    const positiveSeries: Record<string, unknown> = {
      name: '电流',
      type: 'line' as const,
      xAxisIndex: 0,
      yAxisIndex: 1,
      data: split.positive,
      smooth: false,
      showSymbol: false,
      connectNulls: false,
      lineStyle: { width: 1.8, color: theme.success },
      itemStyle: { color: theme.success },
      areaStyle: { origin: 0, color: withAlpha(theme.success, 0.22) },
      z: 2,
    }
    const negativeSeries: Record<string, unknown> = {
      name: '电流',
      type: 'line' as const,
      xAxisIndex: 0,
      yAxisIndex: 1,
      data: split.negative,
      smooth: false,
      showSymbol: false,
      connectNulls: false,
      lineStyle: { width: 1.8, color: theme.danger },
      itemStyle: { color: theme.danger },
      areaStyle: { origin: 0, color: withAlpha(theme.danger, 0.26) },
      z: 2,
    }
    // 零线挂在**有数据**的那条 series 上：全放电时正段是整列 null，
    // 挂在它上面 markLine 不会渲染（静默丢零线）。
    if (hasPositive || !hasNegative) positiveSeries.markLine = zeroLine
    else negativeSeries.markLine = zeroLine
    series.push(positiveSeries, negativeSeries)
  }

  return {
    // 移动端关闭动画：切时间窗时重绘 500 个点，动画只会让人等（契约 §C）
    ...(narrow ? { animation: false } : {}),
    textStyle: { color: theme.text },
    tooltip: {
      trigger: 'axis',
      confine: true,
      backgroundColor: theme.overlay,
      borderColor: theme.border,
      textStyle: { color: theme.text, fontSize: 12 },
      axisPointer: { type: 'line', lineStyle: { color: theme.border } },
      formatter: (params: any) => {
        const list = Array.isArray(params) ? params : [params]
        let ts = NaN
        for (const item of list) {
          const raw = item?.value
          const candidate = Array.isArray(raw) ? Number(raw[0]) : Number(item?.axisValue)
          if (Number.isFinite(candidate)) { ts = candidate; break }
        }
        if (!Number.isFinite(ts)) return ''
        const socValue = nearestValue(socPairs, ts)
        const currentValue = nearestValue(currentPairs, ts)
        const rows: string[] = []
        if (socValue !== null) {
          rows.push(`${dot(theme.primary)}剩余电量 <b>${socValue.toFixed(1)}%</b>`)
        }
        if (currentValue !== null) {
          const color = currentValue >= 0 ? theme.success : theme.danger
          rows.push(`${dot(color)}电流 <b>${directionOf(currentValue)} ${formatSignedAmpere(currentValue)}</b>`)
        }
        if (!rows.length) return ''
        return `<div style="margin-bottom:2px;font-weight:500">${formatDateTime(ts)}</div>${rows.join('<br/>')}`
      },
    },
    grid: [{
      left: GRID.left,
      right: GRID.right,
      top: GRID.top,
      bottom: GRID.bottom,
      containLabel: false,
    }],
    xAxis: [
      {
        type: 'time' as const,
        gridIndex: 0,
        // 轴级字段（毫秒，不是 axisLabel 里的标签级配置）：24h 窗最密 6 小时一个刻度。
        // 不设它时 ECharts 按 splitNumber 自行挑间隔，1h 窗会挑出 5 分钟级、7d 窗会稀到 2 天，
        // 窄屏上要么挤要么空。标签重叠由 axisLabel.hideOverlap 兜底。
        maxInterval: props.xMaxIntervalMs ?? X_MAX_INTERVAL_MS,
        axisTick: { show: false },
        splitLine: { show: false },
        axisLine: { lineStyle: { color: theme.border } },
        ...(extent ? { min: extent[0], max: extent[1] } : {}),
        axisLabel: {
          show: true,
          color: theme.regular,
          fontSize: 10,
          margin: 8,
          hideOverlap: true,
          formatter: (value: number) => tickFormatter(value),
        },
        axisPointer: { label: axisPointerLabel },
      },
    ],
    yAxis: [
      {
        // 左轴：专属 SOC（%），蓝色刻度与蓝色曲线一一对应
        type: 'value' as const,
        position: 'left' as const,
        min: socRange.min,
        max: socRange.max,
        interval: socRange.interval,
        axisLine: { show: false },
        axisTick: { show: false },
        splitLine: { lineStyle: { color: theme.split, type: [3, 3] } },
        axisLabel: {
          color: theme.primary,
          fontSize: 10,
          margin: 6,
          formatter: (value: number) => `${trimNumber(value)}%`,
        },
      },
      {
        // 右轴：专属电流（A），正绿负红，以 0 为轴心对称
        type: 'value' as const,
        position: 'right' as const,
        min: currentRange.min,
        max: currentRange.max,
        interval: currentRange.interval,
        axisLine: { show: false },
        axisTick: { show: false },
        // 右轴不画横向网格：零线已经由 markLine 实线承担，再叠虚线会分不清哪条是 0
        splitLine: { show: false },
        axisLabel: {
          fontSize: 10,
          margin: 6,
          color: (value?: string | number) => {
            const v = Number(value)
            if (v > 0) return theme.success
            if (v < 0) return theme.danger
            return theme.text
          },
          formatter: (value: number) => formatAmpereAxis(value),
        },
      },
    ],
    series,
  }
}

const applyOption = () => {
  if (!chartInstance) return
  const width = chartRef.value?.clientWidth ?? 0
  lastNarrow = isNarrow(width)
  // notMerge：series 条数会随数据变化（全充电时正段有值、负段全 null），
  // merge 模式会把上一轮的 series 留在图上。
  chartInstance.setOption(buildOption(), { notMerge: true })
}

const initChart = () => {
  if (!chartRef.value) return
  chartInstance = echarts.init(chartRef.value)
  applyOption()
  // 首帧后宽度可能仍是 0（折叠块刚展开/父容器还在布局），ResizeObserver 会补一次 resize；
  // 但 option 里的 animation 档位取决于宽度，所以宽度跨过阈值时要重建 option。
  resizeObserver = new ResizeObserver(() => {
    if (!chartInstance) return
    chartInstance.resize()
    const width = chartRef.value?.clientWidth ?? 0
    if (lastNarrow !== isNarrow(width)) applyOption()
  })
  resizeObserver.observe(chartRef.value)
  themeObserver = new MutationObserver(applyOption)
  themeObserver.observe(document.documentElement, { attributes: true, attributeFilter: ['class', 'data-theme'] })
}

watch(
  () => [props.soc, props.current, props.height, props.xMaxIntervalMs],
  applyOption,
  { deep: true },
)

onMounted(initChart)

onUnmounted(() => {
  resizeObserver?.disconnect()
  resizeObserver = null
  themeObserver?.disconnect()
  themeObserver = null
  chartInstance?.dispose()
  chartInstance = null
})

/* ── 探针（测试/取证用：从 DOM 或截图都量不出 grid rect，只能走 ECharts 内部模型）── */
interface RectLike { x: number; y: number; width: number; height: number }

const gridRect = (index: number): RectLike | null => {
  if (!chartInstance) return null
  const internals = chartInstance as unknown as {
    getModel?: () => {
      getComponent: (name: string, index?: number) => {
        coordinateSystem?: { getRect?: () => RectLike }
      }
    }
  }
  const rect = internals.getModel?.()?.getComponent('grid', index)?.coordinateSystem?.getRect?.()
  return rect ? { x: rect.x, y: rect.y, width: rect.width, height: rect.height } : null
}

defineExpose({
  getChartInstance: () => chartInstance,
  /** 左右双轴共用同一绘图区；保留 { soc, current } 形状兼容既有探针 */
  getGridRects: (): { soc: RectLike | null; current: RectLike | null } => {
    const rect = gridRect(0)
    return { soc: rect, current: rect }
  },
  /** 单绘图区 rect（门禁读这个） */
  getPlotRect: (): RectLike | null => gridRect(0),
  /** 排版档：本组件只为「紧凑 + 出血」这一档设计，故恒返回该档（与 LineChart 的 getTopLayout 配套） */
  getLayoutMode: (): { compact: boolean; bleed: boolean } => ({ compact: true, bleed: true }),
})
</script>

<style scoped>
.soc-current-chart {
  width: 100%;
  min-width: 0;
}
</style>
