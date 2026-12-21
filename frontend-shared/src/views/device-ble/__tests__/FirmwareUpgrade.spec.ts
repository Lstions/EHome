import { beforeEach, describe, expect, it, vi } from 'vitest'
import { flushPromises, mount } from '@vue/test-utils'
import { createHash } from 'node:crypto'
import FirmwareUpgrade from '../components/FirmwareUpgrade.vue'
import type { OtaProgress, OtaUploadResult } from '@/services/ble'
import { BleError } from '@/services/ble'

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

function makeFile(size: number, name: string): File {
  const bytes = Uint8Array.from({ length: size }, (_, i) => (i * 5 + 1) & 0xff)
  return new File([bytes as unknown as BlobPart], name)
}

function shaOf(size: number): string {
  const bytes = Uint8Array.from({ length: size }, (_, i) => (i * 5 + 1) & 0xff)
  return createHash('sha256').update(bytes).digest('hex')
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
  sha256: shaOf(1000),
  totalSize: 1000,
  bytesSent: 1000,
  bytesWritten: 1000,
  elapsedMs: 2000,
  end: { verified: true, bytes: 1000, version: '2.10.0' },
}

beforeEach(() => {
  vi.clearAllMocks()
  mockFeedback.confirmDanger.mockReset()
  mockFeedback.confirmDanger.mockResolvedValue(true)
})

describe('FirmwareUpgrade 组件', () => {
  it('只接受 .bin：选择 .ehfw 显示错误且不能开始；选择 .bin 显示文件名/大小/SHA-256/设备当前版本', async () => {
    const client = makeClient()
    const wrapper = mountPanel(client)
    expect(wrapper.find('[data-test="ble-ota-panel"]').exists()).toBe(true)

    await selectFile(wrapper, makeFile(100, 'app.ehfw'))
    expect(wrapper.find('[data-test="ble-ota-file-error"]').text()).toContain('.bin')
    expect(wrapper.find('[data-test="ble-ota-file-info"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()

    await selectFile(wrapper, makeFile(1000, 'app.bin'))
    expect(wrapper.find('[data-test="ble-ota-file-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="ble-ota-file-name"]').text()).toBe('app.bin')
    expect(wrapper.find('[data-test="ble-ota-file-size"]').text()).toContain('1000 字节')
    expect(wrapper.find('[data-test="ble-ota-sha"]').text()).toBe(shaOf(1000))
    expect(wrapper.find('[data-test="ble-ota-current-version"]').text()).toBe('2.10.0')
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeUndefined()
  })

  it('未连接时提示先连接并禁用文件选择/开始', () => {
    const wrapper = mountPanel(makeClient(), { connected: false, client: null })
    expect(wrapper.find('[data-test="ble-ota-need-connection"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="ble-ota-file"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="ble-ota-start"]').attributes('disabled')).toBeDefined()
  })

  it('开始前二次确认包含文件名/大小/SHA-256/不要在升级期间关闭页面或断电；取消确认不调用上传', async () => {
    const client = makeClient()
    mockFeedback.confirmDanger.mockResolvedValueOnce(false)
    const wrapper = mountPanel(client)
    await selectFile(wrapper, makeFile(1000, 'app.bin'))
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()

    expect(mockFeedback.confirmDanger).toHaveBeenCalledTimes(1)
    const [message, options] = mockFeedback.confirmDanger.mock.calls[0] as [string, any]
    expect(message).toContain('app.bin')
    expect(message).toContain('1000 字节')
    expect(message).toContain(shaOf(1000))
    expect(message).toContain('不要关闭页面')
    expect(message).toContain('断电')
    expect(message).toContain('设备将重启')
    expect(options?.title).toContain('确认固件升级')
    expect(client.uploadFirmware).not.toHaveBeenCalled()
    expect(wrapper.emitted('upgrading')).toBeUndefined()
  })

  it('确认后上传：展示进度/速度/耗时与阶段；成功后提示重启，调用现有 REBOOT 且不自动重连', async () => {
    const client = makeClient()
    let callbacks: any
    let resolveUpload: (value: OtaUploadResult) => void = () => {}
    client.uploadFirmware.mockImplementation((_file: File, cb: any) => {
      callbacks = cb
      return new Promise<OtaUploadResult>((resolve) => {
        resolveUpload = resolve
      })
    })
    const wrapper = mountPanel(client)
    const file = makeFile(1000, 'app.bin')
    await selectFile(wrapper, file)
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()

    expect(client.uploadFirmware).toHaveBeenCalledTimes(1)
    const uploaded = client.uploadFirmware.mock.calls[0][0] as File
    expect(uploaded.name).toBe(file.name)
    expect(uploaded.size).toBe(file.size)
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
    expect(wrapper.find('[data-test="ble-ota-success"]').text()).toContain('2.10.0')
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
    client.uploadFirmware.mockImplementation((_file: File, cb: any) => {
      signal = cb.signal
      return new Promise<OtaUploadResult>((_resolve, reject) => {
        cb.signal.addEventListener('abort', () => {
          reject(new BleError('cancelled', '固件升级已取消'))
        })
      })
    })
    const wrapper = mountPanel(client)
    await selectFile(wrapper, makeFile(500, 'app.bin'))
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
    client.uploadFirmware.mockRejectedValue(new BleError('device-error', '设备报告固件升级失败'))
    const wrapper = mountPanel(client)
    await selectFile(wrapper, makeFile(500, 'app.bin'))
    await wrapper.find('[data-test="ble-ota-start"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="ble-ota-error"]').text()).toContain('设备报告固件升级失败')
    expect(mockFeedback.error).toHaveBeenCalledWith(
      expect.stringContaining('固件升级失败：设备报告固件升级失败'),
    )
    expect(wrapper.emitted('upgrading')).toEqual([[true], [false]])
    expect(wrapper.find('[data-test="ble-ota-start"]').exists()).toBe(true)
  })
})
