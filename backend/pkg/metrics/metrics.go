package metrics

import (
	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promauto"
)

var (
	// NodesOnline tracks number of online nodes
	NodesOnline = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "ehome_nodes_online",
		Help: "Number of online nodes",
	})

	// MessagesReceived counts total device messages received by type.
	// (Wording was MQTT-specific; both transports shared this counter and now
	// only the 3.0 TCP path feeds it.)
	MessagesReceived = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_messages_received_total",
		Help: "Total device messages received by type",
	}, []string{"type"})

	// MessagesSent counts total device messages sent by type.
	// (See MessagesReceived: the counter is transport-agnostic.)
	MessagesSent = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_messages_sent_total",
		Help: "Total device messages sent by type",
	}, []string{"type"})

	// DataReportsProcessed counts data reports processed
	DataReportsProcessed = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_data_reports_processed_total",
		Help: "Total data reports processed and stored",
	})

	// DataReportErrors counts data report processing failures
	DataReportErrors = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_data_report_errors_total",
		Help: "Total data report processing errors",
	})

	// PingRTT records ping round-trip time in milliseconds
	PingRTT = promauto.NewHistogram(prometheus.HistogramOpts{
		Name:    "ehome_ping_rtt_milliseconds",
		Help:    "Ping round-trip time in milliseconds",
		Buckets: []float64{1, 5, 10, 25, 50, 100, 250, 500, 1000},
	})

	// WorkerPoolQueueSize tracks current worker pool queue depth
	WorkerPoolQueueSize = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "ehome_worker_pool_queue_size",
		Help: "Current data report worker pool queue depth",
	})

	// PendingWrites tracks pending write commands awaiting response.
	//
	// 与 PendingWriteActiveEntries（ehome_pendingwrite_active_entries）语义重叠：
	// 两者都是"当前在途的写请求数"。这里刻意保留两个名字而不是删掉其一 ——
	// ehome_pending_writes 先存在，删掉会让可能按它配置的看板/告警静默失配；
	// 而保留一个**没有写入点**的 gauge 更糟：它会一直暴露为 0，看起来像
	// "永远没有待写命令"。现由 pendingwrite 的提交/完成路径同时刷新两者。
	PendingWrites = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "ehome_pending_writes",
		Help: "Number of pending write commands awaiting response (same value as ehome_pendingwrite_active_entries)",
	})

	// ConfigManifestsSent counts config manifests sent
	ConfigManifestsSent = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_config_manifests_sent_total",
		Help: "Total config manifest messages sent",
	})

	// OTAUpdates counts OTA update attempts
	OTAUpdates = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_ota_updates_total",
		Help: "Total OTA update attempts by status",
	}, []string{"status"})

	// OTAGateRejected counts OTA gate rejections by machine code.
	//
	// 埋在**闸门判定处**（ota.CreateTaskWithOptions 返回 *firmwareid.GateError 时），
	// 不是 HTTP handler：同一道闸门有「建任务」与「AutoRollback/手动回滚」两条入口，
	// 埋在 HTTP 会让回滚通道的拒绝漏统计。
	//
	// reason 只接受 OTA_GATE_* 机器码（附录 A 唯一真源），不传短名/文案/HTTP 状态码：
	// 看板与告警按机器码聚合，文案改动不应断线。§9.5「闸门拒绝按 reason 计数」。
	OTAGateRejected = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_ota_gate_rejected_total",
		Help: "Total OTA gate rejections by machine code (OTA_GATE_*)",
	}, []string{"reason"})

	// FirmwareUploadRejected counts firmware upload rejections by machine code.
	//
	// 埋在 handler 的统一拒绝出口 rejectFirmwareUpload：FW_PKG_REQUIRED /
	// FW_PKG_INVALID / FW_PKG_UNSUPPORTED / FW_PKG_DIGEST_MISMATCH / FW_PKG_CONFLICT /
	// FW_PKG_TOO_LARGE / FW_DUPLICATE / FW_TOO_LARGE / FW_NOT_IMAGE … 全部经此，
	// 不会因为新增校验分支而漏埋。reason 是机器码而不是 HTTP 状态码 —— 400/409/413
	// 的语义差异远小于机器码（§9.5 的「上传拦截原因」维度）。
	FirmwareUploadRejected = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_firmware_upload_rejected_total",
		Help: "Total firmware upload rejections by machine code (FW_*)",
	}, []string{"reason"})

	// HTTPRequests counts API requests by path and method
	HTTPRequests = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_http_requests_total",
		Help: "Total HTTP API requests by path and method",
	}, []string{"method", "path"})

	// HTTPDuration records HTTP request duration
	HTTPDuration = promauto.NewHistogramVec(prometheus.HistogramOpts{
		Name:    "ehome_http_duration_seconds",
		Help:    "HTTP request duration in seconds",
		Buckets: []float64{0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1},
	}, []string{"method", "path"})

	// --- G10: Additional design metrics ---

	// NodeOnlineCountDeprecated 是历史指标名 ehome_node_online_count。
	//
	// 为什么保留：docs/设计/系统监控.md 与 docs/archive/ 下的设计文档仍按此名
	// 描述在线节点数；删掉它会让这些文档与既有看板静默失配。
	//
	// 为什么必须是可写变量：它原先写成 `_ = promauto.NewGauge(...)` ——
	// 匿名注册后**没有任何写入点**，因此恒为 0。恒为 0 比不暴露更坏：用旧指标名
	// 做的看板会一直显示"0 个在线"，而不是"没有数据"。现已由
	// offlinedetector.publishNodesOnline 与 NodesOnline 同步刷新。
	NodeOnlineCountDeprecated = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "ehome_node_online_count",
		Help: "Online node count (deprecated name; kept in sync with ehome_nodes_online)",
	})

	// EdgeDeviceTotal tracks edge device count by status
	EdgeDeviceTotal = promauto.NewGaugeVec(prometheus.GaugeOpts{
		Name: "ehome_edge_device_total",
		Help: "Edge device count by status",
	}, []string{"status"})

	// DataReceivedTotal counts data reports received by node and status
	DataReceivedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_data_received_total",
		Help: "Data reports received",
	}, []string{"node_id", "status"})

	// MqttPublishFailures counts MQTT publish failures by topic
	MqttPublishFailures = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_mqtt_publish_failures_total",
		Help: "MQTT publish failures",
	}, []string{"topic"})

	// HttpRequestDuration records HTTP request duration with status code label
	HttpRequestDuration = promauto.NewHistogramVec(prometheus.HistogramOpts{
		Name:    "ehome_http_request_duration_seconds",
		Help:    "HTTP request duration",
		Buckets: prometheus.DefBuckets,
	}, []string{"method", "route", "status"})

	// SyncDecisionsTotal counts sync gate decisions by reason and action
	SyncDecisionsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_sync_decisions_total",
		Help: "Sync decisions total",
	}, []string{"reason", "action"})

	// ManifestCommandSkippedNoTemplate counts edge-device command sub-frames
	// skipped during ConfigManifest encoding because the channel has no
	// usable template_id (channel.template_ids empty/dangling/unparseable).
	// F3: findTemplateID no longer falls back to template 1.
	ManifestCommandSkippedNoTemplate = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_manifest_command_skipped_no_template_total",
		Help: "ConfigManifest edge commands skipped due to missing template_id",
	}, []string{"node_id"})

	// --- 8.1: PendingWrite observability metrics ---

	// PendingWriteActiveEntries tracks current pending write entries
	PendingWriteActiveEntries = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "ehome_pendingwrite_active_entries",
		Help: "Current pending write entries",
	})

	// PendingWriteTimeoutTotal counts timeout events in cleanup
	PendingWriteTimeoutTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_pendingwrite_timeout_total",
		Help: "Total timeout count",
	})

	// PendingWriteLateResponseTotal counts late responses (entry already removed)
	PendingWriteLateResponseTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_pendingwrite_late_response_total",
		Help: "Total late response count",
	})

	// PendingWriteDuration records response latency distribution
	PendingWriteDuration = promauto.NewHistogram(prometheus.HistogramOpts{
		Name:    "ehome_pendingwrite_duration_seconds",
		Help:    "Response latency distribution",
		Buckets: []float64{0.1, 0.5, 1, 2, 5, 10},
	})

	// --- 8.1: Worker pool observability metrics ---

	// WorkerPoolOverflowTotal counts queue overflow events
	WorkerPoolOverflowTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_worker_pool_overflow_total",
		Help: "Overflow count",
	})

	// WorkerPoolBackpressureBlockTotal counts backpressure block events
	WorkerPoolBackpressureBlockTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_worker_pool_backpressure_block_total",
		Help: "Backpressure block count",
	})

	// WorkerPoolProcessDuration records processing latency
	WorkerPoolProcessDuration = promauto.NewHistogram(prometheus.HistogramOpts{
		Name:    "ehome_worker_pool_process_duration_seconds",
		Help:    "Processing latency",
		Buckets: []float64{0.01, 0.05, 0.1, 0.5, 1},
	})

	// EventBusDroppedTotal counts ConfigEventBus drops
	EventBusDroppedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_event_bus_dropped_total",
		Help: "ConfigEventBus drops",
	})

	// DataConsumerDBWriteFailures counts persistence failures by consumer and table.
	//
	// 2026-11-13：unified_data 整表退役后，原 UnifiedWritesSkippedTotal
	// （ehome_unified_writes_skipped_total）随停写开关一起删除 —— 没有写入路径就
	// 没有"跳过写入"，保留一个恒为 0 的指标只会让看板继续显示一个不存在的东西。
	DataConsumerDBWriteFailures = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_data_consumer_db_write_failures_total",
		Help: "DataEventBus consumer database write failures",
	}, []string{"consumer", "table"})

	// SourceFrameDiscardedTotal counts 来源组丢帧（方案 §7.1 F-8 / §12.9.3 R-9）。
	//
	// 为什么必须有：丢帧是"静默失效"的主要来源（主备组的备成员帧、组缺失/未启用、
	// 解析器未接线），没有指标就只剩审计日志可查。reason 是**有界枚举**
	//（not_member / not_active_member / group_missing / group_disabled /
	// source_resolver_not_configured），禁止把 device/selector 放进 label（高基数）。
	SourceFrameDiscardedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_source_frame_discarded_total",
		Help: "Source-group frames discarded before evaluation, by bounded reason",
	}, []string{"reason"})

	// RuleInvalidSourceKindTotal counts 规则加载期发现的非法 source_kind（H-3）。
	//
	// 语义（Lead 2026-10-22 裁决 H-3）：加载期 Warn + 计数，**不跳过**规则、
	// 保持回落老路（edge_device），避免"一个拼写错误让规则静默消失"。
	// kind 是**有界枚举**（automation|alert），不是规则 ID / 非法值原文（高基数）。
	RuleInvalidSourceKindTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_rule_invalid_source_kind_total",
		Help: "Rules loaded with an invalid source_kind (warned, fell back to legacy)",
	}, []string{"kind"})

	// SourceGroupDirtyReloadTotal counts 来源组 dirty 全量重载（H-5）。
	//
	// datasource 的 dirty 标记由写路径置位（事务提交后），RunDirtyReloader 周期性
	// PublishAll + ClearDirty；本计数用于发现"重载频繁"（写热/节流失效）与
	// "重载完全没跑"（接线漏了）两种反向故障。
	SourceGroupDirtyReloadTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_source_group_dirty_reload_total",
		Help: "Source-group dirty full reloads (snapshot republish rounds)",
	})

	// DataEventBusDroppedTotal counts data reports dropped by the bounded
	// DataEventBus input queue under backpressure.
	DataEventBusDroppedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_data_event_bus_dropped_total",
		Help: "DataEventBus data reports dropped under backpressure",
	})

	// LogEventBusDroppedTotal counts log batches dropped by stage and consumer.
	LogEventBusDroppedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_log_event_bus_dropped_total",
		Help: "LogEventBus batches dropped under backpressure",
	}, []string{"stage", "consumer"})

	// DeviceActionCreatedTotal deliberately uses a bounded result label rather
	// than action, node, command, or parameter identifiers.
	DeviceActionCreatedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_action_created_total",
		Help: "Durable device action creation results",
	}, []string{"result"})

	DeviceActionAdmissionTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_action_admission_total",
		Help: "Device action admission requests by bounded result",
	}, []string{"result"})

	DeviceActionTransitionsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_action_transitions_total",
		Help: "Durable device action state transitions",
	}, []string{"status"})

	DeviceActionDuration = promauto.NewHistogram(prometheus.HistogramOpts{
		Name:    "ehome_device_action_duration_seconds",
		Help:    "Duration from durable creation to a terminal action state",
		Buckets: []float64{0.1, 0.5, 1, 2, 5, 10, 30, 60, 120, 300},
	})

	DeviceActionQueueDuration = promauto.NewHistogram(prometheus.HistogramOpts{
		Name:    "ehome_device_action_queue_duration_seconds",
		Help:    "Duration from durable creation until downlink publication",
		Buckets: []float64{0.01, 0.05, 0.1, 0.25, 0.5, 1, 2, 5, 10, 30, 60},
	})

	DeviceActionAcceptDuration = promauto.NewHistogram(prometheus.HistogramOpts{
		Name:    "ehome_device_action_accept_duration_seconds",
		Help:    "Duration from downlink publication until collector acceptance",
		Buckets: []float64{0.01, 0.05, 0.1, 0.25, 0.5, 1, 2, 5, 10, 30},
	})

	DeviceActionDispatchTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_action_dispatch_total",
		Help: "Outbox dispatch results",
	}, []string{"result"})

	DeviceActionManualResolutionTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_action_manual_resolution_total",
		Help: "Manual resolution results for UNKNOWN device actions",
	}, []string{"result", "outcome"})

	DeviceActionCapabilityStaleTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_device_action_capability_stale_total",
		Help: "Action catalog responses rejected by a stale ResourceReport",
	})

	SecurityAuditWriteFailuresTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_security_audit_write_failures_total",
		Help: "Security audit events that failed validation, encoding, or persistence",
	})

	// --- Data lifecycle task observability metrics ---

	// LifecycleTaskFailures counts data lifecycle task failures by task type
	// (retention|purge|partition).
	LifecycleTaskFailures = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_lifecycle_task_failures_total",
		Help: "Data lifecycle task failures by task",
	}, []string{"task"})

	// LifecyclePurgedRows counts rows deleted by data lifecycle tasks
	// (retention|purge). Partition DROP uses LifecycleDroppedPartitions instead.
	LifecyclePurgedRows = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_lifecycle_purged_rows_total",
		Help: "Rows purged by data lifecycle task",
	}, []string{"task"})

	// LifecycleDroppedPartitions counts monthly partitions dropped by the
	// partition manager during retention cleanup.
	LifecycleDroppedPartitions = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_lifecycle_dropped_partitions_total",
		Help: "Partitions dropped by data lifecycle partition management",
	})

	// --- 外发通知通道出站投递可观测性 (设计/外发通知通道.md §6) ---

	// NotificationDeliveriesTotal deliberately uses bounded labels only:
	// channel_type | result (delivered|failed|retrying). Channel id and target
	// URL must never become labels — unbounded cardinality and credential leak.
	NotificationDeliveriesTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_notification_deliveries_total",
		Help: "Outbound notification delivery attempts by channel type and result",
	}, []string{"channel_type", "result"})

	NotificationDeliveryDuration = promauto.NewHistogramVec(prometheus.HistogramOpts{
		Name:    "ehome_notification_delivery_duration_seconds",
		Help:    "Outbound notification delivery duration in seconds",
		Buckets: []float64{0.01, 0.05, 0.1, 0.25, 0.5, 1, 2, 5, 10, 30, 60},
	}, []string{"channel_type"})

	// NotificationChannelsEnabled reports how many channels currently participate
	// in outbound delivery (enabled=true).
	NotificationChannelsEnabled = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "ehome_notification_channels_enabled",
		Help: "Number of enabled outbound notification channels",
	})

	// --- V3-2a DataBatch (0x20) observability ---
	//
	// Labels are deliberately absent: node_id / channel_id would be unbounded
	// cardinality, and the per-node view already exists via DataReceivedTotal.
	// The pair frames vs samples is what proves batching actually happens
	// (samples/frames = mean batch size), and rejected is the fail-closed
	// counter that must stay 0 in steady state.

	// DataBatchFramesTotal counts accepted DataBatch frames (0x20).
	DataBatchFramesTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_data_batch_frames_total",
		Help: "Total DataBatch (0x20) frames accepted and fanned out",
	})

	// DataBatchSamplesTotal counts samples fanned out as DataEvents.
	DataBatchSamplesTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_data_batch_samples_total",
		Help: "Total samples fanned out from DataBatch frames into DataEvents",
	})

	// DataBatchRejectedTotal counts DataBatch frames rejected by a strict
	// invariant (count mismatch, out-of-range count, non-zero first delta,
	// non-monotonic delta, empty/oversized raw_data, duplicate known field).
	DataBatchRejectedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_data_batch_rejected_total",
		Help: "Total DataBatch (0x20) frames rejected by a strict invariant",
	})

	// FrameTypeMismatchTotal counts frames whose 12-byte header type disagreed
	// with the message type byte at the start of the payload.
	//
	// 3.0 carries the type TWICE: header offset 3 is what the transport routes
	// on, while payload[0] is what every decoder validates. The two could not
	// disagree before (2.x had no header), so nothing checked. A divergence
	// would be silent in the worst way -- routed as one type, decoded as
	// another -- hence a rejection plus this counter rather than a choice.
	//
	// This should stay flat zero in normal operation. Anything else means the
	// two ends build frames differently.
	FrameTypeMismatchTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_frame_type_mismatch_total",
		Help: "Total frames dropped because the header type disagreed with the payload type byte",
	})

	// --- 3.0 downlink routing (internal/downlink) ---
	//
	// These make delivery failures visible. Without them "the device did not get
	// the command" is indistinguishable from "the command was never framed".
	// (They were introduced to make the TCP-vs-MQTT CHOICE visible; MQTT is gone
	// now, so what remains worth observing is whether a downlink went out at all.)

	// DownlinkOverNativeTotal counts downlinks delivered over TCP+TLS.
	DownlinkOverNativeTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_downlink_over_native_total",
		Help: "Total downlink messages delivered over the native TCP+TLS transport",
	})

	// DownlinkNativeFailedTotal counts downlinks that could NOT be delivered.
	//
	// ⚠ The name is historical: it used to mean "had a TCP session but the write
	// failed, so we retried over MQTT". There is no retry path any more (MQTT
	// was removed 2026-10-08), so this now simply means "the send failed and the
	// caller was told". The metric NAME is kept because renaming a Prometheus
	// series breaks dashboards/alerts; only the meaning is updated here.
	DownlinkNativeFailedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_downlink_native_failed_total",
		Help: "Total downlink messages that could not be delivered (send failed)",
	})

	// DownlinkWrapFailedTotal counts payloads that could not be wrapped into a
	// 3.0 frame (empty, or above the 3.0 payload maximum). A rising value while
	// a node is on TCP means that node may be missing messages.
	DownlinkWrapFailedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_downlink_wrap_failed_total",
		Help: "Total downlink payloads that could not be framed for the 3.0 transport",
	})

	// --- node-level device operations (reboot / factory reset) ---
	//
	// These count FOUR different facts that must not be collapsed:
	//   sent + acked(ok)     -> the device did it
	//   sent + acked(<other>) -> the device refused, and said why
	//   sent + unacked        -> we do not know; the device may have done it
	//   refused               -> we never sent it (already in flight)
	// Reporting the third as a failure would tell an operator a reboot did not
	// happen while the device is already coming back up.

	DeviceOpSentTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_op_sent_total",
		Help: "Total node-level device operations delivered to a transport",
	}, []string{"op"})

	DeviceOpAckedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_op_acked_total",
		Help: "Total device operations the device acknowledged, by result",
	}, []string{"op", "result"})

	DeviceOpUnackedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_op_unacked_total",
		Help: "Total device operations sent that were never acknowledged (outcome unknown)",
	}, []string{"op"})

	DeviceOpRefusedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_op_refused_total",
		Help: "Total device operations refused locally because the node already had one in flight",
	}, []string{"op"})

	DeviceOpSendFailedTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_device_op_send_failed_total",
		Help: "Total device operations that could not be handed to a transport",
	}, []string{"op"})

	DeviceOpBadAckTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_device_op_bad_ack_total",
		Help: "Total malformed device op ACKs dropped",
	})

	DeviceOpStaleAckTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_device_op_stale_ack_total",
		Help: "Total device op ACKs for an unknown or already-expired request",
	})

	// --- certificate rotation (CERT_PUSH 0x24 / CERT_PUSH_ACK 0x25) ---
	//
	// These count the same four facts the device-op metrics do, and for the same
	// reason (P1: an unanswered request is NOT a failed one -- the device may be
	// running the new certificate and only the ACK was lost). "Which nodes have
	// an unanswered rotation" is the query an operator runs before switching the
	// server to trust only the new CA, so it must be a counter, not a log grep.

	CertPushSentTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_cert_push_sent_total",
		Help: "Total CERT_PUSH frames handed to a device transport",
	})

	CertPushAckTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_cert_push_ack_total",
		Help: "Total CERT_PUSH_ACK frames received, by device verdict",
	}, []string{"status"})

	CertPushUnackedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_cert_push_unacked_total",
		Help: "Total CERT_PUSH frames that were never acknowledged (outcome unknown)",
	})

	CertPushSendFailedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_cert_push_send_failed_total",
		Help: "Total CERT_PUSH frames that could not be handed to a device transport",
	})

	CertPushRefusedTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_cert_push_refused_total",
		Help: "Total CERT_PUSH requests refused locally because the node already had one in flight",
	})

	CertPushBadAckTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_cert_push_bad_ack_total",
		Help: "Total malformed CERT_PUSH_ACK frames dropped",
	})

	CertPushStaleAckTotal = promauto.NewCounter(prometheus.CounterOpts{
		Name: "ehome_cert_push_stale_ack_total",
		Help: "Total CERT_PUSH_ACK frames for a push with no pending attempt (server restarted or expired)",
	})

	// AutomationEventsTotal 按 result 统计已落库的自动化事件。
	//
	// 为什么必须有（2026-11-18 生产事故）：自动化失败曾静默 11 小时 ——
	// failed_gate 只写 automation_events 一张表，既没有指标也没有告警，
	// 前端也只订阅 5 个**具名**推送事件（不含 failed_gate），于是"每天早上
	// 该开的 BMS 充电 MOS 没开"只能靠用户发现电池没充电。
	//
	// result 是**有界枚举**（models.AutomationResult* 常量），禁止把
	// rule_id / device_id 放进 label（高基数）。递增点在
	// models.AutomationEvent 的 AfterCreate 钩子里 —— 那里是所有创建路径的
	// 唯一收口，漏一个创建点就少一个信号，而"靠记得加"正是这次事故的教训。
	AutomationEventsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ehome_automation_events_total",
		Help: "Automation events persisted, by bounded result code",
	}, []string{"result"})

	// BuildInfo 暴露**正在运行**的构建身份（方案 §9.5 / T2.1）。
	//
	// info 型指标惯例：值恒为 1，信息全在 label 上。这样发布对账可以直接
	//   ehome_build_info{version="2.9.0",commit="a1b2c3d..."} 1
	// 读到线上真实版本，不必登机器 strings 二进制。写入点是 cmd/server/main.go 的
	// 构建身份注入处（每次部署一个值，运行期不改）。
	BuildInfo = promauto.NewGaugeVec(prometheus.GaugeOpts{
		Name: "ehome_build_info",
		Help: "Running server build identity (always 1); version/commit are labels",
	}, []string{"version", "commit"})
)

// SetBuildInfo 把构建身份写进 BuildInfo。
//
// 先 Reset 再 Set：一个进程只应暴露一个 build 身份。不 Reset 的话，测试里连续
// 注入两次会留下两条序列，线上表现为"同一个实例两个版本"——比没有指标更糟。
func SetBuildInfo(version, commit string) {
	if BuildInfo == nil {
		return
	}
	BuildInfo.Reset()
	BuildInfo.WithLabelValues(version, commit).Set(1)
}
