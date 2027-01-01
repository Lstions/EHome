package config

import (
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"

	"ehome/backend/internal/deviceauth"
	"ehome/backend/pkg/frame"

	"gopkg.in/yaml.v3"
)

// Config holds all server configuration
type Config struct {
	Server         ServerConfig         `yaml:"server"`
	Database       DatabaseConfig       `yaml:"database"`
	Log            LogConfig            `yaml:"log"`
	Ingest         IngestConfig         `yaml:"ingest"`
	DataRetention  DataRetentionConfig  `yaml:"data_retention"`
	AdminBootstrap AdminBootstrapConfig `yaml:"admin_bootstrap"`
	Device         DeviceConfig         `yaml:"device"`
	// FieldResolver 是"数据字段解析层"配置段（设计/数据字段解析层-方案-2026-10-21.md v0.2 §11）。
	// ⚠ 本仓**没有配置热加载**（Load 仅在启动时调用一次，无 fsnotify/viper）：
	// 配置变更需**重启进程**生效。2026-11-14 起**不再有 EHOME_FIELD_RESOLVER_* 环境变量**
	// （11 个），一律走本段的代码默认值 / config.yaml。
	FieldResolver FieldResolverConfig `yaml:"field_resolver"`
	// Telemetry 是遥测写入策略（设计/遥测存储优化方案-2026-11-06.md §3 L1）。
	// ⚠ 与 field_resolver 同理：本仓**没有配置热加载**，改配置必须重启。
	Telemetry TelemetryConfig `yaml:"telemetry"`
	// Cert 是设备证书轮换与 BLE 鉴权密钥服务配置（方案 v0.2 §5 / §6.2）。
	// 只走 config.yaml：证书路径/密钥属于部署身份材料，不新增 EHOME_* 环境变量
	// （env_surface_gate_test 的白名单只放行既有部署身份变量）。
	Cert CertConfig `yaml:"cert"`
	// DeviceClaimTTLSeconds 是待配网认领（device_claims）默认有效期（秒），
	// 默认 1800（30 分钟）；0 表示使用默认值。合法范围 60..86400。
	// 只从 config.yaml 配置，不新增 EHOME_* 环境变量。
	DeviceClaimTTLSeconds int `yaml:"device_claim_ttl_seconds"`
}

const (
	// DefaultDeviceClaimTTLSeconds 是待配网认领默认有效期（30 分钟）。
	DefaultDeviceClaimTTLSeconds = 1800
	minDeviceClaimTTLSeconds     = 60
	maxDeviceClaimTTLSeconds     = 86400
)

// DeviceClaimTTL 返回待配网认领有效期；0/负值回落默认 1800 秒（与 Validate 的
// 范围拒绝互补：启动路径会先拒绝非法值，访问器只做安全兜底）。
func (c *Config) DeviceClaimTTL() time.Duration {
	sec := c.DeviceClaimTTLSeconds
	if sec <= 0 {
		sec = DefaultDeviceClaimTTLSeconds
	}
	return time.Duration(sec) * time.Second
}

// Validate 校验整份配置里 main 启动路径关心的跨段规则（设备传输 + 认领 TTL）。
func (c *Config) Validate() error {
	if err := validateDeviceClaimTTLSeconds(c.DeviceClaimTTLSeconds); err != nil {
		return err
	}
	return c.Device.Validate()
}

func validateDeviceClaimTTLSeconds(sec int) error {
	if sec == 0 {
		return nil // 未配置：使用默认 1800 秒
	}
	if sec < minDeviceClaimTTLSeconds || sec > maxDeviceClaimTTLSeconds {
		return fmt.Errorf("device_claim_ttl_seconds must be between %d and %d seconds (0 = default %d), got %d",
			minDeviceClaimTTLSeconds, maxDeviceClaimTTLSeconds, DefaultDeviceClaimTTLSeconds, sec)
	}
	return nil
}

// CertConfig 配置证书轮换服务（internal/certmgr）。
//
// 默认行为：客户端 CA 信任列表默认取 device 段的有效 client CA 文件
// （device.client_ca_file 或 device.client_ca_files），因此“双 CA 并存”只需
// 把旧/新 CA 一起放进同一个 PEM bundle 或两个文件——与 mTLS 监听器的
// 校验池同源，不存在两套信任配置漂移的问题。
type CertConfig struct {
	// TrustedCAFiles 是服务端校验设备证书所信任的 CA 文件列表（每个文件可包含
	// 多个 CERTIFICATE 块）。为空时回落 device 段的有效 client CA 文件。
	TrustedCAFiles []string `yaml:"trusted_ca_files"`
	// DeviceTrustCAFiles 是下发给设备的 ca_pem 来源（签发服务器证书的 CA）。
	// 为空时与 TrustedCAFiles 相同（当前单 CA 部署的正确取值）。
	DeviceTrustCAFiles []string `yaml:"device_trust_ca_files"`
	// IssueCAFile / IssueCAKeyFile 启用 POST .../certificates/issue 的在线签发。
	// 生产建议离线签发后走 import；在线签发仅用于开发/测试环境。
	IssueCAFile    string `yaml:"issue_ca_file"`
	IssueCAKeyFile string `yaml:"issue_ca_key_file"`
	// StoreEncryptionKey 是 32 字节（64 位 hex）AES-256-GCM 密钥，用于静态加密
	// 设备私钥（device_certificates.key_pem）。为空 = 明文存储并在启动时告警。
	StoreEncryptionKey     string `yaml:"store_encryption_key"`
	StoreEncryptionKeyFile string `yaml:"store_encryption_key_file"`
	// CertificateTTLDays 在线签发证书有效期（天），0 = 365。
	CertificateTTLDays int `yaml:"certificate_ttl_days"`
	// PushTimeoutSec 等待 CERT_PUSH_ACK 的秒数，0 = 30。
	PushTimeoutSec int `yaml:"push_timeout_sec"`
	// DeviceLinkMaxPayload 是设备 3.0 链路单帧 payload 上限（字节），必须与
	// 设备固件的 CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD 一致；0 = 4096（固件
	// 默认值），合法范围 256..8176。CERT_PUSH 编码超过此值时在发送前拒绝，
	// 不会记录/下发一个设备必然拒收的帧。
	DeviceLinkMaxPayload int `yaml:"device_link_max_payload"`
}

// CertSettings 返回补齐默认值后的证书配置。只做路径/数值归一，不读文件
// （文件读取与校验在 certmgr.NewManager 里统一做，失败即拒绝启动）。
func (c *Config) CertSettings() CertConfig {
	cc := c.Cert
	if len(cc.TrustedCAFiles) == 0 {
		cc.TrustedCAFiles = c.Device.EffectiveClientCAFiles()
	}
	if len(cc.DeviceTrustCAFiles) == 0 {
		cc.DeviceTrustCAFiles = cc.TrustedCAFiles
	}
	if cc.DeviceLinkMaxPayload == 0 {
		cc.DeviceLinkMaxPayload = frame.DeviceLinkPayloadDefault
	}
	return cc
}

// TelemetryConfig 是 L1「值不变不入库」写入收窄策略（方案 §3.1；2026-11-07 起无条件生效）。
//
// 【没有开关】2026-11-07 用户裁决「完成并打开 L1、L2，同时删除开关」：
// write_on_change 与 rollup_write 两个布尔字段连同它们的环境变量一起**删除**，
// 不是「默认改成 true」。本结构体剩下的都是**参数**，不是开关：
//
//   - 某 (设备, 字段) 的值与「上次成功落库的值」相同、且距上次成功落库
//     不足 HeartbeatSeconds ⇒ 跳过 INSERT（内存缓存/告警/自动化/WS 照常更新）；
//   - 值变化 ⇒ 必写；距上次落库 ≥ HeartbeatSeconds ⇒ 强制写一帧（心跳，
//     保证时间轴连续、图表不空档）。
//
// 唯一可调的是心跳粒度。要临时停用收窄，只能回滚镜像 —— 这是有意的：
// 留一个 kill-switch 就等于留一条「线上行为随环境变量漂移」的路，
// 而读侧口径（avg 聚合 / 行计数）已经按 L1 生效改过（见 internal/api/history_points.go
// 的 D1、handler_overview.go 的 D2、handler_metrics.go 的 D3），开关一关读侧就先错了。
type TelemetryConfig struct {
	// HeartbeatSeconds 心跳间隔（秒）；<=0 回落默认 60，超过 24h 被钳制。
	// 它同时被 L2 复用为「关键帧间隔」（见 internal/telemetry 的 EnvKeyFrameSeconds）。
	HeartbeatSeconds int `yaml:"heartbeat_seconds"`
}

// DefaultTelemetryHeartbeatSeconds 是心跳默认值（方案 §3.2 实测口径：60s）。
const DefaultTelemetryHeartbeatSeconds = 60

// maxTelemetryHeartbeatSeconds 钳制心跳上界（24h）：心跳语义是「保证时间轴
// 不空档」，写死一个比保留期还大的值等价于关掉心跳，宁可钳制也不静默失效。
const maxTelemetryHeartbeatSeconds = 24 * 60 * 60

// Heartbeat 返回归一化后的心跳间隔：<=0 → 默认 60s；> 24h → 钳制到 24h。
func (t TelemetryConfig) Heartbeat() time.Duration {
	sec := t.HeartbeatSeconds
	if sec <= 0 {
		sec = DefaultTelemetryHeartbeatSeconds
	}
	if sec > maxTelemetryHeartbeatSeconds {
		sec = maxTelemetryHeartbeatSeconds
	}
	return time.Duration(sec) * time.Second
}

// TelemetrySettings 返回补齐默认值后的遥测写入策略。
//
// 与 FieldResolverSettings 同一范式：归一化放在访问器里，保证任何来源
// （YAML / env / 测试手工构造）都不会得到 0 值心跳。
func (c *Config) TelemetrySettings() TelemetryConfig {
	t := c.Telemetry
	if t.HeartbeatSeconds <= 0 {
		t.HeartbeatSeconds = DefaultTelemetryHeartbeatSeconds
	}
	if t.HeartbeatSeconds > maxTelemetryHeartbeatSeconds {
		t.HeartbeatSeconds = maxTelemetryHeartbeatSeconds
	}
	return t
}

// DeviceConfig configures the 3.0 device-facing TCP+TLS listener.
//
// # This is now the ONLY device transport
//
// MQTT was removed from the backend on 2026-10-08, so this listener is the sole
// way a device can reach the server (uplink AND downlink). The `enabled`
// default of false is therefore no longer "safe because MQTT still works" --
// with it off there is no device path at all.
//
// ⚠ Startup does not refuse Enabled=false: the setting is still useful for
// API-only / test deployments, and refusing would break them. But an operator
// who leaves it off on a real deployment gets a server that no device can talk
// to, so the effective configuration is logged loudly at startup (see
// cmd/server/main.go) rather than assumed.
//
// A half-configured listener is refused at startup rather than silently
// skipped, because "I enabled it and nothing listens" is indistinguishable
// from "the device cannot connect" once you are debugging at 3am.
type DeviceConfig struct {
	// Enabled 表示「本次进程是否启动 3.0 设备监听」。
	//
	// **它不是配置项**（yaml:"-"）：由「有 device 配置且 addr 非空」推导（见 Load）。
	// 是否真能启动由 Validate 按 auth_mode 校验材料是否齐全决定，不再以证书
	// 三件套推导（否则 PSK 配置会被误判为“未配置”而静默不监听）。
	// 删除了 EHOME_DEVICE_ENABLED 与 device.enabled：
	// 默认 false + 需要手设 true 的后果是「新部署节点永远离线且无报错」，
	// 而这恰恰是 11-13 复盘里真实发生过的静默失败。
	Enabled bool `yaml:"-"`

	// Addr is the listen address, e.g. ":8443" (design §4.1 default port).
	Addr string `yaml:"addr"`

	// AuthMode selects the device authentication strategy:
	//   psk  (default when omitted): TLS 1.3 external PSK; requires PSKFile.
	//   tls  : server certificate only; the device is NOT authenticated
	//          (node_id is self-reported from the first frame).
	//   mtls : server + verified client certificate; requires CertFile, KeyFile
	//          and at least one client CA file.
	// Missing auth_mode defaults to psk. Legacy mTLS deployments must add
	// auth_mode: mtls explicitly after upgrading; otherwise startup fails
	// closed on the missing psk_file.
	AuthMode string `yaml:"auth_mode"`

	// PSKFile holds the psk identity->32-byte key file (line format
	// node_id=<64 hex chars>) for auth_mode=psk.
	//
	// 2026-12-31 起：启动时加载，**允许空文件/仅注释**（动态生成 PSK）；
	// 但缺失、不可读、格式非法仍然 fail-closed 拒绝启动。运行期 KeyManager
	// 会按需生成/轮换 key 并原子写盘 + 热切换认证器（文件与所在目录必须可写，
	// 文件权限 0600）。PSK 材料只从 config.yaml 配置（无环境变量覆盖）。
	PSKFile string `yaml:"psk_file"`
	// PublicHost / PublicPort 是写给设备（BLE 配网材料）的设备链路可达地址，
	// 例如公网域名/IP 与映射到 8443 的端口。两者必须成对配置；任一配置即校验，
	// 半配置（只填其一时）或与 addr/psk 组合不完整都 fail-closed。
	// 未配置时设备传输仍可监听，但配网材料接口返回 503（fail-closed）。
	PublicHost string `yaml:"public_host"`
	PublicPort int    `yaml:"public_port"`

	// CertFile / KeyFile are the server certificate chain and private key.
	CertFile string `yaml:"cert_file"`
	KeyFile  string `yaml:"key_file"`

	// ClientCAFile is the CA bundle used to verify DEVICE certificates.
	// Required when Enabled: without it the listener would accept any client,
	// which is the opposite of mTLS. A single file may contain several CA
	// certificates (PEM bundle) -- that is the dual-trust mechanism for
	// certificate rotation (证书轮换方案 §2.4).
	ClientCAFile string `yaml:"client_ca_file"`
	// ClientCAFiles 是可选的额外 CA 文件列表；与 ClientCAFile 合并成信任池。
	// 双 CA 轮换期间可把旧 CA 放 client_ca_file、新 CA 放 client_ca_files，
	// 或全部放进一个 bundle。空 = 只用 ClientCAFile。
	ClientCAFiles []string `yaml:"client_ca_files"`

	// ReadTimeoutSec / WriteTimeoutSec bound a single read/write.
	// 0 means "use the built-in default".
	ReadTimeoutSec  int `yaml:"read_timeout_sec"`
	WriteTimeoutSec int `yaml:"write_timeout_sec"`
}

// IsConfigured reports whether any device listener setting is present.
//
// "Any setting" includes addr, auth_mode, psk_file, certificate/CA paths and
// timeouts: a partial configuration must be rejected visibly instead of
// silently leaving the listener off.
func (d DeviceConfig) IsConfigured() bool {
	return strings.TrimSpace(d.Addr) != "" ||
		strings.TrimSpace(d.AuthMode) != "" ||
		strings.TrimSpace(d.PSKFile) != "" ||
		strings.TrimSpace(d.PublicHost) != "" ||
		d.PublicPort != 0 ||
		strings.TrimSpace(d.CertFile) != "" ||
		strings.TrimSpace(d.KeyFile) != "" ||
		len(d.EffectiveClientCAFiles()) > 0 ||
		d.ReadTimeoutSec != 0 || d.WriteTimeoutSec != 0
}

// Validate refuses a partially configured listener.
//
// 2026-11-14：不再由 enabled 开关决定是否校验 —— 开关已删，监听与否由「证书三件套
// 是否齐全」推导。校验规则变成：**完全没配 ⇒ 合法（不监听）；配了一部分 ⇒ 拒绝**。
// 后者是关键：有 cert/key 但没 CA 的「半配置 mTLS」会接受任意客户端，比不监听更危险，
// 而它恰好在「开关默认 false」时代会被静默跳过。
// EffectiveClientCAFiles 返回实际参与 mTLS 信任池的 CA 文件列表（去重保序）。
// ClientCAFile 在前、ClientCAFiles 在后。
func (d DeviceConfig) EffectiveClientCAFiles() []string {
	out := make([]string, 0, 1+len(d.ClientCAFiles))
	seen := map[string]bool{}
	add := func(f string) {
		if f == "" || seen[f] {
			return
		}
		seen[f] = true
		out = append(out, f)
	}
	add(d.ClientCAFile)
	for _, f := range d.ClientCAFiles {
		add(f)
	}
	return out
}

func (d DeviceConfig) Validate() error {
	if !d.IsConfigured() {
		return nil // 完全没配：不监听（合法）
	}
	if strings.TrimSpace(d.Addr) == "" {
		return fmt.Errorf("device.addr is required when device settings are configured")
	}
	if err := d.validatePublicAddress(); err != nil {
		return err
	}
	mode, err := deviceauth.ResolveMode(d.AuthMode)
	if err != nil {
		return fmt.Errorf("device: %w", err)
	}
	if err := (deviceauth.Config{
		Mode:          mode,
		CertFile:      d.CertFile,
		KeyFile:       d.KeyFile,
		ClientCAFiles: d.EffectiveClientCAFiles(),
		PSKFile:       d.PSKFile,
	}).Validate(); err != nil {
		return fmt.Errorf("device: %w", err)
	}
	return nil
}

// validatePublicAddress 校验 device.public_host/public_port 的成对与格式。
// 两者都未配置合法（配网材料接口运行时 503）；只配一半、端口越界、
// host 含空白/路径/scheme 等非法字符均 fail-closed。
func (d DeviceConfig) validatePublicAddress() error {
	host := d.PublicHost
	if strings.TrimSpace(host) == "" && d.PublicPort == 0 {
		return nil
	}
	if strings.TrimSpace(host) == "" {
		return fmt.Errorf("device.public_host is required when device.public_port is configured")
	}
	if d.PublicPort == 0 {
		return fmt.Errorf("device.public_port is required when device.public_host is configured")
	}
	if d.PublicPort < 1 || d.PublicPort > 65535 {
		return fmt.Errorf("device.public_port must be between 1 and 65535 (got %d)", d.PublicPort)
	}
	return validatePublicHost(host)
}

// validatePublicHost 校验 device.public_host，规则与固件 link_cfg_validate 对齐：
// 允许 IPv4 点分十进制或域名，总长 1..63 字节；不接受 IPv6；
// 域名 labels 以 '.' 分隔，每段 1..63，字符集 [A-Za-z0-9_-]，段首/段尾不能是 '-'；
// 纯数字/点的输入必须是合法 IPv4（否则 1.2.3 会被误当域名）。
// 空白、scheme、路径、查询串、端口冒号（非 IPv6）等一律拒绝。
func validatePublicHost(host string) error {
	if host == "" {
		return fmt.Errorf("device.public_host is empty")
	}
	if strings.TrimSpace(host) != host {
		return fmt.Errorf("device.public_host must not contain leading/trailing whitespace")
	}
	if len(host) > 63 {
		return fmt.Errorf("device.public_host exceeds 63 bytes (device link_cfg limit)")
	}
	if looksNumericHost(host) {
		if !isStrictIPv4(host) {
			return fmt.Errorf("device.public_host must be a valid IPv4 address (four octets 0..255)")
		}
		return nil
	}
	if strings.HasPrefix(host, ".") || strings.HasSuffix(host, ".") || strings.Contains(host, "..") {
		return fmt.Errorf("device.public_host has an invalid label")
	}
	for _, label := range strings.Split(host, ".") {
		if len(label) == 0 || len(label) > 63 {
			return fmt.Errorf("device.public_host has an invalid label")
		}
		if label[0] == '-' || label[len(label)-1] == '-' {
			return fmt.Errorf("device.public_host label must not start/end with '-'")
		}
		for i := 0; i < len(label); i++ {
			c := label[i]
			switch {
			case c >= 'a' && c <= 'z', c >= 'A' && c <= 'Z', c >= '0' && c <= '9', c == '-', c == '_':
				continue
			default:
				return fmt.Errorf("device.public_host contains invalid character %q (want IPv4 or host name, no IPv6/scheme/path/port)", c)
			}
		}
	}
	return nil
}

// looksNumericHost 判断 host 是否只含数字与点；这类输入必须按 IPv4 严格校验。
func looksNumericHost(host string) bool {
	for i := 0; i < len(host); i++ {
		if (host[i] < '0' || host[i] > '9') && host[i] != '.' {
			return false
		}
	}
	return true
}

// isStrictIPv4 与固件 is_ipv4 对齐：4 段，每段 1..3 位数字且 0..255。
func isStrictIPv4(host string) bool {
	parts := strings.Split(host, ".")
	if len(parts) != 4 {
		return false
	}
	for _, p := range parts {
		if len(p) < 1 || len(p) > 3 {
			return false
		}
		value := 0
		for i := 0; i < len(p); i++ {
			if p[i] < '0' || p[i] > '9' {
				return false
			}
			value = value*10 + int(p[i]-'0')
		}
		if value > 255 {
			return false
		}
	}
	return true
}

// ============ ControlConfig 已删除（2026-11-14）============
//
// 原来的两个字段都是「急停阀」：DeviceControlV2Enabled（关掉分发器）与
// RawDiagnosticsEnabled（关掉 raw 诊断读写）。它们在生产的取值从未被切换过
// （默认 true / 生产 true），却让「功能是否可用」取决于环境变量。
//
// 现在：分发器**恒开**；raw 诊断的开关收敛成 api.ControlPolicy 的代码字面量
// （见 cmd/server/main.go）。要急停时改代码发版，而不是指望有人记得设变量。

// ServerConfig holds HTTP server settings
type ServerConfig struct {
	Addr string `yaml:"addr"`
}

// IngestConfig holds data-ingest pipeline parallelism settings.
type IngestConfig struct {
	// ParserShards is the number of independent bus workers the heavy
	// consumers (sensor_parser, db_persist) are fanned out into. Devices are
	// hashed by node ID, so per-device ordering is preserved within a shard.
	// Fixed for the process lifetime; 0/1 means the legacy single consumer.
	ParserShards int `yaml:"parser_shards"`
}

// DefaultParserShards fans the heavy consumers out across 8 workers. The
// ingest pipeline was measured saturating a single serial consumer at
// ~64 evt/s; 8 shards lift the ceiling ~8x while staying well inside the
// default PostgreSQL connection budget (25 conns; each shard holds ≤1).
const DefaultParserShards = 8

// DatabaseConfig holds PostgreSQL settings
type DatabaseConfig struct {
	Host     string `yaml:"host"`
	Port     int    `yaml:"port"`
	User     string `yaml:"user"`
	Password string `yaml:"password"`
	DBName   string `yaml:"dbname"`
	SSLMode  string `yaml:"sslmode"`
}

// LogConfig holds logging settings
type LogConfig struct {
	Level string `yaml:"level"`
}

// FieldResolverConfig 是"数据字段解析层"（Field Resolution Layer）的配置段。
//
// 权威设计：docs/设计/数据字段解析层-方案-2026-10-21.md v0.2 §11。
// 生效方式：**改配置必须重启**（本仓无热加载机制，§11 明确不新增 watcher）。
//
// 默认值语义：零值字段一律在 FieldResolver() 访问器里回落到下面这些默认值，
// 因此 YAML 里只写需要偏离默认的键即可。
const (
	// DefaultFieldResolverObserveInterval 观测投影落库间隔（方案 §4.2：每 60s 批量 UPSERT）。
	DefaultFieldResolverObserveInterval = 60 * time.Second
	// DefaultFieldResolverSnapshotTTL 编译缓存兜底 TTL（方案 §4.1 Config.SnapshotTTL 默认 10m）。
	DefaultFieldResolverSnapshotTTL = 10 * time.Minute
	// DefaultFieldResolverMaxSelectorChars 选择器最大字符数（方案 §5.1：64 个 Unicode 字符）。
	DefaultFieldResolverMaxSelectorChars = 64
	// DefaultFieldResolverMaxFamilySize 单族展开上限（方案 §5.1/§11）。
	DefaultFieldResolverMaxFamilySize = 64
	// DefaultFieldResolverMaxVirtualDepth 派生嵌套深度上限（方案 §6.2：默认 4）。
	DefaultFieldResolverMaxVirtualDepth = 4
	// DefaultFieldResolverPreviewMaxSamples 试算取样上限（方案 §8.3：5000 行）。
	DefaultFieldResolverPreviewMaxSamples = 5000
	// DefaultFieldResolverNeverResolvedHours never_resolved 判定窗口（方案 §10：单位**小时**）。
	DefaultFieldResolverNeverResolvedHours = 24
)

// FieldResolverConfig 对应 YAML 的 field_resolver 段。
type FieldResolverConfig struct {
	// Enabled 是 kill switch（默认 false，方案 §11）。关闭并重启后：
	// 特殊 selector 规则不触发 + 落审计；纯字面量行为不变。**不自动降级为字面量**。
	Enabled bool `yaml:"enabled"`
	// AliasesFile 语义别名表路径（方案 §6.1 唯一默认表）。
	AliasesFile string `yaml:"aliases_file"`
	// VirtualFile 派生字段定义路径（方案 §6.2）。
	VirtualFile string `yaml:"virtual_file"`
	// ObserveInterval 观测投影落库间隔，接受 "60s"/"10m" 这类 Go duration 字面量。
	ObserveInterval Duration `yaml:"observe_interval"`
	// SnapshotTTL 编译缓存兜底 TTL。
	SnapshotTTL Duration `yaml:"snapshot_ttl"`
	// MaxSelectorChars / MaxFamilySize / MaxVirtualDepth 是解析层硬上限（方案 §5.1/§6.2）。
	MaxSelectorChars int `yaml:"max_selector_chars"`
	MaxFamilySize    int `yaml:"max_family_size"`
	MaxVirtualDepth  int `yaml:"max_virtual_depth"`
	// PreviewMaxSamples 试算端点（POST /sensor-fields/preview）取数上限（方案 §8.3）。
	PreviewMaxSamples int `yaml:"preview_max_samples"`
	// NeverResolvedHours "配错 selector 24h 内被标记" 的判定窗口，单位小时（方案 §10，v0.2 修正）。
	NeverResolvedHours int `yaml:"never_resolved_hours"`
}

// FieldResolverSettings 返回补齐默认值后的字段解析层配置。
//
// 为什么不把默认值直接写进 defaultConfig：YAML 里显式写 0 与"没写"目前无法区分
// （yaml.v3 没有指针字段的既有先例），把归一化放在访问器里可以保证任何来源
// （YAML / env / 测试手工构造）都不会得到 0 值导致除零或"无上限"。
func (c *Config) FieldResolverSettings() FieldResolverConfig {
	fr := c.FieldResolver
	if fr.ObserveInterval.Duration <= 0 {
		fr.ObserveInterval = Duration{Duration: DefaultFieldResolverObserveInterval}
	}
	if fr.SnapshotTTL.Duration <= 0 {
		fr.SnapshotTTL = Duration{Duration: DefaultFieldResolverSnapshotTTL}
	}
	if fr.MaxSelectorChars <= 0 {
		fr.MaxSelectorChars = DefaultFieldResolverMaxSelectorChars
	}
	if fr.MaxFamilySize <= 0 {
		fr.MaxFamilySize = DefaultFieldResolverMaxFamilySize
	}
	if fr.MaxVirtualDepth <= 0 {
		fr.MaxVirtualDepth = DefaultFieldResolverMaxVirtualDepth
	}
	if fr.PreviewMaxSamples <= 0 {
		fr.PreviewMaxSamples = DefaultFieldResolverPreviewMaxSamples
	}
	if fr.NeverResolvedHours <= 0 {
		fr.NeverResolvedHours = DefaultFieldResolverNeverResolvedHours
	}
	return fr
}

// Duration 是允许 YAML 写 Go duration 字面量（"60s" / "10m"）的配置类型。
//
// 为什么自定义而不是 time.Duration：yaml.v3 把 time.Duration 当整数纳秒解析，
// 设计文档 §11 的样例是 "60s"，直接用 time.Duration 会导致**配置加载失败**
// （cannot unmarshal !!str into time.Duration）。这里同时兼容整数（按秒解释，
// 与 read_timeout_sec 等既有字段的直觉一致），避免运维在两种写法上踩坑。
type Duration struct {
	time.Duration
}

// UnmarshalYAML 实现 yaml.Unmarshaler。
func (d *Duration) UnmarshalYAML(value *yaml.Node) error {
	if value == nil || value.Kind != yaml.ScalarNode {
		return fmt.Errorf("config: duration must be a scalar (e.g. \"60s\")")
	}
	raw := strings.TrimSpace(value.Value)
	if raw == "" {
		return nil
	}
	if parsed, err := time.ParseDuration(raw); err == nil {
		d.Duration = parsed
		return nil
	}
	if seconds, err := strconv.Atoi(raw); err == nil {
		d.Duration = time.Duration(seconds) * time.Second
		return nil
	}
	return fmt.Errorf("config: invalid duration %q (want Go duration like \"60s\" or integer seconds)", raw)
}

// MarshalYAML 让打印/回写时保持可读字符串。
func (d Duration) MarshalYAML() (interface{}, error) {
	return d.Duration.String(), nil
}

// DefaultDataRetentionDays is the system-level retention applied to newly
// created logical devices (方案 v3.3 §4.1). Overridable via the
// EHOME_DATA_RETENTION_DAYS environment variable (or data_retention.days in
// config.yaml). Existing logical devices keep the value snapshotted at
// creation time; changing this setting never retroacts.
const DefaultDataRetentionDays = 90

// DataRetentionConfig holds the system-level data retention policy.
type DataRetentionConfig struct {
	// Days 是系统级保留期（全库统一窗口）。**0 = 永久保留**（2026-11-07），
	// 负值在访问器里归一成默认 90（见 DataRetentionDays）。
	Days int `yaml:"days"` // EHOME_DATA_RETENTION_DAYS; 0 = 永久保留
}

// AdminBootstrapConfig is an explicit, first-run-only administrator
// bootstrap configuration. Both username and password must be supplied;
// there is intentionally no default account or password.
type AdminBootstrapConfig struct {
	Username string `yaml:"username"`
	Password string `yaml:"password"`
	Email    string `yaml:"email"`
}

// Default configuration
func defaultConfig() *Config {
	return &Config{
		Server: ServerConfig{
			Addr: ":8080",
		},
		Database: DatabaseConfig{
			Host:     "localhost",
			Port:     5432,
			User:     "ehome",
			Password: "ehome123",
			DBName:   "ehome",
			SSLMode:  "disable",
		},
		Log: LogConfig{
			Level: "info",
		},
		Ingest:         IngestConfig{ParserShards: DefaultParserShards},
		DataRetention:  DataRetentionConfig{Days: DefaultDataRetentionDays},
		AdminBootstrap: AdminBootstrapConfig{},
		// 字段解析层默认**关闭**（kill switch 默认 off，方案 §11）：
		// 关闭时特殊 selector 一律拒绝、纯字面量行为与今天逐字节相同。
		FieldResolver: FieldResolverConfig{
			Enabled:            false,
			AliasesFile:        "config/field_aliases.yaml",
			VirtualFile:        "config/virtual_fields.yaml",
			ObserveInterval:    Duration{Duration: DefaultFieldResolverObserveInterval},
			SnapshotTTL:        Duration{Duration: DefaultFieldResolverSnapshotTTL},
			MaxSelectorChars:   DefaultFieldResolverMaxSelectorChars,
			MaxFamilySize:      DefaultFieldResolverMaxFamilySize,
			MaxVirtualDepth:    DefaultFieldResolverMaxVirtualDepth,
			PreviewMaxSamples:  DefaultFieldResolverPreviewMaxSamples,
			NeverResolvedHours: DefaultFieldResolverNeverResolvedHours,
		},
		// 遥测写入收窄（L1）2026-11-07 起**无条件生效**，没有开关；
		// 这里只剩心跳参数（默认 60s，方案 §3.2 实测口径）。
		Telemetry: TelemetryConfig{
			HeartbeatSeconds: DefaultTelemetryHeartbeatSeconds,
		},
		DeviceClaimTTLSeconds: DefaultDeviceClaimTTLSeconds,
	}
}

// Load loads configuration with priority: env vars > config.yaml > defaults
func Load() *Config {
	cfg := defaultConfig()

	// Try loading config.yaml
	configPath := getEnv("CONFIG_PATH", "config.yaml")
	if data, err := os.ReadFile(configPath); err == nil {
		if err := yaml.Unmarshal(data, cfg); err != nil {
			fmt.Fprintf(os.Stderr, "Warning: failed to parse %s: %v\n", configPath, err)
		}
	}

	// Override with environment variables (highest priority)
	overrideWithEnv(cfg)

	// 设备监听 = 「有 device 配置且 addr 非空」。没有 enabled 开关，也就没有
	// 「忘了开」：具体材料是否齐全由 Validate/启动加载按 auth_mode 判定并报错，
	// 半配置不会被静默跳过（也不会仅凭证书三件套把 PSK 配置误判成未配置）。
	cfg.Device.Enabled = cfg.Device.IsConfigured() && strings.TrimSpace(cfg.Device.Addr) != ""

	return cfg
}

// overrideWithEnv replaces config values with environment variables if set
func overrideWithEnv(cfg *Config) {
	if v := getEnv("EHOME_SERVER_ADDR", ""); v != "" {
		cfg.Server.Addr = v
	}
	if v := getEnv("EHOME_DB_HOST", ""); v != "" {
		cfg.Database.Host = v
	}
	if v := getEnv("EHOME_DB_PORT", ""); v != "" {
		if n, err := strconv.Atoi(v); err == nil {
			cfg.Database.Port = n
		}
	}
	if v := getEnv("EHOME_DB_USER", ""); v != "" {
		cfg.Database.User = v
	}
	if v := getEnv("EHOME_DB_PASSWORD", ""); v != "" {
		cfg.Database.Password = v
	}
	if v := getEnv("EHOME_DB_NAME", ""); v != "" {
		cfg.Database.DBName = v
	}
	if v := getEnv("LOG_LEVEL", ""); v != "" {
		cfg.Log.Level = v
	}
	// 3.0 设备监听：这里只注入**连接材料**，启不启用由材料是否齐全推导（见 Load 末尾）。
	//
	// 2026-11-14 删除的三个开关：
	//   EHOME_DEVICE_ENABLED           默认 false ⇒ 新部署「节点永远离线且无报错」
	//   EHOME_DEVICE_CONTROL_V2_ENABLED 生产恒 true，从未被切换过
	//   EHOME_RAW_DIAGNOSTICS_ENABLED   生产恒 true，从未被切换过
	if v := getEnv("EHOME_DEVICE_ADDR", ""); v != "" {
		cfg.Device.Addr = v
	}
	if v := getEnv("EHOME_DEVICE_CERT_FILE", ""); v != "" {
		cfg.Device.CertFile = v
	}
	if v := getEnv("EHOME_DEVICE_KEY_FILE", ""); v != "" {
		cfg.Device.KeyFile = v
	}
	if v := getEnv("EHOME_DEVICE_CLIENT_CA_FILE", ""); v != "" {
		cfg.Device.ClientCAFile = v
	}
	if v := getEnv("EHOME_ADMIN_USERNAME", ""); v != "" {
		cfg.AdminBootstrap.Username = v
	}
	if v := getEnv("EHOME_ADMIN_PASSWORD", ""); v != "" {
		cfg.AdminBootstrap.Password = v
	}
	if v := getEnv("EHOME_ADMIN_EMAIL", ""); v != "" {
		cfg.AdminBootstrap.Email = v
	}
	// EHOME_DATA_RETENTION_DAYS: 0 = **永久保留**（不自动删除数据），2026-11-07 用户裁决。
	// 负值仍然拒绝（更可能是写错，而不是「比永久更永久」）。
	if v := getEnv("EHOME_DATA_RETENTION_DAYS", ""); v != "" {
		if n, err := strconv.Atoi(v); err == nil && n >= 0 {
			cfg.DataRetention.Days = n
		}
	}
	// ============ 2026-11-14 收敛：以下行为/调参不再接受环境变量覆盖 ============
	//
	// 一律写死为代码常量或 config.yaml 默认值。它们曾经唯一的实际作用，是让
	// 「生产值」与「代码默认值」悄悄分裂 —— 2026-11-14 的长窗事故就是生产 6h、
	// 代码 1h，重部署丢了变量即全站报错。
	//
	//	EHOME_PARSER_SHARDS                → DefaultParserShards (8)
	//	EHOME_TELEMETRY_HEARTBEAT_SECONDS  → DefaultTelemetryHeartbeatSeconds (60)
	//	EHOME_FIELD_RESOLVER_*（11 个）    → FieldResolverConfig 默认值 / config.yaml
}

func getEnv(key, defaultValue string) string {
	if value := os.Getenv(key); value != "" {
		return value
	}
	return defaultValue
}

// Convenience accessors for backward compatibility
func (c *Config) APIAddr() string { return c.Server.Addr }
func (c *Config) DatabaseURL() string {
	return fmt.Sprintf("postgres://%s:%s@%s:%d/%s?sslmode=%s",
		c.Database.User, c.Database.Password, c.Database.Host,
		c.Database.Port, c.Database.DBName, c.Database.SSLMode)
}
func (c *Config) LogLevel() string         { return c.Log.Level }
func (c *Config) DBConfig() DatabaseConfig { return c.Database }

// DataRetentionDays returns the system-level retention window in days.
//
// **0 = 永久保留**（不自动删除数据），是合法配置值，不是「未配置」。
// 2026-11-07 用户裁决「所有数据要长期保留」（见
// docs/设计/老数据迁移到帧表-分析与契约-2026-11-07.md §5）。
//
// 负值仍然归一成默认 90：零值有明确语义（永久），负值没有 —— 它只可能来自
// 配置写错（shell 变量没展开、减一过头），把它当「永久」会让一个笔误变成
// 「再也不清理」的静默事故，因此 fail-safe 到默认窗口。
//
// ⚠ 调用方必须区分 0 与「小窗口」：0 不能拿去算 cutoff（cutoff 会等于 now，
// 把所有数据判成过期）。用 datalifecycle.IsRetentionPermanent() 判断，
// 或直接依赖 datalifecycle.RunOnce 内部的永久判断。
func (c *Config) DataRetentionDays() int {
	if c.DataRetention.Days >= 0 {
		return c.DataRetention.Days
	}
	return DefaultDataRetentionDays
}

// maxParserShards bounds the shard count from any source (env or YAML):
// each shard is a bus worker with its own mailbox and may hold a DB
// connection, so an absurd YAML value must not create thousands of workers.
const maxParserShards = 64

// ParserShards returns the heavy-consumer shard count, clamped to
// [1, maxParserShards]; 0/negative is normalized to 1 (legacy single
// consumer).
func (c *Config) ParserShards() int {
	if c.Ingest.ParserShards <= 0 {
		return 1
	}
	if c.Ingest.ParserShards > maxParserShards {
		return maxParserShards
	}
	return c.Ingest.ParserShards
}
