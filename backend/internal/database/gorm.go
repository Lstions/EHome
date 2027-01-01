package database

import (
	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/dbschema"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"
	"fmt"
	"log"
	"os"
	"time"

	"gorm.io/driver/postgres"
	"gorm.io/gorm"
	gormlogger "gorm.io/gorm/logger"
)

var DB *gorm.DB

type Config struct {
	Host     string
	Port     int
	User     string
	Password string
	DBName   string
	SSLMode  string
}

func Connect(cfg Config) error {
	dsn := fmt.Sprintf("host=%s port=%d user=%s password=%s dbname=%s sslmode=%s",
		cfg.Host, cfg.Port, cfg.User, cfg.Password, cfg.DBName, cfg.SSLMode)

	var err error
	DB, err = gorm.Open(postgres.Open(dsn), &gorm.Config{
		Logger: gormlogger.New(log.New(os.Stdout, "\r\n", log.LstdFlags), gormlogger.Config{
			SlowThreshold: 200 * time.Millisecond,
			LogLevel:      gormlogger.Warn,
			// record not found 是业务正常路径(如 datalifecycle.identity.go 查询
			// 不存在的 identity_key 后即创建), 业务代码已用 errors.Is 区分。
			// 不忽略则 GORM logger 每次以 Error 级打印 SQL 到 stdout,
			// 不受 LOG_LEVEL 控制——压测/高频上报时成噪声源。
			IgnoreRecordNotFoundError: true,
			Colorful:                  false,
		}),
		DisableForeignKeyConstraintWhenMigrating: true, // GORM AutoMigrate creates wrong-direction FKs; real FKs managed via SQL migration
	})
	if err != nil {
		return fmt.Errorf("failed to connect database: %w", err)
	}

	sqlDB, _ := DB.DB()
	sqlDB.SetMaxOpenConns(25)
	sqlDB.SetMaxIdleConns(10)

	logger.Infof("Database connected successfully")
	return nil
}

func AutoMigrate() error {
	legacyPWM, err := CheckLegacyPWMRows(DB)
	if err != nil {
		return err
	}
	if legacyPWM.MigrationRequired {
		return fmt.Errorf("pwm_configs migration_required: %d legacy row(s) lack hardware_id/channel; reconcile rows against a fresh ResourceReport: %+v", len(legacyPWM.Rows), legacyPWM.Rows)
	}
	// 逻辑设备概念层退役 (2026-10-23): logical_devices / merge_jobs / backfill_jobs
	// 三张表，以及 edge_devices / unified_data / device_data 上的 logical_device_id、
	// data_sources 上的 device_id（= 逻辑设备 id）列，全部移除。
	// 裁决: .contract/logical-device-removal.md。
	//
	// **必须排在 AutoMigrate 之前**，原因（2026-10-23 实测踩到）:
	//   data_sources 上的旧索引 uniq_ds_source / idx_ds_device_status 都以
	//   device_id 为前导列。若先 AutoMigrate 再退役，GORM 会因为「同名索引已存在」
	//   而跳过创建新定义的索引，接着退役把旧索引连同 device_id 一起删掉 ⇒
	//   最终库上**一个唯一索引都没有**（同 (edge_device_id, category) 可以插入
	//   两行，唯一性约束静默消失）。先退役、再 AutoMigrate，则 GORM 在干净的
	//   表面上按新 tag 重建索引，约束回到位。
	// 幂等：重跑时 HasColumn=false / HasTable=false ⇒ 零动作。
	if _, err := RetireLogicalDeviceLayer(DB); err != nil {
		return err
	}
	if err := DB.AutoMigrate(
		// v2.1 表 (保留, GORM 会自动加新字段)
		&models.Node{},
		&models.Channel{},
		&models.ConfigTemplate{},
		&models.EdgeDevice{},
		&models.DeviceConfig{},
		// 数据层时序化 (v3.4 §3.2.1): DeviceData 移出 AutoMigrate — PG 生产库
		// 由 partition_mgr.MigrateTableToPartitioned 建分区母表 (复合主键
		// (id,timestamp))，AutoMigrate 无法建分区表且会把母表降级改写。
		// SQLite 测试库由 testutil/db.go 的 AutoMigrate 覆盖。
		// 数据层时序化 (v3.4 §3.2.1): UnifiedData 移出 AutoMigrate — PG 生产库
		// 由 partition_mgr.MigrateUnifiedDataToPartitioned 建分区母表 (复合主键
		// (id,timestamp))，AutoMigrate 无法建分区表且会把母表降级改写。
		// SQLite 测试库由 testutil/db.go 的 AutoMigrate 覆盖。
		&models.DataSource{},
		&models.DataSourceHealth{},
		&models.FailoverLog{},
		&models.OTATask{},
		&models.Firmware{},
		&models.Notification{},
		// 外发通知通道 (设计/外发通知通道.md §3)
		&models.NotificationChannel{},
		&models.NotificationDelivery{},
		&models.User{},
		&models.AuthState{},
		&models.AuthOutbox{},
		&models.AuthSession{},
		&models.MfaCredential{},
		&models.MfaRecoveryCode{},
		&models.MfaChallenge{},
		&models.InitializationToken{},
		&models.SecurityAuditEvent{},
		&models.Vendor{},
		&models.DeviceModel{},
		&models.NodeEvent{},
		&models.CalibrationCache{},
		&models.PendingWriteRecord{}, // P3-4: pending write persistence
		&models.NodeLog{},            // v2.5: remote ESP32 system-log history
		// v2.6: durable ESP32 boot/crash diagnostics (MSG_DIAG_REPORT 0x1E).
		// (device_id, record_id) is UNIQUE so a device retrying an un-ACKed
		// crash record upserts rather than duplicating evidence.
		&models.DeviceDiagReport{},
		// Phase 1: durable device-action control domain. These are additive
		// tables; no legacy operation history is rewritten during migration.
		&models.CommandExecution{},
		// 电池电压设置等后端编排父命令的事务状态表（设计文档 §7.3.2）。
		&models.CommandTransaction{},
		&models.CommandAttempt{},
		&models.CommandOutbox{},
		&models.CommandInbox{},
		&models.CommandConfirmation{},
		&models.CommandManualResolution{},
		&models.ConfigChangeOutbox{},
		// 清理前置条件 B: 命令域监控计数基线 (单行表)
		// 见 docs/分析/清理前置条件-冷却锚点与监控基线-2026-09-14.md §2.2
		&models.CommandMetricsBaseline{},

		// v3.0: GPIO/PWM peripheral control models
		&models.GPIOConfig{},
		&models.PWMConfig{},

		// 阈值告警引擎 (方案 v0.4 §5.1.1 任务C)
		&models.AlertRule{},
		&models.AlertEvent{},

		// 自动化策略引擎 (设计/自动化策略引擎方案.md v0.1)
		&models.AutomationRule{},
		&models.AutomationEvent{},
		// 日出/日落事件认领（P2，2026-11-18）：(rule_id,event_date,kind) 唯一，
		// 滚动发布/多副本时保证一场事件只执行一次。
		&models.AutomationSunFire{},
		// 多动作子表 (方案 §3.2.3 M1 / §5.1.1, 实施计划 §2 B2)。
		// 唯一索引 (rule_id, seq) 由模型 tag 建出; 历史规则的 seq=1 回填由
		// MigrateAutomationRuleActions (本文件尾部调用) 幂等完成。
		&models.AutomationRuleAction{},

		// 规则数据来源与复合来源 (设计/规则数据来源与复合来源-方案-2026-10-22.md §4):
		// 来源组 + 成员 + 组级切换日志 + 组级健康事件（4 张新表）。
		// ⚠ 与 testutil/db.go 的 allModels **两处清单必须同步**（本仓既有纪律）。
		&models.SourceGroup{},
		&models.SourceGroupMember{},
		&models.SourceGroupFailoverLog{},
		&models.SourceGroupHealth{},

		// 数据字段解析层 (设计/数据字段解析层-方案-2026-10-21.md v0.2 §4.2/§4.3):
		// sensor_field_obs 观测投影表 + sensor_field_meta 丰富层。
		// ⚠ 与 testutil/db.go 的 allModels **两处清单必须同步**（本仓既有纪律）。
		// 两张表都是新增、无存量迁移；device_id 语义 = EdgeDevice.ID（≠ unified_data.edge_device_id）。
		&models.SensorFieldObs{},
		&models.SensorFieldMeta{},

		// 证书轮换与 BLE 鉴权密钥 (方案 v0.2 §5 / §6.2):
		// 设备证书清单（含私钥，KeyPEM json:"-"）、每设备 16B BLE 鉴权密钥、
		// CERT_PUSH 下发/ACK 收敛审计。⚠ 与 testutil/db.go 的 allModels 同步。
		&certmgr.DeviceCertificate{},
		&certmgr.DeviceBLEAuthKey{},
		&certmgr.DeviceCertPush{},
		// 待配网认领（设计《设备凭据加密存储与蓝牙配网方案》§2.3.1）。
		// ⚠ 与 testutil/db.go 的 allModels 同步。
		&models.DeviceClaim{},

		// v2.2 新表 (Phase 2A-2: DB 迁移)
		// 注意: Node 和 EdgeDevice struct 由 T-BE-RENAME-01 并行添加
		// 如果 struct 尚未定义, 注释掉这两行, 等 struct 改名完成后再启用
		// &models.Node{},
		// &models.EdgeDevice{},
	); err != nil {
		return err
	}
	if err := ensureDeviceConfigDefaultConstraint(DB); err != nil {
		return err
	}
	// 来源组部分唯一索引 + 旧表补洞（方案 §6.2 / N-23）：
	// 必须在 AutoMigrate 之后（表已存在）执行；冲突时 fail-closed。
	if err := dbschema.EnsureSourceGroupSchema(DB); err != nil {
		return err
	}
	// 证书清单部分唯一索引（每节点至多一条 ACTIVE）+ (node_id, epoch) 唯一：
	// 必须在 AutoMigrate 之后（表已存在）；重复 active 时 fail-closed。
	if err := dbschema.EnsureDeviceCertificateSchema(DB); err != nil {
		return err
	}
	if _, err = MigrateGPIOChannels(DB); err != nil {
		return err
	}
	if _, err = RetireLegacyPWMChannels(DB); err != nil {
		return err
	}
	// 死 schema 退役 (2026-09): operation_logs 0 写入者/0 读取者/0 行, 已被
	// models.SecurityAuditEvent 取代 (裁决: docs/分析/运行期无界增长表-保留策略
	// 设计-2026-09-13.md §2.7)。模型已从上面的 AutoMigrate 列表移除, 表本身
	// 在此幂等 DROP (DROP TABLE IF EXISTS, 重跑零副作用)。
	// 放在 AutoMigrate 之后: 即便某次显式重加注册建出空表, 也在同一次启动内被清掉。
	_, err = RetireLegacyOperationLogs(DB)
	if err != nil {
		return err
	}
	// 死表退役 (2026-09-15): unified_data_rollup_1m 是"写了没人读, 且读了也不划算"
	// 的冻结件 —— EXPLAIN 实测 30 天窗口查询仅毫秒级 (Index Scan + 分区裁剪),
	// 且该表无 logical_device_id 列 ⇒ 本仓查询协议下接线不可达。建表路径
	// EnsureRollupTable 与其 main.go 调用点已随退役删除; 存量库 (ehome/ehome_test)
	// 里残留的表在此幂等 DROP (裁决: docs/分析/rollup-退役裁决-2026-09-15.md)。
	// 放在 AutoMigrate 之后: 即便某次有人把建表加回来, 也在同一次启动内被清掉。
	if _, err = RetireLegacyRollup1m(DB); err != nil {
		return err
	}
	// 列级 schema 漂移修复 (2026-09-17 生产实测): v2.3 把 OTATask.CollectorID 改名为
	// NodeID 后，代码里已无 collector_id 的读写者，但**老 PG 库上该列仍是 NOT NULL**，
	// 而 AutoMigrate 不会删列 ⇒ 每次建 OTA 任务都报
	//   null value in column "collector_id" ... violates not-null constraint
	// 表现为「OTA 升级」必 500、OTA 功能整体不可用。
	// 单测跑 SQLite 内存库（按模型现建表，无此列）所以从未暴露 —— 属"旧库 schema
	// 漂移"而非模型/逻辑缺陷。在此幂等 DROP（列不存在则零 DDL 副作用）。
	if _, err = MigrateOTATaskDropLegacyCollectorID(DB); err != nil {
		return err
	}
	// 多动作子表数据回填 (2026-10-14, 实施计划 §2 B2): 存量规则的单动作镜像列
	// 回填为 automation_rule_actions 的 seq=1 子行。幂等 (INSERT ... WHERE
	// NOT EXISTS), 重跑零副作用; 原动作列一个字节都不改, 回滚时仍可读。
	if _, err = MigrateAutomationRuleActions(DB); err != nil {
		return err
	}
	// node_id 世代对齐 (2026-10-18, 真机闭环实测): commit 54dae005 把 node_id 从
	// USB-JTAG MAC 改为 base MAC, 解决了两块 C6 撞 id 的问题, 但**没有迁移存量行**。
	// 结果是同一块板在库里有两行: 新 id 在线但无通道(收空 manifest), 旧 id 离线却
	// 占着配置 ⇒ 设备接入后一条数据都没有, 而 UI 显示在线。幂等: 迁移后旧行已软删,
	// 重跑匹配不到任何东西。
	if _, err = MigrateNodeIDFromJTAGMAC(DB); err != nil {
		return err
	}
	// DMA bind_to 大小写规范化 (2026-11-19 回归): 前端曾把资源 id 整串压成小写
	// (busResourceHelpers.resourceBindingKey().toLowerCase())，历史 node.Config 里
	// 因此可能留着 "uart/uart1" 这类**仅仅大小写不同**的 bind_to。设备端
	// dma_pool 用 strcmp 比对 ⇒ 该 GDMA 通道被永久占用（2026-10-04 事故同机制）。
	// 只修"仅大小写不符"的值，未知值原样保留并告警；幂等，修好后重跑零改写。
	//
	// ⚠ **失败不阻断启动**：这是数据修复，不是 schema 变更。2026-11-19 实测教训 ——
	// 迁移里一条 jsonb 文本比较写错就让整套服务 FATAL + CrashLoop 40 秒，代价远大于
	// "历史坏值多留一会儿"。写入校验仍在（坏值新建不进来），漏修的行下一次启动还会再试。
	if _, err = MigrateDMABindToCanonicalCase(DB); err != nil {
		logger.Warnf("[migrate] dma_configs.bind_to 大小写规范化失败（不阻断启动，下次启动重试）: %v", err)
	}
	// 固件身份 schema（方案《固件与平台更新机制》§5.6 / 附录 B）：
	// 回填身份 → 以镜像 version 为准 → 按 elf_sha256 去重 → DROP stable/target_model
	// → 建唯一部分索引 uq_firmwares_elf → 回填 nodes 硬件 → 输出 legacy/duplicate 清单。
	// 必须排在**现有迁移之后**（不是 AutoMigrate 末尾），且整体单事务：
	// 任一步失败返回错误 ⇒ 启动失败（与 abortStartup 口径一致），不留半态。
	// 测试库同源调用点：testutil/db.go（缺一处会让唯一索引只在生产存在，验收假绿）。
	if _, err = dbschema.MigrateFirmwareIdentity(DB, dbschema.FirmwareDir); err != nil {
		return err
	}
	return err
}

func GetDB() *gorm.DB {
	return DB
}
