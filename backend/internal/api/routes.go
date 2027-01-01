package api

import (
	"fmt"
	"net/http"
	"strings"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/automation"
	"ehome/backend/internal/buildinfo"
	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/datasource"
	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/nodemgr"
	"ehome/backend/internal/notify"
	"ehome/backend/internal/ota"
	"ehome/backend/internal/provisioning"
	"ehome/backend/internal/sensorfield"
	"ehome/backend/internal/terminal"
	"ehome/backend/internal/websocket"
	"ehome/backend/pkg/metrics"

	"github.com/gin-gonic/gin"
	"github.com/prometheus/client_golang/prometheus/promhttp"
	"gorm.io/gorm"
)

func nowMillis() int64 {
	return time.Now().UnixMilli()
}

// SetupRoutes configures all API routes by domain
// apiBuildCommit 是构建期注入的 commit（默认 unknown，由 main 调 SetBuildCommit 覆盖）。
// 只在 /health 回显，不参与任何业务逻辑。
var apiBuildCommit = "unknown"

// SetBuildCommit 注入构建来源（main.go 从 ldflags 变量转发）。
func SetBuildCommit(c string) {
	if c != "" {
		apiBuildCommit = c
	}
}

// BuildHeaderName 是所有 /api/* 响应携带当前 build id 的响应头名（方案 §4.3）。
//
// 前端 apiClient 的响应拦截器在读 response.data **之前**拿它与
// import.meta.env.VITE_BUILD_ID 比对：不同就把页面置为 stale —— 这是"正在操作的
// 标签页在下一次 API 响应（通常秒级）就能感知发布"的那条通道（§6.4 通道 1）。
// 放进响应头而不是每个响应体：不用改任何既有响应契约，错误响应也天然带着它。
//
// main.go 的跨源 CORS 配置引用了这个名字来填 Access-Control-Expose-Headers
// （跨源部署时浏览器默认不给 JS 读自定义响应头）。改名字必须同时改那里。
const BuildHeaderName = "X-EHome-Build"

// buildHeaderMiddleware 给**所有 /api/* 响应（含错误）**加 X-EHome-Build。
//
// 覆盖范围刻意是 /api/ 前缀而不是全站：
//   - 静态资源由 gin 的 Static/NoRoute 直接给文件，浏览器按 immutable 缓存，
//     加头没有意义（前端也不经过 axios）；
//   - /health、/readyz、/metrics 是探针/抓取通道，不参与"旧页面提示"。
//
// 时序：头在 c.Next() **之前**写入，所以 JWT 401、参数 400、业务 409、NoRoute 404
// 这些"处理器提前返回"的响应也带着它（gin 在写状态行时序列化当前 header map）。
func buildHeaderMiddleware() gin.HandlerFunc {
	return func(c *gin.Context) {
		if path := c.Request.URL.Path; path == "/api" || strings.HasPrefix(path, "/api/") {
			c.Header(BuildHeaderName, buildinfo.BuildID())
		}
		c.Next()
	}
}

func SetupRoutes(r *gin.Engine, db *gorm.DB, wsHub *websocket.Hub, nodeMgr *nodemgr.Manager, otaMgr *ota.Manager, driverRegistry *drivers.Registry, options ...interface{}) {
	var controlPolicy ControlPolicy
	var commandService *commandexec.Service
	// alertEvaluatorOpt 阈值告警求值器 (方案 v0.4 §5.1.3): 经 *alert.Evaluator
	// option 注入 (main.go), CRUD 写路径调用 Invalidate 即时失效规则缓存。
	var alertEvaluatorOpt alertEvaluator
	// automationEvaluatorOpt 自动化策略求值器 (设计/自动化策略引擎方案.md v0.1):
	// 经 *automation.Evaluator option 注入 (main.go), 同上失效缓存。
	var automationEvaluatorOpt automationEvaluator
	// automationPlannerOpt 自动化编排器 (裁决 4 确认制闭环): 经 *automation.Planner
	// option 注入 (main.go), POST /automation-events/:id/confirm 人工确认执行。
	var automationPlannerOpt automationPlanner
	// automationManualTriggerOpt 手动触发器: 与 planner 同实例 (*automation.Planner),
	// 单独变量承接避免接口类型不含 TriggerRule 方法。
	var automationManualTriggerOpt automationManualTrigger
	// datasourceSvc 数据源主备领域服务 (设计/数据源主备与故障转移.md v1.0 §7):
	// 经 *datasource.Service option 注入 (main.go); 测试未注入时为 nil。
	var datasourceSvc *datasource.Service
	// sourceGroupSvc 来源组领域服务（设计/规则数据来源与复合来源-方案 §7.3）:
	// 经 *datasource.GroupService option 注入 (main.go)；未注入时 /source-groups
	// 九条路由注册显式 503 占位（不 nil 解引用、不静默 404）。
	var sourceGroupSvc *datasource.GroupService
	// notifyDispatcher 外发通知投递器 (设计/外发通知通道.md §4): 经 *notify.Dispatcher
	// option 注入 (main.go), 供 POST /notification-channels/:id/test 真发一条测试消息。
	// 与 datasourceSvc 同规矩: 未注入时 /test 显式 503, 而不是 nil 解引用 panic。
	var notifyDispatcher *notify.Dispatcher
	// fieldResolver 数据字段解析层 (设计/数据字段解析层-方案-2026-10-21.md §8):
	// 经 *sensorfield.Registry option 注入 (main.go); 未注入时四条 /sensor-fields
	// 路由注册显式 503 占位，保持路由存在且不 nil 解引用 panic。
	var fieldResolver *sensorfield.Registry
	// certMgr 证书轮换/库存 + BLE 鉴权密钥服务 (方案 v0.2 §5 / §6.2)。
	// 经 *certmgr.Manager option 注入 (main.go)；未注入时回落到
	// nodeMgr.CertManager()，两者都为空则 /nodes/:id/certificates* 与
	// /nodes/:id/ble-auth-key 注册显式 503 占位（不 404、不 nil panic）。
	var certMgr *certmgr.Manager
	// claimMgr 配网会话与配网材料服务（内部短时会话 + 按需确保 BLE key/PSK）。
	// 经 *provisioning.ClaimManager option 注入 (main.go)；未注入时
	// /device-provisioning* 与 /nodes/:id/provisioning-bundle 注册显式 503 占位
	//（不 404、不 nil panic）。
	var claimMgr *provisioning.ClaimManager
	var firmwareUploadPolicy FirmwareUploadPolicy
	for _, option := range options {
		switch value := option.(type) {
		case ControlPolicy:
			controlPolicy = value
		case *commandexec.Service:
			commandService = value
		// 具体类型判断 (非接口): *automation.Evaluator 与 *alert.Evaluator 都实现
		// Invalidate() 接口, 若用接口 case 会按序首个匹配, automation 永不到达。
		case *automation.Evaluator:
			automationEvaluatorOpt = value
		// 具体类型: *automation.Planner 有 ConfirmEvent 方法, 与上述无方法集交集。
		case *automation.Planner:
			automationPlannerOpt = value
			automationManualTriggerOpt = value
		case *datasource.Service:
			datasourceSvc = value
		case *datasource.GroupService:
			sourceGroupSvc = value
		case *notify.Dispatcher:
			notifyDispatcher = value
		case *sensorfield.Registry:
			fieldResolver = value
		case *certmgr.Manager:
			certMgr = value
		case *provisioning.ClaimManager:
			claimMgr = value
		case FirmwareUploadPolicy:
			firmwareUploadPolicy = value
		case alertEvaluator:
			alertEvaluatorOpt = value
		}
	}
	if certMgr == nil && nodeMgr != nil {
		certMgr = nodeMgr.CertManager()
	}
	controlPolicy = resolveControlPolicy(controlPolicy)
	// 安全响应头 / 请求体上限 / CSRF 必须挂在所有路由之前。
	r.Use(SecurityHeadersMiddleware())
	r.Use(BodyLimitMiddleware(DefaultBodyLimit, defaultBodyLimitSkip))
	r.Use(CSRFMiddleware())
	if wsHub != nil {
		SetSessionRevokedHook(func(sessionID string) { wsHub.DisconnectSession(sessionID) })
	}
	// 构建 id 响应头（§6.4 通道 1）：必须挂在所有路由之前 —— 挂在业务组里会让
	// v1 组之外的 /api/*（含 JWT 401）拿不到头。
	r.Use(buildHeaderMiddleware())
	// Global HTTP metrics middleware
	r.Use(func(c *gin.Context) {
		path := c.FullPath()
		if path == "" {
			path = c.Request.URL.Path
		}
		metrics.HTTPRequests.WithLabelValues(c.Request.Method, path).Inc()
		c.Next()
	})

	// Prometheus metrics endpoint — the canonical unauthenticated scrape
	// target. Prometheus/Alertmanager scrape from outside the API; requiring a
	// session token would break scraping. Exposed format only carries counts
	// over labels (consumer/table) — no row payloads, no PII.
	r.GET("/metrics", metricsAuthMiddleware(), gin.WrapH(promhttp.Handler()))

	// Health check (no auth required)
	r.GET("/health", func(c *gin.Context) {
		c.JSON(http.StatusOK, gin.H{"status": "ok", "commit": apiBuildCommit})
	})

	// 版本端点（方案 §4.3 / T2.2）：公开、根路由，与 /health 同级，**不进** v1 JWT 组。
	// 未登录可读（AC-12）；维护窗口内由维护引擎注册同一个 handler（见 maintenance.go）。
	r.GET("/api/v1/system/version", systemVersionHandler)

	// Login limiter (in-process sliding window; Redis retired in 方案 v3.4 §4 任务B).
	// 2026-11-15：in-session reauthentication 已删除（危险动作不再要求输密码），
	// 因此该 limiter 现在只服务登录。
	authLimiter := authservice.NewLoginLimiter(5, 15*time.Minute)
	registerAuthRoutesWithLimiter(r, db, authLimiter)

	// Firmware download — no auth (ESP32 fetches without JWT)
	RegisterFirmwareDownload(r)

	// API v1: every route in this group requires the authoritative single
	// subject session. Public endpoints are registered explicitly above.
	v1 := r.Group("/api/v1")
	v1.Use(JWTAuthWithDB(db))
	{
		// Phase 1 records actions durably but intentionally has no live
		// transport. The reviewed ChannelCmdV2 dispatcher is a Phase 2 gate.
		if commandService == nil {
			commandService = commandexec.NewService(db, deviceaction.NewBuiltInRegistry(driverRegistry))
		}
		v1.GET("/metrics/prometheus", gin.WrapH(promhttp.Handler()))
		registerAccountRoutesWithLimiter(v1, db, authLimiter)
		registerDeviceRoutes(v1, db, nodeMgr, driverRegistry, controlPolicy)
		registerDataRoutes(v1, db)
		registerOTARoutes(v1, db, otaMgr, nodeMgr, firmwareUploadPolicy)
		registerHARoutes(v1)
		registerTerminalRoutes(v1, db, nodeMgr, controlPolicy)
		registerMetricsRoutes(v1, db)

		// v2.2 routes
		registerNodeRoutes(v1, db, nodeMgr, driverRegistry)
		// Node-level device operations (reboot / factory reset). Registered
		// separately from registerNodeRoutes because it is the only node route
		// that performs a synchronous, acknowledged downlink.
		registerNodeDeviceOpRoutes(v1, db, nodeMgr)
		// 证书库存 / CERT_PUSH 下发 / BLE 鉴权密钥 (方案 v0.2 §5 / §6.2)。
		// certMgr 未注入时这些路由仍注册并返回 503。
		registerCertRoutes(v1, db, nodeMgr, certMgr)
		// 节点页添加节点配网会话（只写内部短时会话，不建 Node）与已存在节点重新配网材料。
		registerDeviceProvisioningRoutes(v1, db, claimMgr)
		registerProvisioningRoutes(v1, db, claimMgr)
		registerEdgeDeviceRoutes(v1, db, nodeMgr, driverRegistry)
		// 电量预测（还要多久用完 / 还要多久充满）：GET /edge-devices/:id/energy-forecast。
		// 只读端点，数据取自 telemetry_rollup_1m 的分钟桶（原始帧 24h@1Hz 会超
		// MaxDecodeFrames 解不出来，理由见 handler_energy_forecast.go 顶部说明）。
		registerEnergyForecastRoutes(v1, db)
		registerDeviceOperationRoutes(v1, commandService, wsHub)
		registerDriverCommandRoutes(v1, db, nodeMgr, driverRegistry)

		// v3.0: GPIO/PWM peripheral control routes
		registerPeriphRoutes(v1, db, nodeMgr)

		// Overview + Notification routes
		registerOverviewRoutes(v1, db)
		registerNotificationRoutes(v1, db)

		// 外发通知通道 (设计/外发通知通道.md §4 冻结契约): 通道 CRUD + 测试投递
		// + 投递审计。tester 未注入时仅 /test 返回 503, CRUD 与审计查询照常可用。
		registerNotificationChannelRoutes(v1, db, notifyDispatcher)

		// 阈值告警引擎 (方案 v0.4 §5.1.3 任务C): 规则 CRUD + 事件查询。
		// evaluator 经 options 注入 (main.go), 单测可传 nil。
		registerAlertRoutes(v1, db, alertEvaluatorOpt)

		// 自动化策略引擎 (设计/自动化策略引擎方案.md v0.1): 规则 CRUD + 事件查询 + 手动触发。
		// planner 供裁决 4 确认制闭环 (POST /automation-events/:id/confirm)。
		// trigger 供手动触发端点 (POST /automation-rules/:id/trigger), 与 planner 同实例。
		// commandService 供 §5.3 校验补强 (action_id Catalog 存在性 + params 规范化)。
		registerAutomationRoutes(v1, db, automationEvaluatorOpt, automationPlannerOpt, automationManualTriggerOpt, commandService)

		// Data reports (placeholder)
		registerDataReportRoutes(v1, db)

		// Data source CRUD routes + /edge-devices/:id/failover-logs (v1.0 §7)。
		// 未注入领域服务时注册显式 503 占位，避免 nil 解引用 panic，并保持路由存在。
		//
		// 2026-10-23: failover-logs 从 /devices/:id 挂到 /edge-devices/:id ——
		// 逻辑设备层移除后，故障切换日志的主语就是边缘设备本身。
		if datasourceSvc == nil {
			registerDataSourceUnavailable(v1.Group("/data-sources"))
			registerFailoverLogUnavailable(v1.Group("/edge-devices"))
		} else {
			registerDataSourceRoutes(v1.Group("/data-sources"), datasourceSvc, db)
			registerFailoverLogRoutes(v1.Group("/edge-devices"), datasourceSvc)
		}
		// 来源总览（数据流架构 v1 §4.1）：**只读投影**端点。
		//
		// 与上面 CRUD 分注册的理由：本组只注册 GET ⇒ 同路径的 POST/PUT/DELETE
		// 由 gin 返 405。这是协议层的只读保证，不依赖前端自律 —— 运维脚本
		// 用 curl 也写不进去。旧 CRUD 保留（deprecated）供既有脚本兼容。
		registerSourceOverviewRoute(v1.Group("/data-sources"), db)

		// 来源组 CRUD + 成员/切换/审计查询（设计/规则数据来源与复合来源-方案 §7.3）。
		// 未注入领域服务时注册 503 占位。
		registerSourceGroupRoutes(v1, db, sourceGroupSvc)

		// 坐标来源（2026-11-14）：日出日落规则的地理位置/时区解析。
		registerGeoRoutes(v1)

		// 数据字段解析层 (设计/数据字段解析层-方案-2026-10-21.md §8.1–§8.4):
		// /sensor-fields、/resolve、/preview、/schema 四条只读+试算端点。
		// 未注入 resolver 时注册 503 占位（测试/API-only 部署路径）。
		registerSensorFieldRoutes(v1, db, fieldResolver)

		// Vendor + DeviceModel + DeviceCategory CRUD
		registerVendorRoutes(v1, db)

		// WebSocket endpoint (general)
		v1.GET("/ws", wsHub.HandleWebSocket)
		// WebSocket status endpoint (alias)
		v1.GET("/ws/status", wsHub.HandleWebSocket)

	}

	// Terminal WebSocket endpoint (separate handler with callbacks)
	// This endpoint also requires JWT auth via query param
	termWSHandler := terminal.NewWSHandler(
		wsHub,
		func(channelID uint) ([]terminal.Entry, error) {
			if !controlPolicy.rawWritesEnabled() {
				return nil, fmt.Errorf("raw terminal diagnostics are disabled")
			}
			return nodeMgr.TerminalMgr().GetHistory(channelID, 256), nil
		},
		validatedTerminalWriteSender(db, func(deviceID string, channelID uint32, data []byte, readSize uint32) error {
			if !controlPolicy.rawWritesEnabled() {
				return fmt.Errorf("raw terminal writes are disabled; use an audited diagnostics service")
			}
			return nodeMgr.SendWriteCommand(deviceID, channelID, data, readSize)
		}),
	)
	r.GET("/api/v1/ws/terminal", JWTAuthWithDB(db), termWSHandler.HandleTerminalWS)
}
