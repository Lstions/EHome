import { beforeEach, describe, expect, it, vi } from 'vitest'
import { flushPromises, mount } from '@vue/test-utils'
import { createHash } from 'node:crypto'
import FirmwareUpgrade from '../components/FirmwareUpgrade.vue'
import type { OtaProgress, OtaUploadResult } from '@/services/ble'
import { BleError, crc32Ieee } from '@/services/ble'

const { mockFeedback } = vi.hoisted(() => ({
  mockFeedback: {
    success: vi.fn(),
    error: vi.fn(),
    warning: vi.fn(),
    info: vi.fn(),
    confirmDanger: vi.fn((_message: string, _options?: unknown) => Promise.resolve(true)),
  },
}))

vi.mock('@/utils/feedback', () => ({ default: mockFeedback }))

// 档位目录：BLE 预检用目录事实（芯片/Flash/PSRAM）与设备档位做交叉核对
vi.mock('@/stores/deviceProfile', () => ({
  useDeviceProfileStore: () => ({
    profiles: [
      { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
      { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
    ],
    catalogReady: true,
    loading: false,
    error: '',
    ensureLoaded: vi.fn(() => Promise.resolve()),
    retry: vi.fn(() => Promise.resolve()),
  }),
}))

function writeCstr(buf: Uint8Array, offset: number, width: number, text: string): void {
  const raw = [...text].map(ch => ch.charCodeAt(0))
  if (raw.length > width - 1) throw new Error('string too long: ' + text)
  // 定宽 C 字符串：先清零整段再写字符（NUL 补齐）
  buf.fill(0, offset, offset + width)
  buf.set(raw, offset)
}

interface ImageOptions {
  profile?: string
  version?: string
  /** 仅身份块使用的版本（缺省与镜像头 version 相同）；用于构造块/头错配 */
  blockVersion?: string
  chipId?: number
  flashMb?: number
  psram?: boolean
  withBlock?: boolean
  corruptCrc?: boolean
}

/** 构造最小 ESP 应用镜像（0xD0 头 + 偏移 256 处的 72 字节身份块），与协议黄金向量同布局。 */
function buildImage(size = 1000, options: ImageOptions = {}): Uint8Array {
  const {
    profile = 's3p-n16',
    version = '3.1.0',
    blockVersion = version,
    chipId = 9,
    flashMb = 16,
    psram = true,
    withBlock = true,
    corruptCrc = false,
  } = options
  const bytes = new Uint8Array(size)
  for (let i = 0; i < size; i += 1) bytes[i] = (i * 13 + 7) & 0xff
  bytes[0] = 0xe9
  bytes[3] = ((flashMb === 8 ? 3 : 4) << 4) & 0xf0
  const dv = new DataView(bytes.buffer)
  dv.setUint16(0x0c, chipId, true)
  dv.setUint32(0x20, 0xabcd5432, true)
  writeCstr(bytes, 0x30, 32, version)
  writeCstr(bytes, 0x50, 32, 'ehome_collector')
  writeCstr(bytes, 0x70, 16, '00:00:00')
  writeCstr(bytes, 0x80, 16, '2026-12-21')
  writeCstr(bytes, 0x90, 32, 'v6.1.0')
  for (let i = 0; i < 32; i += 1) bytes[0xb0 + i] = 0xab
  if (withBlock) {
    const block = new Uint8Array(72)
    block.set([0x45, 0x48, 0x4f, 0x4d, 0x45, 0x49, 0x44, 0x31], 0)
    block[8] = 1
    block[9] = 0
    const bdv = new DataView(block.buffer)
    bdv.setUint16(10, chipId, true)
    bdv.setUint16(12, flashMb, true)
    block[14] = psram ? 1 : 0
    writeCstr(block, 16, 16, profile)
    writeCstr(block, 32, 32, blockVersion)
    const crc = corruptCrc ? 0xdeadbeef : crc32Ieee(block.subarray(0, 68))
    bdv.setUint32(68, crc, true)
    bytes.set(block, 256)
  }
  return bytes
}

function imageFile(size = 1000, options: ImageOptions = {}, name = 'app.bin'): File {
  const bytes = buildImage(size, options)
  return new File([bytes as unknown as BlobPart], name)
}

async function shaOfFile(file: File): Promise<string> {
  return createHash('sha256').update(new Uint8Array(await file.arrayBuffer())).digest('hex')
}

function makeClient() {
  return {
    isAuthenticated: true,
    uploadFirmware: vi.fn(),
    reboot: vi.fn(async () => {}),
  }
}

function mountPanel(client: any, props: Record<string, unknown> = {}) {
  return mount(FirmwareUpgrade, {
    props: {
      client,
      connected: true,
      fwVersion: '2.10.0',
      hwProfile: 's3p-n16',
      fwElfSha256: 'f'.repeat(64),
      ...props,
    },
  })
}

async function selectFile(wrapper: ReturnType<typeof mountPanel>, file: File): Promise<void> {
  const input = wrapper.find('[data-test="ble-ota-file"]')
  Object.defineProperty(input.element, 'files', {
    value: [file],
    configurable: true,
  })
  await input.trigger('change')
  await flushPromises()
  if (file.name.toLowerCase().endsWith('.bin')) {
    // WebCrypto digest 可能跨微任务/宏任务，等 SHA-256 展示完成后再操作按钮。
    await vi.waitFor(() => {
      expect(wrapper.find('[data-test="ble-ota-sha"]').text()).toMatch(/^[0-9a-f]{64}$/)
    })
  }
}

const PROGRESS: OtaProgress = {
  bytesSent: 500,
  bytesReceived: 500,
  bytesWritten: 400,
  totalBytes: 1000,
  percent: 40,
  speedBps: 2048,
  elapsedMs: 1000,
}

const RESULT: OtaUploadResult = {
  sha256: 'a'.repeat(64),
  totalSize: 1000,
  bytesSent: 1000,
  bytesWritten: 1000,
  elapsedMs: 2000,
  end: { verified: true, bytes: 1000, version: '3.1.0' },
}

beforeEach(() => {
  vi.clearAllMocks()
  mockFeedback.confirmDanger.mockReset()
  mockFeedback.confirmDanger.mockResolvedValue(true)
})

describe('FirmwareUpgrade 组件', () => {
  it('只接受 .bin：选择 .ehfw 显示错误且不能开始；选择带身份块的 .bin 展示身份与设备档位', async () => {
    const client = makeClient()
    const wrapper = mountPanel(client)
    expect(wrapper.find('[data-test="ble-ota-panel"]').exists()).toBe(true)

    await selectFile(wrapper, imageFile(1000, {}, 'app.ehfw'))
    expect(wrapper.find('[data-test="ble-ota-file-error"]').text()).toContain('.bin')
    expect(wrapper.find('[data-test="ble-ota-file-info"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()

    const bin = imageFile(1000)
    await selectFile(wrapper, bin)
    expect(wrapper.find('[data-test="ble-ota-file-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="ble-ota-file-name"]').text()).toBe('app.bin')
    expect(wrapper.find('[data-test="ble-ota-file-size"]').text()).toContain('1000 字节')
    expect(wrapper.find('[data-test="ble-ota-sha"]').text()).toBe(await shaOfFile(bin))
    expect(wrapper.find('[data-test="ble-ota-current-version"]').text()).toBe('2.10.0')
    expect(wrapper.find('[data-test="ble-ota-device-profile"]').text()).toBe('s3p-n16')
    // 身份块展示：档位/版本/芯片/Flash/PSRAM
    expect(wrapper.find('[data-test="ble-ota-identity-profile"]').text()).toBe('s3p-n16')
    expect(wrapper.find('[data-test="ble-ota-identity-version"]').text()).toBe('3.1.0')
    expect(wrapper.find('[data-test="ble-ota-identity-chip"]').text()).toBe('ESP32-S3')
    expect(wrapper.find('[data-test="ble-ota-identity-flash"]').text()).toContain('16 MB')
    expect(wrapper.find('[data-test="ble-ota-identity-psram"]').text()).toBe('有')
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeUndefined()
  })

  it('旧固件无 hwProfile（设备无字段 19）：禁用 BLE 升级并提示先通过 HTTP 升级', async () => {
    const client = makeClient()
    const wrapper = mountPanel(client, { hwProfile: '' })
    await selectFile(wrapper, imageFile(1000))
    const reason = wrapper.find('[data-test="ble-ota-block-reason"]')
    expect(reason.exists()).toBe(true)
    expect(reason.text()).toContain('HTTP')
    expect(wrapper.find('[data-test="ble-ota-device-profile"]').text()).toContain('未上报（旧固件）')
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()
  })

  it('缺少身份块 / 坏身份块 / 身份块与镜像头错配：发送前明确拒绝并禁用开始', async () => {
    const missing = mountPanel(makeClient())
    await selectFile(missing, imageFile(1000, { withBlock: false }))
    expect(missing.find('[data-test="ble-ota-file-error"]').text()).toContain('缺少身份块')
    expect(missing.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()

    const badCrc = mountPanel(makeClient())
    await selectFile(badCrc, imageFile(1000, { corruptCrc: true }))
    expect(badCrc.find('[data-test="ble-ota-file-error"]').text()).toContain('身份块损坏')
    expect(badCrc.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()

    const conflict = mountPanel(makeClient())
    await selectFile(conflict, imageFile(1000, { version: '9.9.9', blockVersion: '3.1.0' }))
    // 镜像头是 9.9.9，但身份块仍是 3.1.0 → 交叉核对失败
    expect(conflict.find('[data-test="ble-ota-file-error"]').text()).toContain('不一致')
    expect(conflict.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()
  })

  it('固件档位与设备档位不一致：禁用开始并说明原因', async () => {
    const client = makeClient()
    const wrapper = mountPanel(client, { hwProfile: 'c6-n8' })
    await selectFile(wrapper, imageFile(1000))
    const reason = wrapper.find('[data-test="ble-ota-block-reason"]')
    expect(reason.exists()).toBe(true)
    expect(reason.text()).toContain('不一致')
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()
  })

  it('未连接时提示先连接并禁用文件选择/开始', () => {
    const wrapper = mountPanel(makeClient(), { connected: false, client: null })
    expect(wrapper.find('[data-test="ble-ota-need-connection"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="ble-ota-file"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()
  })

  it('开始前二次确认包含当前版本→目标版本、文件名/大小/SHA-256 与断电提醒；取消确认不调用上传', async () => {
    const client = makeClient()
    mockFeedback.confirmDanger.mockResolvedValueOnce(false)
    const wrapper = mountPanel(client)
    const file = imageFile(1000)
    await selectFile(wrapper, file)
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()

    expect(mockFeedback.confirmDanger).toHaveBeenCalledTimes(1)
    const [message, options] = mockFeedback.confirmDanger.mock.calls[0] as [string, any]
    expect(message).toContain('app.bin')
    expect(message).toContain('1000 字节')
    expect(message).toContain(await shaOfFile(file))
    expect(message).toContain('2.10.0 → 目标版本：3.1.0')
    expect(message).toContain('s3p-n16')
    expect(message).toContain('不要关闭页面')
    expect(message).toContain('断电')
    expect(message).toContain('设备将重启')
    expect(options?.title).toContain('确认固件升级')
    expect(client.uploadFirmware).not.toHaveBeenCalled()
    expect(wrapper.emitted('upgrading')).toBeUndefined()
  })

  it('同版本重刷 / 降级升级需要显式确认并显示当前→目标版本', async () => {
    const sameClient = makeClient()
    sameClient.uploadFirmware.mockResolvedValue(RESULT)
    const same = mountPanel(sameClient)
    await selectFile(same, imageFile(1000, { version: '2.10.0' }))
    await same.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()
    const sameCall = mockFeedback.confirmDanger.mock.calls.at(-1) as [string, any]
    expect(sameCall[0]).toContain('同版本')
    expect(sameCall[0]).toContain('2.10.0')
    expect(sameCall[1]?.title).toBe('确认同版本重刷')
    expect(sameClient.uploadFirmware).toHaveBeenCalledTimes(1)

    const downClient = makeClient()
    downClient.uploadFirmware.mockResolvedValue(RESULT)
    const down = mountPanel(downClient)
    await selectFile(down, imageFile(1000, { version: '2.0.0' }))
    await down.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()
    const downCall = mockFeedback.confirmDanger.mock.calls.at(-1) as [string, any]
    expect(downCall[0]).toContain('降级')
    expect(downCall[0]).toContain('2.10.0')
    expect(downCall[1]?.title).toBe('确认降级升级')
    expect(downClient.uploadFirmware).toHaveBeenCalledTimes(1)
  })

  it('确认后上传：OTA_BEGIN 携带身份块版本，展示进度/阶段，成功展示 OTA_END 真实版本', async () => {
    const client = makeClient()
    let callbacks: any
    let resolveUpload: (value: OtaUploadResult) => void = () => {}
    client.uploadFirmware.mockImplementation((_file: File, options: any) => {
      callbacks = options
      return new Promise<OtaUploadResult>((resolve) => {
        resolveUpload = resolve
      })
    })
    const wrapper = mountPanel(client)
    const file = imageFile(1000)
    await selectFile(wrapper, file)
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()

    expect(client.uploadFirmware).toHaveBeenCalledTimes(1)
    const uploaded = client.uploadFirmware.mock.calls[0][0] as File
    expect(uploaded.name).toBe(file.name)
    expect(uploaded.size).toBe(file.size)
    expect(callbacks.version).toBe('3.1.0')
    expect(callbacks.signal).toBeInstanceOf(AbortSignal)
    expect(wrapper.emitted('upgrading')).toEqual([[true]])
    expect(wrapper.find('[data-test="ble-ota-cancel"]').exists()).toBe(true)

    callbacks.onPhase('transfer')
    callbacks.onProgress(PROGRESS)
    await flushPromises()
    expect(wrapper.find('[data-test="ble-ota-status"]').text()).toContain('正在传输固件')
    const inner = wrapper.find('[data-test="ble-ota-progress"] .el-progress-bar__inner')
    expect(inner.attributes('style')).toContain('width: 40%')
    expect(wrapper.find('[data-test="ble-ota-bytes"]').text()).toContain('400 B')
    expect(wrapper.find('[data-test="ble-ota-speed"]').text()).toContain('2.0 KB/s')
    expect(wrapper.find('[data-test="ble-ota-elapsed"]').text()).toContain('1.0 秒')

    resolveUpload(RESULT)
    await flushPromises()
    expect(wrapper.find('[data-test="ble-ota-success"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="ble-ota-success"]').text()).toContain('需要重启生效')
    expect(wrapper.find('[data-test="ble-ota-result-version"]').text()).toBe('3.1.0')
    expect(wrapper.find('[data-test="ble-ota-status"]').text()).toContain('校验通过')
    expect(wrapper.find('[data-test="ble-ota-cancel"]').exists()).toBe(false)
    expect(wrapper.emitted('upgrading')).toEqual([[true], [false]])
    expect(mockFeedback.success).toHaveBeenCalledWith(
      expect.stringContaining('固件升级完成'),
    )
    expect(client.reboot).not.toHaveBeenCalled()

    await wrapper.find('[data-test="ble-ota-reboot"]').trigger('click')
    await flushPromises()
    expect(mockFeedback.confirmDanger).toHaveBeenCalledWith(
      expect.stringContaining('重启'),
      expect.objectContaining({ title: '重启设备生效' }),
    )
    expect(client.reboot).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="ble-ota-status"]').text()).toContain('不会自动重连')
    expect(wrapper.find('[data-test="ble-ota-reboot"]').attributes('disabled')).toBeDefined()
  })

  it('取消升级：触发 AbortSignal，显示已取消并恢复可重新开始', async () => {
    const client = makeClient()
    let signal: AbortSignal | undefined
    client.uploadFirmware.mockImplementation((_file: File, options: any) => {
      signal = options.signal
      return new Promise<OtaUploadResult>((_resolve, reject) => {
        options.signal.addEventListener('abort', () => {
          reject(new BleError('cancelled', '固件升级已取消'))
        })
      })
    })
    const wrapper = mountPanel(client)
    await selectFile(wrapper, imageFile(1000))
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()
    expect(wrapper.emitted('upgrading')).toEqual([[true]])

    await wrapper.find('[data-test="ble-ota-cancel"]').trigger('click')
    await flushPromises()
    expect(signal?.aborted).toBe(true)
    expect(wrapper.find('[data-test="ble-ota-status"]').text()).toContain('升级已取消')
    expect(wrapper.find('[data-test="ble-ota-error"]').exists()).toBe(false)
    expect(mockFeedback.info).toHaveBeenCalledWith(expect.stringContaining('已取消'))
    expect(wrapper.emitted('upgrading')).toEqual([[true], [false]])
    expect(wrapper.find('[data-test="ble-ota-start"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="ble-ota-cancel"]').exists()).toBe(false)
  })

  it('失败时显示错误原因并恢复操作', async () => {
    const client = makeClient()
    client.uploadFirmware.mockRejectedValue(new BleError('device-error', '固件校验失败：固件身份块损坏'))
    const wrapper = mountPanel(client)
    await selectFile(wrapper, imageFile(1000))
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="ble-ota-error"]').text()).toContain('固件身份块损坏')
    expect(mockFeedback.error).toHaveBeenCalledWith(
      expect.stringContaining('固件升级失败：固件校验失败：固件身份块损坏'),
    )
    expect(wrapper.emitted('upgrading')).toEqual([[true], [false]])
    expect(wrapper.find('[data-test="ble-ota-start"]').exists()).toBe(true)
  })
})
