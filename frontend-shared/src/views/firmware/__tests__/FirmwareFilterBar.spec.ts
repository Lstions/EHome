import { beforeEach, describe, expect, it, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { reactive } from 'vue'
import FirmwareFilterBar from '../components/FirmwareFilterBar.vue'
import { createFirmwareFilters } from '../firmwarePage'

const mocks = vi.hoisted(() => ({
  state: {
    profiles: [] as any[],
    catalogReady: true,
    loading: false,
    error: '',
    ensureLoaded: vi.fn(() => Promise.resolve()),
    retry: vi.fn(() => Promise.resolve()),
  },
}))

vi.mock('@/stores/deviceProfile', () => ({ useDeviceProfileStore: () => mocks.state }))

const PROFILES = [
  { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
  { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
]

beforeEach(() => {
  vi.clearAllMocks()
  mocks.state.profiles = [...PROFILES]
  mocks.state.catalogReady = true
  mocks.state.loading = false
  mocks.state.error = ''
})

describe('FirmwareFilterBar（档位/渠道/关键词/包含已撤回）', () => {
  it('档位下拉选项来自目录接口；不再渲染 chip / Flash 筛选', async () => {
    const filters = reactive(createFirmwareFilters())
    const wrapper = mount(FirmwareFilterBar, { props: { filters } })
    await flushPromises()
    expect(mocks.state.ensureLoaded).toHaveBeenCalled()
    const text = wrapper.text()
    expect(text).toContain('硬件档位')
    expect(text).not.toContain('chip')
    expect(text).not.toContain('Flash')
    const select = wrapper.find('.firmware-filter-form select')
    expect(select.attributes('disabled')).toBeUndefined()
    const options = wrapper.findAll('.firmware-filter-form option').map(o => o.text())
    expect(options).toContain('c6-n8 · ESP32-C6 8MB')
    expect(options).toContain('s3p-n16 · ESP32-S3 16MB + PSRAM')
    // 选择档位触发 search 事件（由父页按 filters.profile 组装参数）
    await select.setValue('s3p-n16')
    expect(filters.profile).toBe('s3p-n16')
    expect(wrapper.emitted('search')).toBeTruthy()
  })

  it('档位目录加载失败：下拉禁用 + 错误提示 + 重试入口（不是空下拉）', async () => {
    mocks.state.profiles = []
    mocks.state.catalogReady = false
    mocks.state.error = '档位目录加载失败：Request failed with status code 404'
    const filters = reactive(createFirmwareFilters())
    const wrapper = mount(FirmwareFilterBar, { props: { filters } })
    await flushPromises()
    const select = wrapper.find('.firmware-filter-form select')
    expect(select.attributes('disabled')).toBeDefined()
    const errorBox = wrapper.find('[data-testid="firmware-profile-catalog-error"]')
    expect(errorBox.exists()).toBe(true)
    expect(errorBox.text()).toContain('档位目录加载失败')
    const retry = wrapper.findAll('button').find(b => b.text().includes('重试'))
    expect(retry).toBeTruthy()
    await retry!.trigger('click')
    expect(mocks.state.retry).toHaveBeenCalled()
  })

  it('重置清空档位/渠道/关键词并触发 reset', async () => {
    const filters = reactive({ ...createFirmwareFilters(), profile: 'c6-n8', channel: 'stable', q: 'abc', node_id: 'N1' })
    const wrapper = mount(FirmwareFilterBar, { props: { filters } })
    await flushPromises()
    const reset = wrapper.findAll('button').find(b => b.text().includes('重置'))
    await reset!.trigger('click')
    expect(filters.profile).toBe('')
    expect(filters.channel).toBe('')
    expect(filters.q).toBe('')
    expect(filters.node_id).toBe('')
    expect(wrapper.emitted('reset')).toBeTruthy()
  })
})
