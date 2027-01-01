import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { flushPromises, mount, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import NodeProvisioningDialog from '../NodeProvisioningDialog.vue'
import { NODE_ONLINE_TIMEOUT_MS } from '../../../composables/useNodeProvisioning'
import { BleError, fromHex } from '@/services/ble'

const {
  mockGetDefaults,
  mockLookup,
  mockCreateSession,
  mockReleaseSession,
  mockNodeBundle,
  mockSession,
  mockCreateProvisioningSession,
  mockDetectEnvironment,
  mockFeedback,
  mockPush,
  sessionState,
} = vi.hoisted(() => {
  const sessionState = { selectedName: null as string | null }
  const mockSession = {
    pickDevice: vi.fn(),
    provision: vi.fn(),
    disconnect: vi.fn(),
    isSelectedForNode: vi.fn((nodeId: string) => sessionState.selectedName === `EHome-${nodeId}`),
  }
  return {
    mockGetDefaults: vi.fn(),
    mockLookup: vi.fn(),
    mockCreateSession: vi.fn(),
    mockReleaseSession: vi.fn(),
    mockNodeBundle: vi.fn(),
    mockSession,
    mockCreateProvisioningSession: vi.fn(() => mockSession),
    mockDetectEnvironment: vi.fn(),
    mockFeedback: { success: vi.fn(), error: vi.fn(), warning: vi.fn(), info: vi.fn() },
    mockPush: vi.fn(),
    sessionState,
  }
})

vi.mock('@/api/deviceProvisioning', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/deviceProvisioning')>()
  return {
    ...actual,
    deviceProvisioningApi: {
      getDefaults: mockGetDefaults,
      lookup: mockLookup,
      createSession: mockCreateSession,
      releaseSession: mockReleaseSession,
      nodeBundle: mockNodeBundle,
    },
  }
})

vi.mock('@/services/ble', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/services/ble')>()
  return {
    ...actual,
    createProvisioningSession: mockCreateProvisioningSession,
    detectBleEnvironment: mockDetectEnvironment,
  }
})

vi.mock('@/utils/feedback', () => ({ default: mockFeedback }))
vi.mock('vue-router', () => ({ useRouter: () => ({ push: mockPush }) }))

const KEY_HEX = '00112233445566778899aabbccddeeff'
const PSK_HEX = 'ab'.repeat(32)
const BUNDLE = {
  session_id: 7,
  node_id: 'node-test',
  ble_auth_key: KEY_HEX,
  link_host: 'ehome.example.com',
  link_port: 8883,
  link_psk: PSK_HEX,
}
const NODE_BUNDLE = {
  node_id: 'node-abc',
  ble_auth_key: KEY_HEX,
  link_host: 'ehome.example.com',
  link_port: 8883,
  link_psk: PSK_HEX,
}
const NODE = { id: 3, node_id: 'F0F5BD02F35C', name: '一号节点', status: 'online' }
const BANNED_WORDS = ['待配网', '已认领', '取消认领', '过期', '继续配网', '设备接入']

function mountDialog(props: { modelValue?: boolean; mode?: 'add' | 'reprovision'; nodeId?: string } = {}) {
  return mount(NodeProvisioningDialog, {
    props: {
      modelValue: props.modelValue ?? true,
      mode: props.mode ?? 'add',
      ...(props.nodeId !== undefined ? { nodeId: props.nodeId } : {}),
    },
  })
}

async function flushAll(): Promise<void> {
  await flushPromises()
  await nextTick()
  await flushPromises()
}

function inputValue(wrapper: ReturnType<typeof mountDialog>, selector: string): string {
  return (wrapper.find(selector).element as HTMLInputElement).value
}

async function fillWifi(wrapper: ReturnType<typeof mountDialog>): Promise<void> {
  await wrapper.find('#np-wifi-ssid').setValue('home-wifi')
  await wrapper.find('#np-wifi-password').setValue('secret-pass')
}

afterEach(() => {
  vi.useRealTimers()
})

/** 模拟 ProvisioningSession：配网失败（拒绝）会清空已选设备。 */
function provisionFailsOnce(error: unknown): void {
  mockSession.provision.mockImplementationOnce(async () => {
    sessionState.selectedName = null
    throw error
  })
}

beforeEach(() => {
  vi.clearAllMocks()
  sessionState.selectedName = null
  mockDetectEnvironment.mockReset()
  mockGetDefaults.mockReset()
  mockLookup.mockReset()
  mockCreateSession.mockReset()
  mockReleaseSession.mockReset()
  mockNodeBundle.mockReset()
  mockCreateProvisioningSession.mockReset()
  mockSession.pickDevice.mockReset()
  mockSession.provision.mockReset()
  mockSession.disconnect.mockReset()
  mockSession.isSelectedForNode.mockReset()
  mockDetectEnvironment.mockReturnValue({ supported: true, secureContext: true, ios: false, reason: null })
  mockGetDefaults.mockResolvedValue({ link_host: 'ehome.example.com', link_port: 8883 })
  mockLookup.mockResolvedValue({ state: 'new' })
  mockCreateSession.mockResolvedValue(BUNDLE)
  mockReleaseSession.mockResolvedValue({ released: true })
  mockNodeBundle.mockResolvedValue(NODE_BUNDLE)
  mockCreateProvisioningSession.mockImplementation(() => mockSession)
  mockSession.isSelectedForNode.mockImplementation(
    (nodeId: string) => sessionState.selectedName === `EHome-${nodeId}`,
  )
  mockSession.pickDevice.mockImplementation(async (options?: { name?: string }) => {
    const name = options?.name ?? 'EHome-node-test'
    sessionState.selectedName = name
    return { deviceId: 'dev-1', deviceName: name }
  })
  mockSession.provision.mockResolvedValue({ applied: true, rebootRequired: false, caps: 3 })
  mockSession.disconnect.mockImplementation(() => {})
})

describe('NodeProvisioningDialog 默认服务器配置与表单', () => {
  it('打开时读取当前服务器配置并预填 host/port，可修改', async () => {
    const wrapper = mountDialog()
    await flushAll()
    expect(mockGetDefaults).toHaveBeenCalledTimes(1)
    // 添加模式选择设备并 lookup=new 后才展示表单；此时默认服务器配置已预填
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(inputValue(wrapper, '#np-link-host')).toBe('ehome.example.com')
    expect(inputValue(wrapper, '#np-link-port')).toBe('8883')
    await wrapper.find('#np-link-host').setValue('custom.example.com')
    await wrapper.find('#np-link-port').setValue('9443')
    expect(inputValue(wrapper, '#np-link-host')).toBe('custom.example.com')
    expect(inputValue(wrapper, '#np-link-port')).toBe('9443')
  })

  it('默认配置加载中显示提示；加载失败显示错误并可重试', async () => {
    let resolveDefaults!: (value: { link_host: string; link_port: number }) => void
    mockGetDefaults.mockReturnValueOnce(
      new Promise((resolve) => {
        resolveDefaults = resolve
      }),
    )
    const wrapper = mountDialog()
    await nextTick()
    expect(wrapper.find('[data-test="np-defaults-loading"]').exists()).toBe(true)
    resolveDefaults({ link_host: 'ehome.example.com', link_port: 8883 })
    await flushAll()
    expect(wrapper.find('[data-test="np-defaults-loading"]').exists()).toBe(false)
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(inputValue(wrapper, '#np-link-host')).toBe('ehome.example.com')

    mockGetDefaults.mockRejectedValueOnce({ status: 503, errorCode: 'PROVISIONING_UNAVAILABLE' })
    const failed = mountDialog()
    await flushAll()
    const alert = failed.find('[data-test="np-defaults-error"]')
    expect(alert.exists()).toBe(true)
    expect(alert.text()).toContain('无法读取默认服务器配置')
    expect(alert.text()).toContain('配网服务暂不可用')
    mockGetDefaults.mockResolvedValueOnce({ link_host: 'ehome.example.com', link_port: 8883 })
    await failed.find('[data-test="np-defaults-retry"]').trigger('click')
    await flushAll()
    expect(failed.find('[data-test="np-defaults-error"]').exists()).toBe(false)
    await failed.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(inputValue(failed, '#np-link-host')).toBe('ehome.example.com')
    expect(inputValue(failed, '#np-link-port')).toBe('8883')
  })

  it('提交前校验 WiFi 与服务器地址/端口：不创建会话，参数校验步骤失败', async () => {
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockFeedback.warning).toHaveBeenCalled()
    expect(mockCreateSession).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-step-params"]').classes()).toContain('is-failed')

    await fillWifi(wrapper)
    await wrapper.find('#np-link-host').setValue('bad host')
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockCreateSession).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-step-params"]').classes()).toContain('is-failed')
    expect(wrapper.find('[data-test="np-last-error"]').text()).toContain('服务器地址')
  })
})

describe('NodeProvisioningDialog 添加模式', () => {
  it('选择设备（namePrefix=EHome-）→ lookup new → 创建会话 → 下发成功 → 节点上线 → 提示并关闭', async () => {
    mockLookup.mockResolvedValueOnce({ state: 'new' }).mockResolvedValueOnce({ state: 'node', node: NODE })
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(mockSession.pickDevice).toHaveBeenCalledWith({ namePrefix: 'EHome-' })
    expect(mockLookup).toHaveBeenCalledWith('node-test')
    expect(wrapper.find('#np-wifi-ssid').exists()).toBe(true)

    await wrapper.find('#np-name-input').setValue('客厅节点')
    await fillWifi(wrapper)
    await wrapper.find('#np-link-host').setValue('custom.example.com')
    await wrapper.find('#np-link-port').setValue('9443')
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()

    expect(mockCreateSession).toHaveBeenCalledWith('node-test', '客厅节点')
    const args = mockSession.provision.mock.calls[0][0]
    expect(args).toMatchObject({
      nodeId: 'node-test',
      wifiSsid: 'home-wifi',
      wifiPassword: 'secret-pass',
      linkHost: 'custom.example.com',
      linkPort: 9443,
    })
    expect(args.linkPsk).toEqual(fromHex(PSK_HEX))
    expect(args.bleAuthKey).toEqual(fromHex(KEY_HEX))
    expect(mockFeedback.success).toHaveBeenCalledWith('节点已添加')
    expect(wrapper.emitted('added')).toEqual([['node-test']])
    expect(wrapper.emitted('update:modelValue')).toEqual([[false]])
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('')
    expect(mockReleaseSession).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-result"]').text()).toContain('配置已生效')
    expect(wrapper.find('[data-test="np-result"]').text()).toContain('无需重启')
    expect(wrapper.find('[data-test="np-result"]').text()).not.toContain('自动重启')
    for (const banned of BANNED_WORDS) {
      expect(wrapper.text(), `不应出现旧术语 ${banned}`).not.toContain(banned)
    }
  })

  it('设备已是节点：显示提示与查看节点，不显示表单和提交按钮', async () => {
    mockLookup.mockResolvedValue({ state: 'node', node: NODE })
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    const exists = wrapper.find('[data-test="np-node-exists"]')
    expect(exists.exists()).toBe(true)
    expect(exists.text()).toContain('一号节点')
    expect(wrapper.find('#np-wifi-ssid').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-submit"]').exists()).toBe(false)
    await wrapper.find('[data-test="np-view-node"]').trigger('click')
    expect(mockPush).toHaveBeenCalledWith('/node/F0F5BD02F35C')
    expect(wrapper.emitted('update:modelValue')).toEqual([[false]])
    for (const banned of BANNED_WORDS) {
      expect(wrapper.text()).not.toContain(banned)
    }
  })

  it('lookup 失败显示错误并可重试查询', async () => {
    mockLookup.mockRejectedValueOnce({ status: 503, errorCode: 'PROVISIONING_UNAVAILABLE' })
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    const error = wrapper.find('[data-test="np-lookup-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('配网服务暂不可用')
    expect(wrapper.find('#np-wifi-ssid').exists()).toBe(false)
    mockLookup.mockResolvedValueOnce({ state: 'new' })
    await wrapper.find('[data-test="np-lookup-retry"]').trigger('click')
    await flushAll()
    expect(wrapper.find('[data-test="np-lookup-error"]').exists()).toBe(false)
    expect(wrapper.find('#np-wifi-ssid').exists()).toBe(true)
  })

  it('创建会话 409 NODE_ALREADY_EXISTS：显示已是节点且不释放会话', async () => {
    mockLookup.mockResolvedValueOnce({ state: 'new' })
    mockCreateSession.mockRejectedValueOnce(
      Object.assign(new Error('already exists'), {
        status: 409,
        errorCode: 'NODE_ALREADY_EXISTS',
        response: { data: { data: { node: NODE } } },
      }),
    )
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    const exists = wrapper.find('[data-test="np-node-exists"]')
    expect(exists.exists()).toBe(true)
    expect(exists.text()).toContain('一号节点')
    expect(wrapper.find('[data-test="np-submit"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-progress"]').exists()).toBe(false)
    expect(mockReleaseSession).not.toHaveBeenCalled()
  })

  it('WiFi 认证失败：自动释放会话、清空已选设备、保留输入与密码，重新选择设备后重试成功', async () => {
    mockLookup
      .mockResolvedValueOnce({ state: 'new' })
      .mockResolvedValueOnce({ state: 'new' })
      .mockResolvedValueOnce({ state: 'node', node: NODE })
    provisionFailsOnce(new BleError('device-error', 'WiFi 校验失败', { detail: 'wifi_auth_failed' }))
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()

    expect(mockReleaseSession).toHaveBeenCalledWith(7)
    expect(wrapper.find('[data-test="np-step-wifi"]').classes()).toContain('is-failed')
    expect(wrapper.find('[data-test="np-progress"]').exists()).toBe(false)
    const errorText = wrapper.find('[data-test="np-last-error"]').text()
    expect(errorText).toContain('WiFi 认证失败')
    expect(errorText).not.toContain('蓝牙配网失败')
    expect(inputValue(wrapper, '#np-wifi-ssid')).toBe('home-wifi')
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('secret-pass')
    expect(wrapper.emitted('added')).toBeUndefined()
    // 失败后缓存设备被清空：UI 不再显示已选设备，提交禁用，并引导重新选择（表单输入保留）
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(false)
    const hint = wrapper.find('[data-test="np-reselect-hint"]')
    expect(hint.exists()).toBe(true)
    expect(hint.text()).toContain('选择蓝牙设备')
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeDefined()

    // 必须重新选择设备：pick/lookup 恢复后按钮可用，输入仍在
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(mockSession.pickDevice).toHaveBeenCalledTimes(2)
    expect(mockLookup).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="np-reselect-hint"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeUndefined()
    expect(inputValue(wrapper, '#np-wifi-ssid')).toBe('home-wifi')
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('secret-pass')

    mockSession.provision.mockResolvedValueOnce({ applied: true, rebootRequired: false, caps: 3 })
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockFeedback.success).toHaveBeenCalledWith('节点已添加')
    expect(wrapper.emitted('added')).toEqual([['node-test']])
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('')
  })

  it('服务器 TLS-PSK 校验失败：高亮 server 步骤并释放会话', async () => {
    mockLookup.mockResolvedValue({ state: 'new' })
    provisionFailsOnce(new BleError('device-error', 'TLS 校验失败', { detail: 'server_tls_failed' }))
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(wrapper.find('[data-test="np-step-server"]').classes()).toContain('is-failed')
    expect(wrapper.find('[data-test="np-last-error"]').text()).toContain('TLS-PSK 校验失败')
    expect(wrapper.find('[data-test="np-last-error"]').text()).toContain('重新选择设备')
    expect(mockReleaseSession).toHaveBeenCalledWith(7)
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-reselect-hint"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeDefined()
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('secret-pass')
  })

  it('热生效后等待节点上线超时：提示配置已生效但尚未上线，不释放已 applied 的会话', async () => {
    mockLookup.mockResolvedValueOnce({ state: 'new' })
    mockSession.provision.mockResolvedValueOnce({ applied: true, rebootRequired: false, caps: 3 })
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)

    vi.useFakeTimers()
    mockLookup.mockResolvedValue({ state: 'new' })
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await vi.advanceTimersByTimeAsync(0)
    const steps = Math.ceil(NODE_ONLINE_TIMEOUT_MS / 2000) + 2
    for (let i = 0; i < steps; i += 1) {
      await vi.advanceTimersByTimeAsync(2000)
    }
    await nextTick()
    const timeout = wrapper.find('[data-test="np-online-timeout"]')
    expect(timeout.exists()).toBe(true)
    expect(timeout.text()).toContain('配置已生效但尚未上线')
    const resultText = wrapper.find('[data-test="np-result"]').text()
    expect(resultText).toContain('配置已生效')
    expect(resultText).toContain('无需重启')
    expect(resultText).not.toContain('自动重启')
    expect(resultText).toContain('尚未上线')
    expect(resultText).not.toContain('正在等待节点上线')
    expect(mockReleaseSession).not.toHaveBeenCalled()
    expect(wrapper.emitted('added')).toBeUndefined()
    expect(mockFeedback.success).not.toHaveBeenCalledWith('节点已添加')
    // 结果已产生后禁止再次「选择蓝牙设备」，避免误操作
    expect(wrapper.find('[data-test="np-pick-device"]').attributes('disabled')).toBeDefined()
  })
})

describe('NodeProvisioningDialog 弹窗生命周期与在途操作', () => {
  it('选择设备被用户取消（user-cancelled）不算失败：清错误、不弹 toast、不写 lastError', async () => {
    mockSession.pickDevice.mockRejectedValueOnce(new BleError('user-cancelled', '已取消选择蓝牙设备'))
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(mockFeedback.error).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-last-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(false)
    expect(mockLookup).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-pick-device"]').attributes('disabled')).toBeUndefined()
  })

  it('选择设备在途时关闭并重开：过期结果不污染新弹窗状态，finally 不清新操作 busy', async () => {
    let resolvePick!: (value: { deviceId: string; deviceName: string }) => void
    mockSession.pickDevice.mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          resolvePick = resolve
        }),
    )
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(wrapper.find('[data-test="np-pick-device"]').attributes('disabled')).toBeDefined()

    await wrapper.setProps({ modelValue: false })
    await wrapper.setProps({ modelValue: true })
    await flushAll()
    resolvePick({ deviceId: 'dev-1', deviceName: 'EHome-node-test' })
    await flushAll()

    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(false)
    expect(mockLookup).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-pick-device"]').attributes('disabled')).toBeUndefined()
  })

  it('配网下发进行中禁止关闭（X/ESC/关闭按钮统一走 closeDialog）；卸载后晚到的 createSession 释放会话', async () => {
    mockLookup.mockResolvedValueOnce({ state: 'new' })
    let resolveCreate!: (value: typeof BUNDLE) => void
    mockCreateSession.mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          resolveCreate = resolve
        }),
    )
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()

    const dialog = wrapper.findComponent('.el-dialog__wrapper') as unknown as VueWrapper<any>
    expect(dialog.props('showClose')).toBe(false)
    expect(dialog.props('closeOnPressEscape')).toBe(false)
    expect(wrapper.find('[data-test="np-close"]').attributes('disabled')).toBeDefined()
    dialog.vm.$emit('update:modelValue', false)
    await flushAll()
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()

    wrapper.unmount()
    resolveCreate(BUNDLE)
    await flushPromises()
    expect(mockReleaseSession).toHaveBeenCalledWith(7)
    expect(mockSession.provision).not.toHaveBeenCalled()
    expect(mockFeedback.error).not.toHaveBeenCalled()
  })

  it('关闭并重开期间 createSession 晚到：释放过期会话且不污染新弹窗状态', async () => {
    mockLookup.mockResolvedValueOnce({ state: 'new' })
    let resolveCreate!: (value: typeof BUNDLE) => void
    mockCreateSession.mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          resolveCreate = resolve
        }),
    )
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()

    await wrapper.setProps({ modelValue: false })
    await wrapper.setProps({ modelValue: true })
    await flushAll()
    const lookupsAfterReopen = mockLookup.mock.calls.length
    resolveCreate(BUNDLE)
    await flushAll()

    expect(mockReleaseSession).toHaveBeenCalledWith(7)
    expect(mockSession.provision).not.toHaveBeenCalled()
    expect(mockFeedback.error).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-last-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-pick-device"]').attributes('disabled')).toBeUndefined()
    expect(mockLookup).toHaveBeenCalledTimes(lookupsAfterReopen)
  })

  it.each<[string, BleError, string]>([
    ['disconnected', new BleError('disconnected', '蓝牙连接已断开'), '蓝牙连接已断开'],
    ['timeout', new BleError('timeout', '设备响应超时'), '设备响应超时'],
  ])('PROVISION 已发起后 %s：结果不确定，不释放会话', async (_code, error, expectedText) => {
    mockLookup.mockResolvedValue({ state: 'new' })
    provisionFailsOnce(error)
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockCreateSession).toHaveBeenCalledTimes(1)
    expect(mockSession.provision).toHaveBeenCalledTimes(1)
    expect(mockReleaseSession).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="np-last-error"]').text()).toContain(expectedText)
    expect(wrapper.find('[data-test="np-progress"]').exists()).toBe(false)
  })

  it.each<[string, BleError]>([
    ['connect-failed', new BleError('connect-failed', 'GATT 连接失败')],
    ['auth-failed', new BleError('auth-failed', '设备鉴权失败')],
    ['unsupported', new BleError('unsupported', '设备固件不支持')],
  ])('PROVISION 阶段明确失败（%s）：释放会话', async (_code, error) => {
    mockLookup.mockResolvedValue({ state: 'new' })
    provisionFailsOnce(error)
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockSession.provision).toHaveBeenCalledTimes(1)
    expect(mockReleaseSession).toHaveBeenCalledWith(7)
    expect(wrapper.find('[data-test="np-progress"]').exists()).toBe(false)
  })

  it('等待节点上线阶段允许关闭并停止轮询', async () => {
    mockLookup.mockResolvedValueOnce({ state: 'new' }).mockResolvedValue({ state: 'new' })
    const wrapper = mountDialog()
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)

    vi.useFakeTimers()
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await vi.advanceTimersByTimeAsync(0)
    expect(wrapper.find('[data-test="np-result"]').text()).toContain('正在等待节点上线')
    const lookupsBeforeClose = mockLookup.mock.calls.length
    const close = wrapper.find('[data-test="np-close"]')
    expect(close.attributes('disabled')).toBeUndefined()
    await close.trigger('click')
    expect(wrapper.emitted('update:modelValue')).toEqual([[false]])
    await vi.advanceTimersByTimeAsync(60000)
    await nextTick()
    expect(mockLookup).toHaveBeenCalledTimes(lookupsBeforeClose)
    expect(wrapper.find('[data-test="np-online-timeout"]').exists()).toBe(false)
    expect(wrapper.emitted('added')).toBeUndefined()
  })
})

describe('NodeProvisioningDialog 重配网模式', () => {
  it('隐藏名称输入，使用 nodeBundle 获取材料并单连接下发成功', async () => {
    const wrapper = mountDialog({ mode: 'reprovision', nodeId: 'node-abc' })
    await flushAll()
    expect(wrapper.find('#np-name-input').exists()).toBe(false)
    expect(wrapper.find('#np-wifi-ssid').exists()).toBe(true)
    // 重配网也必须先选择设备：pick 前按钮禁用
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeDefined()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(mockSession.pickDevice).toHaveBeenCalledWith({ name: 'EHome-node-abc' })
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeUndefined()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockNodeBundle).toHaveBeenCalledWith('node-abc')
    expect(mockCreateSession).not.toHaveBeenCalled()
    const args = mockSession.provision.mock.calls[0][0]
    expect(args.nodeId).toBe('node-abc')
    expect(args.linkHost).toBe('ehome.example.com')
    expect(args.linkPort).toBe(8883)
    expect(args.bleAuthKey).toEqual(fromHex(KEY_HEX))
    expect(mockFeedback.success).toHaveBeenCalledWith('配置已生效，设备正在上线（节点记录保持不变）')
    expect(wrapper.emitted('reprovisioned')).toEqual([['node-abc']])
    expect(wrapper.emitted('update:modelValue')).toEqual([[false]])
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('')
    expect(mockReleaseSession).not.toHaveBeenCalled()
  })

  it('重配网失败保留输入与密码并可重试；旧固件 rebootRequired=true 保留重启文案', async () => {
    provisionFailsOnce(new BleError('device-error', '未获取 IP', { detail: 'wifi_no_ip' }))
    const wrapper = mountDialog({ mode: 'reprovision', nodeId: 'node-abc' })
    await flushAll()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    await fillWifi(wrapper)
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(wrapper.find('[data-test="np-step-wifi"]').classes()).toContain('is-failed')
    expect(wrapper.find('[data-test="np-last-error"]').text()).toContain('未获取 IP')
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('secret-pass')
    expect(wrapper.emitted('reprovisioned')).toBeUndefined()
    // 重配网失败同样清空缓存设备：需重新选择后才能重试
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-reselect-hint"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeDefined()
    await wrapper.find('[data-test="np-pick-device"]').trigger('click')
    await flushAll()
    expect(mockSession.pickDevice).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="np-selected-device"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="np-reselect-hint"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="np-submit"]').attributes('disabled')).toBeUndefined()
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('secret-pass')

    mockSession.provision.mockResolvedValueOnce({ applied: true, rebootRequired: true, caps: 1 })
    await wrapper.find('[data-test="np-submit"]').trigger('click')
    await flushAll()
    expect(mockFeedback.success).toHaveBeenCalledWith(
      '配置已下发，设备重启后将重新上线（节点记录保持不变）',
    )
    expect(wrapper.emitted('reprovisioned')).toEqual([['node-abc']])
    expect(inputValue(wrapper, '#np-wifi-password')).toBe('')
  })
})
