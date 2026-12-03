import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'

const mocks = vi.hoisted(() => ({ getEnergyForecast: vi.fn() }))

vi.mock('@/api/edgeDevice', () => ({
  edgeDeviceApi: { getEnergyForecast: mocks.getEnergyForecast },
}))

import BmsForecastCard from '../components/BmsForecastCard.vue'

/**
 * 电量预测卡的四态渲染契约。
 *
 * 最要紧的一条：**available=false 时绝不能渲染成「不足 1 分钟」**。
 * 服务端在不可用时把 hours 置 0，若模板直接格式化 0，用户会看到
 * "预计还能用 不足 1 分钟" —— 与"无法预测"是完全相反的意思。
 */
function makeForecast(over: Record<string, unknown> = {}) {
  return {
    device_id: 14,
    available: true,
    mode: 'discharge',
    hours: 8.67,
    low_hours: 6.15,
    high_hours: 11.19,
    target_at: new Date(Date.now() + 8.67 * 3600_000).toISOString(),
    target_soc: 0.1,
    rate_a: -4.7,
    remain_ah: 40.8,
    confidence: 'high',
    reason: '',
    samples: 480,
    generated_at: new Date().toISOString(),
    ...over,
  }
}

async function mountWith(over: Record<string, unknown> = {}, props: Record<string, unknown> = {}) {
  mocks.getEnergyForecast.mockResolvedValue(makeForecast(over))
  const wrapper = mount(BmsForecastCard, {
    props: { deviceId: 14, online: true, ...props },
  })
  await flushPromises()
  return wrapper
}

describe('BmsForecastCard', () => {
  beforeEach(() => {
    mocks.getEnergyForecast.mockReset()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('放电：显示时长、目标时刻与目标比例', async () => {
    const wrapper = await mountWith()
    const text = wrapper.text()
    expect(text).toContain('电量预测')
    expect(text).toContain('预计还能用')
    expect(text).toContain('8 小时 40 分')
    expect(text).toContain('降至 10%')
    expect(mocks.getEnergyForecast).toHaveBeenCalledWith(14)
    wrapper.unmount()
  })

  it('充电：措辞切换为「还需充电」，目标是充满', async () => {
    const wrapper = await mountWith({
      mode: 'charge',
      hours: 1.83,
      target_soc: 1,
      rate_a: 20,
      confidence: 'medium',
    })
    const text = wrapper.text()
    expect(text).toContain('预计还需充电')
    expect(text).toContain('充满（100%）')
    wrapper.unmount()
  })

  it('不可用：展示原因，且不得渲染成「不足 1 分钟」', async () => {
    const wrapper = await mountWith({
      available: false,
      hours: 0,
      low_hours: 0,
      high_hours: 0,
      target_at: null,
      confidence: 'none',
      reason: '电量过低（12% < 30%），充电速率不稳定，暂不预测',
    })
    const text = wrapper.text()
    expect(text).toContain('暂无法预测')
    expect(text).toContain('电量过低')
    expect(text).not.toContain('不足 1 分钟')
    expect(text).not.toContain('预计还能用')
    wrapper.unmount()
  })

  it('低可信度：显示「仅供参考」并给出波动区间', async () => {
    const wrapper = await mountWith({ confidence: 'low' })
    const text = wrapper.text()
    expect(text).toContain('仅供参考')
    expect(text).toContain('波动区间')
    expect(text).toContain('受用电变化影响较大')
    wrapper.unmount()
  })

  it('高可信度：仍展示区间但不加免责话术', async () => {
    const wrapper = await mountWith({ confidence: 'high' })
    const text = wrapper.text()
    expect(text).toContain('波动区间')
    expect(text).not.toContain('受用电变化影响较大')
    expect(text).toContain('精度高')
    wrapper.unmount()
  })

  it('设备离线：不发请求，直接提示离线', async () => {
    const wrapper = mount(BmsForecastCard, { props: { deviceId: 14, online: false } })
    await flushPromises()
    expect(wrapper.text()).toContain('设备离线')
    // 离线时预测必然过期，打接口只会拿回一个"数据已过期"的 200 —— 不打。
    expect(mocks.getEnergyForecast).not.toHaveBeenCalled()
    expect(wrapper.text()).not.toContain('预计还能用')
    wrapper.unmount()
  })

  it('已达目标（放电）：说明已降到目标，而不是「不足 1 分钟」', async () => {
    const wrapper = await mountWith({
      hours: 0,
      low_hours: 0,
      high_hours: 0,
      target_at: new Date().toISOString(),
      reason: '已达目标电量',
      confidence: 'high',
    })
    const text = wrapper.text()
    expect(text).toContain('已达目标电量')
    expect(text).toContain('当前电量已降至 10% 以下')
    expect(text).not.toContain('不足 1 分钟')
    expect(text).not.toContain('预计还能用')
    // 这是结论，不是"精度高"的推算值，不应再挂可信度标签。
    expect(text).not.toContain('精度高')
    wrapper.unmount()
  })

  it('已达目标（充电）：显示已充满', async () => {
    const wrapper = await mountWith({
      mode: 'charge',
      hours: 0,
      low_hours: 0,
      high_hours: 0,
      target_soc: 1,
      reason: '已达目标电量',
    })
    const text = wrapper.text()
    expect(text).toContain('电池已充满')
    expect(text).toContain('充电目标 100% 已完成')
    expect(text).not.toContain('不足 1 分钟')
    wrapper.unmount()
  })

  it('请求失败：展示错误与重试按钮，不展示 0', async () => {
    mocks.getEnergyForecast.mockRejectedValue(new Error('network down'))
    const wrapper = mount(BmsForecastCard, { props: { deviceId: 14, online: true } })
    await flushPromises()
    const text = wrapper.text()
    expect(text).toContain('电量预测获取失败')
    expect(text).toContain('network down')
    expect(text).not.toContain('不足 1 分钟')
    wrapper.unmount()
  })

  it('deviceId 为 null 时不发请求', async () => {
    const wrapper = mount(BmsForecastCard, { props: { deviceId: null, online: true } })
    await flushPromises()
    expect(mocks.getEnergyForecast).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})
