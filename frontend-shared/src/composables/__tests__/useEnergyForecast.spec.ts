import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { defineComponent, h, nextTick, ref } from 'vue'
import { mount } from '@vue/test-utils'

const mocks = vi.hoisted(() => ({ getEnergyForecast: vi.fn() }))

vi.mock('@/api/edgeDevice', () => ({
  edgeDeviceApi: { getEnergyForecast: mocks.getEnergyForecast },
}))

import { useEnergyForecast, ENERGY_FORECAST_POLL_MS } from '../useEnergyForecast'

/**
 * 轮询编排契约。
 *
 * 三件事必须由测试钉住，靠读代码看不出来：
 *   1. 在线时 60 秒一次（不是 1 秒 —— 预测窗口是分钟级，快刷只是重渲染）；
 *   2. 离线**停表**（否则设备掉线的几分钟里持续打"数据已过期"的请求）；
 *   3. 恢复在线**立即**取一次（等 60 秒会让用户以为按钮没反应）。
 */
function makeForecast() {
  return {
    device_id: 14,
    available: true,
    mode: 'discharge',
    hours: 8,
    low_hours: 7,
    high_hours: 9,
    target_at: new Date().toISOString(),
    target_soc: 0.1,
    rate_a: -5,
    remain_ah: 40,
    confidence: 'medium',
    reason: '',
    samples: 240,
    generated_at: new Date().toISOString(),
  }
}

function mountComposable(initialId: number | null = 14, initialOnline = true) {
  const deviceId = ref<number | null>(initialId)
  const online = ref(initialOnline)
  const Host = defineComponent({
    setup() {
      useEnergyForecast(deviceId, online)
      return () => h('div')
    },
  })
  const wrapper = mount(Host)
  return { wrapper, deviceId, online }
}

describe('useEnergyForecast', () => {
  beforeEach(() => {
    mocks.getEnergyForecast.mockReset()
    mocks.getEnergyForecast.mockResolvedValue(makeForecast())
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('在线：挂载即取数，之后每 60 秒一次', async () => {
    vi.useFakeTimers()
    const { wrapper } = mountComposable()

    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(ENERGY_FORECAST_POLL_MS)
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(2)
    await vi.advanceTimersByTimeAsync(ENERGY_FORECAST_POLL_MS)
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(3)

    wrapper.unmount()
  })

  it('离线暂停轮询，恢复在线立即刷新', async () => {
    vi.useFakeTimers()
    const { wrapper, online } = mountComposable()
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(1)

    online.value = false
    await nextTick()
    await vi.advanceTimersByTimeAsync(ENERGY_FORECAST_POLL_MS * 3)
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(1)

    online.value = true
    await nextTick()
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(2)

    wrapper.unmount()
  })

  it('deviceId 为 null 不取数，切换设备后立即取一次', async () => {
    vi.useFakeTimers()
    const { wrapper, deviceId } = mountComposable(null)

    expect(mocks.getEnergyForecast).not.toHaveBeenCalled()
    deviceId.value = 14
    await nextTick()
    expect(mocks.getEnergyForecast).toHaveBeenCalledWith(14)

    wrapper.unmount()
  })

  it('卸载后停止轮询（不留下野定时器）', async () => {
    vi.useFakeTimers()
    const { wrapper } = mountComposable()
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(1)

    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(ENERGY_FORECAST_POLL_MS * 3)
    expect(mocks.getEnergyForecast).toHaveBeenCalledTimes(1)
  })
})
