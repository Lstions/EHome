import client from './client'
import { validateLinkHost, validateLinkPort } from '@/services/ble/commands'

/** 后端 envelope 经 axios 拦截器解包后，`response.data` 即业务 data。 */
interface ApiResponse<T> {
  data: T
}

/** 配网默认服务器配置（后端 device.public_host / public_port）。 */
export interface ProvisioningDefaults {
  link_host: string
  link_port: number
}

/** lookup 返回的已有节点摘要。 */
export interface ProvisioningNodeSummary {
  id: number
  node_id: string
  name: string
  status: string
}

/** GET /device-provisioning/lookup：只区分新设备（new）与已有节点（node）。 */
export interface ProvisioningLookup {
  state: 'new' | 'node'
  node?: ProvisioningNodeSummary
}

/** 配网材料（含密钥）：只在内存中传递，不缓存、不写 localStorage、不打印。 */
export interface ProvisioningBundle {
  /** 新会话材料带 session_id；已有节点重配网（nodeBundle）无该字段 */
  session_id?: number
  node_id: string
  /** 32 位十六进制（16 字节 BLE 鉴权密钥） */
  ble_auth_key: string
  link_host: string
  link_port: number
  /** 64 位十六进制（32 字节链路 PSK） */
  link_psk: string
}

/** 后端 device-provisioning 契约错误码（显式保留，不吞掉）。 */
export const NODE_ALREADY_EXISTS = 'NODE_ALREADY_EXISTS'
export const NODE_NOT_FOUND = 'NODE_NOT_FOUND'
export const PROVISIONING_UNAVAILABLE = 'PROVISIONING_UNAVAILABLE'
export const INVALID_NODE_ID = 'INVALID_NODE_ID'
export const INVALID_NAME = 'INVALID_NAME'
export const DEVICE_PROVISIONING_ERROR_CODES = {
  NODE_ALREADY_EXISTS,
  NODE_NOT_FOUND,
  PROVISIONING_UNAVAILABLE,
  INVALID_NODE_ID,
  INVALID_NAME,
} as const

/** 本地校验失败（后端响应/入参不合法时明确拒绝，失败从接口边界暴露）。 */
export class DeviceProvisioningValidationError extends Error {
  readonly code: string
  constructor(code: string, message: string) {
    super(message)
    this.name = 'DeviceProvisioningValidationError'
    this.code = code
  }
}

const NODE_ID_MAX_LEN = 32
const BLE_AUTH_KEY_RE = /^[0-9a-fA-F]{32}$/
const LINK_PSK_RE = /^[0-9a-fA-F]{64}$/

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value)
}

/** 与后端 ValidateKeyIdentity 一致：1..32 个可打印 ASCII（0x21..0x7e），排除 `=` 与 `#`。 */
function isValidNodeId(value: string): boolean {
  if (value.length === 0 || value.length > NODE_ID_MAX_LEN) return false
  for (let i = 0; i < value.length; i += 1) {
    const code = value.charCodeAt(i)
    if (code < 0x21 || code > 0x7e) return false
    if (code === 0x3d || code === 0x23) return false
  }
  return true
}

function readNodeId(value: unknown, label: string): string {
  if (typeof value !== 'string') {
    throw new DeviceProvisioningValidationError('invalid-node-id', `${label} 必须为字符串`)
  }
  const trimmed = value.trim()
  if (!trimmed) {
    throw new DeviceProvisioningValidationError('invalid-node-id', `${label} 不能为空`)
  }
  if (!isValidNodeId(trimmed)) {
    throw new DeviceProvisioningValidationError(
      'invalid-node-id',
      `${label} 格式非法：只允许 1~32 位可打印 ASCII 字符（不含空格、# 与 =）`,
    )
  }
  return trimmed
}

function requirePositiveInt(value: unknown, label: string): number {
  if (typeof value !== 'number' || !Number.isInteger(value) || value <= 0) {
    throw new DeviceProvisioningValidationError('invalid-session-id', `${label} 必须为正整数`)
  }
  return value
}

function parseNodeSummary(raw: unknown): ProvisioningNodeSummary {
  if (!isRecord(raw)) {
    throw new DeviceProvisioningValidationError('invalid-node', 'lookup 返回的节点摘要格式非法')
  }
  return {
    id: typeof raw.id === 'number' ? raw.id : 0,
    node_id: readNodeId(raw.node_id, '节点 node_id'),
    name: typeof raw.name === 'string' ? raw.name : '',
    status: typeof raw.status === 'string' ? raw.status : '',
  }
}

/** 校验默认服务器配置：host/port 必须合法（默认来自后端 device.public_host/public_port）。 */
export function parseProvisioningDefaults(raw: unknown): ProvisioningDefaults {
  if (!isRecord(raw)) {
    throw new DeviceProvisioningValidationError('invalid-defaults', '后端返回的默认服务器配置格式非法')
  }
  if (typeof raw.link_host !== 'string') {
    throw new DeviceProvisioningValidationError('invalid-defaults', '默认服务器配置缺少服务器地址（link_host）')
  }
  const linkHost = raw.link_host.trim()
  const hostError = validateLinkHost(linkHost)
  if (hostError) {
    throw new DeviceProvisioningValidationError('invalid-defaults', `默认服务器地址非法：${hostError}`)
  }
  if (typeof raw.link_port !== 'number' || !Number.isInteger(raw.link_port)) {
    throw new DeviceProvisioningValidationError('invalid-defaults', '默认服务器端口（link_port）必须为整数')
  }
  const portError = validateLinkPort(raw.link_port)
  if (portError) {
    throw new DeviceProvisioningValidationError('invalid-defaults', `默认服务器端口非法：${portError}`)
  }
  return { link_host: linkHost, link_port: raw.link_port }
}

/**
 * 严格校验配网材料：hex 长度（ble_auth_key 32 / link_psk 64）、host、port 与 session_id。
 * 不合格就抛错，绝不把坏材料送去 BLE（否则设备才报错，现场看不出是哪一步）。
 */
export function parseProvisioningBundle(
  raw: unknown,
  options: { requireSessionId?: boolean } = {},
): ProvisioningBundle {
  if (!isRecord(raw)) {
    throw new DeviceProvisioningValidationError('invalid-bundle', '后端返回的配网材料格式非法')
  }
  const nodeId = readNodeId(raw.node_id, '配网材料 node_id')
  if (typeof raw.ble_auth_key !== 'string' || !BLE_AUTH_KEY_RE.test(raw.ble_auth_key)) {
    throw new DeviceProvisioningValidationError(
      'invalid-bundle',
      '后端返回的 BLE 鉴权密钥格式非法（应为 32 位十六进制）',
    )
  }
  if (typeof raw.link_psk !== 'string' || !LINK_PSK_RE.test(raw.link_psk)) {
    throw new DeviceProvisioningValidationError(
      'invalid-bundle',
      '后端返回的链路 PSK 格式非法（应为 64 位十六进制）',
    )
  }
  if (typeof raw.link_host !== 'string') {
    throw new DeviceProvisioningValidationError('invalid-bundle', '配网材料缺少服务器地址（link_host）')
  }
  const linkHost = raw.link_host.trim()
  const hostError = validateLinkHost(linkHost)
  if (hostError) {
    throw new DeviceProvisioningValidationError('invalid-bundle', `配网材料中的服务器地址非法：${hostError}`)
  }
  if (typeof raw.link_port !== 'number' || !Number.isInteger(raw.link_port)) {
    throw new DeviceProvisioningValidationError('invalid-bundle', '配网材料中的端口（link_port）必须为整数')
  }
  const portError = validateLinkPort(raw.link_port)
  if (portError) {
    throw new DeviceProvisioningValidationError('invalid-bundle', `配网材料中的端口非法：${portError}`)
  }
  const requireSessionId = options.requireSessionId === true
  let sessionId: number | undefined
  if (raw.session_id !== undefined && raw.session_id !== null) {
    sessionId = requirePositiveInt(raw.session_id, '配网材料 session_id')
  } else if (requireSessionId) {
    throw new DeviceProvisioningValidationError('invalid-bundle', '配网会话材料缺少 session_id')
  }
  return {
    ...(sessionId !== undefined ? { session_id: sessionId } : {}),
    node_id: nodeId,
    ble_auth_key: raw.ble_auth_key,
    link_host: linkHost,
    link_port: raw.link_port,
    link_psk: raw.link_psk,
  }
}

interface ApiErrorLike {
  status?: number
  errorCode?: string
  /** 传输层错误码（ApiError.code：ECONNABORTED/ETIMEDOUT/ERR_NETWORK 等） */
  code?: string
  message?: string
  response?: { data?: unknown }
}

function readApiError(error: unknown): ApiErrorLike {
  if (typeof error === 'object' && error !== null) {
    const candidate = error as Record<string, unknown>
    return {
      status: typeof candidate.status === 'number' ? candidate.status : undefined,
      errorCode: typeof candidate.errorCode === 'string' ? candidate.errorCode : undefined,
      code: typeof candidate.code === 'string' ? candidate.code : undefined,
      message: typeof candidate.message === 'string' ? candidate.message : undefined,
      response: candidate.response as { data?: unknown } | undefined,
    }
  }
  return { message: typeof error === 'string' ? error : undefined }
}

/** 409 是否表示节点已存在（NODE_ALREADY_EXISTS 或 HTTP 409）。 */
export function isNodeAlreadyExistsError(error: unknown): boolean {
  const { status, errorCode } = readApiError(error)
  return errorCode === NODE_ALREADY_EXISTS || status === 409
}

export function isNodeNotFoundError(error: unknown): boolean {
  const { status, errorCode } = readApiError(error)
  return errorCode === NODE_NOT_FOUND || status === 404
}

export function isProvisioningUnavailableError(error: unknown): boolean {
  const { status, errorCode } = readApiError(error)
  return errorCode === PROVISIONING_UNAVAILABLE || status === 503
}

/** 从 409 NODE_ALREADY_EXISTS 的错误响应里尽量提取节点摘要（data.node）。 */
export function extractAlreadyExistsNode(error: unknown): ProvisioningNodeSummary | null {
  const envelope = readApiError(error).response?.data
  if (!isRecord(envelope)) return null
  const businessData = isRecord(envelope.data) ? envelope.data : envelope
  if (!isRecord(businessData.node)) return null
  try {
    return parseNodeSummary(businessData.node)
  } catch {
    return null
  }
}

/** 把接口错误收敛成可执行中文文案（保留后端原因；409/404/503 给出下一步）。 */
export function describeDeviceProvisioningError(error: unknown, fallback = '操作失败'): string {
  const { status, errorCode, code, message } = readApiError(error)
  const byCode: Record<string, string> = {
    [NODE_ALREADY_EXISTS]: '该设备已是节点：可直接查看节点或重新配网。',
    [NODE_NOT_FOUND]: '节点不存在（可能已被删除）：请刷新节点列表后重试。',
    [PROVISIONING_UNAVAILABLE]: '配网服务暂不可用（服务器地址/端口未配置或后端密钥未就绪）：请联系管理员确认设备服务器配置后重试。',
    [INVALID_NODE_ID]: 'node_id 非法：请确认设备广播名 EHome-<node_id> 与节点 ID 格式。',
    [INVALID_NAME]: '设备名称非法：请修改设备名称后重试。',
  }
  if (errorCode && byCode[errorCode]) return byCode[errorCode]
  if (status === 409) return '该设备已是节点：可直接查看节点或重新配网。'
  if (status === 404) return '节点不存在或配网会话已失效：请刷新节点列表后重试。'
  if (status === 503) {
    return '配网服务暂不可用（服务器地址/端口未配置或后端密钥未就绪）：请联系管理员确认设备服务器配置后重试。'
  }
  // 无服务端响应：把 axios 英文原文收敛为中文可执行提示（不依赖 UI 层 feedback）。
  if (status === undefined) {
    const isTimeout =
      code === 'ECONNABORTED' ||
      code === 'ETIMEDOUT' ||
      (typeof message === 'string' && /timeout of \d+ms exceeded/i.test(message))
    if (isTimeout) return '请求超时：请检查网络或稍后重试。'
    const isNetworkError =
      code === 'ERR_NETWORK' || (typeof message === 'string' && /^network error$/i.test(message.trim()))
    if (isNetworkError) return '网络连接失败：请检查网络连接后重试。'
  }
  if (message) return message
  return fallback
}

/**
 * 设备配网 API 客户端（节点页「添加节点」弹窗与重新配网使用）。
 *
 * 安全纪律：本模块**不缓存密钥、不写 localStorage/sessionStorage、不打印任何密钥**；
 * 配网材料只作为返回值交给调用方在内存中使用，调用方用完即弃。
 */
export const deviceProvisioningApi = {
  /** GET /api/v1/device-provisioning/defaults：默认当前服务器配置（未配置 503）。 */
  async getDefaults(): Promise<ProvisioningDefaults> {
    const response = await client.get<unknown, ApiResponse<ProvisioningDefaults>>(
      '/api/v1/device-provisioning/defaults',
    )
    return parseProvisioningDefaults(response?.data)
  },

  /** GET /api/v1/device-provisioning/lookup?node_id=：new / node 两态。 */
  async lookup(nodeId: string): Promise<ProvisioningLookup> {
    const id = readNodeId(nodeId, 'node_id')
    const response = await client.get<unknown, ApiResponse<ProvisioningLookup>>(
      '/api/v1/device-provisioning/lookup',
      { params: { node_id: id } },
    )
    const data = response?.data
    if (!isRecord(data)) {
      throw new DeviceProvisioningValidationError('invalid-lookup', '后端返回的设备状态格式非法')
    }
    const state = data.state
    if (state !== 'new' && state !== 'node') {
      throw new DeviceProvisioningValidationError('invalid-lookup', `设备状态非法：${String(state)}`)
    }
    if (state === 'node') {
      if (data.node === undefined) {
        throw new DeviceProvisioningValidationError('invalid-lookup', '设备已是节点但缺少节点摘要')
      }
      return { state, node: parseNodeSummary(data.node) }
    }
    return { state }
  },

  /** POST /api/v1/device-provisioning/sessions {node_id,name?} → 配网会话材料。 */
  async createSession(nodeId: string, name?: string): Promise<ProvisioningBundle> {
    const id = readNodeId(nodeId, 'node_id')
    const trimmedName = typeof name === 'string' ? name.trim() : ''
    if (Array.from(trimmedName).length > 64) {
      throw new DeviceProvisioningValidationError('invalid-name', '设备名称过长（最多 64 个字符）')
    }
    const body: { node_id: string; name?: string } = { node_id: id }
    if (trimmedName) body.name = trimmedName
    const response = await client.post<unknown, ApiResponse<ProvisioningBundle>>(
      '/api/v1/device-provisioning/sessions',
      body,
    )
    return parseProvisioningBundle(response?.data, { requireSessionId: true })
  },

  /** DELETE /api/v1/device-provisioning/sessions/:id → {released:true}（仅失败自动释放）。 */
  async releaseSession(sessionId: number): Promise<void> {
    const id = requirePositiveInt(sessionId, '会话语义 ID')
    const response = await client.delete<unknown, ApiResponse<{ released: boolean }>>(
      `/api/v1/device-provisioning/sessions/${id}`,
    )
    const data = response?.data
    if (!isRecord(data) || data.released !== true) {
      throw new DeviceProvisioningValidationError('invalid-session', '后端未确认释放配网会话（released 非 true）')
    }
  },

  /** POST /api/v1/nodes/:id/provisioning-bundle → 仅已有节点的重配网材料。 */
  async nodeBundle(nodeId: string): Promise<ProvisioningBundle> {
    const id = readNodeId(nodeId, 'node_id')
    const response = await client.post<unknown, ApiResponse<ProvisioningBundle>>(
      `/api/v1/nodes/${encodeURIComponent(id)}/provisioning-bundle`,
    )
    return parseProvisioningBundle(response?.data, { requireSessionId: false })
  },
}

