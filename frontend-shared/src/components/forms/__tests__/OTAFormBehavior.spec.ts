import { beforeEach, describe, expect, it, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import OTAForm from '../OTAForm.vue'

const PROFILES = [
  { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
  { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
]

const mocks = vi.hoisted(() => ({
  startOTA: vi.fn(),
  getOTAProgress: vi.fn(),
  feedback: {
    success: vi.fn(),
    error: vi.fn(),
    warning: vi.fn(),
    info: vi.fn(),
    handleError: vi.fn(),
    handleErrorWithContext: vi.fn(),
    confirmDanger: vi.fn(),
  },
  profileState: {
    profiles: [] as any[],
    catalogReady: true,
    loading: false,
    error: '',
    ensureLoaded: vi.fn(() => Promise.resolve()),
    retry: vi.fn(() => Promise.resolve()),
  },
  firmwareStore: {
    list: [] as any[],
    fetchList: vi.fn(async () => {}),
  },
  message: { warning: vi.fn(), success: vi.fn(), error: vi.fn(), info: vi.fn() },
}))

vi.mock('@/api/node', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/node')>()
  return {
    ...actual,
    nodeApi: { ...actual.nodeApi, startOTA: mocks.startOTA, getOTAProgress: mocks.getOTAProgress },
  }
})
vi.mock('@/stores/firmware', () => ({ useFirmwareStore: () => mocks.firmwareStore }))
vi.mock('@/stores/deviceProfile', () => ({ useDeviceProfileStore: () => mocks.profileState }))
vi.mock('@/utils/feedback', () => ({ default: mocks.feedback, feedback: mocks.feedback }))
vi.mock('element-plus', async (importOriginal) => {
  const actual = await importOriginal<typeof import('element-plus')>()
  return { ...actual, ElMessage: Object.assign(vi.fn(), mocks.message) }
})

function fw(patch: Record<string, unknown> = {}) {
  return {
    id: 1,
    version: '3.1.0',
    filename: 'ehome-3.1.0.bin',
    checksum: 'a'.repeat(64),
    size_bytes: 1000,
    url: '/dl/1',
    created_at: '2026-12-01T00:00:00Z',
    profile: 'c6-n8',
    channel: 'stable',
    identity_state: 'verified',
    compatible: true,
    reasons: [],
    ...patch,
  }
}

async function openForm(props: Record<string, unknown> = {}) {
  const wrapper = mount(OTAForm, {
    props: {
      visible: false,
      collectorId: 'NODE-1',
      currentFirmwareVersion: '2.0.0',
      hwProfile: 'c6-n8',
      hwSource: 'reported',
      ...props,
    },
  })
  await wrapper.setProps({ visible: true })
  await flushPromises()
  return wrapper
}

beforeEach(() => {
  vi.clearAllMocks()
  mocks.profileState.profiles = [...PROFILES]
  mocks.profileState.catalogReady = true
  mocks.profileState.error = ''
  mocks.firmwareStore.list = []
  mocks.firmwareStore.fetchList.mockImplementation(async () => {})
  mocks.startOTA.mockReset()
  mocks.getOTAProgress.mockReset()
})

describe('OTAForm · 推荐与列表请求', () => {
  it('带 node_id 拉取全部固件，默认选中 recommended 项', async () => {
    mocks.firmwareStore.list = [
      fw({ id: 1, version: '3.1.0', profile: 'c6-n8', compatible: false, reasons: ['OTA_GATE_MODEL_MISMATCH'] }),
      fw({ id: 2, version: '3.0.0', profile: 'c6-n8', recommended: true }),
    ]
    const wrapper = await openForm()
    expect(mocks.firmwareStore.fetchList).toHaveBeenCalledWith({ node_id: 'NODE-1' })
    const select = wrapper.find('select')
    expect((select.element as HTMLSelectElement).value).toBe('2')
    expect(select.text()).toContain('推荐')
    expect(wrapper.find('[data-testid="ota-no-recommendation"]').exists()).toBe(false)
    expect(wrapper.find('[data-testid="ota-start"]').attributes('disabled')).toBeUndefined()
  })

  it('没有 recommended 项：不默认选中并提示，开始按钮禁用', async () => {
    mocks.firmwareStore.list = [
      fw({ id: 1, version: '3.1.0', profile: 'c6-n8', compatible: true }),
      fw({ id: 2, version: '3.0.0', profile: 's3p-n16', compatible: false, reasons: ['OTA_GATE_MODEL_MISMATCH'] }),
    ]
    const wrapper = await openForm()
    expect((wrapper.find('select').element as HTMLSelectElement).value).toBe('')
    const hint = wrapper.find('[data-testid="ota-no-recommendation"]')
    expect(hint.exists()).toBe(true)
    expect(hint.text()).toContain('没有推荐固件')
    expect(wrapper.find('[data-testid="ota-start"]').attributes('disabled')).toBeDefined()
  })
})

describe('OTAForm · 节点硬件档位门控', () => {
  const cases: Array<[string, Record<string, unknown>, string]> = [
    ['待识别（空档位）', { hwProfile: '', hwSource: '' }, '待识别'],
    ['来源 unknown', { hwProfile: 'c6-n8', hwSource: 'unknown' }, '待识别'],
    ['来源 mismatch', { hwProfile: 'c6-n8', hwSource: 'mismatch' }, '档位与运行探测不一致，需现场重刷'],
    ['档位不在目录', { hwProfile: 'bogus-profile', hwSource: 'reported' }, '不在当前档位目录'],
  ]
  it.each(cases)('%s：展示修复提示并禁用提交', async (_name, props, expected) => {
    mocks.firmwareStore.list = [fw({ id: 2, recommended: true })]
    const wrapper = await openForm(props)
    const issue = wrapper.find('[data-testid="ota-hardware-issue"]')
    expect(issue.exists()).toBe(true)
    expect(issue.text()).toContain(expected)
    expect(wrapper.find('[data-testid="ota-start"]').attributes('disabled')).toBeDefined()
  })

  it('reported + 目录内档位：不显示硬件告警，可提交', async () => {
    mocks.firmwareStore.list = [fw({ id: 2, recommended: true })]
    const wrapper = await openForm({ hwProfile: 'c6-n8', hwSource: 'reported' })
    expect(wrapper.find('[data-testid="ota-hardware-issue"]').exists()).toBe(false)
    expect(wrapper.find('[data-testid="ota-start"]').attributes('disabled')).toBeUndefined()
  })
})

describe('OTAForm · 409 闸门解析与 fix', () => {
  it('解析 node_hw.profile/hw_source 与 firmware.profile；mismatch 无 fix 时只显示说明不渲染命令块', async () => {
    mocks.firmwareStore.list = [fw({ id: 2, recommended: true })]
    mocks.startOTA.mockRejectedValue({
      response: {
        data: {
          code: 409,
          message: 'node hardware profile mismatch',
          error_code: 'OTA_GATE_HARDWARE_UNKNOWN',
          data: {
            reasons: ['OTA_GATE_HARDWARE_UNKNOWN'],
            node_hw: { profile: 'c6-n8', hw_source: 'mismatch' },
            firmware: { profile: 'c6-n8' },
            forceable: false,
            fix: '',
          },
        },
      },
    })
    const wrapper = await openForm()
    await wrapper.find('[data-testid="ota-start"]').trigger('click')
    await flushPromises()
    expect(mocks.startOTA).toHaveBeenCalledTimes(1)
    const fields = wrapper.find('[data-testid="ota-gate-fields"]')
    expect(fields.exists()).toBe(true)
    expect(fields.text()).toContain('节点档位：c6-n8')
    expect(fields.text()).toContain('档位不一致')
    expect(fields.text()).toContain('固件档位：c6-n8')
    const hint = wrapper.find('[data-testid="ota-gate-hardware-hint"]')
    expect(hint.text()).toContain('档位与运行探测不一致，需现场重刷')
    expect(wrapper.find('.gate-fix').exists()).toBe(false)
    expect(wrapper.find('[data-testid="ota-force-toggle"]').exists()).toBe(false)
    expect(wrapper.find('[data-testid="ota-start"]').attributes('disabled')).toBeDefined()
    expect(mocks.feedback.warning).toHaveBeenCalledWith('该固件与节点不兼容，已阻止升级')
  })

  it('兼容旧字段（node_hw.chip/flash_mb/psram 与 firmware.model_key），可执行 fix 才渲染命令块', async () => {
    mocks.firmwareStore.list = [fw({ id: 2, recommended: true, profile: 'esp32c6-n8' })]
    mocks.startOTA.mockRejectedValue({
      response: {
        data: {
          code: 409,
          message: 'chip mismatch',
          data: {
            reasons: ['OTA_GATE_MODEL_MISMATCH'],
            node_hw: { chip: 'esp32c6', flash_mb: 8, psram: 'no' },
            firmware: { model_key: 'esp32c6-n8' },
            forceable: false,
            fix: 'ehomectl node hw set --id NODE-1 --profile c6-n8',
          },
        },
      },
    })
    const wrapper = await openForm()
    await wrapper.find('[data-testid="ota-start"]').trigger('click')
    await flushPromises()
    const fields = wrapper.find('[data-testid="ota-gate-fields"]').text()
    expect(fields).toContain('esp32c6 / 8MB / PSRAM no')
    expect(fields).toContain('固件档位：esp32c6-n8')
    const fix = wrapper.find('.gate-fix')
    expect(fix.exists()).toBe(true)
    expect(fix.text()).toContain('按命令更正后重试')
    expect(fix.find('code').text()).toBe('ehomectl node hw set --id NODE-1 --profile c6-n8')
  })

  it('fix 非 CLI 命令时不渲染命令块（只识别可执行修复）', async () => {
    mocks.firmwareStore.list = [fw({ id: 2, recommended: true })]
    mocks.startOTA.mockRejectedValue({
      response: {
        data: {
          code: 409,
          message: 'mismatch',
          data: {
            reasons: ['OTA_GATE_HARDWARE_UNKNOWN'],
            node_hw: { profile: 'c6-n8', hw_source: 'unknown' },
            firmware: { profile: 'c6-n8' },
            forceable: false,
            fix: '请现场确认档位',
          },
        },
      },
    })
    const wrapper = await openForm()
    await wrapper.find('[data-testid="ota-start"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('.gate-fix').exists()).toBe(false)
  })
})

describe('OTAForm · 成功日志文案', () => {
  it('升级成功日志改为设备已重启并上报新版本，不再写等待设备重启', async () => {
    vi.useFakeTimers()
    try {
      mocks.firmwareStore.list = [fw({ id: 2, recommended: true })]
      mocks.startOTA.mockResolvedValue({ ota_record_id: 9, status: 'pending' })
      mocks.getOTAProgress.mockResolvedValue({ id: 9, status: 'success', progress: 100, created_at: '2026-12-01T00:00:00Z' })
      const wrapper = await openForm()
      const clickPromise = wrapper.find('[data-testid="ota-start"]').trigger('click')
      await vi.advanceTimersByTimeAsync(0)
      await clickPromise
      await flushPromises()
      await vi.advanceTimersByTimeAsync(2000)
      await flushPromises()
      expect(wrapper.text()).toContain('设备已重启并上报新版本')
      expect(wrapper.text()).not.toContain('等待设备重启')
      expect(wrapper.find('[data-testid="ota-start"]').text()).toContain('已完成')
    } finally {
      vi.useRealTimers()
    }
  })
})
