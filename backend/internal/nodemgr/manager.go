package nodemgr

import (
	"context"
	"fmt"
	"strings"
	"sync"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/config"
	"ehome/backend/internal/databus"
	"ehome/backend/internal/deviceinit"
	"ehome/backend/internal/downlink"
	"ehome/backend/internal/drivers"
	"ehome/backend/internal/logstream"
	"ehome/backend/internal/models"
	"ehome/backend/internal/offlinedetector"
	"ehome/backend/internal/ota"
	"ehome/backend/internal/pendingwrite"
	"ehome/backend/internal/telemetry"
	"ehome/backend/internal/terminal"
	"ehome/backend/internal/websocket"
	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/logger"
	"ehome/backend/pkg/metrics"
	"ehome/backend/pkg/parser"

	"gorm.io/gorm"
)

// Manager handles node lifecycle and message processing
type Manager struct {
	db              *gorm.DB
	downlink        downlink.Publisher
	wsHub           *websocket.Hub
	otaMgr          *ota.Manager
	hashMgr         *ConfigHashManager
	pendingWrite    *pendingwrite.Manager
	deviceInit      *deviceinit.Orchestrator
	termMgr         *terminal.Manager
	offlineDetector *offlinedetector.Detector
	driverRegistry  *drivers.Registry
	stopCh          chan struct{}
	stopOnce        sync.Once
	wg              sync.WaitGroup     // for worker pool graceful shutdown
	dataCh          chan dataReportJob // worker pool job channel

	// F7.6: Ping tracking for retry/timeout
	pingTracker *PingTracker
	// latestSinkFn 数据层时序化 (v3.4 §3.2.4): 最新值缓存更新回调,
	// main.go 启动时经 SetLatestSinkFn 注入 (api.SetLatestValue), nil 时跳过。
	latestSinkFn func(models.UnifiedData)
	// alertEvaluator 阈值告警引擎 (方案 v0.4 §5 任务C): main.go 经
	// SetAlertEvaluator 注入, 构造 SensorParserConsumer 时注入解析后回调。
	alertEvaluator interface {
		Evaluate(edgeDeviceID uint, fields []parser.Field, at time.Time)
	}
	// automationEvaluator 自动化策略引擎 (设计/自动化策略引擎方案.md v0.1):
	// main.go 经 SetAutomationEvaluator 注入, 与 alertEvaluator 并列不合并。
	automationEvaluator interface {
		Evaluate(edgeDeviceID uint, fields []parser.Field, at time.Time)
	}
	// sourceHealthSink 数据源主备 (设计/数据源主备与故障转移.md §4): 解析成功
	// 健康回调, main.go 经 SetSourceHealthSink 二阶段注入到所有已构建 consumer。
	sourceHealthSink func(edgeDeviceID uint, sensorNames []string, at time.Time)
	// telemetryRollupSink L3 分钟级预聚合采样回调 (方案 §5.2): main.go 经
	// SetTelemetryRollupSink 二阶段注入到所有已构建 consumer, 与上面几个 sink 同范式。
	telemetryRollupSink func(edgeDeviceID uint, fields []parser.Field, at time.Time)
	// telemetrySink L2 帧级编码双写旁路 (方案 §7 阶段2 第2步): main.go 经
	// SetTelemetrySink 注入。nil = 未启用 (默认), 主写入路径零额外开销。
	telemetrySink telemetry.Sink

	// deviceOps pairs node-level device-op ACKs (0x23) with their requests
	// (0x22). Node-level because a collector reboot has no channel, manifest
	// or edge-device id, so it does not belong in the edge-device pipeline.
	deviceOps *DeviceOpTracker

	// deviceOpTimeout is how long a device op waits for its ACK; 0 = default.
	deviceOpTimeout time.Duration

	// v2.1: Sync mechanism
	eventBus *ConfigEventBus
	syncGate *SyncGate

	// v2.5: Log stream event bus + consumer manager
	logBus        *logstream.LogEventBus
	logDBConsumer *logstream.DBConsumer
	logCleanup    *logstream.LogCleanup

	// v2.5: Data event bus (replaces inline processDataReportJob heavy logic)
	dataBus        *databus.DataEventBus
	periphMu       sync.Mutex
	periphIntentMu sync.Mutex
	periphPending  map[uint32]periphRequestMeta
	periphLatest   map[string]uint32
	// periphWaiters/periphResults bridge asynchronous PeriphRsp frames to
	// synchronous HTTP callers (ADC read). Keyed by request_id.
	periphWaiters sync.Map
	periphResults sync.Map
	// scanWaiters correlates asynchronous I2C ScanReport frames with the HTTP
	// request that triggered them (request_id -> chan i2cScanResult).
	scanWaiters sync.Map
	commandExec *commandexec.Service

	// certMgr 证书轮换服务（CERT_PUSH / CERT_PUSH_ACK 0x24/0x25 的
	// 服务端一半）。由 main.go 经 SetCertManager 注入；nil = 该部署未启用
	// 证书管理（API-only / 单测），此时 ACK 帧只记日志不处理。
	//
	// 为什么注入而不是在 nodemgr 里 new：证书库存/校验/签发属于 certmgr，
	// nodemgr 只负责「把收到的帧交给它」——与 otaMgr / commandExec 同一范式。
	certMgr *certmgr.Manager
	// deviceClaimConsumer 在 Hello 创建/复用节点时消费待配网认领（设计 §2.3.3）。
	// 由 main.go 经 SetDeviceClaimConsumer 注入；nodemgr 不 import provisioning
	//（由接口依赖倒置避免包循环）。nil = 未启用待配网功能，Hello 行为不变。
	deviceClaimConsumer DeviceClaimConsumer

	// parserConsumers 持有所有 sensor_parser 消费者引用, 供 setter
	// 在 NewManager 之后注入 alert/automation/latest sink (并发安全: setter 与
	// 数据帧消费在 main.go 启动序列上串行, 之后 sink 不再变更)。
	parserConsumers []*databus.SensorParserConsumer
}

type periphRequestMeta struct {
	deviceID                       string
	periphType, resourceID, action uint8
	hardwareID                     string
	pin                            int
	created                        time.Time
	previousValue                  uint32
	provisionalValue               uint32
}

func (m *Manager) LockPeriphIntent()   { m.periphIntentMu.Lock() }
func (m *Manager) UnlockPeriphIntent() { m.periphIntentMu.Unlock() }

// SetLatestSinkFn 注入最新值缓存回调 (数据层时序化 v3.4 §3.2.4, main.go 接线)。
// 同时推送给所有已构建的 sensor_parser consumers — NewManager 注册时 sink 还是 nil,
// 必须 setter 二阶段注入, 否则 consumers 持有的 sink 字段永远是 nil。
func (m *Manager) SetLatestSinkFn(fn func(models.UnifiedData)) {
	m.latestSinkFn = fn
	for _, p := range m.parserConsumers {
		p.SetLatestSink(fn)
	}
}

// SetAlertEvaluator 注入阈值告警求值器 (方案 v0.4 §5.1.2, main.go 接线)。
func (m *Manager) SetAlertEvaluator(ev interface {
	Evaluate(edgeDeviceID uint, fields []parser.Field, at time.Time)
}) {
	m.alertEvaluator = ev
	for _, p := range m.parserConsumers {
		p.SetAlertSink(ev.Evaluate)
	}
}

// SetAutomationEvaluator 注入自动化策略求值器 (设计/自动化策略引擎方案.md v0.1,
// main.go 接线), 与 alertEvaluator 并列不合并。
func (m *Manager) SetAutomationEvaluator(ev interface {
	Evaluate(edgeDeviceID uint, fields []parser.Field, at time.Time)
}) {
	m.automationEvaluator = ev
	for _, p := range m.parserConsumers {
		p.SetAutomationSink(ev.Evaluate)
	}
}

// SetSourceHealthSink 注入数据源健康成功回调 (设计/数据源主备与故障转移.md §4,
// main.go 接线)。完全仿 SetLatestSinkFn: 必须同时推送到所有已构建的
// parserConsumers——NewManager 注册时 sink 还是 nil, 只赋值字段不推送则
// consumer 持有的 sink 永远为 nil (引擎"从未触发"复发的根因)。
func (m *Manager) SetSourceHealthSink(sink func(edgeDeviceID uint, sensorNames []string, at time.Time)) {
	m.sourceHealthSink = sink
	for _, p := range m.parserConsumers {
		p.SetSourceHealthSink(sink)
	}
}

// SetTelemetryRollupSink 注入 L3 分钟级预聚合采样回调 (方案 §5.2, main.go 接线)。
// 完全仿 SetSourceHealthSink: 必须同时推送到所有已构建的 parserConsumers ——
// NewManager 注册时 sink 还是 nil, 只赋值字段不推送则 consumer 持有的 sink 永远为 nil
// (本仓「引擎从未触发」复发的根因, 见 SetSourceHealthSink 注记)。
//
// 命名: 不能叫 SetRollupSink —— 那是已退役符号 (旧 unified_data_rollup_1m 的写入件),
// datalifecycle/rollup_retirement_gate_test.go 的源码门禁会判红。
func (m *Manager) SetTelemetryRollupSink(sink func(edgeDeviceID uint, fields []parser.Field, at time.Time)) {
	m.telemetryRollupSink = sink
	for _, p := range m.parserConsumers {
		p.SetTelemetryRollupSink(sink)
	}
}

// SetTelemetrySink 注入 L2 帧级编码双写旁路 (方案 §7 阶段2 第2步, main.go 接线)。
// 同 SetSourceHealthSink 范式: 赋值 + 推送给所有已构建 consumer。
// sink 为 nil (开关关闭时的 SinkOrNil 返回 nil) ⇒ consumer 侧整条旁路不存在。
func (m *Manager) SetTelemetrySink(sink telemetry.Sink) {
	m.telemetrySink = sink
	for _, p := range m.parserConsumers {
		p.SetTelemetrySink(sink)
	}
}

// NewManager creates a new node manager.
//
// parserShards fans the heavy consumers (sensor_parser, db_persist) out into
// that many independent bus workers keyed by node ID (0/1 = legacy single
// consumer). Each shard uses its own streamReassembler: buffers are keyed by
// (deviceID, requestID), so per-device reassembly stays shard-local.
func NewManager(db *gorm.DB, downlinkPublisher downlink.Publisher, wsHub *websocket.Hub, offlineDetector *offlinedetector.Detector, otaMgr *ota.Manager, registries ...*drivers.Registry) *Manager {
	driverRegistry := drivers.NewRegistry()
	if len(registries) > 0 && registries[0] != nil {
		driverRegistry = registries[0]
	} else {
		drivers.RegisterBuiltInDrivers(driverRegistry)
	}
	mgr := &Manager{
		db:              db,
		downlink:        downlinkPublisher,
		wsHub:           wsHub,
		otaMgr:          otaMgr,
		hashMgr:         NewConfigHashManager(),
		pendingWrite:    pendingwrite.NewManager(downlinkPublisher, db),
		deviceInit:      deviceinit.NewOrchestrator(db, downlinkPublisher, driverRegistry),
		termMgr:         terminal.NewManager(),
		offlineDetector: offlineDetector,
		driverRegistry:  driverRegistry,
		stopCh:          make(chan struct{}),
		periphPending:   make(map[uint32]periphRequestMeta),
		periphLatest:    make(map[string]uint32),
	}
	mgr.pingTracker = NewPingTracker()
	mgr.deviceOps = NewDeviceOpTracker()

	// v2.2: Initialize sync mechanism (no epoch generator)
	mgr.eventBus = NewConfigEventBus(1024)
	mgr.syncGate = NewSyncGate(mgr, mgr.eventBus)

	// v2.5: Initialize log stream event bus + consumers
	mgr.logBus = logstream.NewLogEventBus()
	mgr.logDBConsumer = logstream.NewDBConsumer(db)
	mgr.logBus.Register(mgr.logDBConsumer)
	mgr.logBus.Register(logstream.NewWSConsumer(wsHub))

	// NodeLog is migrated at application startup with the rest of the schema;
	// do not make manager construction perform DDL in request/unit-test paths.
	mgr.logCleanup = logstream.NewLogCleanup(db, 72*time.Hour, time.Hour)
	mgr.logCleanup.Start()

	// v2.5: Initialize data event bus + consumers
	mgr.dataBus = databus.NewDataEventBus()
	mgr.dataBus.Register(databus.NewTerminalConsumer(mgr.termMgr))
	mgr.dataBus.Register(databus.NewWSPushConsumer(wsHub))
	mgr.dataBus.Register(databus.NewDataMetricsConsumer())
	mgr.dataBus.Register(databus.NewPendingWriteConsumer(mgr.pendingWrite, mgr.deviceInit, db))

	// 解析器消费者立即构建 (sensor_parser/db_persist), sink 由 setter 后续注入。
	// 之所以允许 setter 后注入: sensorParser 把 sink 当函数指针读 (非持有值拷贝),
	// 调用方 (main.go) 的 SetAlertEvaluator / SetAutomationEvaluator / SetLatestSinkFn
	// 在 NewManager 之后 / Start 之前调用, 时序仍然安全 (单线程 main goroutine)。
	mgr.buildParserConsumers()

	// G10: 启动时先播报一次在线数，避免首次离线检测循环（最多 1s）之前的空窗。
	//
	// 注意这**不是**该指标的唯一维护者：原先只有这一处 Set()，于是 ehome_nodes_online
	// 在进程整个生命周期里被冻结在启动瞬间的读数（2026-10-06 现场实测：
	// DB 3 个节点在线，指标仍报 2）。之后每秒由
	// offlinedetector.checkDBLastSeen → publishNodesOnline 刷新，见该函数处的说明
	// （它驱动的是 critical 告警 EhomeAllNodesOffline，不能停在陈旧值上）。
	var onlineCount int64
	mgr.db.Model(&models.Node{}).Where("status = ?", "online").Count(&onlineCount)
	metrics.NodesOnline.Set(float64(onlineCount))

	return mgr
}

// buildParserConsumers 构建 sensor_parser/db_persist 消费者并注册到 dataBus。
// 由 NewManager 调用一次; alert/automation/latest sink 此时仍为 nil,
// 由 main.go 在 NewManager 之后经 setter 二阶段注入 (setter 会推送到
// mgr.parserConsumers 持有的所有 consumer 引用)。
func (mgr *Manager) buildParserConsumers() {
	db := mgr.db
	wsHub := mgr.wsHub
	offlineDetector := mgr.offlineDetector
	driverRegistry := mgr.driverRegistry

	var deviceActivity func(uint)
	if offlineDetector != nil {
		deviceActivity = offlineDetector.OnEdgeDeviceData
	}
	// 注: 数据层时序化 v3.4 §3.2.2 的 rollup 聚合链路 (RollupConsumer / rollupSink
	// 注入) 已于 2026-09-15 退役删除, 此处的停写注释随之移除。
	// 数据层时序化 (v3.4 §3.2.4): 最新值缓存回调 (main.go 经 SetLatestSinkFn 接线,
	// 避免 nodemgr→api 编译期依赖)。
	latestSinkFn := mgr.latestSinkFn
	// 阈值告警引擎 (方案 v0.4 §5.1.2): 求值器 (main.go 经 SetAlertEvaluator 接线)。
	alertEval := mgr.alertEvaluator
	// 自动化策略引擎 (设计/自动化策略引擎方案.md v0.1): 求值器 (main.go 经
	// SetAutomationEvaluator 接线), 与 alertEval 并列。
	automationEval := mgr.automationEvaluator
	// 数据源主备 (设计/数据源主备与故障转移.md §4): 解析成功健康回调 (main.go
	// 经 SetSourceHealthSink 接线), 与 alertEval/automationEval 并列。
	sourceHealthSink := mgr.sourceHealthSink
	// L3 分钟级预聚合 + L2 帧级编码双写 (方案 §5.2 / §7 阶段2): 与上面几个 sink 同范式,
	// main.go 在 NewManager 之后二阶段注入; 这里取快照供首次构建时注入(通常仍为 nil)。
	telemetryRollupSink := mgr.telemetryRollupSink
	telemetrySink := mgr.telemetrySink
	parserShards := parserShardCount()
	var reassemblers []databus.Reassembler
	for i := 0; i < parserShards; i++ {
		reassemblers = append(reassemblers, newStreamReassembler())
	}
	for i := 0; i < parserShards; i++ {
		parser := databus.NewSensorParserConsumerWithRegistry(db, wsHub, reassemblers[i], driverRegistry, deviceActivity)
		parser.SetTerminalManager(mgr.termMgr)
		mgr.parserConsumers = append(mgr.parserConsumers, parser)
		// 数据层时序化 (v3.4 §3.2.4): 最新值缓存回调注入。
		// 注意: 通过函数变量间接引用 api.SetLatestValue, 避免 nodemgr→api 编译期
		// 依赖 (api 已依赖 nodemgr); main.go 启动时接线。
		if latestSinkFn != nil {
			parser.SetLatestSink(latestSinkFn)
		}
		// 阈值告警引擎 (方案 v0.4 §5.1.2): 解析后回调注入 (alert.Evaluator)。
		if alertEval != nil {
			parser.SetAlertSink(alertEval.Evaluate)
		}
		// 自动化策略引擎 (设计/自动化策略引擎方案.md v0.1): 解析后回调注入,
		// 与 alertSink 同点并列。
		if automationEval != nil {
			parser.SetAutomationSink(automationEval.Evaluate)
		}
		// 数据源主备 (设计/数据源主备与故障转移.md §4): 解析成功健康回调注入,
		// 与 alertSink/automationSink 同点并列。
		if sourceHealthSink != nil {
			parser.SetSourceHealthSink(sourceHealthSink)
		}
		// L3 分钟级预聚合采样回调 (方案 §5.2): 解析成功路径上调用, 与写库解耦。
		if telemetryRollupSink != nil {
			parser.SetTelemetryRollupSink(telemetryRollupSink)
		}
		// L2 帧级编码双写旁路 (方案 §7 阶段2 第2步): nil = 未启用(默认)。
		if telemetrySink != nil {
			parser.SetTelemetrySink(telemetrySink)
		}
		// db_persist 消费者已随 device_data 整表退役删除（2026-11-11，
		// docs/设计/原始数据退役-改造方案-2026-11-11.md §1.2/§2.1）。
		//
		// 为什么它的删除是安全的：它此前唯一的职责是「把原始字节写 device_data」，
		// 而产品裁决「原始数据不入库」。原先它比 sensor_parser 多覆盖的三类样本
		// （ErrorCode!=0 / 空 raw / Handle 内拒收）现在分别由以下路径承载：
		//   · ErrorCode!=0 与空 raw → consumers_light.go 的 "rejected at ingest" WARN；
		//   · 解析失败（含 Handle 内拒收）→ consumers_heavy.go 的 "decode failed" WARN。
		// 即取证能力从"完整原始字节落库"降级为"失败样本前缀 128B 进日志"
		// （方案 §4.2/§4.4 的能力损失表已明确接受）。
		if parserShards <= 1 {
			mgr.dataBus.Register(parser)
			break
		}
		mgr.dataBus.Register(databus.NewShardConsumer(parser, i, parserShards))
	}
}

// parserShardOverride lets tests pin the heavy-consumer shard count. In
// production the value comes from config.Load() (ingest.parser_shards /
// EHOME_PARSER_SHARDS), which reads the same config.yaml main.go already
// loaded; NewManager runs before any override matters.
var parserShardOverride int

// parserShardCount resolves the heavy-consumer shard count. Each parser
// shard owns its own streamReassembler; reassembly buffers are keyed by
// (deviceID, requestID) so they stay shard-local.
func parserShardCount() int {
	if parserShardOverride > 0 {
		return parserShardOverride
	}
	if cfg := config.Load(); cfg != nil {
		return cfg.ParserShards()
	}
	return 1
}

func (m *Manager) Start() {
	m.startWorkerPool()

	// v2.1: Start SyncGate event consumer
	m.syncGate.Start()

	logger.Infof("Collector manager started")
	<-m.stopCh
	// Drain workers: close channel then wait
	close(m.dataCh)
	m.wg.Wait()
	if m.dataBus != nil {
		m.dataBus.Stop()
	}
	if m.logBus != nil {
		m.logBus.Stop()
	}
	if m.logCleanup != nil {
		m.logCleanup.Stop()
	}
	logger.Infof("All workers drained")
}

// Stop begins graceful shutdown. It is safe to call more than once.
func (m *Manager) Stop() {
	m.stopOnce.Do(func() {
		close(m.stopCh)
	})
}

// PendingWrite returns the pending write manager for external access (e.g. API)
func (m *Manager) PendingWrite() *pendingwrite.Manager {
	return m.pendingWrite
}

// TerminalMgr returns the terminal manager for external access
func (m *Manager) TerminalMgr() *terminal.Manager {
	return m.termMgr
}

// SetCommandExecutionService connects the independently constructed control
// domain after composition root setup. Keeping this setter explicit avoids a
// nodemgr↔commandexec construction cycle.
func (m *Manager) SetCommandExecutionService(service *commandexec.Service) {
	m.commandExec = service
}

// SetCertManager injects the certificate rotation service. Must be called
// before Start (main.go wires it right after construction).
//
// nil is a supported state: a deployment without certificate management still
// receives 0x25 frames from devices that were provisioned elsewhere, and those
// must be logged and dropped rather than panic.
func (m *Manager) SetCertManager(mgr *certmgr.Manager) {
	m.certMgr = mgr
}

// CertManager exposes the certificate service (API handlers construct their
// routes from it; nil means the feature is not configured on this deployment).
func (m *Manager) CertManager() *certmgr.Manager {
	return m.certMgr
}

// DeviceClaimConsumer 是待配网认领的消费方接口（由 provisioning.ClaimManager 实现）。
// PeekClaim 在 Create/Save 前取名；ConsumeForNode 在节点持久化成功后删除 claim 并审计。
type DeviceClaimConsumer interface {
	PeekClaim(ctx context.Context, nodeID string) (name string, found bool, err error)
	ConsumeForNode(ctx context.Context, nodeID string) (name string, consumed bool, err error)
}

// SetDeviceClaimConsumer 注入待配网认领消费者。必须在设备监听启动前调用
// （main.go 在 startDeviceTransport 之前接线）。
func (m *Manager) SetDeviceClaimConsumer(consumer DeviceClaimConsumer) {
	m.deviceClaimConsumer = consumer
}

// HandleMessage processes incoming MQTT messages from devices
// HandleMessage is the 2.x (MQTT) entry point: the topic carries the node id.
//
// It stays for the dual-stack window (design 7.3 P0-P3): the backend must keep
// serving 2.8.0 devices over MQTT while 3.0 rolls out. It is a thin wrapper so
// that BOTH transports share one dispatch switch -- two switches would be two
// definitions of "which messages exist", and they would drift.
func (m *Manager) HandleMessage(topic string, payload []byte) {
	parts := strings.Split(topic, "/")
	if len(parts) < 3 {
		logger.Infof("Invalid topic: %s", topic)
		return
	}
	deviceID := parts[1]
	if len(payload) < 1 {
		logger.Infof("Empty payload from %s", deviceID)
		return
	}
	// On MQTT the payload's first byte IS the type; there is no header.
	m.HandleFrame(deviceID, payload[0], payload)
}

// HandleFrame is the 3.0 (TCP+TLS) entry point: the node id comes from the
// client certificate and the type comes from the 12-byte frame header.
//
// ⚠ The message type appears TWICE on the 3.0 wire:
//
//	[12-byte header, type at offset 3][payload, whose first byte is ALSO the type]
//
// The payload keeps its leading type byte because every existing decoder
// (frame.NewDecoder -> MsgType()) reads and validates it; that is the 2.x
// convention and it is what the shared wire_primitives.txt vectors encode
// (case writecmd_golden: "type 6" -> wire starts "06...").
//
// Nothing in the old protocol could disagree with itself, so no check existed.
// Now two copies can diverge, and the failure would be SILENT in the worst way:
// routing would follow the header while parsing followed the payload, so a
// frame could be dispatched as one type and decoded as another. Hence the
// explicit agreement check below.
func (m *Manager) HandleFrame(deviceID string, msgType uint8, payload []byte) {
	// Update heartbeat on every message (no-op since Redis retirement;
	// offline detection relies on DB last_seen)
	if m.offlineDetector != nil {
		m.offlineDetector.UpdateHeartbeat(deviceID)
	}

	if len(payload) < 1 {
		logger.Infof("Empty payload from %s", deviceID)
		return
	}
	if payload[0] != msgType {
		// Two sources of truth disagree. Reject rather than pick one: whichever
		// we picked, the other half of the pipeline would use the other value.
		metrics.FrameTypeMismatchTotal.Inc()
		logger.Warnf("[%s] Frame type mismatch: header says 0x%02X, payload says 0x%02X -- dropped",
			deviceID, msgType, payload[0])
		return
	}
	logger.Debugf("[%s] Received msg type 0x%02X (%d bytes)", deviceID, msgType, len(payload))

	// Record message type as metric
	typeName := frame.MsgTypeName(msgType)
	metrics.MessagesReceived.WithLabelValues(typeName).Inc()

	switch msgType {
	case frame.MsgHello:
		m.handleHello(deviceID, payload)
	case frame.MsgStatusRpt:
		m.handleStatusReport(deviceID, payload)
	case frame.MsgDataRpt:
		m.handleDataReport(deviceID, payload)
	case frame.MsgDataBatch:
		m.handleDataBatch(deviceID, payload)
	case frame.MsgConfigRslt:
		m.handleConfigResult(deviceID, payload)
	case frame.MsgWriteRsp:
		m.handleWriteResponse(deviceID, payload)
	case frame.MsgPong:
		m.handlePong(deviceID, payload)
	case frame.MsgPing:
		m.handlePing(deviceID, payload) // BUG-12: handle device→server Ping
	case frame.MsgOtaProg:
		m.otaMgr.HandleOtaProgress(deviceID, payload)
	case frame.MsgScanRpt:
		m.handleScanReport(deviceID, payload)
	case frame.MsgDeviceOpAck:
		m.handleDeviceOpAck(deviceID, payload)
	case frame.MsgQueryRsp:
		m.handleQueryResponse(deviceID, payload)
	case frame.MsgConfigReport:
		m.handleConfigReport(deviceID, payload)
	case frame.MsgConfigSyncReq:
		m.handleConfigSyncRequest(deviceID, payload)
	case frame.MsgResourceReport:
		m.handleResourceReport(deviceID, payload)
	case frame.MsgChannelCmdV2Ack, frame.MsgChannelCmdV2Final:
		m.handleChannelCmdV2Response(deviceID, payload)
	case frame.MsgPeriphRsp:
		m.handlePeriphResponse(deviceID, payload)
	case frame.MsgLogStream:
		m.handleLogStream(deviceID, payload)
	case frame.MsgDiagReport:
		m.handleDiagReport(deviceID, payload)
	case frame.MsgMemRpt:
		m.handleMemReport(deviceID, payload)
	case frame.MsgCertPushAck:
		// CERT_PUSH_ACK (0x25). The certificate manager owns convergence; this
		// is only the routing decision, so a malformed ACK is logged and dropped
		// instead of tearing down the session (handler never returns fatally).
		m.handleCertPushAck(deviceID, payload)

	// Unimplemented message types — log warning, no panic
	case frame.MsgConfigMfst:
		logger.Warnf("[%s] Unimplemented msg type: ConfigManifest (0x%02X) — no handler", deviceID, msgType)
	case frame.MsgOtaCmd:
		logger.Warnf("[%s] Unimplemented msg type: OtaCommand (0x%02X) — no handler", deviceID, msgType)
	case frame.MsgScanReq:
		logger.Warnf("[%s] Unimplemented msg type: ScanRequest (0x%02X) — no handler", deviceID, msgType)
	case frame.MsgConfigQuery:
		logger.Warnf("[%s] Unimplemented msg type: ConfigQuery (0x%02X) — no handler", deviceID, msgType)
	case frame.MsgConfigSyncRsp:
		logger.Warnf("[%s] Unimplemented msg type: ConfigSyncResponse (0x%02X) — no handler", deviceID, msgType)

	default:
		logger.Warnf("[%s] Unknown msg type: 0x%02X", deviceID, msgType)
	}
}

// === Helpers ===

// buildHashData serializes templates + channels + edge_devices + dmaConfigs into bytes for hash calculation.
// v2.4: added edge_devices — previously missing, causing hash to not change when edge_device
// config (hardware_id, interval_ms, enabled) was modified. Device would receive stale config after reboot.
func (m *Manager) buildHashData(
	templates []models.ConfigTemplate,
	channels []models.Channel,
	edgeDevices []models.EdgeDevice,
	deviceConfigs []models.DeviceConfig,
	dmaConfigs []models.DmaChannelConfig,
	gpioConfigs []models.GPIOConfig,
	pwmConfigs []models.PWMConfig,
) []byte {
	var buf []byte
	for _, t := range templates {
		buf = append(buf, []byte(fmt.Sprintf("t:%d:%s:%d:%d:",
			t.ID, t.WriteData, t.ReadLength, t.DelayMs))...)
	}
	for _, c := range channels {
		buf = append(buf, []byte(fmt.Sprintf("c:%d:%s:%s:%d:%v:%s:",
			c.ID, c.HardwareID, c.TemplateIDs, c.IntervalMs, c.Enabled, c.BusConfig))...)
	}
	for _, ed := range edgeDevices {
		buf = append(buf, []byte(fmt.Sprintf("e:%d:%d:%s:%d:%v:%s:",
			ed.ID, ed.DeviceConfigID, ed.HardwareID, ed.IntervalMs, ed.Enabled, string(ed.CommandIntervals)))...)
	}
	for _, dc := range deviceConfigs {
		buf = append(buf, []byte(fmt.Sprintf("dc:%d:%s:%s:%s:%s:%s:%s:%s:",
			dc.ID, dc.DeviceType, dc.DeviceModel, string(dc.Connection), string(dc.Parser), string(dc.InitFlow), string(dc.Operations), dc.Status))...)
	}
	for _, d := range dmaConfigs {
		buf = append(buf, []byte(fmt.Sprintf("d:%d:%v:%s:", d.DmaID, d.Enabled, d.BindTo))...)
	}
	for _, g := range gpioConfigs {
		buf = append(buf, []byte(fmt.Sprintf("g:%d:%d:%d:%v:", g.Pin, g.Direction, g.InitialLevel, g.Enabled))...)
	}
	for _, p := range pwmConfigs {
		buf = append(buf, []byte(fmt.Sprintf("p:%s:%d:%d:%d:%d:%d:%v:%v:",
			p.HardwareID, p.Channel, p.Pin, p.Frequency, p.Duty, p.Resolution, p.AutoStart, p.Enabled))...)
	}
	return buf
}

// triggerDeviceInit finds devices for a node and triggers initialization.
func (m *Manager) triggerDeviceInit(nodeID string, deviceID string) {
	devices, err := m.loadInitializableEdgeDevices(nodeID)
	if err != nil {
		logger.Warnf("[%s] Failed to load edge devices for init: %v", deviceID, err)
		return
	}
	for _, dev := range devices {
		if m.deviceInit.InitIfNeeded(dev, deviceID) {
			logger.Infof("[%s] Triggered device init: type=%s ch=%d", deviceID, dev.Type, dev.ChannelID)
		}
	}
}

// peripheralExcludedTypes lists channel types that represent standalone
// peripheral resources (GPIO/PWM) rather than bus channels. The numeric
// ESP32 enum values "4"/"6" are retained for backward compatibility with
// legacy stored rows: MigrateGPIOChannels / RetireLegacyPWMChannels disable
// (do not delete) such rows at startup, so pre-migration numeric values can
// still appear in Channel.hardware_type / bus_type.
var peripheralExcludedTypes = []string{"GPIO", "PWM", "4", "6"}

// loadInitializableEdgeDevices applies the same fail-closed transport contract as API init.
func (m *Manager) loadInitializableEdgeDevices(nodeID string) ([]models.EdgeDevice, error) {
	var devices []models.EdgeDevice
	err := m.db.Joins("JOIN channels ON channels.id = edge_devices.channel_id").
		Where("edge_devices.node_id = ?", nodeID).
		Where("edge_devices.enabled = ?", true).
		Where("channels.enabled = ?", true).
		Where("channels.node_id = edge_devices.node_id").
		Where("UPPER(TRIM(channels.hardware_type)) NOT IN ?", peripheralExcludedTypes).
		Where("UPPER(TRIM(channels.bus_type)) NOT IN ?", peripheralExcludedTypes).
		Find(&devices).Error
	return devices, err
}

// DeviceInit returns the device init orchestrator for external access (e.g. API handlers)
func (m *Manager) DeviceInit() *deviceinit.Orchestrator {
	return m.deviceInit
}

// EventBus returns the ConfigEventBus for external access (e.g. API handlers)
func (m *Manager) EventBus() *ConfigEventBus {
	return m.eventBus
}

// SyncGate returns the SyncGate for external access (e.g. main.go startup)
func (m *Manager) SyncGate() *SyncGate {
	return m.syncGate
}

// ConfigHashResult holds the result of a config hash calculation.
type ConfigHashResult struct {
	Hash         string
	ManifestID   string
	ChannelCount int // number of server-side channels for the device
}

// CalcConfigHashForDevice calculates the config hash and manifest ID for a device.
// P2-1: Uses a transaction with REPEATABLE READ isolation so all four queries see a
// consistent snapshot (no partial view of a concurrent write).
// P2-6: All Find queries use ORDER BY id ASC so the hash is deterministic regardless
// of database row-ordering differences.
//
// F2: delegates to the shared snapshot pipeline so the hash input is identical to
// what encodeConfigManifest consumes. The transaction is read-only except for the
// optional driver-template reconciliation (which SendConfigManifestWithDecision
// performs); callers that only need the hash (SyncGate.decide) read the snapshot
// directly.
func (m *Manager) CalcConfigHashForDevice(deviceID string) ConfigHashResult {
	var result ConfigHashResult

	err := m.db.Transaction(func(tx *gorm.DB) error {
		// P2-1: REPEATABLE READ for consistent snapshot across queries.
		// Silently ignored by SQLite — the transaction itself still provides consistency.
		// Use helper instead of raw SQL so SQLite tests don't hit syntax errors.
		SetTransactionIsolation(tx)

		var node models.Node
		if err := tx.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			return err
		}

		snap, err := m.loadManifestSnapshot(tx, node, nil)
		if err != nil {
			return err
		}
		computed := m.calcHashFromSnapshot(snap)
		result = ConfigHashResult{
			Hash:         computed.Hash,
			ManifestID:   computed.ManifestID,
			ChannelCount: computed.ChannelCount,
		}
		return nil
	})

	if err != nil {
		return ConfigHashResult{}
	}
	return result
}

// GetDeviceIDByNodeID resolves a node DB ID to its node_id string.
func (m *Manager) GetDeviceIDByNodeID(nodeDBID uint) string {
	var node models.Node
	if err := m.db.First(&node, nodeDBID).Error; err != nil {
		return ""
	}
	return node.NodeID
}

// GetOnlineDeviceIDs returns device IDs of all online nodes.
func (m *Manager) GetOnlineDeviceIDs() []string {
	var collectors []models.Node
	m.db.Where("status = ?", "online").Find(&collectors)
	ids := make([]string, 0, len(collectors))
	for _, c := range collectors {
		ids = append(ids, c.NodeID)
	}
	return ids
}

// SetTransactionIsolation sets the transaction isolation level to REPEATABLE READ
// on PostgreSQL. On SQLite it is a no-op because SQLite transactions are
// SERIALIZABLE by default (strictly stronger than REPEATABLE READ), and the
// SET TRANSACTION syntax is not supported.
func SetTransactionIsolation(tx *gorm.DB) {
	dialect := tx.Dialector.Name()
	if dialect == "postgres" {
		tx.Exec("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
	}
}
