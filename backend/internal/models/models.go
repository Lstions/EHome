package models

import (
	"encoding/json"
	"time"

	"gorm.io/gorm"
)

// =====================================================================
// v2.2 核心概念: 节点 / 通道 / 设备配置 / 边缘设备
// 完整定义见 docs/设计/00-术语表.md
// =====================================================================

// Node 节点 (v2.2 新名, 替代 v2.1 Collector)
//
// 一个 Node = 一个物理边缘设备 (ESP32-C6/S3) 的中心端抽象
// 字段含义见 docs/设计/节点/详细设计.md
type Node struct {
	ID              uint   `gorm:"primaryKey" json:"id"`
	NodeID          string `gorm:"column:node_id;type:varchar(32);uniqueIndex;not null" json:"node_id"` // 物理 ID (hex string, e.g. "F0F5BD02F35C")
	Name            string `gorm:"size:64;not null" json:"name"`
	Model           string `gorm:"size:20" json:"model"`
	FirmwareVersion string `gorm:"size:32" json:"firmware_version"`
	ProtocolVersion string `gorm:"size:16;default:2.2" json:"protocol_version"`       // v2.2
	Platform        string `gorm:"size:16" json:"platform"`                           // ESP32 / ESP32S3 / ESP32C6
	HwFlashMB       uint16 `gorm:"column:hw_flash_mb;default:0" json:"hw_flash_mb"`   // 硬件容量档；0=未识别（方案 §5.3：未知即拒绝，不可 force）
	HwPsram         string `gorm:"column:hw_psram;size:8;default:''" json:"hw_psram"` // yes/no/""；"" 只由 OTA_GATE_HARDWARE_UNKNOWN 拒绝
	// ── 硬件档位（见 docs/设计/节点.md §2.1 与 docs/设计/固件OTA.md）──
	// hw_profile 是节点兼容性的唯一键；hw_flash_mb/hw_psram/platform 是兼容投影。
	HwProfile     string     `gorm:"column:hw_profile;size:16;default:'';index" json:"hw_profile"`
	HwSource      string     `gorm:"column:hw_source;size:16;default:unknown" json:"hw_source"` // unknown/reported/manual/mismatch/backfill
	HwReportedAt  *time.Time `gorm:"column:hw_reported_at" json:"hw_reported_at"`               // 仅 reported/mismatch 写入
	FwElfSHA256   string     `gorm:"column:fw_elf_sha256;size:64;default:''" json:"fw_elf_sha256"`
	Status        string     `gorm:"size:20;default:offline" json:"status"`
	ConfigVersion string     `gorm:"size:64" json:"config_version"`
	ConfigStatus  string     `gorm:"size:20;default:pending" json:"config_status"`
	LastSeen      *time.Time `json:"last_seen"`
	LastPingAt    *time.Time `json:"last_ping_at"`
	UptimeSeconds uint32     `json:"uptime_seconds"`
	PingLatencyMs int32      `json:"ping_latency_ms"`
	MQTTTopicUp   string     `gorm:"size:128" json:"mqtt_topic_up"`
	MQTTTopicDown string     `gorm:"size:128" json:"mqtt_topic_down"`
	WiFiSSID      string     `gorm:"size:64" json:"wifi_ssid"`
	WiFiRSSI      int        `json:"wifi_rssi"`
	FreeHeapBytes int        `json:"free_heap_bytes"`
	// LargestFreeInternalBytes is StatusReport perf field 29 (P4, 2026-10-10):
	// the largest free internal heap block.  This is the unit the firmware memory
	// gate (main/mem_guard.c) judges on, so it is what makes "did the node pass
	// its gate" answerable from the server.  0 = the device did not send it.
	LargestFreeInternalBytes  int        `json:"largest_free_internal_bytes"`
	Capabilities              string     `gorm:"type:jsonb;default:'{}'" json:"capabilities"`
	HardwareInfo              string     `gorm:"type:jsonb;default:'{}'" json:"hardware_info"`
	DmaChannels               string     `gorm:"type:jsonb;default:'[]'" json:"dma_channels"`
	BootID                    string     `gorm:"size:32" json:"boot_id"`
	ResourceReportedAt        *time.Time `gorm:"index" json:"resource_reported_at"`
	CommandEngineRevision     uint32     `gorm:"default:0" json:"command_engine_revision"`
	CommandEngineCapabilities string     `gorm:"type:jsonb;default:'{}'" json:"command_engine_capabilities"`
	// v2.2 连接元数据
	ConnectionType    string     `gorm:"size:32" json:"connection_type"`
	ConnectionQuality int        `gorm:"default:100" json:"connection_quality"`
	LatencyMs         int        `gorm:"default:0" json:"latency_ms"`
	OnlineDuration    uint64     `gorm:"default:0" json:"online_duration"`
	LastOnlineTime    *time.Time `json:"last_online_time"`
	Config            string     `gorm:"type:jsonb;default:'{}'" json:"config"`
	// v2.1 同步机制字段
	ConfigEpoch     uint64     `gorm:"default:0" json:"config_epoch"`
	LastManifestID  string     `gorm:"size:64" json:"last_manifest_id"`
	ConfigSyncState string     `gorm:"size:20;default:unknown" json:"config_sync_state"`
	LastSyncAt      *time.Time `json:"last_sync_at"`
	LastSyncID      string     `gorm:"size:64" json:"last_sync_id"`

	// ⚠ 2026-10-09（用户要求："DMA 分不到降级为提示"）：
	// 最近一次**成功**配置回执里设备上报的降级告警（JSONB 数组）。
	//
	// 语义：**不是错误** —— 配置成功应用了，只是某些通道从 DMA 降级为
	// 中断/轮询。之所以要显示：用户配了两条 UART 且硬件只有 1 个 DMA 槽位时，
	// 设备会静默降级一条（§211 的 C6 事故就是用户完全看不到原因）。
	//
	// 元素形状：{"code":"dma_degraded","channel_id":49,"message":"..."}
	// ⚠ 空数组 = 无告警；不用 NULL 表示"未知"，避免与"没上报过"混淆。
	ConfigWarnings string `gorm:"type:jsonb;default:'[]'" json:"config_warnings"`
	// ── 地理坐标与 IANA 时区 (节点级权威, 用户裁决 O-3; 方案 §5.1.3) ──
	//
	// 节点 = 一个物理安装位置, 故坐标与时区归节点所有; automation_rules 的同名
	// 三列是**可选覆盖** (NULL = 继承本表值)。日出日落规则求值前必须先解析出
	// 这三项, 缺失即 fail-closed 拒绝保存 (O-7), 运行期缺失则不触发 + 审计。
	//
	// 全部可空且用指针: 经度 0 是合法坐标 (几内亚湾), 用零值表达"未配置"会让
	// "赤道上的节点"与"没配坐标的节点"不可区分 —— 前者应正常求值, 后者必须
	// fail-closed。Go 的 float64 零值无法区分这两者, 指针可以。
	//
	// 不参与任何设备配置下发 (不发给 ESP32): 纯后端求值用。
	Latitude  *float64 `json:"latitude,omitempty"`
	Longitude *float64 `json:"longitude,omitempty"`
	Timezone  *string  `gorm:"size:64" json:"timezone,omitempty"` // IANA 名, 如 Asia/Shanghai

	// v2.5: log stream config (sent to ESP32 via ConfigManifest field 10)
	LogStreamEnabled bool `gorm:"default:false" json:"log_stream_enabled"`
	LogStreamLevel   int  `gorm:"default:2" json:"log_stream_level"` // 0=ERROR 1=WARN 2=INFO 3=DEBUG 4=VERBOSE
	// v2.5: log persistence config (pure backend, NOT sent to ESP32)
	LogPersistEnabled bool `gorm:"default:false" json:"log_persist_enabled"`
	// v2.2 新增: 标记用 v1 (devices/{id}) 还是 v2 (nodes/{id}) topic — REMOVED: 产品未发布, 无需兼容
	// MQTTTopicFormat string         `gorm:"size:16;default:v2" json:"mqtt_topic_format"`
	CreatedAt time.Time      `json:"created_at"`
	UpdatedAt time.Time      `json:"updated_at"`
	DeletedAt gorm.DeletedAt `gorm:"index" json:"-"`
	// 关联
	Channels []Channel `gorm:"foreignKey:NodeID;references:NodeID" json:"channels,omitempty"`
}

// TableName GORM 表名 (Phase 2A-2 DB 迁移后, 用 nodes 表)
func (Node) TableName() string { return "nodes" }

// =====================================================================

// EdgeDevice 边缘设备 (v2.2 新名 + 增强字段, 替代 v2.1 Device)
//
// 一个 EdgeDevice = Node + Channel + DeviceConfig 三元组的实例化
// 字段含义见 docs/设计/边缘设备/详细设计.md
type EdgeDevice struct {
	Type           string `gorm:"column:type;size:32;not null;default:'';index" json:"type"`  // deprecated: use DeviceConfig.DeviceType via JOIN. Kept for backward compat.
	ParserID       string `gorm:"column:parser_id;size:32;type:varchar(32)" json:"parser_id"` // v2.1 字段保留 (从 DeviceConfig.Parser.ID 同步)
	ID             uint   `gorm:"primaryKey" json:"id"`
	Name           string `gorm:"size:64;not null" json:"name"`
	NodeID         string `gorm:"column:node_id;type:varchar(32);index;not null" json:"node_id"` // v2.2 显式 FK (was implicit via Channel)
	ChannelID      uint   `gorm:"index;not null" json:"channel_id"`                              // 保留
	DeviceConfigID uint   `gorm:"index" json:"device_config_id"`                                 // v2.2 FK; 0 = no template (driver fallback)
	HardwareID     string `gorm:"size:16;default:''" json:"hardware_id"`                         // v2.2 新增 (从 Channel 移过来)
	IntervalMs     int    `gorm:"default:5000" json:"interval_ms"`
	Enabled        bool   `gorm:"default:true" json:"enabled"`
	// Status 边缘设备可见状态。取值见 EdgeDeviceStatus* 常量。
	//
	// 默认值从 "active" 改为 EdgeDeviceStatusPending（2026-10-03 缺陷 5）：
	// 设备刚创建、还没有一次成功采集时，此前直接落 "active"，而前端把
	// "active" 渲染成「在线」——于是用户建完设备就看到「在线」，尽管
	// 一条数据都没有。真实在线是**采集成功**的结论，不是创建动作的结论。
	// "pending" 由 databus 收到首个数据帧时提升（见 consumers_heavy.go），
	// 或由 offlinedetector 在超时后判为 offline。
	// index 是必需的（2026-10-03 审查发现的 P1）：offlinedetector 现在**每个 tick（1s）**
	// 执行 `WHERE status <> 'offline'` 来同步设备集合（见 loadActiveDevices 的说明）。
	// 该列原本无索引，每秒一次全表扫 + 全字段物化，设备量大时是不可接受的开销。
	// 加索引后这条查询走 index scan，与「每秒一次」的调用频率相称。
	Status        string     `gorm:"size:20;default:pending;index" json:"status"`
	ErrorCode     int        `gorm:"default:0" json:"error_code"` // v2.2 新增
	LastDataAt    *time.Time `json:"last_data_at"`                // v2.2 新增
	LastError     string     `gorm:"size:256" json:"last_error"`  // v2.2 新增
	ConfigVersion string     `gorm:"size:64" json:"config_version"`
	// DataPurgeRequested 标记「删除该设备时勾选了同时删除数据」。
	//
	// 历史: 该语义原先挂在已删除的 logical_devices.purge_requested 上 (逻辑身份层)。
	// 逻辑设备概念层已整体移除 (2026-10-23, .contract/logical-device-removal.md),
	// 删除语义回到设备自身 —— 它本来就是「某台设备的数据要不要清」的问题。
	// 由 purge 后台任务分批硬删该设备数据后清回 false 并硬删设备行。
	DataPurgeRequested bool `gorm:"column:data_purge_requested;default:false" json:"data_purge_requested"`
	// DataPurgeStartedAt 是 DevicePurger **认领**该设备硬删任务的时间（2026-10-25）。
	//
	// 为什么需要一个「认领」时间而不是只靠 data_purge_requested：
	// purge 是异步分批的（一台设备可能上千万行，删除要跑几分钟），而 restore
	// 可能在这段时间内发生。原实现只在扫描时判一次 deleted_at，之后一直按快照
	// 继续删 —— restore 提交后 purge 仍会删掉它刚选择保留的历史，并把已复活的
	// 设备行物理删掉（不可恢复的数据丢失 + 幽灵删除）。
	//
	// 现在的互斥协议：
	//   · purger 认领：UPDATE ... SET data_purge_started_at=now()
	//     WHERE id=? AND deleted_at IS NOT NULL AND data_purge_requested AND
	//           data_purge_started_at IS NULL  （RowsAffected=0 则不处理）
	//   · restore 在事务里对同一行加行锁，看到非 nil 就 409（清理进行中，不可恢复）
	//   · 认领与 restore 的「清 deleted_at + 清标记」由行锁串行化，二者只有一个生效
	//   · 服务启动/每轮开始时把残留认领清零（进程崩溃后的恢复）
	//
	// nil = 没有进行中的清理。这一列只表达「正在删」，不参与任何业务查询。
	DataPurgeStartedAt *time.Time      `gorm:"column:data_purge_started_at" json:"data_purge_started_at"`
	InitState          string          `gorm:"size:20;default:pending" json:"init_state"`
	InitLastStep       int             `gorm:"default:0" json:"init_last_step"`                                  // v2.2 新增
	InitTotalSteps     int             `gorm:"default:0" json:"init_total_steps"`                                // v2.2 新增
	CommandIntervals   json.RawMessage `gorm:"type:jsonb;default:'{}';serializer:json" json:"command_intervals"` // per-command polling intervals
	CreatedAt          time.Time       `json:"created_at"`
	UpdatedAt          time.Time       `json:"updated_at"`
	DeletedAt          gorm.DeletedAt  `gorm:"index" json:"-"`
	// 非数据库字段 — 仅用于 API 响应中携带最新传感器数据
	LastData map[string]float64 `gorm:"-" json:"last_data,omitempty"`
	// 关联
	Node         Node         `gorm:"foreignKey:NodeID;references:NodeID" json:"node,omitempty"`
	Channel      Channel      `gorm:"foreignKey:ChannelID" json:"channel,omitempty"`
	DeviceConfig DeviceConfig `gorm:"foreignKey:DeviceConfigID" json:"device_config,omitempty"`
}

// TableName GORM 表名
func (EdgeDevice) TableName() string { return "edge_devices" }

// 边缘设备可见状态取值。
//
// 为什么需要 pending 而不是复用 active：设备列表把 active/online 一律渲染成
// 「在线」，而"已创建"与"已采到数据"是两件事。历史上创建即 active，
// 于是新建但从未上报数据的设备永远显示「在线」，且因为 offline 判定要求
// last_data_at 非零（offlinedetector 的零值守卫），它**永远不会**变成离线。
//
// 状态迁移：
//
//	(创建) ──► pending ──(首个数据帧)──► active
//	              │                        │
//	              └──(超时无数据)──► offline ◄──(超时)──┘
//
// active 只由「收到数据」产生（databus），offline 只由「超时」产生
// （offlinedetector）；创建动作本身不再产生任何"在线"结论。
const (
	EdgeDeviceStatusPending = "pending"
	EdgeDeviceStatusActive  = "active"
	EdgeDeviceStatusOffline = "offline"
)

// =====================================================================

// Channel 通道 (v2.2: 物理端点, 不再含 device_type 等业务字段)
//
// 一个 Channel = 一个物理总线实例 (UART/I2C/SPI/GPIO/ADC)
// v2.2 字段含义见 docs/设计/通道/详细设计.md
type Channel struct {
	ID           uint           `gorm:"primaryKey" json:"id"`
	NodeID       string         `gorm:"column:node_id;type:varchar(32);index;not null" json:"node_id"`
	HardwareType string         `gorm:"size:20" json:"hardware_type"`          // SPI/I2C/UART/ADC; GPIO/PWM are standalone peripherals
	HardwareID   string         `gorm:"size:16;default:''" json:"hardware_id"` // 总线上的硬件地址 (e.g. I2C 0x76)
	IntervalMs   int            `gorm:"default:5000" json:"interval_ms"`
	BusType      string         `gorm:"size:20;default:I2C" json:"bus_type"` // I2C/SPI/UART/ADC; legacy GPIO/PWM rejected
	BusConfig    string         `gorm:"type:text" json:"bus_config"`         // JSON bus配置 (引脚/速率等)
	TemplateIDs  string         `gorm:"type:text" json:"template_ids"`       // 逗号分隔的template ID列表
	Config       string         `gorm:"type:text" json:"config"`             // JSON bus_config (兼容旧字段)
	Enabled      bool           `gorm:"default:true" json:"enabled"`
	DmaEnabled   bool           `gorm:"default:false" json:"dma_enabled"`
	CreatedAt    time.Time      `json:"created_at"`
	UpdatedAt    time.Time      `json:"updated_at"`
	DeletedAt    gorm.DeletedAt `gorm:"index" json:"-"`
	// 关联
	EdgeDevices []EdgeDevice `gorm:"foreignKey:ChannelID" json:"edge_devices,omitempty"`
}

// =====================================================================

// ConfigTemplate 配置模板 (保留 v2.1, v2.2 已改名 collector_id → node_id)
//
// 定义读取设备的寄存器序列 (hex write_data + read_length + delay_ms)
type ConfigTemplate struct {
	ID         uint   `gorm:"primaryKey" json:"id"`
	NodeID     string `gorm:"column:node_id;type:varchar(32);index;not null" json:"node_id"` // v2.2: renamed from CollectorID
	WriteData  string `gorm:"type:text;not null" json:"write_data"`
	ReadLength uint32 `gorm:"default:0" json:"read_length"`
	DelayMs    uint32 `gorm:"default:0" json:"delay_ms"`
	// EdgeDeviceID is the owning edge device (方案 v3.3 §2.4, 可空).
	//   - createSingleTemplate 创建路径写入归属;
	//   - 存量模板按 WriteData 尽力 backfill, 匹配不上 (multi-drop 共享池)
	//     留 NULL — 宁留勿删, 删除设备时只处理归属明确的模板;
	//   - sender.reconcileDriverTemplates 自愈路径创建的无归属模板同理留
	//     NULL (自愈目标消灭缺失, 不负责归属推断)。
	// 加在 CreatedAt 前仅对齐测试断言习惯 (模板 ID 不因字段位置变化)。
	EdgeDeviceID *uint     `gorm:"index" json:"edge_device_id,omitempty"`
	CreatedAt    time.Time `json:"created_at"`
	UpdatedAt    time.Time `json:"updated_at"`
}

// =====================================================================

// DeviceConfig 设备配置 (v2.2 强化字段, 但 struct 名不变)
//
// 一种设备型号的协议无关定义 (connection / parser / init_flow)
// 字段含义见 docs/设计/设备配置/详细设计.md
//
// v2.2 新增三大部分 JSONB 字段: connection / parser / init_flow
// (v2.1 老字段保留作 legacy, 后续 v2.3 软删除)
type DeviceConfig struct {
	ID           uint            `gorm:"primaryKey" json:"id"`
	Name         string          `gorm:"size:128;not null;index" json:"name"`
	Description  string          `gorm:"type:text" json:"description"`
	DeviceType   string          `gorm:"size:64;not null;index" json:"device_type"`
	DeviceModel  string          `gorm:"size:64" json:"device_model"`
	Protocol     string          `gorm:"size:32" json:"protocol"`                  // modbus / stream / custom (legacy)
	HardwareType string          `gorm:"size:32" json:"hardware_type"`             // uart / i2c / spi / gpio / adc (legacy)
	ParserID     string          `gorm:"size:64" json:"parser_id"`                 // legacy, v2.2 用 parser JSONB
	Config       json.RawMessage `gorm:"type:jsonb;serializer:json" json:"config"` // JSON: 硬件参数 (legacy, v2.2 用 connection JSONB)
	// v2.2 新增三大部分 JSONB 字段 (推荐使用)
	Connection json.RawMessage `gorm:"type:jsonb;not null;default:'{}';serializer:json" json:"connection"` // 设备连接参数 {protocol, default_params, ...}
	Parser     json.RawMessage `gorm:"type:jsonb;default:'{}';serializer:json" json:"parser"`              // 数据解析器 {id, options}
	InitFlow   json.RawMessage `gorm:"type:jsonb;default:'[]';serializer:json" json:"init_flow"`           // 业务配置流程 {steps: [...]}
	Operations json.RawMessage `gorm:"type:jsonb;default:'{}';serializer:json" json:"operations"`          // 设备支持的操作 {op_id: {name, params, ...}}
	// 关联 (可选)
	VendorID      *uint `gorm:"index" json:"vendor_id,omitempty"`
	DeviceModelID *uint `gorm:"index" json:"device_model_id,omitempty"`
	// 元数据
	IsDefault bool           `gorm:"default:false;index" json:"is_default"`
	Status    string         `gorm:"size:20;default:active" json:"status"` // active / inactive
	CreatedAt time.Time      `json:"created_at"`
	UpdatedAt time.Time      `json:"updated_at"`
	DeletedAt gorm.DeletedAt `gorm:"index" json:"-"`
}

// =====================================================================

// =====================================================================

// UnifiedData 统一数据 (保留)
type UnifiedData struct {
	// 数据层时序化 (方案 v3.4 §3.2.1): PG 生产库为分区母表, 主键复合 (id,timestamp)
	// (PG 分区表约束: 分区键必须进主键)。id 序列全局不变, 业务零感知。
	// SQLite 测试库仍由 AutoMigrate 建普通表 (tag 兼容)。
	ID           uint      `gorm:"primaryKey" json:"id"`
	DeviceID     uint      `gorm:"index;not null" json:"device_id"` // v2.2: 改为 EdgeDeviceID
	SensorName   string    `gorm:"size:32;not null;index" json:"sensor_name"`
	Value        float64   `gorm:"not null" json:"value"`
	Unit         string    `gorm:"size:16" json:"unit"`
	Timestamp    time.Time `gorm:"primaryKey;index" json:"timestamp"` // 复合主键第二列 + 分区键
	CreatedAt    time.Time `json:"created_at"`
	EdgeDeviceID *uint     `gorm:"index" json:"edge_device_id,omitempty"` // v2.2 新增
}

// 注: UnifiedDataRollup1m (分钟级 rollup 聚合表) 已于 2026-09-15 **退役** ——
// 它是"写了没人读, 且读了也不划算"的冻结件: 全仓零 SELECT 消费者, 且 EXPLAIN
// 实测 30 天窗口的 unified_data 查询仅毫秒级 (索引 + 分区裁剪), 而它无
// logical_device_id 列 ⇒ 本仓查询协议下接线不可达。模型/consumer/建表路径已删,
// 存量表由 database.RetireLegacyRollup1m 幂等 DROP。
// 裁决: docs/分析/rollup-退役裁决-2026-09-15.md。

// =====================================================================

// DataSource 数据源主备 (设计/数据源主备与故障转移.md v1.0)
//
// 2026-10-23: 逻辑设备概念层已移除，组键回到 (edge_device_id, category)。
// 原 DeviceID 列（= 逻辑设备 id）已删除：它是逻辑身份层的产物，
// 让同一物理来源在两套 id 空间之间来回映射。数据源就是「某台边缘设备的某个类别」。
type DataSource struct {
	ID uint `gorm:"primaryKey" json:"id"`
	// Category 数据类别（= unified_data.sensor_name 物理名；一期只支持字面量）。
	//
	// 列宽 32→64（2026-10-21 DG-05 / 方案 §14.1 M1）：字段解析层 selector 上限 64 字符，
	// 而本列原先 varchar(32) 会在 33–64 字符值上 **PG 硬报错**（value too long），
	// 与 alert_rules.sensor_name(64)/automation_rules.trigger_sensor_name(64) 不一致。
	// 扩宽不可逆但对存量数据零风险（旧值全部 ≤32）。
	Category     string     `gorm:"size:64;not null;index:idx_ds_device_status,priority:1;uniqueIndex:uniq_ds_source,priority:2" json:"category"`
	EdgeDeviceID uint       `gorm:"not null;index;uniqueIndex:uniq_ds_source,priority:1;index:idx_ds_device_status,priority:2" json:"edge_device_id"`
	SourceType   string     `gorm:"size:20;not null;default:edge_device" json:"source_type"`
	Name         string     `gorm:"size:64;not null" json:"name"`
	Description  string     `gorm:"size:255" json:"description"`
	Priority     int        `gorm:"default:0" json:"priority"`
	IsPrimary    bool       `gorm:"default:false" json:"is_primary"`
	MaxFailCount int        `gorm:"default:3" json:"max_fail_count"`
	FailCount    int        `gorm:"default:0" json:"fail_count"`
	Status       string     `gorm:"size:20;not null;default:standby;index:idx_ds_device_status,priority:3" json:"status"`
	LastSuccess  *time.Time `json:"last_success"`
	LastFailure  *time.Time `json:"last_failure"`
	Config       string     `gorm:"type:text" json:"config"`
	CreatedAt    time.Time  `json:"created_at"`
	UpdatedAt    time.Time  `json:"updated_at"`

	// ── 自动投影（数据流架构 v1 §四 M2，2026-10-23）──
	//
	// 这两个字段把 data_sources 从「人工维护的配置表」变成「自动派生的台账」。
	//
	// 为什么需要 ManagedBy：自动派生必须**永远不覆盖人工配置**。
	// 收敛器只碰 auto 行；manual 行跳过并计数（前端提示"人工配置与自动派生重叠"）。
	// 没有这一列，"自动管理"就会变成"自动覆盖用户的决定"。
	//
	// 取值：auto（派生器维护）| manual（人工创建，默认）
	ManagedBy string `gorm:"column:managed_by;size:16;not null;default:'manual';index" json:"managed_by"`
	// DerivedAt 是最近一次派生命中的时间（auto 行才有值）。
	// 用途：前端展示「数据新鲜度」；也能诊断「派生器是否还在跑」。
	DerivedAt *time.Time `json:"derived_at"`
}

// DataSourceManagedBy Auto/Manual 取值。
const (
	// DataSourceManagedAuto 由派生器维护（收敛器可改）。
	DataSourceManagedAuto = "auto"
	// DataSourceManagedManual 人工创建（收敛器永不覆盖）。
	DataSourceManagedManual = "manual"
)

// DataSourceHealth 数据源健康事件 (failure|transition)
type DataSourceHealth struct {
	ID       uint `gorm:"primaryKey" json:"id"`
	SourceID uint `gorm:"not null;index" json:"source_id"`
	DeviceID uint `gorm:"index" json:"device_id"`
	// Category 与 DataSource.Category 同域同宽（DG-05 列宽统一 64）；只放宽不收紧。
	Category     string    `gorm:"size:64" json:"category"`
	Status       string    `gorm:"size:20;not null" json:"status"`
	Message      string    `gorm:"size:255" json:"message"`
	ResponseTime int       `gorm:"default:0" json:"response_time"`
	CreatedAt    time.Time `json:"created_at"`
}

func (DataSourceHealth) TableName() string { return "data_source_health" }

// FailoverLog 故障切换日志
type FailoverLog struct {
	ID       uint `gorm:"primaryKey" json:"id"`
	DeviceID uint `gorm:"not null;index" json:"device_id"`
	// Category 与 DataSource.Category 同域同宽（DG-05 列宽统一 64）。
	Category     string    `gorm:"size:64;not null" json:"category"`
	FromSourceID uint      `json:"from_source_id"`
	ToSourceID   uint      `json:"to_source_id"`
	Reason       string    `gorm:"size:32;not null" json:"reason"`
	Trigger      string    `gorm:"size:32" json:"trigger"`
	CreatedAt    time.Time `json:"created_at"`
}

func (FailoverLog) TableName() string { return "failover_logs" }

// =====================================================================

// OTATask OTA升级任务 (v2.3: CollectorID → NodeID, DB 列名 node_id)
type OTATask struct {
	ID          uint       `gorm:"primaryKey" json:"id"`
	OtaID       string     `gorm:"column:ota_id;size:64;uniqueIndex;not null" json:"ota_id"`
	NodeID      string     `gorm:"column:node_id;type:varchar(32);index;not null" json:"node_id"`
	FirmwareID  uint       `gorm:"index" json:"firmware_id"`
	Status      string     `gorm:"size:20;default:pending" json:"status"`
	Progress    uint8      `gorm:"default:0" json:"progress"`
	ErrorMsg    string     `gorm:"size:256" json:"error_msg"`
	ToVersion   string     `gorm:"size:32" json:"to_version"`
	ToProfile   string     `gorm:"column:to_profile;size:32;default:''" json:"to_profile"`
	ToElfSHA256 string     `gorm:"column:to_elf_sha256;size:64;default:''" json:"to_elf_sha256"`
	Forced      bool       `gorm:"column:forced;default:false" json:"forced"`                   // 是否绕过闸门（方案 §5.4：只有版本方向两条可 force）
	ForceReason string     `gorm:"column:force_reason;size:256;default:''" json:"force_reason"` // 强制原因（落审计）
	Source      string     `gorm:"column:source;size:16;default:user" json:"source"`            // user/system；system 时闸门跳过版本方向判定（否则回滚天天被拒）
	StartedAt   *time.Time `json:"started_at"`
	CompletedAt *time.Time `json:"completed_at"`
	CreatedAt   time.Time  `json:"created_at"`
	UpdatedAt   time.Time  `json:"updated_at"`
}

// =====================================================================

// 固件渠道（方案 §5.2）：只有三个值，withdrawn 由 withdrawn_at 表达，不占渠道取值。
const (
	FirmwareChannelStable   = "stable"
	FirmwareChannelBeta     = "beta"
	FirmwareChannelInternal = "internal"
)

// Firmware 固件版本
//
// 身份列是方案《固件与平台更新机制》§5.2 的落地：chip / flash_mb / version /
// elf_sha256 来自**镜像自证**，psram 来自**包内清单的 identity.psram**（单文件包
// 之前是构建期 sidecar），两处都不接受人手填写（§3.4 判断 5）。identity_state 把
// 「不知道」放进数据状态而不是请求路径：只有 verified 的行才可选。
//
// stable / target_model 两列已在本方案的启动迁移里 DROP（v1.4 §2.4 R1：不留双真源）；
// 渠道真源是 channel，展示真源是 model_key + build_profile。
type Firmware struct {
	ID             uint   `gorm:"primaryKey" json:"id"`
	Version        string `gorm:"size:32;not null" json:"version"`
	Checksum       string `gorm:"size:64;not null" json:"checksum"` // 落盘 artifact 的 SHA256 hex（设备下载的就是它）
	SizeBytes      uint64 `json:"size_bytes"`
	URL            string `gorm:"size:256;not null" json:"url"`
	Filename       string `gorm:"size:256" json:"filename,omitempty"`
	StoragePath    string `gorm:"size:512" json:"storage_path,omitempty"`
	Changelog      string `gorm:"type:text" json:"changelog,omitempty"`
	MinFromVersion string `gorm:"size:32" json:"min_from_version,omitempty"` // 最低可升级版本(跳级检测)

	// ── 镜像自证的身份 ──
	// 列名全部显式声明：迁移里的部分唯一索引/回填 SQL 直接写列名，
	// 依赖 GORM 的缩略词拆分规则（IDFVer / ElfSHA256 会拆错）太脆。
	Chip       string `gorm:"column:chip;size:16;default:''" json:"chip"`
	FlashMB    uint16 `gorm:"column:flash_mb;default:0" json:"flash_mb"`
	Profile    string `gorm:"column:profile;size:32;default:''" json:"profile"`
	ModelKey   string `gorm:"column:model_key;size:32;default:''" json:"model_key"`
	ElfSHA256  string `gorm:"column:elf_sha256;size:64;default:''" json:"elf_sha256"` // 唯一键（部分索引，见 dbschema）
	BuiltAtRaw string `gorm:"column:built_at_raw;size:32;default:''" json:"built_at_raw"`
	IDFVer     string `gorm:"column:idf_ver;size:32;default:''" json:"idf_ver"`

	// ── 包内清单（方案《固件单文件包》§5.4）──
	// psram 是清单里唯一「镜像说不了」的一位；profile 用于与镜像交叉核对（INV-3）。
	Psram        string `gorm:"column:psram;size:8;default:''" json:"psram"` // 只有 yes / no；"" 只出现在 legacy 行
	BuildProfile string `gorm:"column:build_profile;size:32;default:''" json:"build_profile"`

	// ── 固件包来源（§5.4）──
	// package_name 只进排障（谁传的哪一份）；格式版本恒为 1，将来升版时用于区分。
	PackageName          string `gorm:"column:package_name;size:128;default:''" json:"package_name,omitempty"`
	PackageFormatVersion int16  `gorm:"column:package_format_version;default:1" json:"package_format_version"`

	Channel     string     `gorm:"column:channel;size:16;default:stable" json:"channel"` // stable / beta / internal
	WithdrawnAt *time.Time `gorm:"column:withdrawn_at" json:"withdrawn_at"`              // 撤回状态由该列表达
	// IdentityState 的默认值必须是 verified：空库 + 无 legacy 补齐分支之后，legacy 是
	// 不可达状态；若保留 default:legacy，任何漏写该字段的 INSERT（种子、夹具、导入）
	// 都会造出「不可选」的行（§5.4 / RK-7）。
	IdentityState string         `gorm:"column:identity_state;size:16;default:verified" json:"identity_state"`
	CreatedAt     time.Time      `json:"created_at"`
	DeletedAt     gorm.DeletedAt `json:"-"`
}

// =====================================================================

// Notification 通知 (保留)
type Notification struct {
	ID          uint      `gorm:"primaryKey" json:"id"`
	Type        string    `gorm:"size:20;not null" json:"type"`
	Message     string    `gorm:"type:text;not null" json:"message"`
	Title       string    `gorm:"size:256" json:"title"`
	Description string    `gorm:"type:text" json:"description"`
	Source      string    `gorm:"size:64" json:"source"`
	SourceID    string    `gorm:"size:64" json:"source_id"`
	Read        bool      `gorm:"default:false" json:"read"`
	CreatedAt   time.Time `json:"created_at"`
}

// =====================================================================

// User 用户 (兼容期保留 users 表，活动认证主体最多一个)
const SystemAdminSubjectKey = "system_admin"

type User struct {
	ID                uint       `gorm:"primaryKey" json:"id"`
	Username          string     `gorm:"size:32;uniqueIndex;not null" json:"username"`
	PasswordHash      string     `gorm:"size:128;not null" json:"-"`
	Email             string     `gorm:"size:128" json:"email"`
	Role              string     `gorm:"size:20;default:user" json:"role"`
	Enabled           bool       `gorm:"default:true" json:"enabled"`
	SubjectKey        *string    `gorm:"size:32;uniqueIndex:idx_users_active_subject,where:subject_key = 'system_admin' AND retired_at IS NULL" json:"-"`
	RetiredAt         *time.Time `gorm:"index" json:"-"`
	SessionVersion    int64      `gorm:"not null;default:1;check:session_version > 0" json:"-"`
	PasswordChangedAt *time.Time `json:"password_changed_at,omitempty"`
	LastLoginAt       *time.Time `json:"last_login_at,omitempty"`
	InitializedAt     *time.Time `json:"initialized_at,omitempty"`
	CreatedAt         time.Time  `json:"created_at"`
	UpdatedAt         time.Time  `json:"updated_at"`
}

// =====================================================================

// Vendor 厂商 (保留)
type Vendor struct {
	ID        uint          `gorm:"primaryKey" json:"id"`
	Name      string        `gorm:"size:64;not null" json:"name"`
	CreatedAt time.Time     `json:"created_at"`
	Models    []DeviceModel `gorm:"foreignKey:VendorID" json:"models,omitempty"`
}

// DeviceModel 设备型号 (保留)
type DeviceModel struct {
	ID        uint      `gorm:"primaryKey" json:"id"`
	VendorID  uint      `gorm:"index;not null" json:"vendor_id"`
	Name      string    `gorm:"size:64;not null" json:"name"`
	Type      string    `gorm:"size:32;not null" json:"type"`
	Fields    string    `gorm:"type:text" json:"fields"`
	CreatedAt time.Time `json:"created_at"`
}

// =====================================================================

// NodeEvent 节点状态变更事件 (v2.3: renamed from NodeEvent)
type NodeEvent struct {
	ID        uint      `gorm:"primaryKey" json:"id"`
	NodeID    string    `gorm:"column:node_id;type:varchar(32);index;not null" json:"node_id"`
	EventType string    `gorm:"size:20;not null" json:"event_type"`
	OldStatus string    `gorm:"size:20" json:"old_status"`
	NewStatus string    `gorm:"size:20" json:"new_status"`
	CreatedAt time.Time `json:"created_at"`
}

// =====================================================================

// CalibrationCache 校准数据缓存 (保留)
type CalibrationCache struct {
	ID           uint      `gorm:"primaryKey" json:"id"`
	NodeID       string    `gorm:"column:node_id;type:varchar(32);index;not null" json:"node_id"`
	EdgeDeviceID uint      `gorm:"column:edge_device_id;index:idx_calibration_edge_kind,unique" json:"edge_device_id"`
	DeviceType   string    `gorm:"size:32;not null;index:idx_calibration_edge_kind,unique" json:"device_type"`
	Data         string    `gorm:"type:text;not null" json:"data"`
	CreatedAt    time.Time `json:"created_at"`
	UpdatedAt    time.Time `json:"updated_at"`
}

// =====================================================================

// PendingWriteRecord P3-4: PendingWrite persistence table (SQLite WAL)
// Stores in-flight write commands so they survive backend restarts.
type PendingWriteRecord struct {
	RequestID   uint32    `gorm:"primaryKey;column:request_id"`
	DeviceID    string    `gorm:"column:device_id;index"`
	ChannelID   uint32    `gorm:"column:channel_id"`
	Data        []byte    `gorm:"column:data;type:bytea"`
	ReadSize    uint32    `gorm:"column:read_size"`
	SentAt      time.Time `gorm:"column:sent_at;index"`
	TimeoutAt   time.Time `gorm:"column:timeout_at;index"`
	OperationID string    `gorm:"column:operation_id"`
}

func (PendingWriteRecord) TableName() string {
	return "pending_writes"
}

// =====================================================================

// GPIOConfig GPIO 引脚配置 (v3.0: 从通道系统中剥离, 独立外设控制)
//
// 一个 GPIOConfig = 一个 GPIO 引脚的配置 (direction + initial_level + label)
// (node_id, pin) 复合唯一索引确保同一节点同一引脚只能有一个配置
type GPIOConfig struct {
	ID           uint      `gorm:"primaryKey" json:"id"`
	NodeID       string    `gorm:"column:node_id;type:varchar(32);index:idx_gpio_node_pin,unique;not null" json:"node_id"`
	Pin          int       `gorm:"index:idx_gpio_node_pin,unique;not null" json:"pin"`
	Direction    uint8     `gorm:"not null" json:"direction"` // 0=INPUT, 1=OUTPUT, 2=INPUT_PULLUP, 3=INPUT_PULLDOWN
	InitialLevel uint8     `gorm:"default:0" json:"initial_level"`
	Label        string    `gorm:"size:64" json:"label"`
	Enabled      bool      `gorm:"default:true" json:"enabled"`
	CreatedAt    time.Time `json:"created_at"`
	UpdatedAt    time.Time `json:"updated_at"`
}

func (GPIOConfig) TableName() string { return "gpio_configs" }

// =====================================================================

// PWMConfig PWM 通道配置 (v3.0: 全新, 从通道系统中剥离)
//
// 一个 PWMConfig = 一个 PWM 硬件通道及其当前输出引脚路由的配置。
// hardware_id/channel 标识 ESP32 ResourceReport 上报的 PWM 资源；pin 仅是输出路由。
// (node_id, hardware_id) 和 (node_id, pin) 分别保持唯一。
// AutoStart 替代 Running — 运行时状态不持久化
type PWMConfig struct {
	ID         uint      `gorm:"primaryKey" json:"id"`
	NodeID     string    `gorm:"column:node_id;type:varchar(32);index:idx_pwm_node_hw,unique;index:idx_pwm_node_pin,unique;not null" json:"node_id"`
	HardwareID string    `gorm:"column:hardware_id;size:16;index:idx_pwm_node_hw,unique;not null" json:"hardware_id"`
	Channel    uint8     `gorm:"not null" json:"channel"`
	Pin        int       `gorm:"index:idx_pwm_node_pin,unique;not null" json:"pin"`
	Frequency  uint32    `gorm:"not null" json:"frequency"`
	Duty       uint16    `gorm:"default:0" json:"duty"`        // 0-10000 = 0.00%-100.00%
	Resolution uint8     `gorm:"default:14" json:"resolution"` // 分辨率位数 (4-20, 默认 14)
	AutoStart  bool      `gorm:"default:false" json:"auto_start"`
	Label      string    `gorm:"size:64" json:"label"`
	Enabled    bool      `gorm:"default:true" json:"enabled"`
	CreatedAt  time.Time `json:"created_at"`
	UpdatedAt  time.Time `json:"updated_at"`
}

func (PWMConfig) TableName() string { return "pwm_configs" }

// =====================================================================

// DmaChannelInfo represents a single DMA channel reported by the device
type DmaChannelInfo struct {
	DmaID         uint32 `json:"dma_id"`
	Name          string `json:"name"`
	DmaType       uint8  `json:"dma_type"`
	Capabilities  uint8  `json:"capabilities"`
	MaxBurst      uint32 `json:"max_burst"`
	State         uint8  `json:"state"` // 0=free, 1=allocated, 2=disabled
	BoundTo       string `json:"bound_to"`
	CompatibleBus uint8  `json:"compatible_bus"`
	// DeviceAllocated is true when the device's channel report says at least
	// one DMA-enabled channel actually got a DMA lease for this bus. It is
	// derived from hardware_info.channels[].dma_allocated, not from config
	// intent; nil/false means the device did not confirm it.
	DeviceAllocated bool `json:"device_allocated"`
}

// DmaChannelConfig represents DMA channel configuration to send to device
type DmaChannelConfig struct {
	DmaID   uint32 `json:"dma_id"`
	Enabled bool   `json:"enabled"`
	BindTo  string `json:"bind_to"`
}

// =====================================================================
