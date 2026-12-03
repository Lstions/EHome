// Package predict 提供 BMS 电量「还能用多久」与「还要充多久」的在线预测。
//
// # 为什么单独成包
//
// 预测是纯计算：输入一段 (时间, 剩余容量, 电流) 样本，输出一个时长与置信区间。
// 它不碰数据库、不碰设备、不依赖时钟之外的任何外部状态 —— 因此可以完全用真实
// 历史数据做离线回放验证，也就能把「算法准不准」变成可复现的测试，而不是靠
// 上线后观察用户抱怨。
//
// # 算法选择的依据（实测数据，非拍脑袋）
//
// 全部结论来自生产库 2026-11-06~12-01 共 24.8 天、211.8 万帧 BMS 原始数据的
// 回放验证（见 predict_validation_test.go）。关键发现：
//
//  1. 放电侧负载极稳（1 小时窗内电流变异系数中位 0.10），放电电流与 SOC 基本
//     无关，因此线性外推成立。**用中位数**而非均值：MAE 的最优预测是条件中位数，
//     实测均值与截尾均值都更差。
//
//  2. 曾尝试用「过去窗口统计量 × 校准因子」修正中位数对未来均值的系统性低估
//     （实测低估约 5%，k≈1.10）。**结论是不做校准**：加校准后 MAE 从 1.04 升到
//     1.29 %SOC —— 偏差修正引入的方差代价大于偏差收益。
//
//  3. 也尝试过用「时段负荷曲线」做先验混合（前向积分 I(τ)=w·I_local+(1-w)·I_profile），
//     两折交叉验证下与纯局部中位数差异落在折间方差内（±0.5 %SOC），不构成增益，
//     却引入对节点时区/经纬度配置的依赖。**因此不引入负荷曲线**，保持算法无配置依赖。
//
//  4. 充电侧与放电相反：充电功率由光伏驱动、呈阶梯跳变，**短窗口（15 分钟）均值**
//     明显优于中位数与长窗口 —— 需要快速跟随当前功率台阶。
//
//  5. 大误差几乎全部来自「工况切换」（放电中途开始充电），而非负载估计误差。
//     纯放电窗口 4 小时 MAE 仅 4.48 %SOC，含切换则达 27 %SOC。这属于行为不可预测性，
//     不是算法缺陷，因此本包的做法是：只对「当前工况持续」做外推，并在置信度上
//     如实反映随前瞻长度增长的不确定性。
package predict

import (
	"fmt"
	"math"
	"sort"
	"time"
)

// Mode 是当前电池的工况。
type Mode int

const (
	// ModeUnknown 表示样本不足以判断工况。
	ModeUnknown Mode = iota
	// ModeDischarge 表示净放电（电流为负）。
	ModeDischarge
	// ModeCharge 表示净充电（电流为正）。
	ModeCharge
	// ModeIdle 表示静置或电流在阈值以内，无法预测。
	ModeIdle
)

func (m Mode) String() string {
	switch m {
	case ModeDischarge:
		return "discharge"
	case ModeCharge:
		return "charge"
	case ModeIdle:
		return "idle"
	default:
		return "unknown"
	}
}

// Confidence 是预测结果的可信度分级。
type Confidence int

const (
	// ConfNone 表示结果不可用。
	ConfNone Confidence = iota
	// ConfLow 表示前瞻过长或样本质量一般，只能当粗略参考。
	ConfLow
	// ConfMedium 表示可用，但建议按小时级展示。
	ConfMedium
	// ConfHigh 表示精度较好（短前瞻且样本充分）。
	ConfHigh
)

func (c Confidence) String() string {
	switch c {
	case ConfLow:
		return "low"
	case ConfMedium:
		return "medium"
	case ConfHigh:
		return "high"
	default:
		return "none"
	}
}

// Sample 是一个时刻的电量读数。
//
// CurrentA 的符号约定与 BMS 一致：**负值=放电，正值=充电**。
// RemainAh 是 BMS 库仑计给出的剩余容量（Ah），不是百分比 —— 百分比只有 1% 分辨率，
// 在 98.7 Ah 的电池上等于 12.6 分钟的量化台阶，不足以支撑分钟级预测。
type Sample struct {
	TS       time.Time
	RemainAh float64
	CurrentA float64
}

// Config 是预测参数。零值不可用，请用 DefaultConfig 构造后按需覆盖。
type Config struct {
	// NominalAh 是电池标称容量（Ah），用于换算目标电量。
	NominalAh float64
	// TargetSOC 是放电预测的目标电量比例（0~1）。放电到该比例以下即视为「用完」。
	TargetSOC float64
	// ChargeTargetSOC 是充电预测的目标电量比例（0~1），通常为 1.0（充满）。
	ChargeTargetSOC float64
	// DischargeWin 是放电侧估计负载所用的回看窗口。
	//
	// 取 180 分钟：负载在 1 小时尺度上的自相关已衰减到 0.18，更长窗口等于在估计
	// 当前工况的「基础负载」而非瞬时值，这正是长前瞻外推需要的量。实测 180 分钟
	// 在 2/4/6 小时前瞻上与 60~240 分钟各档差异均在折间方差内，取中间值最稳。
	DischargeWin time.Duration
	// ChargeWin 是充电侧估计功率所用的回看窗口。
	//
	// 取 15 分钟：充电功率是阶梯跳变的，长窗口会把已经过去的低功率台阶平均进来，
	// 导致系统性低估当前充电速度。实测 15 分钟均值显著优于 30~120 分钟。
	ChargeWin time.Duration
	// ModeWin 是判定工况所用的回看窗口。
	ModeWin time.Duration
	// IdleThreshold 是工况判定的电流阈值（A，取绝对值）。
	IdleThreshold float64
	// MaxGap 是允许的最大采样间隔，超过则视为数据缺口，拒绝出值。
	MaxGap time.Duration
	// FallbackWin 是同向样本跨度不足时的回退窗口。
	//
	// 为什么需要：刚结束充电转入放电的头半小时里，DischargeWin 窗口内绝大部分
	// 是充电样本，放电中位数只用几分钟数据估出来，会系统性偏低 —— 实测导致
	// 高 SOC 时预测「还能用 15 小时」而实际只有 9 小时。回退到 24 小时窗口可以
	// 拿到前一晚同工况的负载，是这种情况下唯一有信息量的估计。
	FallbackWin time.Duration
	// MinSamples 是窗口内所需的最少样本数。
	MinSamples int
	// MinCoverage 是窗口内样本必须覆盖的最小时间比例（0~1）。
	MinCoverage float64
	// MaxDischargeHours 是放电预测允许输出的最长时长，超出即拒绝。
	//
	// 取 18 小时：实测放电段最长约 17.8 小时，更长的外推没有样本支撑。
	MaxDischargeHours float64
	// MaxChargeHours 是充电预测允许输出的最长时长，超出即拒绝。
	//
	// 取 5 小时：充电由光伏驱动，功率台阶随日照变化，超过 5 小时的外推实测
	// MAPE 超过 100%，给出去只会误导用户。
	MaxChargeHours float64
	// ChargeMinSOC 是允许做充电预测的最低电量比例。
	//
	// 取 0.30：低于 30% 时充电电流往往只是微弱涓流（实测 0~10% 区间的充电电流
	// 中位仅 1.66 A），线性外推会得出几十小时的荒谬结果。实测该区间 MAE 达
	// 3~7 小时，无论用均值、分位数还是最大值都救不回来 —— 因此直接拒绝，
	// 由上层展示「日照不足，暂无法估计」。
	ChargeMinSOC float64
}

// DefaultConfig 返回基于生产数据实测标定的默认参数。
func DefaultConfig(nominalAh float64) Config {
	return Config{
		NominalAh:         nominalAh,
		TargetSOC:         0.10,
		ChargeTargetSOC:   1.0,
		DischargeWin:      180 * time.Minute,
		ChargeWin:         15 * time.Minute,
		ModeWin:           10 * time.Minute,
		IdleThreshold:     1.0,
		MaxGap:            3 * time.Minute,
		FallbackWin:       24 * time.Hour,
		MinSamples:        5,
		MinCoverage:       0.6,
		MaxDischargeHours: 18,
		MaxChargeHours:    5,
		ChargeMinSOC:      0.30,
	}
}

// Estimate 是一次预测的结果。
type Estimate struct {
	// Valid 为 false 时其余字段无意义，Reason 说明原因。
	Valid bool
	// Mode 是本次预测所依据的工况。
	Mode Mode
	// Hours 是预计还需多少小时到达目标。
	Hours float64
	// LowHours / HighHours 是置信区间（约为 ±1 个标准差的经验带宽）。
	LowHours  float64
	HighHours float64
	// RateA 是本次使用的等效电流（A，带符号）。
	RateA float64
	// RemainAh 是距目标还差的电量（Ah，非负）。
	RemainAh float64
	// TargetAt 是预计到达目标的时刻。
	TargetAt time.Time
	// Confidence 是可信度分级。
	Confidence Confidence
	// Reason 在 Valid 为 false 时说明拒绝原因；有效时可为空。
	Reason string
}

// 经验不确定度模型：σ(h) = k · h^p，单位为小时。
//
// 参数由生产数据两折交叉验证的轨迹误差拟合而来（纯工况窗口）：
//
//	放电: 1/2/4/6 小时 MAE = 1.08/2.20/4.48/6.91 %SOC
//	      → 折合 14/28/56/87 分钟 → 近似线性，k=0.235, p=1.0
//	充电: 1/2/4 小时 MAE = 4.40/11.10/28.28 %SOC
//	      → 折合 19/47/120 分钟 → 超线性，k=0.32, p=1.32
//
// 用 MAE 而不是标准差作为带宽依据：MAE 是可复现的验收指标，且与用户感知的
// 「大概差多久」量级一致。带宽给 ±1 个 MAE，实际覆盖约 6~7 成情况。
const (
	dischargeSigmaK = 0.235
	dischargeSigmaP = 1.0
	chargeSigmaK    = 0.32
	chargeSigmaP    = 1.32
)

// UncertaintyHours 返回给定时长与工况下的经验不确定度（小时）。
func UncertaintyHours(hours float64, mode Mode) float64 {
	if hours <= 0 {
		return 0
	}
	switch mode {
	case ModeDischarge:
		return dischargeSigmaK * math.Pow(hours, dischargeSigmaP)
	case ModeCharge:
		return chargeSigmaK * math.Pow(hours, chargeSigmaP)
	default:
		return 0
	}
}

// Predict 依据样本预测到达目标电量所需的时长。
//
// samples 可以乱序、可以包含 now 之后的样本（会被忽略）；函数不修改入参。
// **建议传入最近 24 小时的样本**：刚切换工况时主窗口内同向样本不足，函数会
// 回退到 24 小时窗口取前一周期同工况的负载；若历史不足则只能拒绝出值。
//
// 返回的 Estimate.Valid 为 false 时表示当前不适合出值（工况不明、样本不足、
// 存在数据缺口、已到目标、超出可预测范围等），调用方应展示「--」而不是猜测。
func Predict(samples []Sample, now time.Time, cfg Config) Estimate {
	if cfg.NominalAh <= 0 {
		return Estimate{Reason: "标称容量无效"}
	}
	if cfg.TargetSOC <= 0 || cfg.TargetSOC > 1 {
		return Estimate{Reason: "目标电量比例无效"}
	}

	// 只保留 now 及之前的样本，按时间升序。调用方可能传入乱序缓冲。
	hist := make([]Sample, 0, len(samples))
	for _, s := range samples {
		if s.TS.After(now) {
			continue
		}
		hist = append(hist, s)
	}
	if len(hist) == 0 {
		return Estimate{Reason: "无可用样本"}
	}
	sort.Slice(hist, func(i, j int) bool { return hist[i].TS.Before(hist[j].TS) })

	latest := hist[len(hist)-1]

	// 工况判定：看最近 ModeWin 内的样本，要求同向样本占绝对多数。
	// 用占比而非「最后一帧的符号」是为了抗单帧毛刺（BMS 偶发 0 值或反号）。
	mode := detectMode(hist, now, cfg)
	switch mode {
	case ModeIdle:
		return Estimate{Mode: mode, Reason: "电池静置，电流过小，无法预测"}
	case ModeUnknown:
		return Estimate{Mode: mode, Reason: "工况不明或样本不足"}
	}

	win := cfg.DischargeWin
	sign := -1.0
	if mode == ModeCharge {
		// 低电量时的充电速率是涓流，外推会给出几十小时的荒谬值。
		// 实测该区间无论用均值/分位数/最大值都无法把 MAE 压到可接受范围，
		// 所以宁可不给数字。
		if cfg.ChargeMinSOC > 0 {
			if soc := latest.RemainAh / cfg.NominalAh; soc < cfg.ChargeMinSOC {
				return Estimate{Mode: mode, Reason: fmt.Sprintf(
					"电量过低（%.0f%% < %.0f%%），充电速率不稳定，暂不预测",
					soc*100, cfg.ChargeMinSOC*100)}
			}
		}
		win = cfg.ChargeWin
		sign = 1.0
	}

	rate, usedFallback, err := estimateRate(hist, now, win, sign, cfg)
	if err != nil {
		return Estimate{Mode: mode, Reason: err.Error()}
	}
	if math.Abs(rate) < 1e-9 {
		return Estimate{Mode: mode, Reason: "等效电流为零"}
	}

	targetAh := cfg.NominalAh * cfg.TargetSOC
	var remain float64
	if mode == ModeDischarge {
		remain = latest.RemainAh - targetAh
	} else {
		remain = cfg.NominalAh*cfg.ChargeTargetSOC - latest.RemainAh
	}
	if remain <= 0 {
		return Estimate{
			Mode: mode, Valid: true, Hours: 0, LowHours: 0, HighHours: 0,
			RateA: rate, RemainAh: 0, TargetAt: now, Confidence: ConfHigh,
			Reason: "已达目标电量",
		}
	}

	hours := remain / math.Abs(rate)

	// 超出可预测范围直接拒绝，而不是给一个低可信度的数字。
	// 理由：一个「预计 38 小时充满」的数值，即使标注了低可信度，用户仍会记住它。
	// 拒绝出值迫使上层展示「暂无法估计」，这在语义上是正确的。
	limit := cfg.MaxDischargeHours
	if mode == ModeCharge {
		limit = cfg.MaxChargeHours
	}
	if limit > 0 && hours > limit {
		return Estimate{Mode: mode, Reason: fmt.Sprintf(
			"预计 %.1f 小时超出可预测范围（上限 %.0f 小时）", hours, limit)}
	}

	sigma := UncertaintyHours(hours, mode)

	est := Estimate{
		Valid:      true,
		Mode:       mode,
		Hours:      hours,
		LowHours:   math.Max(0, hours-sigma),
		HighHours:  hours + sigma,
		RateA:      rate,
		RemainAh:   remain,
		TargetAt:   now.Add(time.Duration(hours * float64(time.Hour))),
		Confidence: gradeConfidence(hours, sigma),
	}
	// 回退窗口的估计来自更早的工况，不能给最高可信度。
	if usedFallback && est.Confidence > ConfMedium {
		est.Confidence = ConfMedium
	}
	return est
}

// estimateRate 估计指定工况下的等效电流。
//
// 先用主窗口；若同向样本跨度不足（典型场景：刚结束充电转入放电，主窗口里
// 绝大部分是充电样本），回退到 FallbackWin 取前一晚同工况的负载。
// 回退得到的估计信息量更弱，调用方应据此压低可信度。
func estimateRate(hist []Sample, now time.Time, primary time.Duration, sign float64, cfg Config) (float64, bool, error) {
	primarySpan := time.Duration(float64(primary) * cfg.MinCoverage)
	rate, err := rateInWindow(hist, now, primary, primarySpan, sign, cfg)
	if err == nil {
		return rate, false, nil
	}
	if cfg.FallbackWin > primary {
		if r2, e2 := rateInWindow(hist, now, cfg.FallbackWin, 30*time.Minute, sign, cfg); e2 == nil {
			return r2, true, nil
		}
	}
	return 0, false, err
}

// rateInWindow 在 [now-w, now] 内按工况估计等效电流，要求同向样本跨度 >= minSpan。
func rateInWindow(hist []Sample, now time.Time, w, minSpan time.Duration, sign float64, cfg Config) (float64, error) {
	from := now.Add(-w)
	seg := make([]Sample, 0, 64)
	for _, s := range hist {
		if !s.TS.Before(from) {
			seg = append(seg, s)
		}
	}
	if len(seg) < cfg.MinSamples {
		return 0, fmt.Errorf("窗口样本不足（%d < %d）", len(seg), cfg.MinSamples)
	}

	// 缺口：窗口内任何相邻样本间隔超限都拒绝。
	// 生产数据 25 天里有 5 处缺口（最长 267 分钟），跨缺口平均会把两段不同工况
	// 的负载混在一起，产出一个「看起来合理但完全错」的估计。
	for i := 1; i < len(seg); i++ {
		if seg[i].TS.Sub(seg[i-1].TS) > cfg.MaxGap {
			return 0, fmt.Errorf("窗口内存在数据缺口（%s）",
				seg[i].TS.Sub(seg[i-1].TS).Round(time.Second))
		}
	}

	// 只取与工况同向的样本：反向样本属于切换过程，混进来会拉平台阶。
	vals := make([]float64, 0, len(seg))
	var first, last time.Time
	for _, s := range seg {
		if sign < 0 && s.CurrentA < -cfg.IdleThreshold {
			vals = append(vals, s.CurrentA)
			if first.IsZero() {
				first = s.TS
			}
			last = s.TS
		}
		if sign > 0 && s.CurrentA > cfg.IdleThreshold {
			vals = append(vals, s.CurrentA)
			if first.IsZero() {
				first = s.TS
			}
			last = s.TS
		}
	}
	if len(vals) < cfg.MinSamples {
		return 0, fmt.Errorf("同向样本不足（%d < %d）", len(vals), cfg.MinSamples)
	}

	// 跨度检查：只看样本条数不够。刚切换工况时可能有一百个样本，但只铺开几分钟，
	// 中位数被切换瞬间的瞬态主导 —— 实测会让高 SOC 的放电预测偏长约 70%。
	span := last.Sub(first)
	if span < minSpan {
		return 0, fmt.Errorf("同向样本跨度不足（%s < %s）",
			span.Round(time.Second), minSpan.Round(time.Second))
	}

	if sign > 0 {
		return mean(vals), nil
	}
	return median(vals), nil
}

// detectMode 依据最近 ModeWin 的样本判定工况。
func detectMode(hist []Sample, now time.Time, cfg Config) Mode {
	from := now.Add(-cfg.ModeWin)
	var dis, chg, total int
	for i := len(hist) - 1; i >= 0; i-- {
		s := hist[i]
		if s.TS.Before(from) {
			break
		}
		total++
		switch {
		case s.CurrentA < -cfg.IdleThreshold:
			dis++
		case s.CurrentA > cfg.IdleThreshold:
			chg++
		}
	}
	if total < cfg.MinSamples {
		return ModeUnknown
	}
	// 要求同向占比 >= 0.8，避免切换瞬间的混合窗口被误判。
	if float64(dis) >= 0.8*float64(total) {
		return ModeDischarge
	}
	if float64(chg) >= 0.8*float64(total) {
		return ModeCharge
	}
	if dis == 0 && chg == 0 {
		return ModeIdle
	}
	return ModeUnknown
}

// gradeConfidence 按**绝对**不确定度分级。
//
// 为什么不用相对不确定度（σ/h）：本包的不确定度模型是 σ=k·h^p，放电侧 p=1，
// 相对值恒等于 k，永远不会降级 —— 那等于没分级。真正决定「这个数字能不能信」
// 的是绝对带宽：用户看到「还剩 8 小时」，±30 分钟和 ±3 小时是两回事。
//
// 阈值取自实测：放电 σ(4h)=0.94h、σ(8h)=1.88h；充电 σ(2h)=0.80h、σ(4h)=2.0h。
// 即放电在 4 小时内可用、充电在 2 小时内可用，与回放结论一致。
func gradeConfidence(hours, sigma float64) Confidence {
	if hours <= 0 {
		return ConfHigh
	}
	switch {
	case sigma <= 0.5:
		return ConfHigh
	case sigma <= 1.5:
		return ConfMedium
	default:
		return ConfLow
	}
}

func median(v []float64) float64 {
	c := make([]float64, len(v))
	copy(c, v)
	sort.Float64s(c)
	n := len(c)
	if n == 0 {
		return 0
	}
	if n%2 == 1 {
		return c[n/2]
	}
	return (c[n/2-1] + c[n/2]) / 2
}

func mean(v []float64) float64 {
	if len(v) == 0 {
		return 0
	}
	var s float64
	for _, x := range v {
		s += x
	}
	return s / float64(len(v))
}
