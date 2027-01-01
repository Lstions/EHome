import client from './client'

interface ApiResponse<T> {
  code: number
  message: string
  data: T
}

// ============================================================
// v2.2 正式类型
// ============================================================

export interface Node {
  id: number
  node_id: string
  name: string
  model: string
  firmware_version: string
  status: 'online' | 'offline'
  connection_type: string
  connection_quality: number
  latency_ms: number
  ping_latency_ms: number
  last_online_time: string
  online_duration: number
  capabilities: Record<string, any>
  config: Record<string, any>
  created_at: string
  // 与后端 models.Node json tag 对齐的遥测/硬件字段
  uptime_seconds?: number
  wifi_rssi?: number
  wifi_ssid?: string
  free_heap_bytes?: number
  // P4 (2026-10-10): largest free INTERNAL heap block — the unit the firmware's
  // memory gate (main/mem_guard.c) judges on.  Undefined/0 means the device did
  // not send it (firmware older than field 29).
  largest_free_internal_bytes?: number
  platform?: string
  // ── 硬件档位档案（方案 §3.4 / §4.2；新列为唯一真源）────────────────────
  /** 硬件档位（如 `s3p-n16`）；空 = 待识别 */
  hw_profile?: string
  /** 档位来源：reported / manual / backfill / mismatch / unknown */
  hw_source?: string
  /** 最近一次设备上报档位的时间（reported/mismatch 时有值） */
  hw_reported_at?: string | null
  /** 当前运行固件的 ELF SHA-256（64 位小写 hex，来自 Hello 字段 13） */
  fw_elf_sha256?: string
  /** @deprecated 兼容窗口旧投影列；新代码用 `hw_profile`（P3 清理） */
  hw_flash_mb?: number
  /** @deprecated 兼容窗口旧投影列；新代码用 `hw_profile`（P3 清理） */
  hw_psram?: string | boolean
  hardware_info?: Record<string, any>
  dma_channels?: unknown[]
  config_version?: string
  config_status?: string
  last_seen?: string | null
  boot_id?: string
  log_stream_enabled?: boolean
  log_stream_level?: number
  log_persist_enabled?: boolean
  // v2.2 同步机制字段
  protocol_version?: string
  config_sync_state?: 'in_sync' | 'syncing' | 'failed' | 'lag' | 'error' | 'unknown'
  config_epoch?: number
  last_manifest_id?: string
  last_sync_at?: string
  last_sync_id?: string
  /**
   * ⚠ 2026-10-09（用户要求："DMA 分不到降级为提示"）：
   * 最近一次**成功**配置回执里设备上报的降级告警。
   *
   * ⚠ 语义上**不是错误**：配置成功应用了，只是某些通道从 DMA 降级为
   * 中断/轮询（功能正常）。所以它与 config_status 分开显示，
   * 不能让用户以为配置失败了。
   *
   * 后端 nodes.config_warnings（JSONB 数组），空数组 = 无告警。
   */
  config_warnings?: NodeConfigWarning[]
}

/** 删除节点时的可选参数。factoryReset=true 会在设备在线时同步执行恢复出厂。 */
export interface NodeDeleteOptions {
  factoryReset?: boolean
}

/** DELETE /api/v1/nodes/:id?factory_reset=true 的业务结果（旧后端/普通删除可为空对象）。 */
export interface NodeDeleteResult {
  deleted?: boolean
  /** performed=设备在线并已执行恢复出厂；skipped_offline=设备离线，仅删除节点 */
  factory_reset?: 'performed' | 'skipped_offline'
}

/** 带恢复出厂的删除需等待设备 ACK（后端最多等 15s），前端超时需大于该值。 */
export const NODE_DELETE_FACTORY_RESET_TIMEOUT_MS = 20000

/** 配置告警（后端 buildConfigWarnings 产出）。 */
export interface NodeConfigWarning {
  /** 目前只有 'dma_degraded'。 */
  code: string
  /** 相关通道 id（可能缺省）。 */
  channel_id?: number
  /** 面向用户的中文说明（后端已写好，前端原样显示）。 */
  message: string
}

export interface NodeListResponse {
  total: number
  page: number
  page_size: number
  items: Node[]
}

export interface NodeListParams {
  /** 状态筛选, 服务端生效 (Count 与 Find 两侧同时应用) */
  status?: string
  /** 硬件档位筛选（目录 id；`unknown` 匹配 hw_profile 为空或不在目录的节点） */
  profile?: string
  /** @deprecated 兼容窗口旧参数；新代码用 `profile` */
  model?: string
  /** 服务端全库检索 (name / node_id / hw_profile / 原始 model，大小写不敏感) */
  search?: string
  page?: number
  page_size?: number
}

export interface OTARecord {
  id: number
  /** 后端 models.OTATask.NodeID（DB 列 collector_id，json 名 node_id） */
  node_id: string
  ota_id?: string
  firmware_id: number
  /** 后端字段名是 to_version（非 to_version 别名 from_version 不存在于 OTATask） */
  to_version?: string
  from_version?: string
  status: string
  progress: number
  /** 后端 models.OTATask.ErrorMsg json:"error_msg" */
  error_msg?: string
  error_message?: string
  started_at?: string
  created_at: string
  completed_at?: string
  /** 是否绕过闸门（契约 §5.4）；历史记录里展示「强制」标记 */
  forced?: boolean
  /** 强制原因（写入安全审计） */
  force_reason?: string
  /** `user`（人工）/ `system`（系统回滚） */
  source?: string
}

/** Persisted ESP32 log record returned by the node history API. */
export interface NodeLogEntry {
  id: number
  node_id: string
  level: number
  /** ESP uptime in microseconds; not a wall-clock timestamp. */
  ts: number
  tag: string
  message: string
  /** Server receipt time in RFC3339 format. */
  created_at: string
}

/**
 * Node log API query. The current backend accepts one numeric level only.
 * Wall-clock values may be Unix milliseconds or RFC3339 strings.
 */
export interface NodeLogQuery {
  from?: number | string
  to?: number | string
  level?: number
  tag?: string
  q?: string
  page?: number
  size?: number
}

export interface NodeLogPage {
  total: number
  page: number
  size: number
  logs: NodeLogEntry[]
}

// ============================================================
// 外设相关类型定义
// ============================================================

export interface PeripheralInfo {
  id: string
  status: 'available' | 'configured' | 'error'
  mode?: string
  baudrate?: number
  assigned_device_id?: string
  assigned_device_type?: string
  assigned_device_name?: string
  config?: Record<string, any>
  unassigning?: boolean // 前端状态
}

export interface HardwareConfig {
  uart?: PeripheralInfo[]
  i2c?: PeripheralInfo[]
  spi?: PeripheralInfo[]
}

// 总线资源配置
export interface GPIOBusResource {
  id: string
  enabled: boolean
  direction?: 'input' | 'output'
  pull?: 'none' | 'pullup' | 'pulldown'
  config_id?: number | null
  pin?: number
  features?: number
}

export interface PWMBusResource {
  id: string
  channel: number
  timer_count: number
  max_resolution_bits: number
}

export interface ADCBusResource {
  id: string
  enabled: boolean
  attenuation?: '0db' | '2.5db' | '6db' | '11db'
  vref_mv?: number
  config_id?: number | null
  unit?: number
  channel?: number
  bits?: number
}

export interface I2CBusResource {
  id: string
  enabled: boolean
  mode?: 'master' | 'slave'
  freq_hz?: number
  config_id?: number | null
  port?: number
  features?: number
}

export interface SPIBusResource {
  id: string
  enabled: boolean
  mode?: 'master' | 'slave'
  clock_hz?: number
  config_id?: number | null
  port?: number
  features?: number
}

export interface UARTBusResource {
  id: string
  enabled: boolean
  baud_rate?: number
  data_bits?: number
  parity?: 'none' | 'even' | 'odd'
  stop_bits?: number
  config_id?: number | null
  port?: number
  default_tx?: number
  default_rx?: number
}

export interface Capabilities {
  model?: string
  buses?: {
    gpio?: GPIOBusResource[]
    pwm?: PWMBusResource[]
    adc?: ADCBusResource[]
    i2c?: I2CBusResource[]
    spi?: SPIBusResource[]
    uart?: UARTBusResource[]
  }
}

// ============================================================
// DMA 相关类型定义
// ============================================================

export interface DmaChannelInfo {
  dma_id: number
  name: string
  dma_type: number
  capabilities: number
  max_burst: number
  state: number       // 0=free, 1=allocated, 2=disabled
  bound_to: string
  compatible_bus: number
  /** True only when the device's channel report confirms a DMA lease. */
  device_allocated?: boolean
}

export interface DmaChannelConfig {
  dma_id: number
  enabled: boolean
  bind_to: string
}

export interface PeripheralAssignment {
  peripheral_type: 'uart' | 'i2c' | 'spi'
  peripheral_id: string
  device_type: string
  device_name: string
  protocol: 'modbus' | 'stream'
  template_id?: number // 配置模板ID（可选）
  config?: Record<string, any>
}

// ============================================================
// API (nodeApi)
// ============================================================

export const nodeApi = {
  /**
   * GET /api/v1/nodes — 真分页列表 (负债 I-11)。
   *
   * 契约 (架构评估 P1.2 裁决, 与 /automation-events 等分页端点一致):
   * `data = { items, total, page, page_size }`; total 是**过滤后全量**条数
   * (不是当前页条数), page/page_size 是后端 clamp 后的回显。
   *
   * 历史 (为什么必须改): 本方法原先兼容"后端返回裸数组"这一旧形状, 并对裸数组
   * 回填 `page_size: inner.length` —— 那正是"假分页"的最后一块遮羞布: 后端忽略
   * page 参数时, 前端照样能拼出一个看起来自洽的分页信封, 掩盖了"翻页其实没生效"。
   * 后端补分页后该兼容分支失去意义, 且**有害**: 它会让契约回退到裸数组时静默通过。
   * 因此这里只认新契约, 形状不符即返回空页 (调用方展示空态, 而不是假装成功)。
   */
  async getList(params?: NodeListParams): Promise<NodeListResponse> {
    // 拦截器返回后端统一 envelope; data 为 {items,total,page,page_size}。
    const response = await client.get<unknown, ApiResponse<NodeListResponse>>('/api/v1/nodes', { params })
    const inner = response.data
    if (inner && Array.isArray(inner.items)) {
      return {
        // 后端自本任务起回显 page/page_size; 旧后端缺省时以请求值兜底,
        // 保证分页器受控值不跳变。total 缺失时退化为当前页条数 (不假装有更多页)。
        total: inner.total ?? inner.items.length,
        page: inner.page ?? params?.page ?? 1,
        page_size: inner.page_size ?? params?.page_size ?? 20,
        items: inner.items,
      }
    }
    return { total: 0, page: params?.page ?? 1, page_size: params?.page_size ?? 20, items: [] }
  },


  async getDetail(id: number | string): Promise<Node> {
    // 拦截器返回后端统一 envelope；data 为节点对象。
    const response = await client.get<unknown, ApiResponse<Node>>(`/api/v1/nodes/${id}`)
    return response.data
  },

  async update(id: number | string, data: { name?: string }): Promise<void> {
    await client.put(`/api/v1/nodes/${id}`, data)
  },

  async delete(id: number | string, options?: NodeDeleteOptions): Promise<NodeDeleteResult> {
    // 旧调用（无参数）保持原行为：普通删除，不触发设备恢复出厂。
    if (options?.factoryReset === true) {
      const response = await client.delete<unknown, ApiResponse<NodeDeleteResult>>(
        `/api/v1/nodes/${id}`,
        {
          params: { factory_reset: true },
          timeout: NODE_DELETE_FACTORY_RESET_TIMEOUT_MS,
        },
      )
      return response?.data ?? {}
    }
    await client.delete(`/api/v1/nodes/${id}`)
    return {}
  },

  async getConfig(id: number | string): Promise<Record<string, any>> {
    const response = await client.get<unknown, ApiResponse<Record<string, any>>>(`/api/v1/nodes/${id}/config`)
    return response.data
  },

  async updateConfig(id: number | string, config: Record<string, any>): Promise<void> {
    await client.put(`/api/v1/nodes/${id}/config`, config)
  },

  async syncConfig(id: number | string): Promise<void> {
    await client.post(`/api/v1/nodes/${id}/config/sync`)
  },

  /**
   * 建 OTA 任务（契约 §4.3：新增 `force` / `force_reason`；闸门不通过 → 409 + data.reasons）。
   *
   * 第三参兼容两种写法：
   * · `startOTA(id, fwId, true)` —— 既有调用方/用例沿用的布尔形态；
   * · `startOTA(id, fwId, { force: true, force_reason: '...' })` —— M1b 的强制入口，
   *   `force_reason` 会被后端写入安全审计（AC-8），因此**只在非空时发送**。
   */
  async startOTA(
    id: number | string,
    firmwareId: number,
    forceOrOptions: boolean | { force?: boolean; force_reason?: string } = false,
  ): Promise<{ ota_record_id?: number, id?: number, status: string }> {
    const options = typeof forceOrOptions === 'boolean'
      ? { force: forceOrOptions, force_reason: '' }
      : { force: forceOrOptions.force === true, force_reason: (forceOrOptions.force_reason || '').trim() }
    const payload: Record<string, unknown> = {
      node_id: id,
      firmware_id: firmwareId,
      force: options.force,
    }
    if (options.force && options.force_reason) {
      payload.force_reason = options.force_reason
    }
    const response = await client.post<unknown, ApiResponse<{ ota_record_id?: number, id?: number, status: string }>>(
      `/api/v1/ota/tasks`,
      payload
    )
    return response.data
  },

  async getOTAProgress(_id: number | string, recordId: number): Promise<OTARecord> {
    const response = await client.get<unknown, ApiResponse<OTARecord>>(
      `/api/v1/ota/tasks/${recordId}`
    )
    return response.data
  },

  async getOTAHistory(id: number | string): Promise<OTARecord[]> {
    // 后端 getNodeOTAHistory 返回的是 Success(gin.H{"data": tasks})，
    // 即被信封包成 { code, data: { data: [...] }, message } —— 真正的数组在
    // response.data.data。过去这里直接 return response.data，拿到的是对象而非数组，
    // el-table 把该对象当成"一行"渲染，于是出现一行 '— / 空状态徽标 / 0%' 的脏行，
    // 真实记录全部不可见（2026-09-17 生产实测）。
    // 这里同时兼容"直接返回数组"的形态，避免后端扁平化后再次回归。
    const response = await client.get<unknown, ApiResponse<unknown>>(`/api/v1/nodes/${id}/ota/history`)
    const payload = response?.data
    if (Array.isArray(payload)) return payload as OTARecord[]
    const nested = (payload as { data?: unknown } | undefined)?.data
    return Array.isArray(nested) ? (nested as OTARecord[]) : []
  },

  async cancelOTA(_id: number | string, recordId: number): Promise<void> {
    await client.post(`/api/v1/ota/tasks/${recordId}/cancel`)
  },

  // 硬件配置管理
  //
  // ⚠️ **`updateHardwareConfig` 是无操作（no-op），不要用它"保存"任何东西。**
  // 后端 `PUT /api/v1/nodes/:id/hardware/config`（handler_node.go:427-449）内
  // **0 处 db 写**，只回 `{"status":"updated"}`；且主动拒绝写 `buses`
  // （400 "hardware.buses is read-only reported state"）。
  //
  // 它的唯一前端调用方曾是死文件 `ChannelPanel.vue`（C5 已删除）。那个页面有个
  // 「保存配置」按钮调它，然后弹「总线配置已保存」—— 即**假成功**：
  // 用户以为配置已持久化，实际什么都没存。删除死文件时**刻意未迁移**该能力。
  //
  // 保留导出而非删除的理由：后端端点仍在（`handler_test.go:723` 有契约测试），
  // 删前端导出会让"端点存在但无客户端"更难发现；留此注释比留一个会用错的函数安全。
  // 若确认后端端点也要退役，应连同 `handler_node.go` 的 PUT 分支一并删除。
  async getHardwareConfig(id: number | string): Promise<Record<string, any>> {
    const response = await client.get<unknown, ApiResponse<Record<string, any>>>(`/api/v1/nodes/${id}/hardware/config`)
    return response.data
  },

  /** @deprecated 后端不持久化任何内容，见上方说明。零消费者（仅契约测试引用）。 */
  async updateHardwareConfig(id: number | string, hardware: Record<string, any>): Promise<void> {
    await client.put(`/api/v1/nodes/${id}/hardware/config`, { hardware })
  },

  // 硬件资源能力（新架构）
  async getCapabilities(id: number | string): Promise<Capabilities> {
    const response = await client.get<unknown, ApiResponse<Capabilities>>(
      `/api/v1/nodes/${id}/capabilities`
    )
    return response.data
  },

  // 向节点下发 QueryResources，触发 ReportResources 上报并更新 DB
  async queryResources(id: number | string): Promise<{ request_id: string }> {
    const response = await client.post<unknown, ApiResponse<{ request_id: string }>>(
      `/api/v1/nodes/${id}/query-resources`
    )
    return response.data
  },

  // 扫描 I2C 总线设备
  async scanI2C(id: number | string, hardwareId: string): Promise<{ devices: string[] }> {
    const response = await client.post<unknown, ApiResponse<{ devices: string[] }>>(
      `/api/v1/nodes/${id}/bus/i2c/scan`,
      { hardware_id: hardwareId }
    )
    return response.data
  },

  async ping(id: number | string): Promise<{ timestamp_us: string }> {
    const response = await client.post<unknown, ApiResponse<{ timestamp_us: string }>>(
      `/api/v1/nodes/${id}/ping`
    )
    return response.data
  },

  // DMA 通道管理
  async getDmaChannels(id: number | string): Promise<DmaChannelInfo[]> {
    const response = await client.get<unknown, ApiResponse<{ dma_channels: DmaChannelInfo[] }>>(
      `/api/v1/nodes/${id}/dma-channels`
    )
    return response.data?.dma_channels || []
  },

  async updateDmaConfig(id: number | string, configs: DmaChannelConfig[]): Promise<void> {
    await client.put(`/api/v1/nodes/${id}/dma-config`, configs)
  },

  /** Real AHB-GDMA memory copy self-test (2KB, checksum verified). */
  async dmaSelftest(id: number | string): Promise<{ passed: boolean; bytes: number; checksum: number; request_id: number }> {
    const response = await client.post<unknown, ApiResponse<{ passed: boolean; bytes: number; checksum: number; request_id: number }>>(
      `/api/v1/nodes/${id}/dma/selftest`
    )
    return response.data
  },

  // v2.5: Log stream API
  async getLogConfig(id: number | string): Promise<{ stream_enabled: boolean; level: number; persist_enabled: boolean }> {
    return client.get<unknown, { stream_enabled: boolean; level: number; persist_enabled: boolean }>(`/api/v1/nodes/${id}/log-config`)
  },

  async updateLogConfig(id: number | string, data: { stream_enabled?: boolean; level?: number }): Promise<void> {
    await client.put(`/api/v1/nodes/${id}/log-config`, data)
  },

  async updateLogPersist(id: number | string, enabled: boolean): Promise<void> {
    await client.put(`/api/v1/nodes/${id}/log-persist`, { enabled })
  },

  async getNodeLogs(id: number | string, params: NodeLogQuery = {}): Promise<NodeLogPage> {
    return client.get<unknown, NodeLogPage>(`/api/v1/nodes/${id}/logs`, { params })
  },

  async deleteNodeLogs(id: number | string, before?: number | string): Promise<{ deleted: number }> {
    const params = before !== undefined ? { before } : {}
    return client.delete<unknown, { deleted: number }>(`/api/v1/nodes/${id}/logs`, { params })
  },
}
