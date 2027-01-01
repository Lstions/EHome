/**
 * BLE 本地管理服务入口（Web Bluetooth）。
 *
 * 用法（页面）：
 * ```ts
 * const client = createBleClient({
 *   nodeId: route.params.id as string, // 只用于请求 API，可为数字 DB id
 *   authKeyProvider: async (nodeId) => {
 *     const res = await nodeBleAuthKeyApi.get(nodeId)
 *     // 握手 HMAC 的 node_id 用后端返回的 data.node_id（设备真实 node_id）
 *     return { key: fromHex(res.ble_auth_key), nodeId: res.node_id }
 *   },
 * })
 * await client.connect()          // 必须在按钮点击（用户手势）中调用
 * const info = await client.getInfo()
 * ```
 *
 * 浏览器要求（方案 §6.4）：
 *   · 页面必须运行在 HTTPS 安全上下文（Web Bluetooth 与 WebCrypto 的共同限制）；
 *   · Chrome / Edge（Android、Windows、macOS、Linux、ChromeOS）支持；iOS 不支持，需用 App；
 *   · requestDevice() 必须由用户手势触发。
 */
export * from './types'
export * from './errors'
export * from './tlv'
export * from './fragment'
export * from './hmac'
export * from './session'
export * from './commands'
export * from './webBluetooth'
export * from './bleClient'
export * from './provisioning'
export * from './provisioningErrors'
export * from './ota'
export * from './fwIdentity'

import { BleClient, type BleClientOptions } from './bleClient'

/** 创建 BLE 管理客户端（未注入 transport 时使用 Web Bluetooth 生产实现）。 */
export function createBleClient(options: BleClientOptions): BleClient {
  return new BleClient(options)
}
