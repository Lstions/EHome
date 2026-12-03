/**
 * 电量预测的展示口径。
 *
 * 单独成模块的理由：这些函数决定"用户看到的那个数字"，而预测本身的精度是有限的
 * （实测可用区间 MAE 0.3 小时，长前瞻 1.5 小时）。把取整规则集中在这里，才能用
 * 单测钉住"低可信度必须取整到 30 分钟"这类**防误导**约束 —— 塞进 SFC 就测不到，
 * 改一次模板就可能悄悄退化成显示"8 小时 37 分"这种假精确。
 */
import type { ForecastConfidence, ForecastMode } from '@/api/edgeDevice'

export type { ForecastConfidence, ForecastMode }

/**
 * 把小时数格式化成用户可读的时长。
 *
 * 取整策略随可信度变化，这是**刻意的信息降级**：
 *   · high   —— 取整到 5 分钟（实测 ±6~18 分钟，5 分钟粒度不夸大精度）
 *   · medium —— 取整到 5 分钟（±20~50 分钟，仍是分钟级）
 *   · low    —— 取整到 30 分钟（±1.5 小时以上，再给"37 分"就是假精确）
 *
 * 最小显示单位是一个 step：宁可说"约 5 分钟"也不说"0 分钟"，后者会被读成"已经没了"。
 */
export function formatDuration(hours: number, confidence: ForecastConfidence = 'high'): string {
  if (!Number.isFinite(hours) || hours < 0) return '—'
  if (hours === 0) return '不足 1 分钟'

  const step = confidence === 'low' ? 30 : 5
  let minutes = Math.round((hours * 60) / step) * step
  if (minutes < step) minutes = step

  if (minutes < 60) return `${minutes} 分钟`
  const h = Math.floor(minutes / 60)
  const m = minutes % 60
  return m === 0 ? `${h} 小时` : `${h} 小时 ${m} 分`
}

/**
 * 把 ISO 时刻格式化成"什么时候到目标"。
 *
 * 跨天必须带日期前缀：用户晚上看到"预计 06:35 用完"会以为是今天早上，
 * 而实际是明天 —— 这是最容易读错的一类文案。
 */
export function formatTargetTime(iso: string | null | undefined, now: Date = new Date()): string {
  if (!iso) return '—'
  const d = new Date(iso)
  if (Number.isNaN(d.getTime())) return '—'

  const hhmm = `${String(d.getHours()).padStart(2, '0')}:${String(d.getMinutes()).padStart(2, '0')}`
  if (d.toDateString() === now.toDateString()) return hhmm

  const tomorrow = new Date(now)
  tomorrow.setDate(now.getDate() + 1)
  if (d.toDateString() === tomorrow.toDateString()) return `明天 ${hhmm}`

  return `${d.getMonth() + 1}月${d.getDate()}日 ${hhmm}`
}

/** 可信度标签。type 直接喂给 el-tag。 */
export function confidenceLabel(c: ForecastConfidence): { text: string; type: 'success' | 'warning' | 'info' } {
  switch (c) {
    case 'high':
      return { text: '精度高', type: 'success' }
    case 'medium':
      return { text: '精度一般', type: 'warning' }
    case 'low':
      return { text: '仅供参考', type: 'warning' }
    default:
      return { text: '不可用', type: 'info' }
  }
}

/** 预测主标题：放电说"还能用"，充电说"还要充"，其余不显示。 */
export function forecastTitle(mode: ForecastMode): string {
  if (mode === 'discharge') return '预计还能用'
  if (mode === 'charge') return '预计还需充电'
  return ''
}

/**
 * 目标描述：把 0.1 这类比例翻译成人话。
 *
 * 充电目标固定 100%，放电目标来自后端 target_soc（默认 10%）——
 * 不写死 10%，否则改配置后文案会与数字对不上。
 */
export function targetLabel(mode: ForecastMode, targetSoc: number): string {
  const pct = Math.round((Number.isFinite(targetSoc) ? targetSoc : 0) * 100)
  if (mode === 'charge') return '充满（100%）'
  if (mode === 'discharge') return `降至 ${pct}%`
  return ''
}

/**
 * 「已达目标」的标题。
 *
 * 后端在剩余电量已经低于目标时返回 available=true、hours=0，并带上
 * reason="已达目标电量"。这种情况必须与"还剩几分钟"分开说 ——
 * 共用 formatDuration(0) 会显示「不足 1 分钟」，语义正好相反。
 */
export function reachedLabel(mode: ForecastMode): string {
  if (mode === 'charge') return '电池已充满'
  if (mode === 'discharge') return '已达目标电量'
  return ''
}

/** 「已达目标」的补充说明：说明到的是哪个目标，避免用户误读成"还能再用很久"。 */
export function reachedHint(mode: ForecastMode, targetSoc: number): string {
  if (mode === 'charge') return '充电目标 100% 已完成'
  if (mode === 'discharge') {
    const pct = Math.round((Number.isFinite(targetSoc) ? targetSoc : 0) * 100)
    return `当前电量已降至 ${pct}% 以下，建议及时补电`
  }
  return ''
}

/** 置信区间的展示文本；区间退化成一个点时不显示。 */
export function formatRange(low: number, high: number, confidence: ForecastConfidence): string {
  if (confidence === 'none') return ''
  if (!Number.isFinite(low) || !Number.isFinite(high)) return ''
  if (high - low < 0.05) return ''
  return `${formatDuration(low, confidence)} ~ ${formatDuration(high, confidence)}`
}
