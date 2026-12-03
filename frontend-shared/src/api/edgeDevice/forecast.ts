/**
 * 边缘设备**电量预测域**。
 *
 * 边界：只负责 GET /edge-devices/:id/energy-forecast 这一条只读取数。
 * 预测算法本身在服务端（backend/internal/predict），前端不做任何估算 ——
 * 一旦前端也自己算一遍，两边口径必然漂移，用户会看到两个不同的"还剩多久"。
 */
import client, { type ApiEnvelope } from '../client'

/** 与后端 predict.Confidence 同域。 */
export type ForecastConfidence = 'high' | 'medium' | 'low' | 'none'

/** 与后端 predict.Mode 同域。 */
export type ForecastMode = 'discharge' | 'charge' | 'idle' | 'unknown'

/**
 * 服务端返回的电量预测。
 *
 * 契约要点：`available=false` 时只有 `reason` 有意义，其余数值字段一律为 0。
 * 因此渲染前**必须先判 available**，不能拿 hours=0 去格式化 —— 那会显示
 * "不足 1 分钟"，与"无法预测"是完全相反的意思。
 */
export interface EnergyForecast {
  device_id: number
  /** 本次预测是否可用。false 时只有 reason 有意义。 */
  available: boolean
  mode: ForecastMode
  /** 预计到达目标还需的小时数。 */
  hours: number
  /** 经验置信区间下界（小时）。 */
  low_hours: number
  /** 经验置信区间上界（小时）。 */
  high_hours: number
  /** 预计到达目标的绝对时刻（RFC3339）；不可用时为 null。 */
  target_at: string | null
  /** 本次预测的目标电量比例（0~1）：放电默认 0.10，充电为 1.0。 */
  target_soc: number
  /** 本次使用的等效电流（A，负=放电 正=充电）。 */
  rate_a: number
  /** 距目标还差的电量（Ah）。 */
  remain_ah: number
  /** 可信度：high / medium / low / none。前端据此决定文案强度。 */
  confidence: ForecastConfidence
  /** 不可用时的原因，可直接展示。 */
  reason: string
  /** 参与预测的样本数（排障用）。 */
  samples: number
  /** 服务端生成时刻（RFC3339）。 */
  generated_at: string
}

export const forecastApi = {
  /**
   * 取某台设备当前的电量预测。
   *
   * 为什么不用实时流（WebSocket）：预测需要 24 小时历史做回退估计，是**服务端
   * 计算**的结果，不是设备上报的字段。它的更新频率天然是分钟级（算法窗口 15~180
   * 分钟），走 WS 推反而会让前端每秒重渲染一个几乎不变的数字。
   */
  async getEnergyForecast(id: number): Promise<EnergyForecast> {
    const response = await client.get<unknown, ApiEnvelope<EnergyForecast>>(
      `/api/v1/edge-devices/${id}/energy-forecast`,
    )
    return response.data
  },
}
