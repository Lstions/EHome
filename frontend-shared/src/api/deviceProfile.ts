import client, { type ApiEnvelope } from './client'

/**
 * 硬件档位目录（`GET /api/v1/device-profiles`，方案 §4.2）。
 *
 * 目录由后端 `backend/internal/deviceprofile/profiles.json` 唯一维护；前端**不得**
 * 本地写死芯片/容量/档位列表，只通过该只读接口获取并在会话内缓存。
 */
export interface DeviceProfile {
  id: string
  /** `esp32c6` / `esp32s3` */
  chip: string
  /** 镜像头 chip_id：S3=0x0009，C6=0x000D */
  chip_id: number
  flash_mb: number
  psram: boolean
  ota_slot_bytes: number
  partition_table: string
  ble_default: boolean
  display_name: string
}

export const deviceProfileApi = {
  /** 目录按 id 升序返回，无分页；响应 `data` 为 `DeviceProfile[]`。 */
  async list(): Promise<DeviceProfile[]> {
    const response = await client.get<unknown, ApiEnvelope<DeviceProfile[]>>('/api/v1/device-profiles')
    const list = response?.data
    if (!Array.isArray(list)) return []
    return list.filter((item): item is DeviceProfile =>
      Boolean(item && typeof item === 'object' && typeof (item as DeviceProfile).id === 'string' && (item as DeviceProfile).id.trim())
    )
  },
}
