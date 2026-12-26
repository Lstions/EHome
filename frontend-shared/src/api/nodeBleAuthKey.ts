import client from './client'

// ApiResponse mirrors the shape the response interceptor leaves on `response.data`
// (the interceptor unwraps the transport envelope, see api/client.ts).
interface ApiResponse<T> {
  data: T
}

// nodeBleAuthKey.ts -- BLE 本地管理的鉴权密钥获取。
//
// 为什么单独一个文件而不是塞进 api/node.ts：node.ts 是节点 CRUD/遥测的大杂烩，
// 而 BLE 鉴权密钥归 certmgr 管理（`device_ble_auth_keys`；旧证书方案存放在证书清单域），
// 供已登录且有权访问该设备的 App/网页获取。它的权限语义、缓存策略与脱敏要求都与
// 节点列表不同 —— 合并会让 `nodeApi` 的每个使用者都多一份密钥风险。

/** GET /api/v1/nodes/:nodeId/ble-auth-key 的响应 data。 */
export interface NodeBleAuthKey {
  node_id: string
  /** 32 位十六进制（16 字节）BLE 握手密钥；现由固件构建期注入（与后端该值一致），不再随证书包下发。 */
  ble_auth_key: string
}

/** BLE 鉴权密钥的 hex 长度（16 字节）。 */
export const BLE_AUTH_KEY_HEX_LENGTH = 32

const BLE_AUTH_KEY_HEX_RE = /^[0-9a-f]+$/i

/** 校验平台下发的密钥形态（不合法时页面必须明确拒绝，而不是拿错误密钥去握手）。 */
export function isBleAuthKeyHex(value: unknown): value is string {
  return (
    typeof value === 'string' &&
    value.length === BLE_AUTH_KEY_HEX_LENGTH &&
    BLE_AUTH_KEY_HEX_RE.test(value)
  )
}

export const nodeBleAuthKeyApi = {
  /**
   * 取指定节点（node_id 或数字 id）的 BLE 握手密钥。
   *
   * 权限：需要登录（JWT），后端按“可访问该设备”的规则校验；未授权返回 403。
   * 后端接口若尚未就绪，前端按本契约封装即可（调用处会以“获取 BLE 鉴权密钥失败”提示）。
   */
  async get(nodeId: number | string): Promise<NodeBleAuthKey> {
    const id = String(nodeId).trim()
    if (!id) {
      throw new Error('节点 ID 不能为空')
    }
    const response = await client.get<unknown, ApiResponse<NodeBleAuthKey>>(
      `/api/v1/nodes/${encodeURIComponent(id)}/ble-auth-key`,
    )
    return response.data
  },
}
