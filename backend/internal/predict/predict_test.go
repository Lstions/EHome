package predict

import (
	"math"
	"strings"
	"testing"
	"time"
)

func ts(min int) time.Time {
	base := time.Date(2026, 12, 1, 20, 0, 0, 0, time.UTC)
	return base.Add(time.Duration(min) * time.Minute)
}

// mkSamples 构造一段等间隔样本。
func mkSamples(n int, stepMin int, rc0, rcStep, cur float64) []Sample {
	out := make([]Sample, 0, n)
	for i := 0; i < n; i++ {
		out = append(out, Sample{
			TS:       ts(i * stepMin),
			RemainAh: rc0 + rcStep*float64(i),
			CurrentA: cur,
		})
	}
	return out
}

func TestMedian(t *testing.T) {
	cases := []struct {
		in   []float64
		want float64
	}{
		{[]float64{1}, 1},
		{[]float64{3, 1, 2}, 2},
		{[]float64{4, 1, 3, 2}, 2.5},
		{[]float64{-5, -5, -5}, -5},
		{nil, 0},
	}
	for _, c := range cases {
		if got := median(c.in); got != c.want {
			t.Errorf("median(%v)=%v, want %v", c.in, got, c.want)
		}
	}
}

func TestMean(t *testing.T) {
	if got := mean([]float64{1, 2, 3}); got != 2 {
		t.Errorf("mean=%v want 2", got)
	}
	if got := mean(nil); got != 0 {
		t.Errorf("mean(nil)=%v want 0", got)
	}
}

// 恒流放电：剩余 60 Ah、电流 -5 A、目标 10%（9.87 Ah）→ (60-9.87)/5 = 10.026 h
func TestPredictDischargeConstant(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(200, 1, 60, 0, -5)
	now := s[len(s)-1].TS
	got := Predict(s, now, cfg)

	if !got.Valid {
		t.Fatalf("expected valid, reason=%q", got.Reason)
	}
	if got.Mode != ModeDischarge {
		t.Fatalf("mode=%v want discharge", got.Mode)
	}
	want := (60.0 - 9.87) / 5.0
	if math.Abs(got.Hours-want) > 1e-6 {
		t.Errorf("hours=%.6f want %.6f", got.Hours, want)
	}
	if got.LowHours > got.Hours || got.HighHours < got.Hours {
		t.Errorf("bad band: low=%.3f h=%.3f high=%.3f", got.LowHours, got.Hours, got.HighHours)
	}
	// 10 小时前瞻必须被标为低可信度：σ=0.235×10≈2.4h，这个数字只能当粗略参考。
	// 若这里返回 High，说明可信度分级失效（用户会被一个 ±2.4 小时的数字误导）。
	if got.Confidence != ConfLow {
		t.Errorf("confidence=%v want low for 10h horizon", got.Confidence)
	}
}

// 短前瞻必须给出高可信度，否则前端会把可靠结果也标成「仅供参考」。
func TestPredictDischargeShortHorizonHighConfidence(t *testing.T) {
	cfg := DefaultConfig(98.7)
	// 剩余 14 Ah、目标 9.87 Ah、电流 -5 A → 0.83 h，σ≈0.19h → High
	s := mkSamples(200, 1, 14, 0, -5)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if !got.Valid {
		t.Fatalf("expected valid, reason=%q", got.Reason)
	}
	if got.Confidence != ConfHigh {
		t.Errorf("confidence=%v want high for 0.83h horizon (σ=%.2f)", got.Confidence, got.HighHours-got.Hours)
	}
}

// 恒流充电：剩余 50 Ah、电流 +20 A、目标 100%（98.7 Ah）→ 48.7/20 = 2.435 h
func TestPredictChargeConstant(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(40, 1, 50, 0, 20)
	now := s[len(s)-1].TS
	got := Predict(s, now, cfg)

	if !got.Valid {
		t.Fatalf("expected valid, reason=%q", got.Reason)
	}
	if got.Mode != ModeCharge {
		t.Fatalf("mode=%v want charge", got.Mode)
	}
	want := (98.7 - 50.0) / 20.0
	if math.Abs(got.Hours-want) > 1e-6 {
		t.Errorf("hours=%.6f want %.6f", got.Hours, want)
	}
}

// 静置应拒绝出值，而不是返回一个巨大或无穷的时长。
func TestPredictIdleRejected(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(60, 1, 60, 0, 0.2)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if got.Valid {
		t.Fatalf("expected invalid for idle, got hours=%.3f", got.Hours)
	}
	if got.Mode != ModeIdle {
		t.Errorf("mode=%v want idle", got.Mode)
	}
}

// 窗口内存在缺口必须拒绝：跨缺口平均会把两段工况混在一起。
// 这里用 200 个样本保证覆盖率达标，确保拒绝原因确实是缺口而不是覆盖不足。
func TestPredictGapRejected(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(200, 1, 60, 0, -5)
	// 在中间挖一个 31 分钟的洞
	s = append(s[:80], s[112:]...)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if got.Valid {
		t.Fatalf("expected invalid on gap, got hours=%.3f", got.Hours)
	}
	if !strings.Contains(got.Reason, "缺口") {
		t.Errorf("reason=%q, want 缺口", got.Reason)
	}
}

// 样本太少应拒绝。
func TestPredictTooFewSamples(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(3, 1, 60, 0, -5)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if got.Valid {
		t.Fatalf("expected invalid with 3 samples")
	}
}

// 已低于目标电量时返回 0 小时且有效。
func TestPredictAlreadyAtTarget(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(200, 1, 8, 0, -5) // 8 Ah < 9.87 Ah 目标
	got := Predict(s, s[len(s)-1].TS, cfg)
	if !got.Valid {
		t.Fatalf("expected valid, reason=%q", got.Reason)
	}
	if got.Hours != 0 {
		t.Errorf("hours=%.3f want 0", got.Hours)
	}
}

// now 之后的样本必须被忽略，否则会把未来的读数当成当前状态。
func TestPredictIgnoresFuture(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(400, 1, 60, 0, -5)
	now := s[300].TS
	got := Predict(s, now, cfg)
	if !got.Valid {
		t.Fatalf("expected valid, reason=%q", got.Reason)
	}
	// 若误用了未来样本，RemainAh 会偏离 60。
	if math.Abs(got.RemainAh-(60.0-9.87)) > 1e-6 {
		t.Errorf("remain=%.4f want %.4f", got.RemainAh, 60.0-9.87)
	}
}

// 乱序输入必须与有序输入给出相同结果。
func TestPredictUnsortedInput(t *testing.T) {
	cfg := DefaultConfig(98.7)
	s := mkSamples(120, 1, 60, 0, -5)
	rev := make([]Sample, len(s))
	for i := range s {
		rev[i] = s[len(s)-1-i]
	}
	now := s[len(s)-1].TS
	a := Predict(s, now, cfg)
	b := Predict(rev, now, cfg)
	if a.Valid != b.Valid || math.Abs(a.Hours-b.Hours) > 1e-9 {
		t.Errorf("sorted vs reversed differ: %v/%.6f vs %v/%.6f",
			a.Valid, a.Hours, b.Valid, b.Hours)
	}
}

// 不确定度应随前瞻单调增长，且充电侧增长快于放电侧。
func TestUncertaintyMonotonic(t *testing.T) {
	prev := 0.0
	for h := 0.5; h <= 12; h += 0.5 {
		u := UncertaintyHours(h, ModeDischarge)
		if u < prev {
			t.Fatalf("discharge uncertainty not monotonic at h=%.1f", h)
		}
		prev = u
	}
	if UncertaintyHours(4, ModeCharge) <= UncertaintyHours(4, ModeDischarge) {
		t.Errorf("charge uncertainty should exceed discharge at h=4")
	}
}

// 长前瞻必须降级为低可信度。
func TestConfidenceDegradesWithHorizon(t *testing.T) {
	short := gradeConfidence(1, UncertaintyHours(1, ModeDischarge))
	long := gradeConfidence(12, UncertaintyHours(12, ModeDischarge))
	if short != ConfHigh {
		t.Errorf("1h should be high, got %v", short)
	}
	if long == ConfHigh {
		t.Errorf("12h should not be high, got %v", long)
	}
	// 充电侧衰减更快：4 小时即应降到 Low。
	if c := gradeConfidence(4, UncertaintyHours(4, ModeCharge)); c != ConfLow {
		t.Errorf("charge 4h should be low, got %v", c)
	}
}

// 无效配置必须拒绝而不是产出 NaN。
func TestInvalidConfig(t *testing.T) {
	s := mkSamples(60, 1, 60, 0, -5)
	now := s[len(s)-1].TS

	if got := Predict(s, now, Config{NominalAh: 0, TargetSOC: 0.1}); got.Valid {
		t.Error("expected invalid for zero nominal capacity")
	}
	cfg := DefaultConfig(98.7)
	cfg.TargetSOC = 0
	if got := Predict(s, now, cfg); got.Valid {
		t.Error("expected invalid for zero target")
	}
}

// 低电量充电必须拒绝：此时充电电流是涓流，外推会给出几十小时的荒谬值。
func TestChargeRefusedAtLowSOC(t *testing.T) {
	cfg := DefaultConfig(98.7)
	// 20% 电量、充电 40 A → 算术上 1.97h 可以算出来，但速率不可信。
	s := mkSamples(60, 1, 20, 0, 40)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if got.Valid {
		t.Fatalf("expected refusal below ChargeMinSOC, got %.2f h", got.Hours)
	}
	if !strings.Contains(got.Reason, "电量过低") {
		t.Errorf("reason=%q, want 电量过低", got.Reason)
	}
}

// 充电超出可预测范围必须拒绝。
func TestChargeRefusedBeyondMaxHours(t *testing.T) {
	cfg := DefaultConfig(98.7)
	// 91% 电量、充电 1.5 A → 5.8h > 5h 上限
	s := mkSamples(60, 1, 90, 0, 1.5)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if got.Valid {
		t.Fatalf("expected refusal beyond MaxChargeHours, got %.2f h", got.Hours)
	}
	if !strings.Contains(got.Reason, "超出可预测范围") {
		t.Errorf("reason=%q, want 超出可预测范围", got.Reason)
	}
}

// 放电超出可预测范围必须拒绝。
func TestDischargeRefusedBeyondMaxHours(t *testing.T) {
	cfg := DefaultConfig(98.7)
	// 满电、放电 4 A → 22.2h > 18h 上限
	s := mkSamples(200, 1, 98.7, 0, -4)
	got := Predict(s, s[len(s)-1].TS, cfg)
	if got.Valid {
		t.Fatalf("expected refusal beyond MaxDischargeHours, got %.2f h", got.Hours)
	}
}

// 输出不得出现 NaN/Inf —— 前端拿到 NaN 会渲染成 "NaN 小时"。
func TestNoNaN(t *testing.T) {
	cfg := DefaultConfig(98.7)
	cases := [][]Sample{
		mkSamples(60, 1, 60, 0, -5),
		mkSamples(60, 1, 60, 0, 5),
		mkSamples(60, 1, 60, 0, 0),
		mkSamples(5, 1, 60, 0, -5),
	}
	for i, s := range cases {
		got := Predict(s, s[len(s)-1].TS, cfg)
		for _, v := range []float64{got.Hours, got.LowHours, got.HighHours, got.RateA, got.RemainAh} {
			if math.IsNaN(v) || math.IsInf(v, 0) {
				t.Errorf("case %d produced non-finite value %v", i, v)
			}
		}
	}
}
