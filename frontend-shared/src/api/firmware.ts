import client, { type ApiEnvelope } from './client'

/**
 * 固件身份与渠道（数据模型 §5.2 / 契约 §4.3）。
 *
 * 破坏性变更（M0，v1.5 方案）：`target_model` 与 `stable` 两列**已从库中删除**，
 * 前端不得再读写它们 —— 展示信息由 `model_key`（chip-flash，不含 p）+ `build_profile`
 * 承担；稳定性由 `channel` 表达。旧字段留在类型里会让「删列」在界面上表现为
 * 一排空型号，正是本节要消灭的形态（T0.6 / AC-17）。
 */
export interface Firmware {
  id: number
  version: string
  filename: string
  checksum: string
  size_bytes: number
  url: string
  changelog?: string
  min_from_version?: string
  created_at: string

  // ── 身份（镜像头 + 包内清单交叉校验，不接受人手填写）──────────────────────
  /** 硬件档位（如 `s3p-n16`）；节点/固件兼容性的唯一键（目录见 /device-profiles） */
  profile?: string
  /** `esp32c6` / `esp32s3` */
  chip?: string
  /** 8 / 16；0 = 未知（只有 legacy 行会如此） */
  flash_mb?: number
  /** `yes` / `no`；`''` 只出现在 identity_state='legacy' 的行 */
  psram?: string
  /** @deprecated 兼容窗口旧投影（chip-flash，不含 p）；新代码用 `profile`（P3 清理） */
  model_key?: string
  /** @deprecated 兼容窗口旧列；以 `profile` 为准（P3 清理） */
  build_profile?: string
  elf_sha256?: string
  built_at_raw?: string
  idf_ver?: string

  // ── 生命周期与身份状态 ───────────────────────────────────────────────────
  channel?: FirmwareChannel | string
  /** 撤回时间；非空 = 已撤回（不可选、可恢复、可下载历史） */
  withdrawn_at?: string | null
  identity_state?: FirmwareIdentityState | string

  // ── T1b.1：**仅当列表带 node_id 过滤时**，后端逐行给出兼容判定 ─────────────
  /** false = 置灰（单一模式：命中即置灰） */
  compatible?: boolean
  /** 命中的闸门机器码（与 409 的 data.reasons 同源），用于展示原因 */
  reasons?: string[]
  /** 仅带 `node_id` 查询时返回：本次结果集中最高版本的兼容稳定版 */
  recommended?: boolean
}

export type FirmwareChannel = 'stable' | 'beta' | 'internal'
export type FirmwareIdentityState = 'verified' | 'legacy' | 'duplicate'

/**
 * 列表查询参数（契约 §4.3）。
 *
 * `status` / `model` / `page` / `page_size` **已从契约删除**：后端不声明也不承诺语义。
 * 固件量级为几十条，端点不做分页，`data` 形状仍是 `Firmware[]`；
 * 页面的分页是**纯前端**的（避免一次删掉用户已有的翻页习惯）。
 */
export interface FirmwareListParams {
  node_id?: number | string
  /** 硬件档位目录 id；非法 400 */
  profile?: string
  /** @deprecated 兼容窗口旧参数，新代码用 `profile` */
  chip?: string
  /** @deprecated 兼容窗口旧参数，新代码用 `profile` */
  flash_mb?: number
  channel?: string
  q?: string
  include_withdrawn?: boolean
}

/** PUT {id} 只允许这三项（version 由镜像决定、target_model/stable 列已删）。 */
export interface FirmwareUpdatePayload {
  changelog?: string
  channel?: string
  min_from_version?: string
}

/**
 * 上传表单字段名（multipart）。
 *
 * ⚠️ 与后端 handler 的契约点：**只有一个字段** `file`，装着固件包本身
 * （包=镜像+清单，配对由包结构保证，不再有第二个文件）。只在这里改一次即可
 * 全链路生效（FirmwareUploadDialog 也用它）。
 */
export const FIRMWARE_UPLOAD_FIELD = 'file'

/** 组装上传体（单文件：§6.5「上传体只有 file」）。 */
export function buildFirmwareUploadFormData(pkg: File): FormData {
  const formData = new FormData()
  formData.append(FIRMWARE_UPLOAD_FIELD, pkg)
  return formData
}

/* ────────────────────────────────────────────────────────────────────────────
 * 闸门原因码 → 用户可读文案（附录 A 的唯一前端映射）
 *
 * 与后端附录 A「错误码总表」逐条对应。文案原则：先说**事实**（哪里不匹配），
 * 再说**动作**（该怎么修）；硬件类一律不给「强制」假希望 —— 那类分支后端不接受 force，
 * 前端就不该出现强制入口（AC-8 UI 侧）。
 * ──────────────────────────────────────────────────────────────────────────── */
export const OTA_GATE_REASON_TEXT: Record<string, string> = {
  OTA_GATE_WITHDRAWN: '该固件已撤回，不能再用于升级',
  // 单文件包改造后用户手上只有 .ehfw：D-6 保留下来的 identity_state 列让
  // 「从备份恢复的旧行」仍会走到这条闸门，文案必须指向现在真实存在的产物形态。
  OTA_GATE_FIRMWARE_UNVERIFIED: '固件身份未验证（历史数据），需重新上传带身份块的固件包（.ehfw）',
  OTA_GATE_HARDWARE_UNKNOWN: '节点硬件档位未识别或来源不可信（待识别/档位不一致），需先确认节点硬件档位',
  OTA_GATE_MODEL_MISMATCH: '芯片平台与节点硬件档位不一致',
  OTA_GATE_FLASH_MISMATCH: 'Flash 容量与节点硬件档位不一致',
  OTA_GATE_PSRAM_REQUIRED: '该固件档位需要 PSRAM，节点硬件档位没有 PSRAM',
  OTA_GATE_PSRAM_MISMATCH: '该固件档位不带 PSRAM，节点硬件档位有 PSRAM',
  OTA_GATE_IMAGE_TOO_LARGE: '固件超出节点硬件档位的分区槽容量',
  OTA_GATE_NOT_AN_UPGRADE: '目标版本不高于节点当前版本',
  OTA_GATE_BELOW_MIN_VERSION: '节点当前版本低于该固件要求的最低版本',
}

/** 版本方向类原因（**唯二**允许 force 的分支，§6.3 第 9/10 条）。 */
export const OTA_FORCEABLE_REASONS = ['OTA_GATE_NOT_AN_UPGRADE', 'OTA_GATE_BELOW_MIN_VERSION'] as const

/** 机器码 → 文案；未知码原样返回（后端新增分支时至少不是空白）。 */
export function gateReasonText(reason: string): string {
  return OTA_GATE_REASON_TEXT[reason] || reason
}

/** 一组原因码 → 可读文案数组（去重、去空）。 */
export function describeGateReasons(reasons?: string[] | null): string[] {
  if (!Array.isArray(reasons)) return []
  const out: string[] = []
  for (const reason of reasons) {
    if (typeof reason !== 'string' || !reason) continue
    const text = gateReasonText(reason)
    if (!out.includes(text)) out.push(text)
  }
  return out
}

/**
 * 该固件能否被选用于 OTA（UI 侧的第一道过滤）。
 *
 * 判据与后端闸门第 1/2 条同源：撤回的不可选；身份未验证（legacy/duplicate）
 * 不进入可选集合（AC-17 明确要求「列表可见但不可选」）。`compatible === false`
 * 由服务端逐行给出（带 node_id 查询时），有则以它为准。
 */
export function isFirmwareSelectable(firmware: Firmware): boolean {
  if (firmware.withdrawn_at) return false
  const identity = firmware.identity_state
  if (identity && identity !== 'verified') return false
  if (firmware.compatible === false) return false
  return true
}

/** 身份状态 → 中文（'verified' 之外的两态都需要重传，必须让用户看见）。 */
export function firmwareIdentityText(state?: string): string {
  if (state === 'verified') return '已验证'
  if (state === 'legacy') return '未验证（旧数据）'
  if (state === 'duplicate') return '重复构建'
  return '未知'
}

/** 渠道 → 中文。 */
export function firmwareChannelText(channel?: string): string {
  if (channel === 'stable') return '稳定'
  if (channel === 'beta') return '灰度'
  if (channel === 'internal') return '内部'
  return channel || '未知'
}

/** 列表/详情展示用「档位」：以 `profile` 为准；旧行无 profile 返回空串（UI 显示未知档位）。 */
export function firmwareProfileText(firmware: Firmware): string {
  return (firmware.profile || '').trim()
}

/* ────────────────────────────────────────────────────────────────────────────
 * 上传 / 管理动作的错误文案（附录 A）
 *
 * 错误码 → 人话。**不再**只透出后端 message（多数是英文机器话术），
 * 而是给出「发生了什么 + 该怎么修」。未知码退回服务端 message。
 * ──────────────────────────────────────────────────────────────────────────── */
export const FIRMWARE_ERROR_TEXT: Record<string, string> = {
  // ── 固件包（单文件，§5.3 建议列的逐字对应；`FW_META_*` 已废弃、服务端不再产生）──
  FW_PKG_REQUIRED: '这是裸 ESP 镜像（未打包）；用 `esp32-collector/tools/pack_firmware.py` 打包成 .ehfw 后上传',
  FW_PKG_INVALID: '固件包结构不合法（ZIP/清单条目、名称或压缩方式非法）；用 `ehomectl firmware verify --pkg <file>` 看第一个错误',
  FW_PKG_UNSUPPORTED: '固件包清单格式版本高于服务端，请升级平台',
  FW_PKG_DIGEST_MISMATCH: '包内镜像的长度/SHA256 与清单不一致，包已损坏或被改动，重新打包',
  FW_PKG_CONFLICT: '包内清单的档位/PSRAM 与镜像事实不一致，用构建产出的原始包重传',
  FW_PKG_TOO_LARGE: '固件包异常膨胀或整包超过 8 MiB 上限',
  FW_NOT_IMAGE: '既不是 .ehfw（或同格式 .zip）也不是裸 ESP 固件镜像（magic 不是 0xE9）',
  FW_TRUNCATED: '固件镜像被截断或过短，无法解析镜像头',
  FW_PROJECT_MISMATCH: '镜像 project 不是 ehome_collector，传错项目的产物了',
  FW_CHIP_UNSUPPORTED: '镜像内的芯片不在硬件档位目录支持范围（esp32c6 / esp32s3）',
  FW_FLASH_UNSUPPORTED: '镜像内的 Flash 容量不在硬件档位目录支持范围（8MB / 16MB）',
  FW_TOO_LARGE: '固件镜像超过该硬件档位的分区槽上限',
  FW_DUPLICATE: '同一份构建已经上传过（elf_sha256 重复），无需重传',
  FW_VERSION_DUPLICATE: '同一硬件档位下该版本号已存在（不同构建）；请升级版本号或删除同版本旧行',
  FW_IDENTITY_MISSING: '固件镜像缺少身份块；请用 build_firmware.sh 按档位重新构建并打包后上传',
  FW_IDENTITY_INVALID: '固件身份块损坏（CRC/格式/字符串/保留字节非法或合法块多于一个）；请重新构建并打包',
  FW_IDENTITY_CONFLICT: '固件身份块与镜像头的芯片/Flash/版本不一致；请重新按档位构建',
  FW_PROFILE_UNSUPPORTED: '固件档位不在当前平台的档位目录（或目录事实不一致）；请确认构建传入的档位',
  FIRMWARE_IN_USE: '该固件有在途 OTA 任务，暂时不能撤回或删除；等任务结束后再试',
}

/** 从任意错误里取机器码（ApiError.errorCode，其次 response.data.error_code）。 */
export function firmwareErrorCode(error: unknown): string {
  const candidate = error as { errorCode?: unknown; response?: { data?: { error_code?: unknown } } } | null
  const direct = candidate?.errorCode
  if (typeof direct === 'string' && direct) return direct
  const nested = candidate?.response?.data?.error_code
  return typeof nested === 'string' ? nested : ''
}

/** 上传失败的人话文案：已知码给动作建议，未知码退回服务端 message / 兜底。 */
export function uploadErrorMessage(error: unknown): string {
  const code = firmwareErrorCode(error)
  if (code && FIRMWARE_ERROR_TEXT[code]) return FIRMWARE_ERROR_TEXT[code]
  const message = (error as { message?: unknown } | null)?.message
  return typeof message === 'string' && message ? message : '上传失败'
}

/**
 * 撤回/删除保护（409 FIRMWARE_IN_USE）的人话文案。
 *
 * 设计要点（T1b.2 / DEF-10）：**不能**把 409 说成「操作失败」——
 * 用户需要知道「不是坏了，是有任务在跑，等它结束」。`el-button` 的禁用态
 * 做不到这一点（禁用不说话），所以这里选择「允许点击 + 明确解释」。
 */
export function firmwareActionErrorMessage(
  error: unknown,
  action: 'delete' | 'withdraw' | 'download' | 'copy-url'
): string {
  const code = firmwareErrorCode(error)
  if (code === 'FIRMWARE_IN_USE') {
    return action === 'delete'
      ? '删除被拒绝：该固件有在途 OTA 任务，等任务结束或取消后再删除'
      : '撤回被拒绝：该固件有在途 OTA 任务，等任务结束或取消后再撤回'
  }
  if (code && FIRMWARE_ERROR_TEXT[code]) return FIRMWARE_ERROR_TEXT[code]
  const message = (error as { message?: unknown } | null)?.message
  const fallbackByAction: Record<typeof action, string> = {
    delete: '删除失败',
    withdraw: '撤回失败',
    download: '下载地址获取失败',
    'copy-url': '下载链接获取失败',
  }
  const fallback = fallbackByAction[action]
  return typeof message === 'string' && message ? message : fallback
}

/** 下载票（30 分钟有效）；expires_at 为 RFC3339，供 UI 提示有效期。 */
export interface FirmwareDownloadTicket {
  url: string
  expires_at: string
}

export const firmwareApi = {
  async getList(params?: FirmwareListParams): Promise<{ total: number, list: Firmware[] }> {
    // 后端统一 envelope: {code, data: Firmware[], message}（**故意不分页**，见 Params 注释）
    const response = await client.get<unknown, ApiEnvelope<Firmware[]>>('/api/v1/firmwares', { params })
    const list = response.data ?? []
    return { total: list.length, list }
  },

  /**
   * 上传固件包，返回新增的那一条 `Firmware`。
   *
   * 没有第二形态：历史上命中同 `elf_sha256` 的 legacy 行会 200 + 就地补齐
   * （响应带 `completed_legacy`），空库之后服务端不再产生该字段（§9.2），
   * 同 `elf_sha256` 一律 409 `FW_DUPLICATE` —— 没有生产者的分支一并删除。
   */
  async upload(formData: FormData): Promise<Firmware> {
    // 后端统一 envelope: {code, data: Firmware, message}
    const response = await client.post<unknown, ApiEnvelope<Firmware>>(
      '/api/v1/firmwares/upload',
      formData
    )
    return response.data
  },

  async update(id: number, data: FirmwareUpdatePayload): Promise<void> {
    await client.put(`/api/v1/firmwares/${id}`, data)
  },

  /** 撤回（契约 §4.3）：有在途任务 → 409 FIRMWARE_IN_USE。 */
  async withdraw(id: number): Promise<void> {
    await client.post(`/api/v1/firmwares/${id}/withdraw`)
  },

  async delete(id: number): Promise<void> {
    await client.delete(`/api/v1/firmwares/${id}`)
  },

  /**
   * 取一次性下载票（修复「下载/复制链接 401」）。
   *
   * 公开下载路由只认 HMAC 票据（expires+signature），不接受 JWT——
   * 旧实现把长期 token 拼进 URL，服务端从未有这条分支，所以必然 401。
   * 这里改为在已鉴权接口里换票，再由浏览器打开票据 URL。
   */
  async createDownloadTicket(id: number): Promise<FirmwareDownloadTicket> {
    const response = await client.post<unknown, ApiEnvelope<FirmwareDownloadTicket>>(
      `/api/v1/firmwares/${id}/download-ticket`
    )
    return response.data
  }
}
