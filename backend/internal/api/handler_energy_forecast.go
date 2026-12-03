package api

import (
	"context"
	"errors"
	"fmt"
	"math"
	"net/http"
	"strconv"
	"time"

	"ehome/backend/internal/datalifecycle"
	"ehome/backend/internal/models"
	"ehome/backend/internal/predict"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// 电量预测端点：把 predict 包接到 HTTP 上。
//
// ==================== 为什么数据源选 rollup 而不是原始帧（2026-12-01）====================
//
// 预测需要最近 24 小时的历史（工况刚切换时要回退到前一周期同工况的负载）。原始帧
// 在 1 Hz 下是 86,400 行/天，而 telemetry 解码路径有 MaxDecodeFrames(32768) 与
// frameDecodeMaxWindow 两道护栏 —— 24 小时根本解不出来，会被判「未覆盖」返回空。
//
// telemetry_rollup_1m 正好是 1,440 行/天，且 RollupFieldStat 直接给了 Avg / Last：
//   · current 用 Avg（分钟均值）—— 预测要的是"这段时间平均在放多少电"，不是某一秒的快照；
//   · remaining_capacity 用 Last（分钟末值）—— 状态量要的是"此刻剩多少"。
//
// 实测生产 device 14 最近 24 小时有 1,439 个分钟桶（覆盖率 99.9%），足够。
//
// 代价：分钟级粒度比 1 Hz 粗。但预测窗口是 15~180 分钟，分钟粒度不影响中位数/均值的
// 估计精度（回放验证就是用分钟级序列做的，验收指标直接适用）。

const (
	// energyForecastLookback 是预测所需的回看窗口。
	//
	// 24 小时不是随手取的：predict 包在工况刚切换时（典型场景：刚充完电转入放电，
	// 主窗口里几乎全是充电样本）会回退到 24 小时窗口取前一周期同工况的负载。
	// 给不足 24 小时，这个回退分支就永远不会生效，高 SOC 时段的预测会退回
	// 「偏长 70%」的旧缺陷。
	energyForecastLookback = 24 * time.Hour
	// energyForecastStale 是判定数据过期的阈值。
	//
	// 超过它就不再出值：预测的主语是"当前状态"，拿十分钟前的数据算出来的
	// "还剩 8 小时"是错的，而且错得看不出来（数字看起来完全合理）。
	energyForecastStale = 10 * time.Minute
)

// EnergyForecastResponse 是 GET /edge-devices/:id/energy-forecast 的响应体。
//
// 契约要点：**Available=false 时前端必须展示 Reason，而不是把 0 当成"马上就没了"**。
// 因此 Hours 等数值字段在不可用时一律为 0 且不带 omitempty —— 让前端能靠
// Available 一个字段决定渲染分支，不必猜哪些字段"可能不存在"。
type EnergyForecastResponse struct {
	DeviceID uint `json:"device_id"`
	// Available 表示本次预测是否可用。false 时只有 Reason 有意义。
	Available bool   `json:"available"`
	Mode      string `json:"mode"`
	// Hours 是预计到达目标电量还需的小时数。
	Hours float64 `json:"hours"`
	// LowHours / HighHours 是经验置信区间（±1 个 MAE）。
	LowHours  float64 `json:"low_hours"`
	HighHours float64 `json:"high_hours"`
	// TargetAt 是预计到达目标的绝对时刻；不可用时为 nil。
	TargetAt *time.Time `json:"target_at"`
	// TargetSOC 是本次预测的目标电量比例（0~1）。放电默认 0.10，充电为 1.0。
	TargetSOC float64 `json:"target_soc"`
	// RateA 是本次使用的等效电流（A，负=放电 正=充电）。
	RateA float64 `json:"rate_a"`
	// RemainAh 是距目标还差的电量（Ah）。
	RemainAh float64 `json:"remain_ah"`
	// Confidence 是可信度分级：high / medium / low / none。
	//
	// 前端必须按它决定文案强度：low 时加"仅供参考"，none 时不出数字。
	// 实测精度：high/medium 区间 MAE 0.298 小时，low 区间 1.487 小时。
	Confidence string `json:"confidence"`
	// Reason 在 Available=false 时说明原因，可直接展示给用户。
	Reason string `json:"reason"`
	// Samples 是参与本次预测的样本数，用于排障。
	Samples int `json:"samples"`
	// GeneratedAt 是服务端生成时刻，前端据此判断新鲜度。
	GeneratedAt time.Time `json:"generated_at"`
}

// registerEnergyForecastRoutes 注册电量预测端点。
//
// 只注册 GET ⇒ 同路径的 POST/PUT/DELETE 由 gin 返 405，是协议层的只读保证。
func registerEnergyForecastRoutes(v1 *gin.RouterGroup, db *gorm.DB) {
	v1.GET("/edge-devices/:id/energy-forecast", getEnergyForecastHandler(db))
}

func getEnergyForecastHandler(db *gorm.DB) gin.HandlerFunc {
	return func(c *gin.Context) {
		id64, err := strconv.ParseUint(c.Param("id"), 10, 32)
		if err != nil {
			Error(c, http.StatusBadRequest, "invalid device id")
			return
		}
		deviceID := uint(id64)
		ctx := c.Request.Context()

		// 先确认设备存在：否则不存在的 id 会拿到一个「没有数据」的 200，
		// 前端分不清"设备不存在"和"设备在但没上报"。
		var dev models.EdgeDevice
		if err := db.WithContext(ctx).Select("id").First(&dev, deviceID).Error; err != nil {
			if errors.Is(err, gorm.ErrRecordNotFound) {
				Error(c, http.StatusNotFound, "edge device not found")
				return
			}
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}

		resp, err := buildEnergyForecast(ctx, db, deviceID, time.Now().UTC())
		if err != nil {
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}
		Success(c, resp)
	}
}

// buildEnergyForecast 组装一次预测。返回的 error 只表示**基础设施故障**
// （查询失败）；数据层面的"没法预测"走 Available=false + Reason。
func buildEnergyForecast(ctx context.Context, db *gorm.DB, deviceID uint, now time.Time) (EnergyForecastResponse, error) {
	out := EnergyForecastResponse{
		DeviceID:    deviceID,
		GeneratedAt: now,
		// Mode 在算出工况前一律是 "unknown"：空字符串不符合前端
		// ForecastMode 联合类型，前端任何按 mode 分支的渲染都会落到
		// "未命中" 的隐式分支上（例如标题为空）。提前给一个合法的
		// 零值，契约就从"可能是残缺对象"变成"一定是完整对象"。
		Mode:       predict.ModeUnknown.String(),
		Confidence: predict.ConfNone.String(),
	}
	from := now.Add(-energyForecastLookback)

	// 标称容量是预测的分母，缺了就没法把 Ah 换算成"还剩多久"。
	_, nomStats, _, err := datalifecycle.ReadRollupStats(ctx, db, deviceID, "nominal_capacity", from, now)
	if err != nil {
		return out, fmt.Errorf("read nominal_capacity: %w", err)
	}
	if len(nomStats) == 0 {
		out.Reason = "该设备未上报标称容量，不支持电量预测"
		return out, nil
	}
	nominal := nomStats[len(nomStats)-1].Last
	if nominal <= 0 {
		out.Reason = "标称容量无效，不支持电量预测"
		return out, nil
	}

	curBuckets, curStats, _, err := datalifecycle.ReadRollupStats(ctx, db, deviceID, "current", from, now)
	if err != nil {
		return out, fmt.Errorf("read current: %w", err)
	}
	rcBuckets, rcStats, _, err := datalifecycle.ReadRollupStats(ctx, db, deviceID, "remaining_capacity", from, now)
	if err != nil {
		return out, fmt.Errorf("read remaining_capacity: %w", err)
	}

	// 两个字段的分钟桶不一定一一对应（某分钟可能只解析出其中一个字段），
	// 因此按桶时间戳做交集，而不是按下标硬对齐。
	curByBucket := make(map[int64]float64, len(curBuckets))
	for i, b := range curBuckets {
		curByBucket[b.Unix()] = curStats[i].Avg
	}
	samples := make([]predict.Sample, 0, len(rcBuckets))
	for i, b := range rcBuckets {
		cur, ok := curByBucket[b.Unix()]
		if !ok {
			continue
		}
		samples = append(samples, predict.Sample{
			TS:       b,
			RemainAh: rcStats[i].Last,
			CurrentA: cur,
		})
	}
	if len(samples) == 0 {
		out.Reason = "该设备最近 24 小时没有可用的电量与电流数据"
		return out, nil
	}

	last := samples[len(samples)-1]
	if age := now.Sub(last.TS); age > energyForecastStale {
		out.Reason = fmt.Sprintf("数据已过期（最近一次上报在 %d 分钟前）", int(age.Minutes()))
		return out, nil
	}

	cfg := predict.DefaultConfig(nominal)
	est := predict.Predict(samples, now, cfg)

	out.Samples = len(samples)
	out.Mode = est.Mode.String()
	out.Confidence = est.Confidence.String()
	// Reason 在**有效**结果里也可能有值：唯一的情况是「已达目标电量」
	// （Predict 返回 Valid=true、Hours=0、Reason="已达目标电量"）。
	// 透传给前端，才能把"已到目标"与"马上就到（0.00 小时）"分开；
	// 否则前端只能看到 hours=0，渲染成"不足 1 分钟"——语义正好相反。
	out.Reason = est.Reason
	out.TargetSOC = cfg.TargetSOC
	if est.Mode == predict.ModeCharge {
		out.TargetSOC = cfg.ChargeTargetSOC
	}
	if !est.Valid {
		return out, nil
	}

	targetAt := est.TargetAt
	out.Available = true
	out.Hours = roundTo(est.Hours, 2)
	out.LowHours = roundTo(est.LowHours, 2)
	out.HighHours = roundTo(est.HighHours, 2)
	out.RateA = roundTo(est.RateA, 2)
	out.RemainAh = roundTo(est.RemainAh, 2)
	out.TargetAt = &targetAt
	return out, nil
}

// roundTo 保留 n 位小数。返回值用于 JSON 展示，不参与后续计算。
func roundTo(v float64, n int) float64 {
	if math.IsNaN(v) || math.IsInf(v, 0) {
		return 0
	}
	p := math.Pow(10, float64(n))
	return math.Round(v*p) / p
}
