/**
 * SOC 与电流卡片的纯计算辅助：方向判断、读数格式、坐标轴量程与窗口统计。
 *
 * 独立成模块是为了让卡片与图表共用同一份口径，并能直接单测
 * （见 __tests__/SocCurrentFormat.spec.ts）。
 */

/** 判「在充电/在放电」的最小电流：噪声（±0.15A 级）不算方向 */
export const CHARGE_EPS = 0.15

export type CurrentDirection = '充电' | '放电' | '近零'

/** 电流方向词：读数、tooltip 与结论统一用这一份阈值 */
export function directionOf(value: number, eps = CHARGE_EPS): CurrentDirection {
  if (value > eps) return '充电'
  if (value < -eps) return '放电'
  return '近零'
}

/** 电流读数：带符号两位小数（−5.39A / +2.60A） */
export function formatSignedAmpere(value: number): string {
  return `${value < 0 ? '\u2212' : '+'}${Math.abs(value).toFixed(2)}A`
}

/** 刻度数字：整数不带小数，非整数保留 1 位 */
export function trimNumber(value: number): string {
  return Number.isInteger(value) ? String(value) : String(Math.round(value * 10) / 10)
}

/** 电流轴刻度：正号 / 负号（− 用排版减号）+ 单位 */
export function formatAmpereAxis(value: number): string {
  const n = trimNumber(Math.abs(value))
  if (value > 0) return `+${n}A`
  if (value < 0) return `−${n}A`
  return '0A'
}

/** 时间序对：[时间戳(ms), 值] */
export type Pair = [number, number]

/** 带时间与数值的点位最小形状（卡片点位与图表点位都满足） */
export interface TimedValue {
  time: string | number
  value: number
}

const NICE_MULTIPLIERS = [1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10]

/** 把绝对值向上取到「好看」的刻度基数（1/1.5/2/2.5/... × 10^n） */
export function niceCeil(value: number): number {
  const abs = Math.abs(value)
  if (!Number.isFinite(abs) || abs < 1e-9) return 0
  const magnitude = Math.pow(10, Math.floor(Math.log10(abs)))
  const normalized = abs / magnitude
  const multiplier = NICE_MULTIPLIERS.find((m) => normalized <= m + 1e-9) ?? 10
  return Number((multiplier * magnitude).toPrecision(12))
}

/** SOC 左轴的候选步长（整数，保证 3 个整数刻度） */
const SOC_STEPS = [5, 10, 20, 25, 50]

/**
 * SOC 左轴量程（%）：在 0..100 内取 3 个整数刻度（min / min+step / min+2×step），
 * 保证包住全部数据且步长好看（不再出现 30/65/100 这类怪刻度）。
 */
export function socAxisRange(points: Pair[]): { min: number; max: number; interval: number } {
  if (!points.length) return { min: 0, max: 100, interval: 50 }
  let dMin = Number.POSITIVE_INFINITY
  let dMax = Number.NEGATIVE_INFINITY
  for (const [, value] of points) {
    if (value < dMin) dMin = value
    if (value > dMax) dMax = value
  }
  if (!Number.isFinite(dMin) || !Number.isFinite(dMax)) return { min: 0, max: 100, interval: 50 }
  dMin = Math.max(0, Math.min(100, dMin))
  dMax = Math.max(0, Math.min(100, dMax))
  const mid = (dMin + dMax) / 2
  for (const step of SOC_STEPS) {
    const span = step * 2
    if (span > 100) continue
    const loMin = Math.max(0, Math.ceil((dMax - span) / step) * step)
    const loMax = Math.min(100 - span, Math.floor(dMin / step) * step)
    if (loMin > loMax) continue
    const desired = Math.round((mid - step) / step) * step
    const lo = Math.min(loMax, Math.max(loMin, desired))
    return { min: lo, max: lo + span, interval: step }
  }
  return { min: 0, max: 100, interval: 50 }
}

/**
 * 电流右轴量程（A）：以 0 为轴心的对称量程 −M / 0 / +M，
 * M = max(5, niceCeil(P90(|I|)))：
 *   · P90 代表普通电流水平，少量瞬时尖刺（如一次 −60A）不会把常态 −4A 压平；
 *   · 保底 ±5A，常见小电流（±4A 级）也有清晰可读的刻度；
 *   · 样本少于 10 个时退回最大值，避免早期少量点位被低估。
 * 超出 ±M 的点位在图上贴边截断，tooltip 仍显示原始值。
 */
export function currentAxisRange(points: Pair[]): { min: number; max: number; interval: number } {
  const absList: number[] = []
  for (const [, value] of points) {
    const abs = Math.abs(value)
    if (Number.isFinite(abs)) absList.push(abs)
  }
  if (!absList.length) return { min: -5, max: 5, interval: 5 }
  absList.sort((a, b) => a - b)
  const basis = absList.length < 10
    ? absList[absList.length - 1]
    : absList[Math.floor((absList.length - 1) * 0.9)]
  const m = Math.max(5, niceCeil(basis))
  return { min: -m, max: m, interval: m }
}

export interface FlowStats {
  /** 电流对时间积分：正=净充电（Ah），负=净放电（Ah） */
  netAh: number
  /** 充电方向积分总量（Ah，非负） */
  chargeAh: number
  /** 放电方向积分总量（Ah，非负） */
  dischargeAh: number
  /** SOC 净变化（%）：首尾各 10 分钟窗口均值之差，避免单点毛刺 */
  socDelta: number
}

function windowAverage(points: TimedValue[], from: number, to: number): number | null {
  let sum = 0
  let count = 0
  for (const point of points) {
    const ts = new Date(point.time).getTime()
    if (!Number.isFinite(ts)) continue
    if (ts >= from && ts <= to) {
      const value = Number(point.value)
      if (!Number.isFinite(value)) continue
      sum += value
      count += 1
    }
  }
  return count > 0 ? sum / count : null
}

/** SOC 净变化：首/末各取 10 分钟窗口均值之差（窗口过短时退回首末点） */
function socDeltaFromWindows(soc: TimedValue[]): number {
  const first = soc[0]
  const last = soc[soc.length - 1]
  const t0 = new Date(first.time).getTime()
  const t1 = new Date(last.time).getTime()
  if (!Number.isFinite(t0) || !Number.isFinite(t1) || t1 <= t0) return last.value - first.value
  const win = Math.min(10 * 60 * 1000, (t1 - t0) / 2)
  const startAvg = windowAverage(soc, t0, t0 + win) ?? first.value
  const endAvg = windowAverage(soc, t1 - win, t1) ?? last.value
  return endAvg - startAvg
}

/**
 * 充放电统计：与采样密度无关的时间积分（Ah）+ 抗边界毛刺的 SOC 差。
 * 电流点数少于 4 或 SOC 少于 2 时不判定（否则结论是编的）。
 */
export function computeFlowStats(current: TimedValue[], soc: TimedValue[]): FlowStats | null {
  if (current.length < 4 || soc.length < 2) return null
  let chargeAh = 0
  let dischargeAh = 0
  for (let i = 1; i < current.length; i += 1) {
    const prev = current[i - 1]
    const cur = current[i]
    const t0 = new Date(prev.time).getTime()
    const t1 = new Date(cur.time).getTime()
    const v0 = Number(prev.value)
    const v1 = Number(cur.value)
    if (!Number.isFinite(t0) || !Number.isFinite(t1) || t1 <= t0) continue
    if (!Number.isFinite(v0) || !Number.isFinite(v1)) continue
    const ah = ((v0 + v1) / 2) * ((t1 - t0) / 3600000)
    if (ah >= 0) chargeAh += ah
    else dischargeAh += -ah
  }
  const socDelta = socDeltaFromWindows(soc)
  if (!Number.isFinite(socDelta)) return null
  return { netAh: chargeAh - dischargeAh, chargeAh, dischargeAh, socDelta }
}
