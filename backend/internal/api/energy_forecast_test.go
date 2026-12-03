package api

import (
	"context"
	"encoding/json"
	"fmt"
	"math"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/datalifecycle"

	"github.com/gin-gonic/gin"
	"gorm.io/driver/postgres"
	"gorm.io/gorm"
	"gorm.io/gorm/logger"
)

// 电量预测端点的集成测试。
//
// 为什么是集成测试而不是单元测试：本端点唯一有风险的部分是「从 rollup 表按字段名
// 取数、按分钟桶求交集、喂给 predict 包」这段胶水 —— 字段名写错、桶对不齐、单位
// 搞反，全都会产出一个**看起来合理**的数字。纯函数测不出来，必须走真库。
//
// 安全约束：
//   - 只在 EHOME_TEST_DSN 显式设置时才跑（默认跳过），避免误连生产；
//   - 只使用 990001~990006 这段**合成设备 ID**，测试前后各清理一次；
//   - 不建表、不改结构，只 INSERT/DELETE 自己那几行。
//
// 运行：
//
//	EHOME_TEST_DSN='host=172.21.0.2 port=5432 user=ehome password=... dbname=ehome sslmode=disable' \
//	  go test ./internal/api -run TestEnergyForecast -v

const (
	testDeviceDischarge = uint(990001)
	testDeviceCharge    = uint(990002)
	testDeviceNoData    = uint(990003)
	testDeviceStale     = uint(990004)
	testDeviceNoNominal = uint(990005)
	testDeviceHTTP      = uint(990006)

	testNominalAh = 98.7
)

func openForecastTestDB(t *testing.T) *gorm.DB {
	t.Helper()
	dsn := os.Getenv("EHOME_TEST_DSN")
	if dsn == "" {
		t.Skip("EHOME_TEST_DSN 未设置，跳过电量预测集成测试")
	}
	db, err := gorm.Open(postgres.Open(dsn), &gorm.Config{Logger: logger.Discard})
	if err != nil {
		t.Fatalf("open test db: %v", err)
	}
	sqlDB, err := db.DB()
	if err != nil {
		t.Fatalf("get sql.DB: %v", err)
	}
	if err := sqlDB.Ping(); err != nil {
		t.Fatalf("ping test db: %v", err)
	}
	return db
}

// seedDevice 建立一条合成设备记录，并在测试结束时连同其 rollup 行一起清掉。
func seedDevice(t *testing.T, db *gorm.DB, id uint) {
	t.Helper()
	cleanup := func() {
		db.Exec("DELETE FROM telemetry_rollup_1m WHERE device_id = ?", id)
		db.Exec("DELETE FROM edge_devices WHERE id = ?", id)
	}
	cleanup()
	err := db.Exec(
		`INSERT INTO edge_devices (id, type, name, node_id, channel_id, status)
		 VALUES (?, ?, ?, ?, ?, ?)`,
		id, "jiabaida_bms", fmt.Sprintf("forecast-test-%d", id), "TESTNODE", 1, "active",
	).Error
	if err != nil {
		t.Fatalf("seed edge_devices: %v", err)
	}
	t.Cleanup(cleanup)
}

// seedRollup 写入一个分钟桶。用包自己的 EncodeRollupPayloadV1 编码，
// 保证与生产写入侧格式完全一致 —— 手搓 payload 会让测试失去意义。
func seedRollup(t *testing.T, db *gorm.DB, deviceID uint, ts time.Time, cur, rc float64, nominal *float64) {
	t.Helper()
	fields := map[string]*datalifecycle.RollupFieldStat{
		"current":            {Avg: cur, Min: cur, Max: cur, Last: cur, Count: 60},
		"remaining_capacity": {Avg: rc, Min: rc, Max: rc, Last: rc, Count: 60},
	}
	if nominal != nil {
		n := *nominal
		fields["nominal_capacity"] = &datalifecycle.RollupFieldStat{
			Avg: n, Min: n, Max: n, Last: n, Count: 60,
		}
	}
	payload, err := datalifecycle.EncodeRollupPayloadV1(fields)
	if err != nil {
		t.Fatalf("encode rollup payload: %v", err)
	}
	err = db.Exec(
		"INSERT INTO telemetry_rollup_1m (device_id, bucket, payload, updated_at) VALUES (?, ?, ?, now())",
		deviceID, ts.UTC().Truncate(time.Minute), payload,
	).Error
	if err != nil {
		t.Fatalf("insert rollup: %v", err)
	}
}

func floatPtr(v float64) *float64 { return &v }

func TestEnergyForecastDischarge(t *testing.T) {
	db := openForecastTestDB(t)
	seedDevice(t, db, testDeviceDischarge)

	now := time.Now().UTC().Truncate(time.Minute)
	nom := testNominalAh
	// 8 小时持续 5 A 放电：rc 由 90 线性降到 50。
	// 期望 remain = 50 - 98.7*0.10 = 40.13 Ah，hours = 40.13/5 = 8.03 h。
	for i := 0; i <= 480; i++ {
		ts := now.Add(-time.Duration(i) * time.Minute)
		rc := 50 + 5*float64(i)/60.0
		seedRollup(t, db, testDeviceDischarge, ts, -5, rc, &nom)
	}

	got, err := buildEnergyForecast(context.Background(), db, testDeviceDischarge, now)
	if err != nil {
		t.Fatalf("buildEnergyForecast: %v", err)
	}
	if !got.Available {
		t.Fatalf("expected available, reason=%q", got.Reason)
	}
	if got.Mode != "discharge" {
		t.Errorf("mode=%q want discharge", got.Mode)
	}
	wantHours := (50.0 - testNominalAh*0.10) / 5.0
	if math.Abs(got.Hours-wantHours) > 0.05 {
		t.Errorf("hours=%.2f want ~%.2f", got.Hours, wantHours)
	}
	if got.TargetAt == nil {
		t.Fatal("TargetAt 不应为空")
	}
	if got.TargetSOC != 0.10 {
		t.Errorf("target_soc=%.2f want 0.10", got.TargetSOC)
	}
	if got.Samples < 400 {
		t.Errorf("samples=%d 偏少，rollup 交集可能没对上", got.Samples)
	}
	if got.LowHours > got.Hours || got.HighHours < got.Hours {
		t.Errorf("置信区间不合法: %.2f / %.2f / %.2f", got.LowHours, got.Hours, got.HighHours)
	}
	t.Logf("放电：mode=%s hours=%.2f [%.2f, %.2f] rate=%.2f samples=%d conf=%s",
		got.Mode, got.Hours, got.LowHours, got.HighHours, got.RateA, got.Samples, got.Confidence)
}

func TestEnergyForecastCharge(t *testing.T) {
	db := openForecastTestDB(t)
	seedDevice(t, db, testDeviceCharge)

	now := time.Now().UTC().Truncate(time.Minute)
	nom := testNominalAh
	// 先放电 8 小时（rc 90 → 52.5），最后 30 分钟以 20 A 充到 62.5。
	// 期望 remain = 98.7 - 62.5 = 36.2 Ah，hours = 36.2/20 = 1.81 h。
	// 注意两个循环的桶区间不能重叠（同 device+bucket 是主键）：
	// 放电覆盖 [30, 480] 分钟前，充电覆盖 [0, 29] 分钟前。
	for i := 30; i <= 480; i++ {
		ts := now.Add(-time.Duration(i) * time.Minute)
		rc := 52.5 + 5*float64(i-30)/60.0
		seedRollup(t, db, testDeviceCharge, ts, -5, rc, &nom)
	}
	for i := 0; i < 30; i++ {
		ts := now.Add(-time.Duration(i) * time.Minute)
		rc := 62.5 - 20*float64(i)/60.0
		seedRollup(t, db, testDeviceCharge, ts, 20, rc, &nom)
	}

	got, err := buildEnergyForecast(context.Background(), db, testDeviceCharge, now)
	if err != nil {
		t.Fatalf("buildEnergyForecast: %v", err)
	}
	if !got.Available {
		t.Fatalf("expected available, reason=%q", got.Reason)
	}
	if got.Mode != "charge" {
		t.Errorf("mode=%q want charge", got.Mode)
	}
	wantHours := (testNominalAh - 62.5) / 20.0
	if math.Abs(got.Hours-wantHours) > 0.05 {
		t.Errorf("hours=%.2f want ~%.2f", got.Hours, wantHours)
	}
	if got.TargetSOC != 1.0 {
		t.Errorf("target_soc=%.2f want 1.0", got.TargetSOC)
	}
	t.Logf("充电：mode=%s hours=%.2f rate=%.2f samples=%d conf=%s",
		got.Mode, got.Hours, got.RateA, got.Samples, got.Confidence)
}

func TestEnergyForecastNoData(t *testing.T) {
	db := openForecastTestDB(t)
	seedDevice(t, db, testDeviceNoData)

	got, err := buildEnergyForecast(context.Background(), db, testDeviceNoData, time.Now().UTC())
	if err != nil {
		t.Fatalf("buildEnergyForecast: %v", err)
	}
	if got.Available {
		t.Fatalf("expected unavailable, got hours=%.2f", got.Hours)
	}
	if !strings.Contains(got.Reason, "没有可用") && !strings.Contains(got.Reason, "标称容量") {
		t.Errorf("reason=%q 未说明原因", got.Reason)
	}
	t.Logf("无数据：reason=%q", got.Reason)
}

func TestEnergyForecastStale(t *testing.T) {
	db := openForecastTestDB(t)
	seedDevice(t, db, testDeviceStale)

	// 数据停在 2 小时前 —— 超过 10 分钟的新鲜度阈值。
	end := time.Now().UTC().Truncate(time.Minute).Add(-2 * time.Hour)
	nom := testNominalAh
	for i := 0; i <= 300; i++ {
		ts := end.Add(-time.Duration(i) * time.Minute)
		rc := 50 + 5*float64(i)/60.0
		seedRollup(t, db, testDeviceStale, ts, -5, rc, &nom)
	}

	got, err := buildEnergyForecast(context.Background(), db, testDeviceStale, time.Now().UTC())
	if err != nil {
		t.Fatalf("buildEnergyForecast: %v", err)
	}
	if got.Available {
		t.Fatalf("过期数据不应出值，got hours=%.2f", got.Hours)
	}
	if !strings.Contains(got.Reason, "过期") {
		t.Errorf("reason=%q 应说明数据过期", got.Reason)
	}
	t.Logf("过期：reason=%q", got.Reason)
}

func TestEnergyForecastMissingNominal(t *testing.T) {
	db := openForecastTestDB(t)
	seedDevice(t, db, testDeviceNoNominal)

	now := time.Now().UTC().Truncate(time.Minute)
	for i := 0; i <= 120; i++ {
		ts := now.Add(-time.Duration(i) * time.Minute)
		rc := 50 + 5*float64(i)/60.0
		seedRollup(t, db, testDeviceNoNominal, ts, -5, rc, nil) // 不写 nominal_capacity
	}

	got, err := buildEnergyForecast(context.Background(), db, testDeviceNoNominal, now)
	if err != nil {
		t.Fatalf("buildEnergyForecast: %v", err)
	}
	if got.Available {
		t.Fatalf("缺标称容量不应出值，got hours=%.2f", got.Hours)
	}
	if !strings.Contains(got.Reason, "标称容量") {
		t.Errorf("reason=%q 应说明缺标称容量", got.Reason)
	}
	t.Logf("缺标称容量：reason=%q", got.Reason)
}

// TestEnergyForecastHTTP 走完整 HTTP 路径，验证响应信封与状态码。
func TestEnergyForecastHTTP(t *testing.T) {
	db := openForecastTestDB(t)
	seedDevice(t, db, testDeviceHTTP)

	now := time.Now().UTC().Truncate(time.Minute)
	nom := testNominalAh
	for i := 0; i <= 300; i++ {
		ts := now.Add(-time.Duration(i) * time.Minute)
		rc := 50 + 5*float64(i)/60.0
		seedRollup(t, db, testDeviceHTTP, ts, -5, rc, &nom)
	}

	gin.SetMode(gin.TestMode)
	r := gin.New()
	v1 := r.Group("/api/v1")
	registerEnergyForecastRoutes(v1, db)

	// 1) 正常设备
	w := httptest.NewRecorder()
	r.ServeHTTP(w, httptest.NewRequest(http.MethodGet,
		fmt.Sprintf("/api/v1/edge-devices/%d/energy-forecast", testDeviceHTTP), nil))
	if w.Code != http.StatusOK {
		t.Fatalf("status=%d body=%s", w.Code, w.Body.String())
	}
	var env struct {
		Code int                    `json:"code"`
		Data EnergyForecastResponse `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
		t.Fatalf("decode: %v body=%s", err, w.Body.String())
	}
	if env.Code != 200 {
		t.Errorf("envelope code=%d want 200", env.Code)
	}
	if !env.Data.Available {
		t.Fatalf("expected available, reason=%q", env.Data.Reason)
	}
	if env.Data.TargetAt == nil {
		t.Error("target_at 缺失")
	}
	t.Logf("HTTP 200：hours=%.2f mode=%s conf=%s", env.Data.Hours, env.Data.Mode, env.Data.Confidence)

	// 2) 非法 id → 400
	w = httptest.NewRecorder()
	r.ServeHTTP(w, httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/abc/energy-forecast", nil))
	if w.Code != http.StatusBadRequest {
		t.Errorf("invalid id status=%d want 400", w.Code)
	}

	// 3) 不存在的设备 → 404（而不是 200 + "没有数据"）
	w = httptest.NewRecorder()
	r.ServeHTTP(w, httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/999999/energy-forecast", nil))
	if w.Code != http.StatusNotFound {
		t.Errorf("unknown device status=%d want 404", w.Code)
	}

	// 4) 非 GET 方法不得成功写入。
	//    gin 默认 HandleMethodNotAllowed=false，未匹配的方法走 NoRoute 返 404；
	//    无论 404 还是 405，只读保证都成立 —— 这里断言"不是 2xx"，
	//    而不是钉死某个具体码，避免测试绑死 gin 的配置开关。
	w = httptest.NewRecorder()
	r.ServeHTTP(w, httptest.NewRequest(http.MethodPost,
		fmt.Sprintf("/api/v1/edge-devices/%d/energy-forecast", testDeviceHTTP), nil))
	if w.Code >= 200 && w.Code < 300 {
		t.Errorf("POST status=%d，只读端点不应接受写请求", w.Code)
	}
}
