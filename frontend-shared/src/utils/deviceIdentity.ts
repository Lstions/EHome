import type { DeviceProfile } from '@/api/deviceProfile'
import type { Node } from '@/api/node'
import { UNKNOWN } from '@/utils/format'

/**
 * 设备身份统一格式化（方案 §3.7 / §4.4）：芯片平台、硬件档位、档位来源、版本与错误文案。
 *
 * 术语与唯一口径见 docs/设计/节点.md §2.1：
 *   · 芯片平台 `chip`（esp32c6 / esp32s3）—— 不称「型号」；
 *   · 硬件档位 `profile`（c6-n8 … s3p-n16）—— 节点与固件兼容性的唯一键；
 *   · 档位来源 `hw_source`：reported / manual / backfill / mismatch / unknown；
 *   · 档位目录只来自 `/api/v1/device-profiles`，不在前端写死芯片/容量/档位列表。
 */

/** 节点档位筛选里合成的「待识别」值（仅节点筛选使用，固件筛选不需要）。 */
export const NODE_PROFILE_UNKNOWN_FILTER = 'unknown'
export const NODE_PROFILE_UNKNOWN_FILTER_LABEL = '待识别（unknown）'
/** 节点档位为空时的展示文案。 */
export const NODE_PROFILE_PENDING_LABEL = '待识别'
/** 固件档位为空时的展示文案。 */
export const FIRMWARE_PROFILE_UNKNOWN_LABEL = '未知档位'

export const NODE_HW_SOURCE_UNKNOWN = 'unknown'
export const NODE_HW_SOURCE_REPORTED = 'reported'
export const NODE_HW_SOURCE_MISMATCH = 'mismatch'
export const NODE_HW_SOURCE_MANUAL = 'manual'
export const NODE_HW_SOURCE_BACKFILL = 'backfill'

/** `mismatch` 节点的现场处置说明（远程不可修，只能现场重刷正确档位）。 */
export const NODE_HW_MISMATCH_HINT = '档位与运行探测不一致，需现场重刷'
export const NODE_HW_UNKNOWN_HINT = '节点硬件档位待识别，请先通过设备上报或人工确认档位'

const HW_SOURCE_LABELS: Record<string, string> = {
  reported: '设备上报',
  manual: '人工设置',
  backfill: '历史回填',
  mismatch: '档位不一致',
  unknown: '待识别',
}

/** 档位来源 → 中文（unknown / 空 = 待识别）。未知取值原样返回，不伪造成已知来源。 */
export function hwSourceText(source?: string | null): string {
  const key = (source || '').trim()
  if (!key) return HW_SOURCE_LABELS.unknown
  return HW_SOURCE_LABELS[key] || key
}

/** 档位来源标签颜色（仅展示用）。 */
export function hwSourceTagType(source?: string | null): 'success' | 'warning' | 'info' | 'danger' {
  const key = (source || '').trim()
  if (key === NODE_HW_SOURCE_REPORTED) return 'success'
  if (key === NODE_HW_SOURCE_MANUAL || key === NODE_HW_SOURCE_BACKFILL) return 'info'
  if (key === NODE_HW_SOURCE_MISMATCH) return 'danger'
  return 'warning'
}

export function isHwSourceMismatch(source?: string | null): boolean {
  return (source || '').trim() === NODE_HW_SOURCE_MISMATCH
}

/** 服务端闸门第 3 条认可的档位来源（待识别/不一致一律拒绝）。 */
export function isHwSourceUsable(source?: string | null): boolean {
  const key = (source || '').trim()
  return key === NODE_HW_SOURCE_REPORTED || key === NODE_HW_SOURCE_MANUAL || key === NODE_HW_SOURCE_BACKFILL
}

/** 芯片平台规范展示名：`esp32c6` → `ESP32-C6`，`esp32s3`/`esp32s3p` → `ESP32-S3`。 */
export function chipPlatformText(chip?: string | null): string {
  const raw = (chip || '').trim()
  if (!raw) return UNKNOWN
  const normalized = raw.toLowerCase().replace(/[\s_-]+/g, '')
  const stripped = normalized.endsWith('p') ? normalized.slice(0, -1) : normalized
  if (stripped === 'esp32c6') return 'ESP32-C6'
  if (stripped === 'esp32s3') return 'ESP32-S3'
  if (stripped === 'esp32') return 'ESP32'
  return raw
}

export function findDeviceProfile(
  profiles: readonly DeviceProfile[] | null | undefined,
  id?: string | null,
): DeviceProfile | undefined {
  const key = (id || '').trim()
  if (!key || !Array.isArray(profiles)) return undefined
  return profiles.find(profile => profile && profile.id === key)
}

export function isKnownDeviceProfile(
  id: string | null | undefined,
  profiles: readonly DeviceProfile[] | null | undefined,
): boolean {
  return Boolean(findDeviceProfile(profiles, id))
}

/** 档位下拉选项文案：`id · display_name`（显示名缺省/与 id 相同只显示 id）。 */
export function profileOptionLabel(profile: DeviceProfile): string {
  const name = (profile.display_name || '').trim()
  return name && name !== profile.id ? `${profile.id} · ${name}` : profile.id
}

/**
 * 节点档位展示：空 = 待识别；目录里找不到或目录加载失败（catalogUnavailable）
 * = 原样档位 + 标注「未知档位」（不隐藏数据）。
 */
export function nodeProfileLabel(
  profile: string | null | undefined,
  profiles: readonly DeviceProfile[] | null | undefined,
  options: { catalogUnavailable?: boolean } = {},
): string {
  const id = (profile || '').trim()
  if (!id) return NODE_PROFILE_PENDING_LABEL
  const list = profiles || []
  if (list.length > 0) {
    return findDeviceProfile(list, id) ? id : `${id}（${FIRMWARE_PROFILE_UNKNOWN_LABEL}）`
  }
  if (options.catalogUnavailable) return `${id}（${FIRMWARE_PROFILE_UNKNOWN_LABEL}）`
  return id
}

/** 固件档位展示：空 = 未知档位。 */
export function firmwareProfileLabel(profile?: string | null): string {
  const id = (profile || '').trim()
  return id || FIRMWARE_PROFILE_UNKNOWN_LABEL
}

/** 节点芯片平台：优先取档位目录里该档位的 chip，其次 platform 兼容投影（原始上报）。 */
export function nodeChipPlatformText(
  node: Pick<Node, 'hw_profile' | 'platform'> | null | undefined,
  profiles: readonly DeviceProfile[] | null | undefined,
): string {
  if (!node) return UNKNOWN
  const profile = findDeviceProfile(profiles, node.hw_profile)
  if (profile?.chip) return chipPlatformText(profile.chip)
  if (node.platform) return chipPlatformText(node.platform)
  return UNKNOWN
}

/** 节点是否在「待识别（unknown）」筛选中：hw_profile 为空或不在当前档位目录。 */
export function isUnknownNodeProfile(
  node: Pick<Node, 'hw_profile'> | null | undefined,
  profiles: readonly DeviceProfile[] | null | undefined,
): boolean {
  const id = (node?.hw_profile || '').trim()
  if (!id) return true
  const list = profiles || []
  if (list.length > 0) return !findDeviceProfile(list, id)
  return false
}

/**
 * 节点硬件是否可用于创建 OTA 任务（与后端闸门第 3 条同口径）：
 * 来源 unknown/空 或 mismatch、档位为空/不在目录均不可提交；返回空串表示通过。
 */
export function nodeHardwareIssue(
  profile: string | null | undefined,
  source: string | null | undefined,
  profiles: readonly DeviceProfile[] | null | undefined,
): string {
  const id = (profile || '').trim()
  const src = (source || '').trim()
  if (src === NODE_HW_SOURCE_MISMATCH) return NODE_HW_MISMATCH_HINT
  if (!src || src === NODE_HW_SOURCE_UNKNOWN) return NODE_HW_UNKNOWN_HINT
  if (src !== NODE_HW_SOURCE_REPORTED && src !== NODE_HW_SOURCE_MANUAL && src !== NODE_HW_SOURCE_BACKFILL) {
    return NODE_HW_UNKNOWN_HINT
  }
  if (!id) return NODE_HW_UNKNOWN_HINT
  const list = profiles || []
  if (list.length > 0 && !findDeviceProfile(list, id)) {
    return `节点硬件档位 ${id} 不在当前档位目录，请先现场确认或重刷正确档位`
  }
  return ''
}

/** 后端 409 `data.fix` 只有可执行的 CLI 命令才渲染命令块（mismatch 为空串）。 */
export function isExecutableFixCommand(fix?: string | null): boolean {
  return /^\s*ehomectl(?:\s|$)/.test(fix || '')
}

/** 版本号三段数字比较（整段必须为数字，否则按 0；与后端 CompareVersion 同口径）。 */
export function compareVersionNumbers(a?: string | null, b?: string | null): number {
  const parts = (value: string | null | undefined): number[] => {
    const segments = (value || '').trim().split('.')
    const out: number[] = []
    for (let i = 0; i < 3; i += 1) {
      const segment = segments[i] || ''
      out.push(/^[+-]?\d+$/.test(segment) ? Number.parseInt(segment, 10) : 0)
    }
    return out
  }
  const left = parts(a)
  const right = parts(b)
  for (let i = 0; i < 3; i += 1) {
    if (left[i] !== right[i]) return left[i] > right[i] ? 1 : -1
  }
  return 0
}

export type FirmwareVersionRelation = 'same' | 'upgrade' | 'downgrade' | 'unknown'

/** BLE 本地升级的目标版本与设备当前版本关系（同版本/降级需显式确认）。 */
export function firmwareVersionRelation(
  target?: string | null,
  current?: string | null,
): FirmwareVersionRelation {
  if (!(target || '').trim() || !(current || '').trim()) return 'unknown'
  const diff = compareVersionNumbers(target, current)
  if (diff === 0) return 'same'
  return diff > 0 ? 'upgrade' : 'downgrade'
}

/** 版本号展示：空 = —；已有 v 前缀保持原样。 */
export function versionLabel(version?: string | null): string {
  const value = (version || '').trim()
  if (!value) return UNKNOWN
  return /^v/i.test(value) ? value : `v${value}`
}

/** 档位目录加载失败的统一错误文案（store 与页面共用）。 */
export function deviceProfileLoadErrorText(error: unknown): string {
  const message =
    (error && typeof error === 'object' && 'message' in error && typeof (error as { message?: unknown }).message === 'string'
      ? (error as { message: string }).message
      : typeof error === 'string'
        ? error
        : '')
  return message ? `档位目录加载失败：${message}` : '档位目录加载失败'
}
