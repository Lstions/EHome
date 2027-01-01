/**
 * 蓝牙配网逐环节校验的错误映射（§13.2 / §13.3）。
 * PROVISION 失败为 status=ERROR + field3 错误短码（wifi_* / server_* / apply_failed / invalid_param）；
 * 按短码映射失败步骤与中文可执行提示，避免页面只显示泛化的“蓝牙配网失败”。
 *
 * 注意：固件短码表只匹配 BleError code==='device-error' 的 detail/message；
 * 传输层错误（write-failed 的 busy/mtu、device-error 的 operation-busy/ota-busy 等）
 * 按 error.code 单独映射，不能当成固件短码。
 */
import { BleError } from './errors'

/** 配网步骤 key（与页面步骤条一致）。 */
export type ProvisioningStageKey = 'params' | 'connect' | 'wifi' | 'server' | 'apply'

export interface ProvisioningStep {
  key: ProvisioningStageKey
  label: string
}

/** 页面步骤条顺序：参数校验 → 连接设备 → 设备校验 WiFi → 校验服务器 → 写入并生效。 */
export const PROVISIONING_STEPS: readonly ProvisioningStep[] = [
  { key: 'params', label: '参数校验' },
  { key: 'connect', label: '连接设备' },
  { key: 'wifi', label: '设备校验 WiFi' },
  { key: 'server', label: '校验服务器' },
  { key: 'apply', label: '写入并生效' },
] as const

export interface ProvisioningFailure {
  stage: ProvisioningStageKey
  /** 原始错误短码/错误码（排查用；页面用 message 展示） */
  code: string
  /** 面向用户的中文可执行提示 */
  message: string
  /** 是否允许保留表单直接重试 */
  retryable: boolean
}

interface StageMessage {
  stage: ProvisioningStageKey
  message: string
}

/** 固件 PROVISION 逐环节错误短码 → 失败步骤 + 可执行提示（§13.3）。 */
export const PROVISIONING_ERROR_MESSAGES: Readonly<Record<string, StageMessage>> = {
  invalid_param: {
    stage: 'params',
    message: '配网参数校验失败：请检查 WiFi 名称/密码、服务器地址/端口与密钥格式后重试（设备配置未改变）。',
  },
  wifi_auth_failed: {
    stage: 'wifi',
    message: 'WiFi 认证失败：请检查 WiFi 名称与密码后重试（设备配置未改变）。',
  },
  wifi_connect_timeout: {
    stage: 'wifi',
    message: 'WiFi 连接超时（未获取 IP）：请确认设备在 WiFi 覆盖范围内且信号稳定后重试。',
  },
  wifi_no_ip: {
    stage: 'wifi',
    message: 'WiFi 已连接但未获取 IP（DHCP 失败）：请检查路由器 DHCP/地址池后重试。',
  },
  server_unreachable: {
    stage: 'server',
    message: '服务器不可达：请检查服务器地址与端口（网络连通性/防火墙）后重试。',
  },
  server_tls_failed: {
    stage: 'server',
    message: '服务器 TLS-PSK 校验失败：请检查服务器地址/端口，并确认平台下发的 PSK 与服务器一致后重试。',
  },
  apply_failed: {
    stage: 'apply',
    message: '写入并生效失败：设备配置未改变，请稍后重试；若持续失败请重启设备后再试。',
  },
  // 协议/会话类固件短码：给出中文原因，不把英文短码直接抛给用户。
  no_session: { stage: 'connect', message: '配网会话尚未建立：请重新选择设备后重试。' },
  invalid_state: { stage: 'connect', message: '配网会话状态失效：请重新选择设备后重试。' },
  bad_tag: {
    stage: 'connect',
    message: '配网载荷校验失败（bad_tag）：请确认节点与平台下发的密钥/会话一致，或重新获取配网材料后重试。',
  },
  crypto_fail: { stage: 'connect', message: '设备加密处理失败：请重新选择设备后重试。' },
  unauthorized: {
    stage: 'connect',
    message: '设备未授权该操作（unauthorized）：请重新选择设备并在完成鉴权后重试。',
  },
  already_configured: {
    stage: 'apply',
    message: '设备已处于已配置状态或本次配网已成功：请稍等设备上线；如需修改请再次发起配网。',
  },
  unsupported: { stage: 'apply', message: '设备固件不支持该配网操作：请先升级固件后重试。' },
  busy: { stage: 'apply', message: '设备正忙（可能正在执行 OTA 等操作）：请稍后重试。' },
  no_mem: {
    stage: 'apply',
    message: '设备内存不足（no_mem）：设备配置未改变，请重启设备后重试。',
  },
  timeout: {
    stage: 'apply',
    message: '设备处理超时（timeout）：设备配置未改变，请保持设备在附近后重试；必要时重启设备。',
  },
  error: {
    stage: 'apply',
    message: '设备处理失败（error）：设备配置未改变，请稍后重试；若持续失败请重启设备。',
  },
}

/** 仅 BleError code==='device-error' 的 detail 或 message 可能是固件短码。 */
function deviceErrorCodeOf(error: BleError): string {
  const detail = typeof error.detail === 'string' ? error.detail.trim() : ''
  if (detail) return detail
  return typeof error.message === 'string' ? error.message.trim() : ''
}

/** 非固件短码错误（含 BleError 与普通对象）的排查用错误码。 */
function errorCodeOf(error: unknown): string {
  if (error instanceof BleError) {
    const detail = typeof error.detail === 'string' ? error.detail.trim() : ''
    return detail || error.code
  }
  if (error && typeof error === 'object') {
    const candidate = error as {
      detail?: unknown
      errorCode?: unknown
      code?: unknown
      message?: unknown
    }
    if (typeof candidate.detail === 'string' && candidate.detail.trim()) return candidate.detail.trim()
    if (typeof candidate.errorCode === 'string' && candidate.errorCode.trim()) return candidate.errorCode.trim()
    if (
      typeof candidate.code === 'string' &&
      candidate.code.trim() &&
      candidate.code !== 'device-error'
    ) {
      return candidate.code.trim()
    }
    if (typeof candidate.message === 'string') return candidate.message.trim()
  }
  return typeof error === 'string' ? error.trim() : ''
}

/**
 * 把配网异常收敛成「失败步骤 + 中文可执行提示」。
 * 识别顺序：device-error 固件短码 → BleError 按 error.code 映射 → 普通异常。
 */
export function resolveProvisioningFailure(error: unknown): ProvisioningFailure {
  if (error instanceof BleError) {
    const rawCode = errorCodeOf(error)
    switch (error.code) {
      case 'device-error': {
        const code = deviceErrorCodeOf(error)
        // 传输/会话层标记：不是固件短码，按实际阶段与中文原因提示。
        if (code === 'operation-busy') {
          return {
            stage: 'connect',
            code,
            message: '当前有蓝牙操作进行中：请等待完成后再选择设备或重试。',
            retryable: true,
          }
        }
        if (code === 'ota-busy') {
          return {
            stage: 'apply',
            code,
            message: '设备正在执行固件升级（ota-busy）：请等待升级完成或取消后再试。',
            retryable: true,
          }
        }
        const device = PROVISIONING_ERROR_MESSAGES[code]
        if (device) {
          return { stage: device.stage, code, message: device.message, retryable: true }
        }
        // 未登记的新短码也按前缀归类，绝不显示泛化“蓝牙配网失败”。
        if (code.startsWith('wifi_')) {
          return {
            stage: 'wifi',
            code,
            message: `设备 WiFi 校验失败（${code}）：请检查 WiFi 名称/密码与信号后重试。`,
            retryable: true,
          }
        }
        if (code.startsWith('server_')) {
          return {
            stage: 'server',
            code,
            message: `服务器校验失败（${code}）：请检查服务器地址/端口与网络连通性后重试。`,
            retryable: true,
          }
        }
        return {
          stage: 'apply',
          code: code || 'device-error',
          message: `设备校验或应用失败（${code || '未知原因'}）：设备配置未改变，请稍后重试。`,
          retryable: true,
        }
      }
      case 'write-failed': {
        if (error.detail === 'busy') {
          return {
            stage: 'connect',
            code: 'busy',
            message: '蓝牙正在处理上一条 GATT 操作：请稍后重试。',
            retryable: true,
          }
        }
        if (error.detail === 'mtu') {
          return {
            stage: 'connect',
            code: 'mtu',
            message: '蓝牙写入载荷超过协商 MTU：请保持设备在附近后重新连接重试。',
            retryable: true,
          }
        }
        return {
          stage: 'connect',
          code: rawCode,
          message: error.message || '蓝牙写入失败：请保持设备在附近后重试。',
          retryable: true,
        }
      }
      case 'connect-failed':
        return {
          stage: 'connect',
          code: rawCode,
          message: `${error.message}；请确认设备在附近后重新选择设备再重试。`,
          retryable: true,
        }
      case 'disconnected':
        return {
          stage: 'connect',
          code: rawCode,
          message: '蓝牙连接已断开：请确认设备在附近，重新选择设备后再试。',
          retryable: true,
        }
      case 'device-not-found':
        return {
          stage: 'connect',
          code: rawCode,
          message: '未找到设备：请确认设备已上电并在附近，然后重新选择设备重试。',
          retryable: true,
        }
      case 'timeout':
        return {
          stage: 'connect',
          code: rawCode,
          message: '设备响应超时：请保持设备在蓝牙范围内、靠近设备后重试；必要时重新选择设备。',
          retryable: true,
        }
      case 'unsupported':
        return {
          stage: 'connect',
          code: rawCode,
          message: error.message || '设备固件不支持该配网功能：请先升级固件后重试。',
          retryable: false,
        }
      case 'auth-failed':
      case 'unauthorized': {
        const fallbackMessage =
          error.code === 'unauthorized'
            ? '蓝牙尚未完成鉴权：请重新连接设备后重试。'
            : '设备鉴权失败：请确认节点 ID 与平台下发的密钥一致后重试。'
        return {
          stage: 'connect',
          code: rawCode,
          message: error.message || fallbackMessage,
          retryable: true,
        }
      }
      case 'user-cancelled':
        return {
          stage: 'connect',
          code: rawCode,
          message: error.message || '已取消选择蓝牙设备',
          retryable: true,
        }
      default:
        return {
          stage: 'connect',
          code: rawCode,
          message: error.message || '蓝牙配网失败：请检查设备与网络后重试。',
          retryable: true,
        }
    }
  }
  if (error && typeof error === 'object') {
    const message = (error as { message?: unknown }).message
    if (typeof message === 'string' && message.trim()) {
      return { stage: 'connect', code: errorCodeOf(error) || 'unknown', message: message.trim(), retryable: true }
    }
  }
  return {
    stage: 'connect',
    code: errorCodeOf(error) || 'unknown',
    message: '蓝牙配网失败：请检查设备与网络后重试。',
    retryable: true,
  }
}
