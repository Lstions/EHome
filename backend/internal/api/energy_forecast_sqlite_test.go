package api

// energy_forecast_sqlite_test.go — 电量预测端点的 **SQLite 集成测试**。
//
// 与 energy_forecast_test.go（PostgreSQL，需 EHOME_TEST_DSN，默认跳过）互补：
// 这里把「从 rollup 按字段名取数 → 按分钟桶求交集 → 喂 predict」这段胶水
// 变成**默认就会跑**的回归。它挡的是既不会让编译失败、也不会让纯函数测试
// 变红的那一类错误：字段名写错（例如把 remaining_capacity 写成 remain_ah）、
// 桶交集退化成按下标对齐、单位/符号搞反 —— 三者都会产出一个**看起来合理**
// 的数字，只有真库才能证伪。
//
// 时间基准全部相对 time.Now() 构造：处理器内部用真实时钟，写死日期会让
// 「10 分钟过期」这类用例在几周后自然失效。

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strconv"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/datalifecycle"
	"ehome/backend/internal/models"

	"github.com/gin-gonic/gin"
	"gorm.io/driver/sqlite"
	"gorm.io/gorm"
	"gorm.io/gorm/logger"
)

const forecastSQLiteDeviceID = uint(990101)

// forecastEnvelope 是响应信封的测试侧镜像。刻意只声明用得到的字段：
// 契约本身由 handler 的结构体钉住，这里只需要读回结果。
type forecastEnvelope struct {
	Code    int                    `json:"code"`
	Message string                 `json:"message"`
	Data    EnergyForecastResponse `json:"data"`
}

// newForecastSQLiteDB 建一个最小可用的内存库：edge_devices + telemetry_rollup_1m。
//
// 只建这两张表是刻意的 —— 处理器**只允许**依赖这两张表。哪天它开始读
// unified_data 或 device_config，本测试会立刻报 "no such table"，而不是
// 在线上才发现数据源已经被退役。
func newForecastSQLiteDB(t *testing.T) *gorm.DB {
	t.Helper()
	db, err := gorm.Open(sqlite.Open(":memory:"), &gorm.Config{Logger: logger.Discard})
	if err != nil {
		t.Fatalf("open sqlite: %v", err)
	}
	if sqlDB, err := db.DB(); err == nil {
		// 内存库 + 连接池会让每个连接看到不同的库，必须钉成单连接。
		sqlDB.SetMaxOpenConns(1)
	}
	if err := db.AutoMigrate(&models.EdgeDevice{}); err != nil {
		t.Fatalf("migrate edge_devices: %v", err)
	}
	if err := db.Exec(`CREATE TABLE telemetry_rollup_1m (
		device_id integer NOT NULL,
		bucket    TIMESTAMP NOT NULL,
		payload   BLOB NOT NULL,
		PRIMARY KEY (device_id, bucket)
	)`).Error; err != nil {
		t.Fatalf("create telemetry_rollup_1m: %v", err)
	}
	return db
}

// seedForecastDevice 写入一条可被处理器 First(&dev, id) 查到的设备行。
// 列集合与生产路径保持一致（type/node_id/channel_id 都是 not null）。
func seedForecastDevice(t *testing.T, db *gorm.DB, id uint) {
	t.Helper()
	if err := db.Exec(
		`INSERT INTO edge_devices (id, type, name, node_id, channel_id, status)
		 VALUES (?, ?, ?, ?, ?, ?)`,
		id, "jiabaida_bms", "forecast-sqlite", "TESTNODE", 1, "active",
	).Error; err != nil {
		t.Fatalf("seed edge_devices: %v", err)
	}
}

// seedForecastMinutes 写入 n 个连续分钟桶，字段口径与 datalifecycle 写侧一致。
//
// 每个字段的 Avg/Min/Max/Last 都写成同一个值：本测试要证的是「按字段名取数、
// 按桶求交集、单位换算」这段胶水，不是读取侧该取 Avg 还是 Last（那个选择
// 由 handler 注释与回放验证负责）。写入侧只有一个值时，取错统计量也不会
// 让断言变绿/变红 —— 刻意的，避免测试与实现互为镜像。
func seedForecastMinutes(
	t *testing.T, db *gorm.DB, deviceID uint, end time.Time, minutes int,
	cur, remainAh float64, nominalAh *float64,
) {
	t.Helper()
	start := end.Add(-time.Duration(minutes-1) * time.Minute)
	for i := 0; i < minutes; i++ {
		fields := map[string]*datalifecycle.RollupFieldStat{
			"current":            {Avg: cur, Min: cur, Max: cur, Last: cur, Count: 60},
			"remaining_capacity": {Avg: remainAh, Min: remainAh, Max: remainAh, Last: remainAh, Count: 60},
		}
		if nominalAh != nil {
			n := *nominalAh
			fields["nominal_capacity"] = &datalifecycle.RollupFieldStat{
				Avg: n, Min: n, Max: n, Last: n, Count: 60,
			}
		}
		payload, err := datalifecycle.EncodeRollupPayloadV1(fields)
		if err != nil {
			t.Fatalf("encode rollup payload: %v", err)
		}
		ts := start.Add(time.Duration(i) * time.Minute).UTC()
		if err := db.Exec(
			"INSERT INTO telemetry_rollup_1m (device_id, bucket, payload) VALUES (?, ?, ?)",
			deviceID, ts, payload,
		).Error; err != nil {
			t.Fatalf("seed rollup row %d: %v", i, err)
		}
	}
}

// callForecast 起一个只注册预测路由的 gin 引擎并请求一次。
func callForecast(t *testing.T, db *gorm.DB, path string) (*httptest.ResponseRecorder, forecastEnvelope) {
	t.Helper()
	gin.SetMode(gin.TestMode)
	router := gin.New()
	registerEnergyForecastRoutes(router.Group("/api/v1"), db)

	w := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodGet, path, nil)
	router.ServeHTTP(w, req)

	var env forecastEnvelope
	if w.Code == http.StatusOK {
		if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
			t.Fatalf("decode envelope: %v (body=%s)", err, w.Body.String())
		}
	}
	return w, env
}

func forecastPath(id uint) string {
	return "/api/v1/edge-devices/" + strconv.FormatUint(uint64(id), 10) + "/energy-forecast"
}

func float64Ptr(v float64) *float64 { return &v }

// TestEnergyForecastSQLiteDischarge 是主路径：200 分钟恒流放电 + 标称容量，
// 期望拿到一个有效、方向正确（放电）、量级正确的时长。
func TestEnergyForecastSQLiteDischarge(t *testing.T) {
	db := newForecastSQLiteDB(t)
	seedForecastDevice(t, db, forecastSQLiteDeviceID)

	now := time.Now().UTC().Truncate(time.Minute)
	seedForecastMinutes(t, db, forecastSQLiteDeviceID, now, 200, -5, 60, float64Ptr(98.7))

	w, env := callForecast(t, db, forecastPath(forecastSQLiteDeviceID))
	if w.Code != http.StatusOK {
		t.Fatalf("status = %d, body = %s", w.Code, w.Body.String())
	}
	if env.Code != http.StatusOK {
		t.Fatalf("envelope code = %d, want 200", env.Code)
	}
	d := env.Data
	if !d.Available {
		t.Fatalf("available = false, reason = %q", d.Reason)
	}
	if d.Mode != "discharge" {
		t.Errorf("mode = %q, want discharge", d.Mode)
	}
	// (60 - 98.7*0.10) / 5 = 10.026 h
	if d.Hours < 9.9 || d.Hours > 10.2 {
		t.Errorf("hours = %v, want ~10.03", d.Hours)
	}
	if d.LowHours >= d.Hours || d.HighHours <= d.Hours {
		t.Errorf("confidence interval = [%v, %v], want it to bracket %v", d.LowHours, d.HighHours, d.Hours)
	}
	if d.RateA > -4.9 || d.RateA < -5.1 {
		t.Errorf("rate_a = %v, want ~ -5", d.RateA)
	}
	if d.Confidence == "none" {
		t.Errorf("confidence = none on a valid result")
	}
	if d.TargetSOC != 0.1 {
		t.Errorf("target_soc = %v, want 0.1", d.TargetSOC)
	}
	if d.TargetAt == nil {
		t.Errorf("target_at = nil, want a timestamp")
	}
}

// TestEnergyForecastSQLiteAtTarget 钉住「已达目标」的契约：
// available=true + hours=0 + reason 非空。前端靠 reason 的透传把这个状态
// 与「马上就到」区分开 —— 如果 handler 在可用分支丢掉了 reason，本用例变红。
func TestEnergyForecastSQLiteAtTarget(t *testing.T) {
	db := newForecastSQLiteDB(t)
	seedForecastDevice(t, db, forecastSQLiteDeviceID)

	now := time.Now().UTC().Truncate(time.Minute)
	// 目标 = 98.7 * 0.10 = 9.87 Ah；剩余 9 Ah 已在目标之下。
	seedForecastMinutes(t, db, forecastSQLiteDeviceID, now, 200, -5, 9, float64Ptr(98.7))

	_, env := callForecast(t, db, forecastPath(forecastSQLiteDeviceID))
	d := env.Data
	if !d.Available {
		t.Fatalf("available = false, reason = %q", d.Reason)
	}
	if d.Hours != 0 {
		t.Errorf("hours = %v, want 0", d.Hours)
	}
	if !strings.Contains(d.Reason, "已达目标") {
		t.Errorf("reason = %q, want it to mention 已达目标", d.Reason)
	}
	if d.Mode != "discharge" {
		t.Errorf("mode = %q, want discharge", d.Mode)
	}
}

// TestEnergyForecastSQLiteUnknownMode 钉住 mode 的零值契约：
// 任何「来不及算工况」的早退都必须给 "unknown"，不能是空字符串
// （前端 ForecastMode 是联合类型，空串会落到未定义分支）。
func TestEnergyForecastSQLiteUnknownMode(t *testing.T) {
	db := newForecastSQLiteDB(t)
	seedForecastDevice(t, db, forecastSQLiteDeviceID)

	// 只有标称容量、没有 current/remaining_capacity ⇒ 无可用样本。
	now := time.Now().UTC().Truncate(time.Minute)
	// 写一个只含 nominal 的桶：容量存在，却没有电流/剩余容量。
	fields := map[string]*datalifecycle.RollupFieldStat{
		"nominal_capacity": {Avg: 98.7, Min: 98.7, Max: 98.7, Last: 98.7, Count: 60},
	}
	payload, err := datalifecycle.EncodeRollupPayloadV1(fields)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if err := db.Exec(
		"INSERT INTO telemetry_rollup_1m (device_id, bucket, payload) VALUES (?, ?, ?)",
		forecastSQLiteDeviceID, now, payload,
	).Error; err != nil {
		t.Fatalf("insert nominal-only bucket: %v", err)
	}

	_, env := callForecast(t, db, forecastPath(forecastSQLiteDeviceID))
	d := env.Data
	if d.Available {
		t.Fatalf("available = true on a device without samples")
	}
	if d.Mode != "unknown" {
		t.Errorf("mode = %q, want unknown", d.Mode)
	}
	if !strings.Contains(d.Reason, "没有可用") {
		t.Errorf("reason = %q, want the no-sample explanation", d.Reason)
	}
}

// TestEnergyForecastSQLiteIdle 验证工况判定结果真的被透传（不是永远 unknown）。
func TestEnergyForecastSQLiteIdle(t *testing.T) {
	db := newForecastSQLiteDB(t)
	seedForecastDevice(t, db, forecastSQLiteDeviceID)

	now := time.Now().UTC().Truncate(time.Minute)
	seedForecastMinutes(t, db, forecastSQLiteDeviceID, now, 30, 0, 50, float64Ptr(98.7))

	_, env := callForecast(t, db, forecastPath(forecastSQLiteDeviceID))
	d := env.Data
	if d.Available {
		t.Fatalf("available = true on an idle battery")
	}
	if d.Mode != "idle" {
		t.Errorf("mode = %q, want idle", d.Mode)
	}
	if !strings.Contains(d.Reason, "静置") {
		t.Errorf("reason = %q, want it to mention 静置", d.Reason)
	}
}

// TestEnergyForecastSQLiteStale 验证 10 分钟过期判定：旧数据宁可不出值。
func TestEnergyForecastSQLiteStale(t *testing.T) {
	db := newForecastSQLiteDB(t)
	seedForecastDevice(t, db, forecastSQLiteDeviceID)

	now := time.Now().UTC().Truncate(time.Minute)
	seedForecastMinutes(t, db, forecastSQLiteDeviceID, now.Add(-30*time.Minute), 200, -5, 60, float64Ptr(98.7))

	_, env := callForecast(t, db, forecastPath(forecastSQLiteDeviceID))
	d := env.Data
	if d.Available {
		t.Fatalf("available = true on stale data")
	}
	if !strings.Contains(d.Reason, "过期") {
		t.Errorf("reason = %q, want staleness", d.Reason)
	}
	if d.Mode != "unknown" {
		t.Errorf("mode = %q, want unknown", d.Mode)
	}
}

// TestEnergyForecastSQLiteDeviceNotFound 与 400：不存在与非法 id 必须能在
// 响应层分辨，前端不能把两者都渲染成"暂无数据"。
func TestEnergyForecastSQLiteDeviceNotFound(t *testing.T) {
	db := newForecastSQLiteDB(t)
	gin.SetMode(gin.TestMode)
	router := gin.New()
	registerEnergyForecastRoutes(router.Group("/api/v1"), db)

	cases := []struct {
		path string
		want int
	}{
		{"/api/v1/edge-devices/424242/energy-forecast", http.StatusNotFound},
		{"/api/v1/edge-devices/abc/energy-forecast", http.StatusBadRequest},
	}
	for _, tc := range cases {
		w := httptest.NewRecorder()
		router.ServeHTTP(w, httptest.NewRequest(http.MethodGet, tc.path, nil))
		if w.Code != tc.want {
			t.Errorf("%s: status = %d, want %d", tc.path, w.Code, tc.want)
		}
	}
}
