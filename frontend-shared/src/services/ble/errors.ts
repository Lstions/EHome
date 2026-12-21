/**
 * BLE 服务层错误类型。
 *
 * 为什么要有自己的错误码：页面必须能区分「浏览器不支持 / 非 HTTPS / 用户取消选择设备 /
 * 握手失败 / 命令超时 / 设备返回错误」——这些的处置完全不同（换浏览器、换地址、
 * 重试、核对节点 ID、看设备日志）。把所有失败都压成一句 `Error.message` 会让
 * 现场用户无法判断下一步，正是本仓反复吃过的“错误不可行动”亏。
 */

export type BleErrorCode =
  /** 浏览器没有 navigator.bluetooth（iOS Safari 等） */
  | 'unsupported'
  /** 非安全上下文：Web Bluetooth / WebCrypto 都不可用，必须 HTTPS */
  | 'insecure-context'
  /** 用户取消了设备选择弹窗 */
  | 'user-cancelled'
  /** 设备未在广播/不可达 */
  | 'device-not-found'
  /** 连接 GATT / 发现服务失败 */
  | 'connect-failed'
  /** 找不到管理服务或 RX/TX 特征 */
  | 'service-not-found'
  /** GATT 写入失败（含 ATT 载荷过长） */
  | 'write-failed'
  /** 连接已断开 */
  | 'disconnected'
  /** 重复连接 */
  | 'already-connected'
  /** 尚未完成握手 */
  | 'unauthorized'
  /** 设备未响应（超时） */
  | 'timeout'
  /** 分片头/序号/偏移非法，或重组超限 */
  | 'fragment-error'
  /** TLV 帧缺失必需字段或字段非法 */
  | 'protocol-error'
  /** 设备返回 status=ERROR（error 字段带原因） */
  | 'device-error'
  /** 响应 proof 与本地计算结果不一致 */
  | 'auth-failed'
  /** 无法确定节点 ID（广播名不含 EHome-<node_id> 且未手填） */
  | 'node-id-required'
  /** 鉴权密钥获取/解析失败 */
  | 'api-error'
  /** 本地参数非法（host/port/ssid 等） */
  | 'invalid-argument'
  /** 用户主动取消（如固件升级取消） */
  | 'cancelled'

export interface BleErrorOptions {
  /** 原始异常（DOMException / APIError 等），仅用于排查，不展示给用户 */
  cause?: unknown
  /** 附加细节（例如设备返回的原始 error 文本） */
  detail?: string
}

export class BleError extends Error {
  readonly code: BleErrorCode
  readonly detail?: string

  constructor(code: BleErrorCode, message: string, options: BleErrorOptions = {}) {
    super(message, options.cause === undefined ? undefined : { cause: options.cause })
    this.name = 'BleError'
    this.code = code
    this.detail = options.detail
  }
}

export function isBleError(value: unknown): value is BleError {
  return value instanceof BleError
}

/**
 * 把任意异常收敛成一句可执行的中文文案。
 * 已是 BleError 时原样返回（构造时已经写好面向用户的文案）。
 */
export function bleErrorMessage(error: unknown, fallback = '蓝牙操作失败'): string {
  if (isBleError(error)) return error.message
  if (error instanceof Error && error.message) return error.message
  if (typeof error === 'string' && error) return error
  return fallback
}
