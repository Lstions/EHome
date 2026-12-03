import { describe, it, expect } from 'vitest'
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

/**
 * 电量预测的展示口径契约。
 *
 * 这些断言守的是**防误导**而不是"格式好看"：
 *   · 低可信度必须粗粒度取整，否则会把 ±1.5 小时的结果显示成"8 小时 37 分"；
 *   · 跨天必须带日期前缀，否则晚上的"预计 06:35 用完"会被读成今早；
 *   · 0 小时必须说"不足 1 分钟"，不能说"0 分钟"（会被读成"已经没了"）。
 */
describe('formatDuration', () => {
  it('高可信度取整到 5 分钟', () => {
    // 8.67h = 520.2 分钟 → 520 → 8 小时 40 分
    expect(formatDuration(8.67, 'high')).toBe('8 小时 40 分')
    // 0.4h = 24 分钟 → 25 → 25 分钟
    expect(formatDuration(0.4, 'high')).toBe('25 分钟')
  })

  it('低可信度取整到 30 分钟（不得出现分钟级假精确）', () => {
    // 520.2 分钟 → 510 → 8 小时 30 分
    expect(formatDuration(8.67, 'low')).toBe('8 小时 30 分')
    expect(formatDuration(8.67, 'low')).not.toMatch(/37|40/)
  })

  it('极小值给一个 step，而不是 0', () => {
    expect(formatDuration(0.01, 'high')).toBe('5 分钟')
    expect(formatDuration(0.01, 'low')).toBe('30 分钟')
  })

  it('0 小时说「不足 1 分钟」而不是「0 分钟」', () => {
    expect(formatDuration(0, 'high')).toBe('不足 1 分钟')
  })

  it('非法输入返回占位符而不是 NaN', () => {
    expect(formatDuration(Number.NaN)).toBe('—')
    expect(formatDuration(-1)).toBe('—')
    expect(formatDuration(Number.POSITIVE_INFINITY)).toBe('—')
  })

  it('整小时不显示 0 分', () => {
    expect(formatDuration(2, 'high')).toBe('2 小时')
  })
})

describe('formatTargetTime', () => {
  const now = new Date(2026, 11, 1, 23, 0, 0) // 本地时间 2026-12-01 23:00

  it('同一天只显示时分', () => {
    const d = new Date(2026, 11, 1, 23, 30, 0)
    expect(formatTargetTime(d.toISOString(), now)).toBe('23:30')
  })

  it('次日必须带「明天」前缀（否则会被读成今天）', () => {
    const d = new Date(2026, 11, 2, 6, 35, 0)
    expect(formatTargetTime(d.toISOString(), now)).toBe('明天 06:35')
  })

  it('更远的日子带日期', () => {
    const d = new Date(2026, 11, 5, 8, 0, 0)
    expect(formatTargetTime(d.toISOString(), now)).toBe('12月5日 08:00')
  })

  it('空值与非法值返回占位符', () => {
    expect(formatTargetTime(null, now)).toBe('—')
    expect(formatTargetTime(undefined, now)).toBe('—')
    expect(formatTargetTime('not-a-date', now)).toBe('—')
  })
})

describe('confidenceLabel', () => {
  it('分级文案与类型', () => {
    expect(confidenceLabel('high')).toEqual({ text: '精度高', type: 'success' })
    expect(confidenceLabel('medium').type).toBe('warning')
    expect(confidenceLabel('low').text).toBe('仅供参考')
    expect(confidenceLabel('none').type).toBe('info')
  })
})

describe('forecastTitle / targetLabel', () => {
  it('放电与充电的措辞不同', () => {
    expect(forecastTitle('discharge')).toBe('预计还能用')
    expect(forecastTitle('charge')).toBe('预计还需充电')
    expect(forecastTitle('idle')).toBe('')
  })

  it('目标比例来自后端而非写死', () => {
    expect(targetLabel('discharge', 0.1)).toBe('降至 10%')
    expect(targetLabel('discharge', 0.2)).toBe('降至 20%')
    expect(targetLabel('charge', 1)).toBe('充满（100%）')
  })
})

describe('reachedLabel / reachedHint', () => {
  it('放电：说「已达目标」并给出目标比例，不把它说成"还剩几分钟"', () => {
    expect(reachedLabel('discharge')).toBe('已达目标电量')
    expect(reachedHint('discharge', 0.1)).toContain('10%')
    expect(reachedHint('discharge', 0.1)).not.toMatch(/分钟/)
  })

  it('充电：说「已充满」而不是「已达目标电量」', () => {
    expect(reachedLabel('charge')).toBe('电池已充满')
    expect(reachedHint('charge', 1)).toContain('100%')
  })

  it('未知工况不产出文案（避免把但书渲染成结论）', () => {
    expect(reachedLabel('unknown')).toBe('')
    expect(reachedHint('unknown', 0.1)).toBe('')
  })
})

describe('formatRange', () => {
  it('正常区间输出两端', () => {
    // 6.15h = 369 分钟 → 370（5 分钟取整）→ 6 小时 10 分
    // 9.93h = 595.8 分钟 → 595 → 9 小时 55 分
    expect(formatRange(6.15, 9.93, 'high')).toBe('6 小时 10 分 ~ 9 小时 55 分')
  })

  it('区间退化成一个点时不显示', () => {
    expect(formatRange(5, 5, 'high')).toBe('')
  })

  it('不可用时不显示', () => {
    expect(formatRange(6, 9, 'none')).toBe('')
  })

  it('非法值不显示', () => {
    expect(formatRange(Number.NaN, 9, 'high')).toBe('')
  })
})
