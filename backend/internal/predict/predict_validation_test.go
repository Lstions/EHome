package predict

import (
	"encoding/csv"
	"fmt"
	"math"
	"os"
	"sort"
	"strconv"
	"testing"
	"time"
)

// 本文件是**算法验收**，不是单元测试：用生产库回放数据验证精度。
//
// 数据来源：生产库 telemetry_frame（设备 14 slot 1，BMS 综合帧 1 Hz）经解码后
// 按分钟聚合的 CSV，列为 bucket,rsoc,remaining_capacity,current,...
// 通过环境变量 EHOME_PREDICT_DATA 指定路径；未设置时跳过，因此不污染常规 go test。
//
// 运行：
//
//	EHOME_PREDICT_DATA=/tmp/bms_1m.csv go test ./internal/predict -run 'TestValidation|TestParity' -v

func loadSamples(t *testing.T, path string) []Sample {
	t.Helper()
	f, err := os.Open(path)
	if err != nil {
		t.Fatalf("open %s: %v", path, err)
	}
	defer f.Close()

	r := csv.NewReader(f)
	header, err := r.Read()
	if err != nil {
		t.Fatalf("read header: %v", err)
	}
	idx := map[string]int{}
	for i, h := range header {
		idx[h] = i
	}
	for _, need := range []string{"bucket", "remaining_capacity", "current"} {
		if _, ok := idx[need]; !ok {
			t.Fatalf("csv missing column %q", need)
		}
	}

	rows, err := r.ReadAll()
	if err != nil {
		t.Fatalf("read all: %v", err)
	}
	out := make([]Sample, 0, len(rows))
	for _, row := range rows {
		if len(row) <= idx["current"] {
			continue
		}
		tsv, err := time.Parse("2006-01-02 15:04:05", row[idx["bucket"]])
		if err != nil {
			continue
		}
		rc, err1 := strconv.ParseFloat(row[idx["remaining_capacity"]], 64)
		cur, err2 := strconv.ParseFloat(row[idx["current"]], 64)
		if err1 != nil || err2 != nil {
			continue
		}
		out = append(out, Sample{TS: tsv, RemainAh: rc, CurrentA: cur})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].TS.Before(out[j].TS) })
	return out
}

// run 是一段连续的单一工况。
type run struct {
	start, end int // [start, end)
	discharge  bool
}

// splitRuns 按电流符号切分连续工况段，间隔超限即断开。
func splitRuns(all []Sample, thresh float64, maxGap time.Duration) []run {
	var runs []run
	cur := -1
	discharge := false
	for i, s := range all {
		var sign int
		switch {
		case s.CurrentA < -thresh:
			sign = -1
		case s.CurrentA > thresh:
			sign = 1
		}
		broken := i == 0 || all[i].TS.Sub(all[i-1].TS) > maxGap
		if cur < 0 || sign == 0 || broken || (sign < 0) != discharge {
			if cur >= 0 {
				runs = append(runs, run{start: cur, end: i, discharge: discharge})
			}
			cur = i
			discharge = sign < 0
			continue
		}
	}
	if cur >= 0 {
		runs = append(runs, run{start: cur, end: len(all), discharge: discharge})
	}
	// 丢弃过短的段
	out := runs[:0]
	for _, r := range runs {
		if r.end-r.start >= 30 {
			out = append(out, r)
		}
	}
	return out
}

// hoursToTarget 在段内从 i 出发找真实到达目标的时刻；超出段尾返回 -1。
func hoursToTarget(all []Sample, i, end int, targetAh float64, discharge bool) float64 {
	for k := i + 1; k < end; k++ {
		if all[k].TS.Sub(all[k-1].TS) > 3*time.Minute {
			return -1
		}
		if discharge && all[k].RemainAh <= targetAh {
			return all[k].TS.Sub(all[i].TS).Hours()
		}
		if !discharge && all[k].RemainAh >= targetAh {
			return all[k].TS.Sub(all[i].TS).Hours()
		}
	}
	return -1
}

type stat struct {
	errs, preds, acts []float64
	confs             []Confidence
}

func (s *stat) add(e, p, a float64, c Confidence) {
	s.errs = append(s.errs, e)
	s.preds = append(s.preds, p)
	s.acts = append(s.acts, a)
	s.confs = append(s.confs, c)
}

func (s *stat) line() (n int, medAct, medPred, mae, h05, h1, h2 float64) {
	n = len(s.errs)
	if n == 0 {
		return
	}
	var sum, a5, a1, a2 float64
	for _, e := range s.errs {
		sum += e
		if e <= 0.5 {
			a5++
		}
		if e <= 1.0 {
			a1++
		}
		if e <= 2.0 {
			a2++
		}
	}
	mae = sum / float64(n)
	medAct = median(s.acts)
	medPred = median(s.preds)
	h05 = 100 * a5 / float64(n)
	h1 = 100 * a1 / float64(n)
	h2 = 100 * a2 / float64(n)
	return
}

// TestValidation 用真实数据回放验证预测精度，按起点 SOC 十分位分桶。
func TestValidation(t *testing.T) {
	path := os.Getenv("EHOME_PREDICT_DATA")
	if path == "" {
		t.Skip("EHOME_PREDICT_DATA 未设置，跳过真实数据验收")
	}
	all := loadSamples(t, path)
	if len(all) < 1000 {
		t.Fatalf("样本过少: %d", len(all))
	}
	t.Logf("载入 %d 个分钟级样本: %s ~ %s", len(all), all[0].TS, all[len(all)-1].TS)

	cfg := DefaultConfig(98.7)
	disTarget := cfg.NominalAh * cfg.TargetSOC
	chgTarget := cfg.NominalAh * cfg.ChargeTargetSOC
	socOf := func(rc float64) int { return int(math.Round(rc / cfg.NominalAh * 100)) }

	runs := splitRuns(all, cfg.IdleThreshold, cfg.MaxGap)
	var nDis, nChg int
	for _, r := range runs {
		if r.discharge {
			nDis++
		} else {
			nChg++
		}
	}
	t.Logf("切分出 %d 个工况段（放电 %d / 充电 %d）", len(runs), nDis, nChg)

	// 每 15 分钟采一个评估点，兼顾样本量与相关性。
	const step = 15
	disStats := map[int]*stat{}
	chgStats := map[int]*stat{}
	reasons := map[string]int{}
	var evalPoints int

	for _, r := range runs {
		target := disTarget
		if !r.discharge {
			target = chgTarget
		}
		reach := hoursToTarget(all, r.start, r.end, target, r.discharge)
		if reach < 0 {
			continue // 该段没走到目标（工况先变了），不作为验收样本
		}
		for i := r.start; i < r.end; i += step {
			act := hoursToTarget(all, i, r.end, target, r.discharge)
			if act < 0 {
				continue
			}
			est := Predict(all[:i+1], all[i].TS, cfg)
			if !est.Valid {
				reasons[est.Reason]++
				continue
			}
			evalPoints++
			soc := socOf(all[i].RemainAh)
			if r.discharge {
				if disStats[soc] == nil {
					disStats[soc] = &stat{}
				}
				disStats[soc].add(math.Abs(est.Hours-act), est.Hours, act, est.Confidence)
			} else {
				if chgStats[soc] == nil {
					chgStats[soc] = &stat{}
				}
				chgStats[soc].add(math.Abs(est.Hours-act), est.Hours, act, est.Confidence)
			}
		}
	}
	t.Logf("有效评估点 %d，拒绝 %d", evalPoints, countMap(reasons))
	for k, v := range reasons {
		t.Logf("  拒绝原因: %-40s ×%d", k, v)
	}

	hdr := "%-10s %6s %10s %10s %10s %8s %8s %8s"
	t.Log("=== 放电 → 10% 目标 ===")
	t.Logf(hdr, "起点SOC", "样本", "实际中位h", "预测中位h", "MAE(h)", "±0.5h", "±1h", "±2h")
	report(t, disStats)

	t.Log("=== 充电 → 100% 目标 ===")
	t.Logf(hdr, "起点SOC", "样本", "实际中位h", "预测中位h", "MAE(h)", "±0.5h", "±1h", "±2h")
	report(t, chgStats)

	// 验收门槛：只对本包声明「可用」的区间（ConfHigh / ConfMedium）设精度承诺。
	//
	// ConfLow 的结果前端必须加限定语（「仅供参考」），不属于精度承诺范围 ——
	// 但这不等于可以随便给错值，所以另外统计了 Low 档的误差用于观察。
	var okErr, lowErr, shortErr []float64
	for _, m := range []map[int]*stat{disStats, chgStats} {
		for _, s := range m {
			for k, a := range s.acts {
				if s.confs[k] >= ConfMedium {
					okErr = append(okErr, s.errs[k])
					if a <= 1.0 {
						shortErr = append(shortErr, s.errs[k])
					}
				} else {
					lowErr = append(lowErr, s.errs[k])
				}
			}
		}
	}
	if len(okErr) > 0 {
		t.Logf("可用区间（High+Medium）%d 例，MAE = %.3f h", len(okErr), mean(okErr))
	}
	if len(lowErr) > 0 {
		t.Logf("低可信度区间（Low）%d 例，MAE = %.3f h（仅供参考，不计入承诺）",
			len(lowErr), mean(lowErr))
	}
	if len(shortErr) > 0 {
		mae := mean(shortErr)
		t.Logf("短前瞻（实际剩余 ≤1h 且可信度达标）%d 例，MAE = %.3f h", len(shortErr), mae)
		if mae > 0.5 {
			t.Errorf("短前瞻精度不达标：MAE %.3f h > 0.5 h", mae)
		}
	}
	if len(okErr) > 0 {
		if mae := mean(okErr); mae > 1.0 {
			t.Errorf("可用区间整体精度不达标：MAE %.3f h > 1.0 h", mae)
		}
	}
}

func countMap(m map[string]int) int {
	n := 0
	for _, v := range m {
		n += v
	}
	return n
}

func report(t *testing.T, m map[int]*stat) {
	keys := make([]int, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Sort(sort.Reverse(sort.IntSlice(keys)))
	for _, k := range keys {
		n, ma, mp, mae, h05, h1, h2 := m[k].line()
		if n == 0 {
			continue
		}
		t.Logf("%-10s %6d %10.2f %10.2f %10.2f %7.0f%% %7.0f%% %7.0f%%",
			fmt.Sprintf("%d%%", k), n, ma, mp, mae, h05, h1, h2)
	}
}

// refRate 是**独立于实现**的参考算法，用于发现实现漂移。
//
// 规格（与包注释一致）：
//   - 放电：主窗口 180 分钟内放电样本的中位数；同向样本跨度需 >= 窗口×0.6，
//     否则回退到 24 小时窗口（跨度 >= 30 分钟）。
//   - 充电：主窗口 15 分钟内充电样本的均值；跨度需 >= 窗口×0.6，
//     否则回退到 24 小时窗口（跨度 >= 30 分钟）。
//   - 窗口内相邻样本间隔超过 3 分钟即视为缺口，该窗口不可用。
func refRate(all []Sample, i int, discharge bool, cfg Config) (float64, bool) {
	sign := 1.0
	primary := cfg.ChargeWin
	if discharge {
		sign = -1.0
		primary = cfg.DischargeWin
	}

	try := func(w time.Duration, minSpan time.Duration) (float64, bool) {
		from := all[i].TS.Add(-w)
		var vals []float64
		var oldest, newest time.Time
		var prev time.Time
		for k := i; k >= 0 && !all[k].TS.Before(from); k-- {
			if !prev.IsZero() && prev.Sub(all[k].TS) > cfg.MaxGap {
				return 0, false // 缺口
			}
			prev = all[k].TS
			if (sign < 0 && all[k].CurrentA < -cfg.IdleThreshold) ||
				(sign > 0 && all[k].CurrentA > cfg.IdleThreshold) {
				vals = append(vals, all[k].CurrentA)
				if newest.IsZero() {
					newest = all[k].TS // 倒序遍历：首次命中即最新
				}
				oldest = all[k].TS // 每次覆盖，循环结束时为最旧
			}
		}
		if len(vals) < cfg.MinSamples {
			return 0, false
		}
		if newest.Sub(oldest) < minSpan {
			return 0, false
		}
		if discharge {
			return median(vals), true
		}
		return mean(vals), true
	}

	if r, ok := try(primary, time.Duration(float64(primary)*cfg.MinCoverage)); ok {
		return r, false
	}
	if r, ok := try(cfg.FallbackWin, 30*time.Minute); ok {
		return r, true
	}
	return 0, false
}

// TestParityWithReference 校验 Go 实现的速率估计与独立参考算法一致。
func TestParityWithReference(t *testing.T) {
	path := os.Getenv("EHOME_PREDICT_DATA")
	if path == "" {
		t.Skip("EHOME_PREDICT_DATA 未设置，跳过一致性校验")
	}
	all := loadSamples(t, path)
	cfg := DefaultConfig(98.7)

	checked, fallbackUsed, mismatch := 0, 0, 0
	for i := 300; i < len(all); i += 37 {
		cur := all[i].CurrentA
		if math.Abs(cur) < 1.0 {
			continue
		}
		est := Predict(all[:i+1], all[i].TS, cfg)
		if !est.Valid {
			continue
		}
		// 用实现判定的工况去校验速率计算：工况判定本身有迟滞（按最近 10 分钟
		// 的同向占比），与瞬时电流符号在切换点必然不同，那是有意设计，不是漂移。
		ref, fb := refRate(all, i, est.Mode == ModeDischarge, cfg)
		if fb {
			fallbackUsed++
		}
		checked++
		if math.Abs(est.RateA-ref) > 1e-6 {
			mismatch++
			if mismatch <= 5 {
				t.Errorf("t=%s rate=%.6f ref=%.6f", all[i].TS, est.RateA, ref)
			}
		}
	}
	t.Logf("一致性校验：检查 %d 点（其中回退窗口 %d 点），不一致 %d 点",
		checked, fallbackUsed, mismatch)
	if mismatch > 0 {
		t.Errorf("Go 实现与参考算法存在 %d 处不一致", mismatch)
	}
	if fallbackUsed == 0 {
		t.Logf("提示：本次数据未触发回退分支，回退逻辑未被覆盖")
	}
}
