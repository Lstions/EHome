import { beforeEach, describe, expect, it, vi } from 'vitest'
import { flushPromises, mount } from '@vue/test-utils'
import BluetoothManage from '../BluetoothManage.vue'
import FirmwareUpgrade from '../components/FirmwareUpgrade.vue'
import { fromHex, type BleDiagnostic } from '@/services/ble'

/**
 * 蓝牙本地管理页（Web Bluetooth）门禁。
 *
 * 真机 BLE 无法在 CI 跑，页面测试锁定的是**不能靠真机才发现**的部分：
 *   · 不支持环境（iOS/非 HTTPS）给出明确原因与替代路径，连接按钮禁用；
 *   · 连接前/握手时通过 GET /api/v1/nodes/:id/ble-auth-key 取密钥，非法/失败收敛为 api-error；
 *   · 连接、握手、状态/设备信息/链路信息渲染与操作确认（恢复出厂二次确认）。
 * 协议编解码/分片/HMAC 由 services/ble/__tests__ 逐字节覆盖。
 */

const { mockGet, mockNodeDetail, mockDetectEnvironment, mockCreateBleClient, mockFeedback, mockClientRef, mockRoute, mockPush } = vi.hoisted(() => {
  const ref: { current: any } = { current: null }
  const route = { params: { id: 'node-1' }, query: {}, path: '/node/node-1/ble' }
  return {
    mockGet: vi.fn(),
    mockNodeDetail: vi.fn(),
    mockDetectEnvironment: vi.fn(),
    mockCreateBleClient: vi.fn((options: unknown) => {
      const client = ref.current
      client.__options = options
      return client
    }),
    mockClientRef: ref,
    mockRoute: route,
    mockPush: vi.fn(),
    mockFeedback: {
      success: vi.fn(),
      error: vi.fn(),
      warning: vi.fn(),
      info: vi.fn(),
      confirmDanger: vi.fn((_message: string, _options?: unknown) => Promise.resolve(true)),
    },
  }
})

vi.mock('vue-router', () => ({
  useRoute: () => mockRoute,
  useRouter: () => ({ push: mockPush }),
}))

vi.mock('@/api/nodeBleAuthKey', () => ({
  nodeBleAuthKeyApi: { get: mockGet },
  isBleAuthKeyHex: (value: unknown) => typeof value === 'string' && /^[0-9a-f]{32}$/i.test(value),
}))
// 数字 DB id 解析真实 node_id 用节点详情接口（openReprovisionDialog）。
vi.mock('@/api/node', () => ({ nodeApi: { getDetail: mockNodeDetail } }))

vi.mock('@/utils/feedback', () => ({ default: mockFeedback }))

// 档位目录：页面展示芯片平台/硬件档位与 FirmwareUpgrade 预检都从这里取（不写死档位表）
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

// 只替换环境探测与客户端工厂；协议常量/BleError/fromHex/encodeCertBundle 用真实实现。
vi.mock('@/services/ble', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/services/ble')>()
  return {
    ...actual,
    detectBleEnvironment: () => mockDetectEnvironment(),
    createBleClient: (options: unknown) => mockCreateBleClient(options),
  }
})

const KEY_HEX = '00112233445566778899aabbccddeeff'
const SUPPORTED_ENV = { supported: true, secureContext: true, ios: false, reason: null }

const INFO = {
  nodeId: 'node-1',
  hwModel: 'c6-n8',
  hwProfile: 'c6-n8',
  fwVersion: '2.9.0',
  fwElfSha256: 'e'.repeat(64),
  uptimeSec: 3660,
  wifiState: 2,
  linkState: 1,
  certActiveSlot: 1,
  certEpoch: 3,
  nvsFreeEntries: 50,
}
const STATUS = {
  freeHeap: 120000,
  minHeap: 90000,
  lastError: 0,
  wifiRssi: -55,
  linkConnected: true,
}

function createFakeClient(): any {
  const client: any = {
    isAuthenticated: false,
    state: 'idle',
    deviceName: 'EHome-node-1',
    nodeId: 'node-1',
    fragmentBytes: 20,
    onStateChange: null as null | ((state: string, detail?: string) => void),
    onDiagnostic: null as null | ((diagnostic: BleDiagnostic) => void),
    onCertProgress: null,
    connect: vi.fn(async () => {
      client.onStateChange?.('requesting')
      client.onStateChange?.('connecting')
      client.isAuthenticated = true
      client.onStateChange?.('connected')
    }),
    disconnect: vi.fn(() => {
      client.isAuthenticated = false
      client.onStateChange?.('disconnected')
    }),
    getInfo: vi.fn(async () => INFO),
    getStatus: vi.fn(async () => STATUS),
    getLinkConfig: vi.fn(async () => ({
      host: 'ehome.example.com',
      port: 8883,
      source: 1,
    })),
    wifiScan: vi.fn(async () => ({
      count: 1,
      aps: [{ ssid: 'ap-one', rssi: -45, authMode: 3 }],
    })),
    wifiSet: vi.fn(async () => {}),
    setLinkConfig: vi.fn(async () => ({ applied: true })),
    pushCertificate: vi.fn(async () => ({ activeSlot: 1, epoch: 4 })),
    reboot: vi.fn(async () => {}),
    factoryReset: vi.fn(async () => {}),
  }
  return client
}

function mountPage() {
  return mount(BluetoothManage, {
    global: {
      stubs: {
        PageHeader: { template: '<div class="page-header-stub" />' },
        NodeProvisioningDialog: {
          name: 'NodeProvisioningDialog',
          props: ['modelValue', 'mode', 'nodeId'],
          emits: ['update:modelValue', 'reprovisioned'],
          template: '<div data-test="np-dialog-stub" />',
        },
      },
    },
  })
}

async function connectPage(wrapper: ReturnType<typeof mountPage>): Promise<any> {
  await wrapper.find('[data-test="ble-connect"]').trigger('click')
  await flushPromises()
  return mockClientRef.current
}

beforeEach(() => {
  vi.clearAllMocks()
  mockGet.mockReset()
  mockGet.mockResolvedValue({ node_id: 'node-1', ble_auth_key: KEY_HEX })
  mockNodeDetail.mockReset()
  mockNodeDetail.mockResolvedValue({ node_id: 'node-1' })
  mockRoute.params.id = 'node-1'
  mockRoute.path = '/node/node-1/ble'
  mockDetectEnvironment.mockReturnValue(SUPPORTED_ENV)
  mockFeedback.confirmDanger.mockReset()
  mockFeedback.confirmDanger.mockResolvedValue(true)
  mockClientRef.current = createFakeClient()
})

describe('蓝牙本地管理页 — 环境与密钥', () => {
  it('不支持 Web Bluetooth 的环境给出 HTTPS/iOS 原因并禁用连接', () => {
    mockDetectEnvironment.mockReturnValue({
      supported: false,
      secureContext: false,
      ios: true,
      reason: 'Web Bluetooth 只能在 HTTPS 安全上下文中使用；iOS 请使用 App',
    })
    const wrapper = mountPage()
    const alert = wrapper.find('[data-test="ble-unsupported"]')
    expect(alert.exists()).toBe(true)
    expect(alert.text()).toContain('HTTPS')
    expect(alert.text()).toContain('iOS')
    expect(wrapper.find('[data-test="ble-https-note"]').exists()).toBe(false)
    const button = wrapper.find('[data-test="ble-connect"]')
    expect(button.attributes('disabled')).toBeDefined()
  })

  it('连接时取 BLE 鉴权密钥，并渲染设备信息/状态/服务器连接信息', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)

    expect(mockCreateBleClient).toHaveBeenCalledTimes(1)
    const options = mockCreateBleClient.mock.calls[0][0] as any
    expect(options.nodeId).toBe('node-1')
    expect(typeof options.authKeyProvider).toBe('function')

    const material = await options.authKeyProvider('node-1')
    expect(mockGet).toHaveBeenCalledWith('node-1')
    expect([...material.key]).toEqual([...fromHex(KEY_HEX)])
    expect(material.nodeId).toBe('node-1')

    expect(client.connect).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="ble-state"]').text()).toBe('已连接')
    const infoCard = wrapper.find('[data-test="ble-info-card"]').text()
    expect(infoCard).toContain('c6-n8')
    expect(infoCard).toContain('2.9.0')
    expect(infoCard).toContain('芯片平台')
    expect(infoCard).toContain('ESP32-C6')
    expect(infoCard).toContain('硬件档位')
    expect(infoCard).not.toContain('硬件型号')
    expect(wrapper.find('[data-test="ble-hw-profile"]').text()).toBe('c6-n8')
    expect(wrapper.find('[data-test="ble-chip-platform"]').text()).toBe('ESP32-C6')
    expect(wrapper.find('[data-test="ble-fw-elf-sha256"]').text()).toBe('e'.repeat(64))
    // 传给 FirmwareUpgrade 的旧固件门控字段（hwProfile/fwVersion/fwElfSha256）
    const upgrade = wrapper.findComponent(FirmwareUpgrade)
    expect(upgrade.props('hwProfile')).toBe('c6-n8')
    expect(upgrade.props('fwVersion')).toBe('2.9.0')
    expect(upgrade.props('fwElfSha256')).toBe('e'.repeat(64))
    expect(wrapper.find('[data-test="ble-status-card"]').text()).toContain('-55 dBm')
    expect(wrapper.find('[data-test="ble-link-source"]').text()).toContain('NVS 覆盖值')
    expect((wrapper.find('#ble-link-host').element as HTMLInputElement).value).toBe('ehome.example.com')
    expect(wrapper.find('[data-test="ble-cert-card"]').exists()).toBe(true)
  })

  it('纯 PSK 固件未上报证书槽字段时隐藏证书槽与证书推送入口', async () => {
    const client = createFakeClient()
    client.getInfo = vi.fn(async () => ({
      ...INFO,
      certActiveSlot: undefined,
      certEpoch: undefined,
    }))
    mockClientRef.current = client
    const wrapper = mountPage()
    await connectPage(wrapper)

    const infoCard = wrapper.find('[data-test="ble-info-card"]').text()
    expect(infoCard).toContain('c6-n8')
    expect(infoCard).not.toContain('证书槽')
    expect(wrapper.find('[data-test="ble-cert-card"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="ble-push-cert"]').exists()).toBe(false)
  })

  it('后端返回非法密钥 / 请求失败时都收敛为 api-error（不拿坏密钥握手）', async () => {
    const wrapper = mountPage()
    await connectPage(wrapper)
    const options = mockCreateBleClient.mock.calls[0][0] as any

    mockGet.mockResolvedValueOnce({ node_id: 'node-1', ble_auth_key: 'not-hex' })
    await expect(options.authKeyProvider('node-1')).rejects.toMatchObject({ code: 'api-error' })

    mockGet.mockRejectedValueOnce(new Error('403 Forbidden'))
    await expect(options.authKeyProvider('node-1')).rejects.toMatchObject({
      code: 'api-error',
      message: expect.stringContaining('获取 BLE 鉴权密钥失败'),
    })
  })

  it('路由参数仅用于请求 API；握手身份用响应 data.node_id，缺省时不伪造', async () => {
    // 路由参数是数字 DB id，后端返回真实设备 node_id。
    mockRoute.params.id = '12'
    mockRoute.path = '/node/12/ble'
    mockGet.mockResolvedValue({ node_id: 'node-real-abc', ble_auth_key: KEY_HEX })
    const wrapper = mountPage()
    await connectPage(wrapper)
    const options = mockCreateBleClient.mock.calls[0][0] as any
    expect(options.nodeId).toBe('12')

    const material = await options.authKeyProvider('12')
    expect(mockGet).toHaveBeenCalledWith('12')
    expect([...material.key]).toEqual([...fromHex(KEY_HEX)])
    expect(material.nodeId).toBe('node-real-abc')

    // 后端未返回 node_id：交给客户端退回设备广播完整 node_id，而不是路由参数。
    mockGet.mockResolvedValueOnce({ ble_auth_key: KEY_HEX })
    const fallback = await options.authKeyProvider('12')
    expect(fallback.nodeId).toBeUndefined()

    // node_id 形态非法 / 空白：明确 api-error。
    mockGet.mockResolvedValueOnce({ node_id: 12, ble_auth_key: KEY_HEX })
    await expect(options.authKeyProvider('12')).rejects.toMatchObject({ code: 'api-error' })
    mockGet.mockResolvedValueOnce({ node_id: '   ', ble_auth_key: KEY_HEX })
    await expect(options.authKeyProvider('12')).rejects.toMatchObject({ code: 'api-error' })
  })
})

describe('蓝牙本地管理页 — 管理操作', () => {
  it('WiFi 扫描/保存与服务器地址保存都调用客户端', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)

    await wrapper.find('[data-test="ble-wifi-scan"]').trigger('click')
    await flushPromises()
    expect(client.wifiScan).toHaveBeenCalledTimes(1)
    expect(wrapper.find('#ble-wifi-ap').exists()).toBe(true)

    await wrapper.find('#ble-wifi-ssid').setValue('MyWiFi')
    await wrapper.find('#ble-wifi-password').setValue('secret123')
    await wrapper.find('[data-test="ble-wifi-save"]').trigger('click')
    await flushPromises()
    expect(client.wifiSet).toHaveBeenCalledWith('MyWiFi', 'secret123')

    await wrapper.find('#ble-link-host').setValue('ehome2.example.com')
    await wrapper.find('#ble-link-port').setValue('8884')
    await wrapper.find('[data-test="ble-link-save"]').trigger('click')
    await flushPromises()
    expect(client.setLinkConfig).toHaveBeenCalledWith('ehome2.example.com', '8884')
    expect(mockFeedback.success).toHaveBeenCalledWith(
      expect.stringContaining('服务器地址已保存'),
    )
  })

  it('恢复出厂必须经过确认；取消确认时不下发命令', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)

    await wrapper.find('[data-test="ble-factory-reset"]').trigger('click')
    await flushPromises()
    expect(mockFeedback.confirmDanger).toHaveBeenCalledTimes(1)
    expect(mockFeedback.confirmDanger.mock.calls[0][0]).toContain('BLE 鉴权密钥')
    expect(mockFeedback.confirmDanger.mock.calls[0][0]).toContain('重新配网')
    expect(mockFeedback.confirmDanger.mock.calls[0][0]).toContain('链路 PSK')
    expect(mockFeedback.confirmDanger.mock.calls[0][0]).not.toContain('待蓝牙配网')
    expect(mockFeedback.confirmDanger.mock.calls[0][0]).not.toContain('设备接入')
    expect(mockFeedback.confirmDanger.mock.calls[0][0]).not.toContain('保留 BLE 鉴权密钥')
    expect(client.factoryReset).toHaveBeenCalledTimes(1)

    mockFeedback.confirmDanger.mockResolvedValueOnce(false)
    await wrapper.find('[data-test="ble-factory-reset"]').trigger('click')
    await flushPromises()
    expect(client.factoryReset).toHaveBeenCalledTimes(1)
  })

  it('提供已配置节点「重新配网」入口：在本页打开 NodeProvisioningDialog(reprovision) 并传入解析后的 node_id', async () => {
    const wrapper = mountPage()
    const button = wrapper.find('[data-test="ble-reprovision-entry"]')
    expect(button.exists()).toBe(true)
    expect(button.text()).toContain('重新配网')
    expect(wrapper.findComponent({ name: 'NodeProvisioningDialog' }).props('modelValue')).toBe(false)
    await button.trigger('click')
    await flushPromises()
    const dialog = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(dialog.props('modelValue')).toBe(true)
    expect(dialog.props('mode')).toBe('reprovision')
    expect(dialog.props('nodeId')).toBe('node-1')
    expect(mockPush).not.toHaveBeenCalled()
  })

  it('打开「重新配网」弹窗前静默断开并复位本页已有 BLE 连接（不弹 info）', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)
    expect(wrapper.find('[data-test="ble-state"]').text()).toBe('已连接')
    expect(wrapper.find('[data-test="ble-info-card"]').text()).toContain('c6-n8')
    expect(wrapper.find('[data-test="ble-link-source"]').exists()).toBe(true)

    await wrapper.find('[data-test="ble-reprovision-entry"]').trigger('click')
    await flushPromises()

    expect(client.disconnect).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="ble-state"]').text()).toBe('已断开')
    expect(wrapper.find('[data-test="ble-info-card"]').text()).not.toContain('c6-n8')
    expect(wrapper.find('[data-test="ble-link-source"]').exists()).toBe(false)
    expect(mockFeedback.info).not.toHaveBeenCalled()
    const dialog = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(dialog.props('modelValue')).toBe(true)
    expect(dialog.props('mode')).toBe('reprovision')
    expect(dialog.props('nodeId')).toBe('node-1')
  })

  it('其它 BLE 操作进行中时「重新配网」按钮禁用且不打开弹窗', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)
    let releaseSave!: () => void
    client.wifiSet = vi.fn(
      () =>
        new Promise<void>((resolve) => {
          releaseSave = resolve
        }),
    )
    await wrapper.find('#ble-wifi-ssid').setValue('MyWiFi')
    await wrapper.find('[data-test="ble-wifi-save"]').trigger('click')
    await flushPromises()
    const entry = wrapper.find('[data-test="ble-reprovision-entry"]')
    expect(entry.attributes('disabled')).toBeDefined()
    await entry.trigger('click')
    await flushPromises()
    expect(mockNodeDetail).not.toHaveBeenCalled()
    expect(wrapper.findComponent({ name: 'NodeProvisioningDialog' }).props('modelValue')).toBe(false)
    releaseSave()
    await flushPromises()
    expect(entry.attributes('disabled')).toBeUndefined()
  })

  it('数字 DB id 打开重新配网弹窗：通过节点详情解析真实 node_id，不把数字 id 当 node_id', async () => {
    mockRoute.params.id = '12'
    mockRoute.path = '/node/12/ble'
    mockNodeDetail.mockResolvedValueOnce({ node_id: 'F0F5BD02F35C' })
    const wrapper = mountPage()
    await wrapper.find('[data-test="ble-reprovision-entry"]').trigger('click')
    await flushPromises()
    expect(mockNodeDetail).toHaveBeenCalledWith('12')
    const dialog = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(dialog.props('modelValue')).toBe(true)
    expect(dialog.props('mode')).toBe('reprovision')
    expect(dialog.props('nodeId')).toBe('F0F5BD02F35C')
  })

  it('已连接设备优先用握手/设备信息里的真实 node_id（数字路由参数不会透传）', async () => {
    mockRoute.params.id = '12'
    mockRoute.path = '/node/12/ble'
    mockGet.mockResolvedValue({ node_id: 'node-real-abc', ble_auth_key: KEY_HEX })
    const client = createFakeClient()
    client.nodeId = 'node-real-abc'
    mockClientRef.current = client
    const wrapper = mountPage()
    await connectPage(wrapper)
    await wrapper.find('[data-test="ble-reprovision-entry"]').trigger('click')
    await flushPromises()
    expect(mockNodeDetail).not.toHaveBeenCalled()
    const dialog = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(dialog.props('modelValue')).toBe(true)
    expect(dialog.props('nodeId')).toBe('node-real-abc')
  })

  it('无法解析真实 node_id（节点详情失败/缺 node_id）：禁止打开弹窗并提示', async () => {
    mockRoute.params.id = '12'
    mockRoute.path = '/node/12/ble'
    mockNodeDetail.mockRejectedValueOnce(new Error('404'))
    const wrapper = mountPage()
    await wrapper.find('[data-test="ble-reprovision-entry"]').trigger('click')
    await flushPromises()
    const dialog = wrapper.findComponent({ name: 'NodeProvisioningDialog' })
    expect(dialog.props('modelValue')).toBe(false)
    expect(mockFeedback.warning).toHaveBeenCalledWith(expect.stringContaining('无法解析真实 node_id'))
  })

  it('断开连接会清空已展示的数据', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)
    expect(wrapper.find('[data-test="ble-info-card"]').text()).toContain('c6-n8')

    await wrapper.find('[data-test="ble-disconnect"]').trigger('click')
    await flushPromises()
    expect(client.disconnect).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="ble-info-card"]').text()).not.toContain('c6-n8')
    expect(wrapper.find('[data-test="ble-state"]').text()).toBe('已断开')
  })
})

describe('蓝牙本地管理页 — BLE OTA 入口与升级锁', () => {
  it('挂载固件升级入口；升级期间禁用 WiFi/服务器地址/证书/恢复出厂/重启等操作，结束后恢复', async () => {
    const wrapper = mountPage()
    const client = await connectPage(wrapper)
    expect(wrapper.find('[data-test="ble-ota-card"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="ble-ota-panel"]').exists()).toBe(true)
    const upgrade = wrapper.findComponent(FirmwareUpgrade)
    expect(upgrade.exists()).toBe(true)

    upgrade.vm.$emit('upgrading', true)
    await flushPromises()
    expect(wrapper.find('[data-test="ble-ota-lock"]').exists()).toBe(true)
    for (const selector of [
      'ble-connect',
      'ble-disconnect',
      'ble-refresh-info',
      'ble-refresh-status',
      'ble-refresh-link',
      'ble-wifi-scan',
      'ble-wifi-save',
      'ble-link-save',
      'ble-push-cert',
      'ble-reboot',
      'ble-factory-reset',
      'ble-reprovision-entry',
    ]) {
      expect(wrapper.find(`[data-test="${selector}"]`).attributes('disabled')).toBeDefined()
    }
    expect(wrapper.find('#ble-link-host').attributes('disabled')).toBeDefined()
    expect(wrapper.find('#ble-wifi-ssid').attributes('disabled')).toBeDefined()

    // 处理器也有保护：即使按钮事件被触发也不会发送管理命令/确认框
    await wrapper.find('[data-test="ble-factory-reset"]').trigger('click')
    await wrapper.find('[data-test="ble-wifi-save"]').trigger('click')
    await wrapper.find('[data-test="ble-link-save"]').trigger('click')
    await wrapper.find('[data-test="ble-disconnect"]').trigger('click')
    await flushPromises()
    expect(client.factoryReset).not.toHaveBeenCalled()
    expect(client.wifiSet).not.toHaveBeenCalled()
    expect(client.setLinkConfig).not.toHaveBeenCalled()
    expect(client.disconnect).not.toHaveBeenCalled()
    expect(mockFeedback.confirmDanger).not.toHaveBeenCalled()

    upgrade.vm.$emit('upgrading', false)
    await flushPromises()
    expect(wrapper.find('[data-test="ble-ota-lock"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="ble-wifi-save"]').attributes('disabled')).toBeUndefined()
    expect(wrapper.find('[data-test="ble-link-save"]').attributes('disabled')).toBeUndefined()
    expect(wrapper.find('[data-test="ble-factory-reset"]').attributes('disabled')).toBeUndefined()
    expect(wrapper.find('#ble-link-host').attributes('disabled')).toBeUndefined()
  })
})

describe('蓝牙本地管理页 — 连接重试与诊断状态', () => {
  it('连接重试时状态栏显示当前阶段/重试进度，且不刷错误 toast', async () => {
    let resolveConnect: (() => void) | undefined
    const client = createFakeClient()
    client.connect = vi.fn(
      () =>
        new Promise<void>((resolve) => {
          resolveConnect = () => {
            client.isAuthenticated = true
            client.onStateChange?.('connected')
            resolve()
          }
        }),
    )
    mockClientRef.current = client
    const wrapper = mountPage()
    await wrapper.find('[data-test="ble-connect"]').trigger('click')
    await flushPromises()

    // 第 1 次尝试失败 → 进入退避重试：只更新状态栏，不弹错误 toast
    client.onStateChange?.('connecting', '第 1/3 次尝试失败：GATT 连接失败；500ms 后重试')
    client.onDiagnostic?.({
      stage: 'retry',
      attempt: 1,
      elapsedMs: 520,
      message: '第 1/3 次尝试失败：GATT 连接失败；500ms 后重试',
    })
    await flushPromises()
    const retryLine = wrapper.find('[data-test="ble-diagnostic"]')
    expect(retryLine.exists()).toBe(true)
    expect(retryLine.text()).toContain('重试中')
    expect(retryLine.text()).toContain('第 1/3 次尝试失败')
    expect(mockFeedback.error).not.toHaveBeenCalled()

    // 第 2 次尝试进入握手阶段
    client.onDiagnostic?.({ stage: 'handshake', attempt: 2, elapsedMs: 900 })
    await flushPromises()
    const stageLine = wrapper.find('[data-test="ble-diagnostic"]')
    expect(stageLine.text()).toContain('当前阶段：握手鉴权')
    expect(stageLine.text()).toContain('第 2/3 次尝试')
    expect(mockFeedback.error).not.toHaveBeenCalled()

    // 最终成功：清除阶段提示，只提示一次成功
    resolveConnect?.()
    await flushPromises()
    expect(wrapper.find('[data-test="ble-state"]').text()).toBe('已连接')
    expect(wrapper.find('[data-test="ble-diagnostic"]').exists()).toBe(false)
    expect(mockFeedback.success).toHaveBeenCalledWith('蓝牙连接与握手完成')
    expect(mockFeedback.error).not.toHaveBeenCalled()
  })

  it('最终连接失败时显示已尝试次数与最后原因，并清理诊断阶段提示', async () => {
    const client = createFakeClient()
    client.connect = vi.fn(async () => {
      client.onDiagnostic?.({
        stage: 'retry',
        attempt: 2,
        elapsedMs: 1520,
        message: '第 2/3 次尝试失败：GATT 连接失败；1000ms 后重试',
      })
      throw new Error('蓝牙连接失败（已尝试 3 次，最后原因：GATT 连接失败）')
    })
    mockClientRef.current = client
    const wrapper = mountPage()
    await wrapper.find('[data-test="ble-connect"]').trigger('click')
    await flushPromises()
    expect(mockFeedback.error).toHaveBeenCalledWith(
      '连接蓝牙设备失败：蓝牙连接失败（已尝试 3 次，最后原因：GATT 连接失败）',
    )
    expect(wrapper.find('[data-test="ble-last-error"]').text()).toContain('已尝试 3 次')
    expect(wrapper.find('[data-test="ble-diagnostic"]').exists()).toBe(false)
    expect(client.isAuthenticated).toBe(false)
  })
})
