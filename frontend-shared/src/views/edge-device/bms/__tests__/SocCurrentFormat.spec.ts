import { describe, expect, it } from 'vitest'
import {
  computeFlowStats,
  currentAxisRange,
  directionOf,
  formatAmpereAxis,
  formatSignedAmpere,
  niceCeil,
  socAxisRange,
  type Pair,
} from '@/views/edge-device/bms/diag/socCurrentFormat'

const T0 = 1_700_000_000_000

/** 等间隔点位（默认每分钟一个） */
function series(values: number[], stepSec = 60, startMs = T0) {
  return values.map((value, i) => ({ time: startMs + i * stepSec * 1000, value }))
}

/** 把 values 构造成 [ts, value] 序对，供坐标轴纯函数使用 */
function pairs(values: number[]): Pair[] {
  return values.map((value, i) => [T0 + i * 60_000, value])
}

describe('directionOf：电流方向词统一使用 0.15A 阈值', () => {
  it('正负方向与近零区', () => {
    expect(directionOf(4.2)).toBe('充电')
    expect(directionOf(-3.94)).toBe('放电')
    expect(directionOf(0.1)).toBe('近零')
    expect(directionOf(-0.15)).toBe('近零')
    expect(directionOf(0.15)).toBe('近零')
    expect(directionOf(0.16)).toBe('充电')
    expect(directionOf(-0.16)).toBe('放电')
  })
})

describe('读数格式：带符号电流与右轴刻度', () => {
  it('带符号两位小数（负号用排版减号）', () => {
    expect(formatSignedAmpere(-5.39)).toBe('−5.39A')
    expect(formatSignedAmpere(2.6)).toBe('+2.60A')
  })

  it('刻度标签：正号 / 0A / 负号 + 单位', () => {
    expect(formatAmpereAxis(20)).toBe('+20A')
    expect(formatAmpereAxis(0)).toBe('0A')
    expect(formatAmpereAxis(-20)).toBe('−20A')
    expect(formatAmpereAxis(2.5)).toBe('+2.5A')
  })
})

describe('socAxisRange：左轴固定 3 个整数刻度，包住数据且不越 0..100', () => {
  const cases: Array<{ name: string; data: number[]; min: number; max: number; interval: number }> = [
    { name: '93..97 → 90/95/100', data: [93, 97], min: 90, max: 100, interval: 5 },
    { name: '81..96 → 80/90/100', data: [81, 96], min: 80, max: 100, interval: 10 },
    { name: '0..100 → 0/50/100', data: [0, 100], min: 0, max: 100, interval: 50 },
    { name: '恒 50 → 45/50/55', data: [50, 50], min: 45, max: 55, interval: 5 },
  ]
  for (const c of cases) {
    it(c.name, () => {
      expect(socAxisRange(pairs(c.data))).toEqual({ min: c.min, max: c.max, interval: c.interval })
    })
  }

  it('空数据回退 0/50/100', () => {
    expect(socAxisRange([])).toEqual({ min: 0, max: 100, interval: 50 })
  })

  it('任意数据下：3 个刻度、不越界、且覆盖全部数据点', () => {
    const samples = [[2, 3], [68.5, 70], [99, 100], [12, 99], [40, 40]]
    for (const values of samples) {
      const r = socAxisRange(pairs(values))
      expect(r.max - r.min).toBe(r.interval * 2)
      expect(r.min).toBeGreaterThanOrEqual(0)
      expect(r.max).toBeLessThanOrEqual(100)
      expect(r.min).toBeLessThanOrEqual(Math.min(...values))
      expect(r.max).toBeGreaterThanOrEqual(Math.max(...values))
      expect(Number.isInteger(r.interval)).toBe(true)
    }
  })
})

describe('currentAxisRange：右轴以 0 为轴心对称 ±M（覆盖全部数据 + ±5A 保底）', () => {
  it('真实大电流不会被截断：−62.5A 尖刺 → niceCeil=80 → ±80A', () => {
    const typical = Array.from({ length: 240 }, (_, i) => (i === 120 ? -62.5 : -4 + 0.3 * Math.sin(i)))
    expect(currentAxisRange(pairs(typical))).toEqual({ min: -80, max: 80, interval: 80 })
  })

  it('+22.66A 实际充电峰值 → niceCeil=25 → ±25A（修复 ±15A 截断）', () => {
    expect(currentAxisRange(pairs([-5, 10, 22.66, -2]))).toEqual({ min: -25, max: 25, interval: 25 })
  })

  it('常见小电流（3.94A / 0.8A / 空数据）统一保底 ±5A', () => {
    expect(currentAxisRange(pairs([-3.94, 4]))).toEqual({ min: -5, max: 5, interval: 5 })
    expect(currentAxisRange(pairs([0.8, -0.3]))).toEqual({ min: -5, max: 5, interval: 5 })
    expect(currentAxisRange([])).toEqual({ min: -5, max: 5, interval: 5 })
  })

  it('持续大电流时动态扩展：持续 12A → P90=12 → niceCeil=15 → ±15A', () => {
    const sustained = Array.from({ length: 20 }, () => 12)
    expect(currentAxisRange(pairs(sustained))).toEqual({ min: -15, max: 15, interval: 15 })
  })

  it('样本少于 10 个时退回最大值：18.4A → ±20A', () => {
    expect(currentAxisRange(pairs([-18.4, 12, -4]))).toEqual({ min: -20, max: 20, interval: 20 })
  })

  it('niceCeil 取整规则', () => {
    expect(niceCeil(18.4)).toBe(20)
    expect(niceCeil(3.94)).toBe(4)
    expect(niceCeil(12)).toBe(15)
    expect(niceCeil(0)).toBe(0)
  })
})

describe('computeFlowStats：按时间积分（Ah）而不是数采样点数', () => {
  it('恒流 +10A 持续 3 分钟 → 净充 0.5Ah', () => {
    const stats = computeFlowStats(series([10, 10, 10, 10]), series([90, 90, 91, 91]))
    expect(stats).not.toBeNull()
    expect(stats!.chargeAh).toBeCloseTo(0.5, 5)
    expect(stats!.dischargeAh).toBeCloseTo(0, 5)
    expect(stats!.netAh).toBeCloseTo(0.5, 5)
    expect(stats!.socDelta).toBeCloseTo(1, 5)
  })

  it('恒流 -6A 持续 5 分钟 → 净放 0.5Ah', () => {
    const stats = computeFlowStats(
      series([-6, -6, -6, -6, -6, -6]),
      series([80, 80, 80, 80, 80, 80]),
    )
    expect(stats!.dischargeAh).toBeCloseTo(0.5, 5)
    expect(stats!.netAh).toBeCloseTo(-0.5, 5)
  })

  it('采样不均时按时间加权（1 小时长充电段压过 2 分钟短放电段的点数）', () => {
    const points = [
      { time: T0, value: -10 },
      { time: T0 + 60_000, value: -10 },
      { time: T0 + 120_000, value: 10 },
      { time: T0 + 3_600_000, value: 10 },
    ]
    const stats = computeFlowStats(points, series([80, 80, 80, 80]))
    // 若按点数算正负应各占一半；按 Ah 算充电段占绝对主导
    expect(stats!.netAh).toBeCloseTo(9.5, 3)
    expect(stats!.chargeAh / (stats!.chargeAh + stats!.dischargeAh)).toBeGreaterThan(0.9)
  })

  it('SOC 净变化取首尾 10 分钟窗口均值，单点毛刺不会把方向判反', () => {
    // 60 分钟分钟级点位：起点毛刺 85、中段 90、后段 93、末点毛刺 88
    const socValues: number[] = []
    for (let i = 0; i <= 60; i += 1) {
      if (i === 0) socValues.push(85)
      else if (i >= 51 && i <= 59) socValues.push(93)
      else if (i === 60) socValues.push(88)
      else socValues.push(90)
    }
    const stats = computeFlowStats(series(Array(60).fill(-4), 60), series(socValues, 60))
    // 单点首尾相减 = 88 - 85 = +3；窗口均值：首 10 分钟 (85+10×90)/11≈89.55、
    // 末 10 分钟 (90+9×93+88)/11≈92.27 → +2.73（都不受单点毛刺主导）
    expect(stats!.socDelta).toBeCloseTo(2.727, 2)
    const endpointDelta = socValues[socValues.length - 1] - socValues[0]
    expect(endpointDelta).toBe(3)
  })

  it('点数不足不判定（<4 电流点或 <2 SOC 点）', () => {
    expect(computeFlowStats(series([10, 10, 10]), series([90, 91]))).toBeNull()
    expect(computeFlowStats(series([10, 10, 10, 10]), series([90]))).toBeNull()
  })
})
