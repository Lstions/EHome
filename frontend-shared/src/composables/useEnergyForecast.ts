/**
 * useEnergyForecast —— 电量预测的取数与轮询。
 *
 * 为什么不复用 useRealtimeData：实时层消费的是 WebSocket 推送的**设备上报字段**，
 * 而电量预测是服务端基于 24 小时历史算出来的**派生结果**，没有对应的 WS 通道。
 * 硬塞进实时层会让"哪些字段来自设备"这件事变模糊，排障时无法区分。
 *
 * 轮询周期的依据：算法窗口是 15~180 分钟，结果本身分钟级变化。60 秒刷新一次
 * 既能跟上状态变化，又不会让一个几乎不变的数字频繁触发重渲染。
 *
 * 离线即停：设备离线时预测没有意义（主窗口取不到新样本），继续每秒/每分钟
 * 打一个必然返回"数据已过期"的请求纯属浪费。离线只停表、**不清结果** ——
 * 卡片会走离线分支，恢复在线时立即刷新一次，首屏不用再闪骨架。
 */
import { onUnmounted, ref, watch, type Ref } from 'vue'
// 走 barrel 里的合并出口：与其余调用点保持同一写法，不单独引域文件。
import { edgeDeviceApi, type EnergyForecast } from '@/api/edgeDevice'

/** 轮询间隔。与后端 rollup 的分钟粒度对齐，不需要更快。 */
export const ENERGY_FORECAST_POLL_MS = 60_000

/**
 * @param deviceId 设备 id；null 表示设备尚未加载，不取数。
 * @param online   设备在线状态（可选）。传了就按它暂停/恢复轮询；
 *                 不传则维持旧的「只要 id 存在就轮询」行为。
 */
export function useEnergyForecast(
  deviceId: Ref<number | null>,
  online?: Ref<boolean>,
) {
  const data = ref<EnergyForecast | null>(null)
  const loading = ref(false)
  const error = ref<string | null>(null)

  let timer: ReturnType<typeof setInterval> | null = null
  // generation 用来丢弃"设备已切换/组件已卸载"后才返回的响应，
  // 否则快速切设备时旧设备的预测会盖掉新设备的。
  let generation = 0

  function stop() {
    if (timer !== null) {
      clearInterval(timer)
      timer = null
    }
  }

  function shouldPoll(): boolean {
    if (deviceId.value === null || deviceId.value === undefined) return false
    if (online && !online.value) return false
    return true
  }

  async function refresh() {
    const id = deviceId.value
    if (id === null || id === undefined) {
      data.value = null
      loading.value = false
      return
    }
    const gen = ++generation
    loading.value = true
    try {
      const res = await edgeDeviceApi.getEnergyForecast(id)
      if (gen !== generation) return
      data.value = res
      error.value = null
    } catch (e) {
      if (gen !== generation) return
      error.value = e instanceof Error ? e.message : String(e)
    } finally {
      if (gen === generation) loading.value = false
    }
  }

  function start() {
    stop()
    if (!shouldPoll()) return
    void refresh()
    timer = setInterval(() => {
      void refresh()
    }, ENERGY_FORECAST_POLL_MS)
  }

  /** 依据「设备 id + 在线状态」重新编排轮询。 */
  function sync() {
    generation++
    error.value = null
    const id = deviceId.value
    if (id === null || id === undefined) {
      stop()
      data.value = null
      loading.value = false
      return
    }
    if (online && !online.value) {
      stop()
      loading.value = false
      return
    }
    start()
  }

  watch(
    deviceId,
    () => {
      data.value = null
      sync()
    },
    { immediate: true },
  )
  // 只在调用方提供 online 时才订阅：不传的调用点（含既有测试）行为不变。
  if (online) watch(online, () => sync())

  onUnmounted(stop)

  return { data, loading, error, refresh, stop }
}
