import { beforeEach, describe, expect, it, vi } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { useDeviceProfileStore } from '../deviceProfile'
import { clearSessionCaches } from '@/utils/sessionCache'

const { mockList } = vi.hoisted(() => ({ mockList: vi.fn() }))
vi.mock('@/api/deviceProfile', () => ({ deviceProfileApi: { list: mockList } }))

const PROFILES = [
  { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
  { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
]

describe('deviceProfile store（会话内缓存与失败状态）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('加载成功：缓存目录，catalogReady=true，重复 ensureLoaded 不再请求', async () => {
    mockList.mockResolvedValue(PROFILES)
    const store = useDeviceProfileStore()
    expect(store.catalogReady).toBe(false)
    await store.ensureLoaded()
    expect(mockList).toHaveBeenCalledTimes(1)
    expect(store.profiles).toEqual(PROFILES)
    expect(store.loaded).toBe(true)
    expect(store.error).toBe('')
    expect(store.catalogReady).toBe(true)
    expect(store.findProfile('c6-n8')?.chip).toBe('esp32c6')
    await store.ensureLoaded()
    expect(mockList).toHaveBeenCalledTimes(1)
  })

  it('加载失败：记录错误并禁用目录（catalogReady=false），ensureLoaded 不自动重试，retry 重新加载', async () => {
    mockList.mockRejectedValueOnce(new Error('Request failed with status code 404'))
    const store = useDeviceProfileStore()
    await store.ensureLoaded()
    expect(store.profiles).toEqual([])
    expect(store.error).toContain('档位目录加载失败')
    expect(store.error).toContain('404')
    expect(store.loading).toBe(false)
    expect(store.catalogReady).toBe(false)
    // 失败后页面再次挂载不反复打请求（用户显式重试才重发）
    await store.ensureLoaded()
    expect(mockList).toHaveBeenCalledTimes(1)

    mockList.mockResolvedValueOnce(PROFILES)
    await store.retry()
    expect(mockList).toHaveBeenCalledTimes(2)
    expect(store.error).toBe('')
    expect(store.catalogReady).toBe(true)
    expect(store.profiles).toHaveLength(2)
  })

  it('空目录按失败处理（不渲染空下拉）', async () => {
    mockList.mockResolvedValueOnce([])
    const store = useDeviceProfileStore()
    await store.ensureLoaded()
    expect(store.error).toBe('档位目录为空')
    expect(store.catalogReady).toBe(false)
  })

  it('并发 ensureLoaded 共享同一请求；force 重新加载', async () => {
    let resolve!: (value: unknown) => void
    mockList.mockImplementationOnce(() => new Promise(r => { resolve = r }))
    const store = useDeviceProfileStore()
    const first = store.ensureLoaded()
    const second = store.ensureLoaded()
    expect(mockList).toHaveBeenCalledTimes(1)
    resolve(PROFILES)
    await Promise.all([first, second])
    expect(store.profiles).toHaveLength(2)

    mockList.mockResolvedValueOnce(PROFILES.slice(0, 1))
    await store.load(true)
    expect(mockList).toHaveBeenCalledTimes(2)
    expect(store.profiles).toHaveLength(1)
  })

  it('clearSessionCaches（登录/登出）会清空目录会话缓存', async () => {
    mockList.mockResolvedValue(PROFILES)
    const store = useDeviceProfileStore()
    await store.ensureLoaded()
    expect(store.catalogReady).toBe(true)
    clearSessionCaches()
    expect(store.profiles).toEqual([])
    expect(store.loaded).toBe(false)
  })

  it('clearCache 清空状态；会话切换前在途响应不写回', async () => {
    let resolve!: (value: unknown) => void
    mockList.mockImplementationOnce(() => new Promise(r => { resolve = r }))
    const store = useDeviceProfileStore()
    const pending = store.load()
    store.clearCache()
    resolve(PROFILES)
    await pending
    expect(store.profiles).toEqual([])
    expect(store.loaded).toBe(false)
    expect(store.loading).toBe(false)
    expect(store.error).toBe('')
  })
})
