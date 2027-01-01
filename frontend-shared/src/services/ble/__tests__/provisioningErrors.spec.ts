import { describe, expect, it } from 'vitest'
import { BleError } from '../errors'
import {
  PROVISIONING_ERROR_MESSAGES,
  PROVISIONING_STEPS,
  resolveProvisioningFailure,
} from '../provisioningErrors'

describe('配网逐环节错误映射（§13.3）', () => {
  it('步骤条顺序：参数校验 → 连接设备 → 设备校验 WiFi → 校验服务器 → 写入并生效', () => {
    expect(PROVISIONING_STEPS.map((step) => step.label)).toEqual([
      '参数校验',
      '连接设备',
      '设备校验 WiFi',
      '校验服务器',
      '写入并生效',
    ])
  })

  it('WiFi 阶段错误短码 → wifi 步骤 + 中文可执行提示', () => {
    const cases: Array<[string, RegExp]> = [
      ['wifi_auth_failed', /WiFi 认证失败/],
      ['wifi_connect_timeout', /WiFi 连接超时/],
      ['wifi_no_ip', /未获取 IP|DHCP/],
    ]
    for (const [code, pattern] of cases) {
      const failure = resolveProvisioningFailure(
        new BleError('device-error', code, { detail: code }),
      )
      expect(failure.stage, code).toBe('wifi')
      expect(failure.code, code).toBe(code)
      expect(failure.message, code).toMatch(pattern)
      expect(failure.message, code).not.toBe(code)
      expect(failure.retryable, code).toBe(true)
      expect(PROVISIONING_ERROR_MESSAGES[code].stage).toBe('wifi')
    }
  })

  it('服务器阶段错误短码 → server 步骤 + 中文可执行提示', () => {
    const unreachable = resolveProvisioningFailure(
      new BleError('device-error', 'server_unreachable', { detail: 'server_unreachable' }),
    )
    expect(unreachable.stage).toBe('server')
    expect(unreachable.message).toMatch(/服务器不可达/)
    const tls = resolveProvisioningFailure(
      new BleError('device-error', 'server_tls_failed', { detail: 'server_tls_failed' }),
    )
    expect(tls.stage).toBe('server')
    expect(tls.message).toMatch(/TLS-PSK/)
  })

  it('应用/参数阶段错误短码 → apply/params 步骤', () => {
    const apply = resolveProvisioningFailure(
      new BleError('device-error', 'apply_failed', { detail: 'apply_failed' }),
    )
    expect(apply.stage).toBe('apply')
    expect(apply.message).toMatch(/写入并生效失败/)
    const params = resolveProvisioningFailure(
      new BleError('device-error', 'invalid_param', { detail: 'invalid_param' }),
    )
    expect(params.stage).toBe('params')
    expect(params.message).toMatch(/参数校验失败/)
  })

  it('不把 device-error 显示成泛化的“蓝牙配网失败”：未知短码按前缀归类', () => {
    const wifiUnknown = resolveProvisioningFailure(
      new BleError('device-error', 'wifi_dns_failed', { detail: 'wifi_dns_failed' }),
    )
    expect(wifiUnknown.stage).toBe('wifi')
    expect(wifiUnknown.message).toContain('wifi_dns_failed')
    expect(wifiUnknown.message).not.toContain('蓝牙配网失败')
    const serverUnknown = resolveProvisioningFailure(
      new BleError('device-error', 'server_reset', { detail: 'server_reset' }),
    )
    expect(serverUnknown.stage).toBe('server')
    expect(serverUnknown.message).toContain('server_reset')
    const other = resolveProvisioningFailure(
      new BleError('device-error', 'mystery_failure', { detail: 'mystery_failure' }),
    )
    expect(other.stage).toBe('apply')
    expect(other.message).toContain('mystery_failure')
    expect(other.message).not.toBe('蓝牙配网失败')
  })

  it('缓存设备连接失败/断开/超时：给出重新选择设备的可执行提示', () => {
    const connectFailed = resolveProvisioningFailure(
      new BleError('connect-failed', 'GATT 连接失败：设备可能已离开范围'),
    )
    expect(connectFailed.stage).toBe('connect')
    expect(connectFailed.message).toContain('重新选择设备')
    const disconnected = resolveProvisioningFailure(
      new BleError('disconnected', '蓝牙连接已断开'),
    )
    expect(disconnected.stage).toBe('connect')
    expect(disconnected.message).toContain('重新选择设备')
    const timeout = resolveProvisioningFailure(new BleError('timeout', '响应超时'))
    expect(timeout.stage).toBe('connect')
    expect(timeout.message).toContain('超时')
    expect(timeout.message).not.toMatch(/unauthorized/i)
  })

  it('旧固件 unsupported 保留中文升级提示且标记不可重试；用户取消/鉴权失败不暴露英文短码', () => {
    const oldFirmware = resolveProvisioningFailure(
      new BleError('unsupported', '设备固件不支持加密蓝牙配网；请先升级固件后再蓝牙配网', {
        detail: 'old-firmware',
      }),
    )
    expect(oldFirmware.stage).toBe('connect')
    expect(oldFirmware.message).toContain('升级固件')
    expect(oldFirmware.retryable).toBe(false)
    const cancelled = resolveProvisioningFailure(
      new BleError('user-cancelled', '已取消选择蓝牙设备'),
    )
    expect(cancelled.message).toBe('已取消选择蓝牙设备')
    const authFailed = resolveProvisioningFailure(
      new BleError('auth-failed', '设备鉴权失败：BLE 鉴权密钥不匹配'),
    )
    expect(authFailed.stage).toBe('connect')
    expect(authFailed.message).toContain('鉴权失败')
  })

  it('传输层 busy/mtu 不当作固件短码：write-failed 映射连接阶段提示', () => {
    const busy = resolveProvisioningFailure(
      new BleError('write-failed', 'GATT 写入失败：蓝牙正在处理上一条 GATT 操作', { detail: 'busy' }),
    )
    expect(busy.stage).toBe('connect')
    expect(busy.message).toMatch(/蓝牙正在处理上一条/)
    expect(busy.message).not.toMatch(/设备正忙（可能正在执行 OTA/)
    const mtu = resolveProvisioningFailure(
      new BleError('write-failed', 'GATT 写入载荷超过协商 MTU', { detail: 'mtu' }),
    )
    expect(mtu.stage).toBe('connect')
    expect(mtu.message).toMatch(/MTU/)
    expect(mtu.message).not.toMatch(/设备正忙/)
    // connect-failed 的 busy 也按连接失败提示，不落入固件 busy 文案
    const gattBusy = resolveProvisioningFailure(
      new BleError('connect-failed', 'GATT 连接失败：蓝牙正在处理上一条操作', { detail: 'busy' }),
    )
    expect(gattBusy.stage).toBe('connect')
    expect(gattBusy.message).toContain('重新选择设备')
    expect(gattBusy.message).not.toMatch(/设备正忙/)
  })

  it('device-error 的 operation-busy/ota-busy 按传输层阶段提示；固件 busy 仍按 apply', () => {
    const operationBusy = resolveProvisioningFailure(
      new BleError('device-error', '当前有蓝牙操作进行中，请等待完成后再选择设备', {
        detail: 'operation-busy',
      }),
    )
    expect(operationBusy.stage).toBe('connect')
    expect(operationBusy.message).toMatch(/当前有蓝牙操作进行中/)
    expect(operationBusy.message).not.toMatch(/可能正在执行 OTA/)
    const otaBusy = resolveProvisioningFailure(
      new BleError('device-error', '固件升级进行中，请等待升级完成或取消后再操作', { detail: 'ota-busy' }),
    )
    expect(otaBusy.stage).toBe('apply')
    expect(otaBusy.message).toMatch(/固件升级/)
    expect(otaBusy.message).toMatch(/稍后|等待|取消/)
    const firmwareBusy = resolveProvisioningFailure(
      new BleError('device-error', 'busy', { detail: 'busy' }),
    )
    expect(firmwareBusy.stage).toBe('apply')
    expect(firmwareBusy.message).toMatch(/设备正忙/)
  })

  it('真实固件短码：bad_tag/no_mem/timeout/error/unauthorized 均有中文映射且不再包含 decrypt_failed', () => {
    const badTag = resolveProvisioningFailure(
      new BleError('device-error', 'bad_tag', { detail: 'bad_tag' }),
    )
    expect(badTag.stage).toBe('connect')
    expect(badTag.message).toContain('bad_tag')
    expect(badTag.message).toMatch(/密钥|会话|配网材料/)
    expect(PROVISIONING_ERROR_MESSAGES.bad_tag.stage).toBe('connect')

    for (const [code, pattern] of [
      ['no_mem', /内存不足/],
      ['timeout', /超时/],
      ['error', /处理失败/],
    ] as const) {
      const failure = resolveProvisioningFailure(new BleError('device-error', code, { detail: code }))
      expect(failure.stage, code).toBe('apply')
      expect(failure.code, code).toBe(code)
      expect(failure.message, code).toMatch(pattern)
      expect(failure.message, code).not.toBe(code)
      expect(failure.retryable, code).toBe(true)
    }

    const unauthorized = resolveProvisioningFailure(
      new BleError('device-error', 'unauthorized', { detail: 'unauthorized' }),
    )
    expect(unauthorized.stage).toBe('connect')
    expect(unauthorized.message).toMatch(/未授权|鉴权/)
    expect(unauthorized.message).not.toBe('unauthorized')

    expect('decrypt_failed' in PROVISIONING_ERROR_MESSAGES).toBe(false)
    expect('bad_tag' in PROVISIONING_ERROR_MESSAGES).toBe(true)
    expect('no_mem' in PROVISIONING_ERROR_MESSAGES).toBe(true)
    expect('unauthorized' in PROVISIONING_ERROR_MESSAGES).toBe(true)
  })

  it('auth-failed/unauthorized 使用 error.message 的中文原因；user-cancelled 给温和提示', () => {
    const authFailed = resolveProvisioningFailure(
      new BleError('auth-failed', '设备鉴权失败：BLE 鉴权密钥不匹配（请确认节点 ID 与平台下发的密钥一致）'),
    )
    expect(authFailed.stage).toBe('connect')
    expect(authFailed.message).toBe('设备鉴权失败：BLE 鉴权密钥不匹配（请确认节点 ID 与平台下发的密钥一致）')
    const unauthorized = resolveProvisioningFailure(
      new BleError('unauthorized', '蓝牙尚未完成握手：请重新连接设备', { detail: 'unauthorized' }),
    )
    expect(unauthorized.stage).toBe('connect')
    expect(unauthorized.message).toBe('蓝牙尚未完成握手：请重新连接设备')
    const cancelled = resolveProvisioningFailure(
      new BleError('user-cancelled', '已取消选择蓝牙设备'),
    )
    expect(cancelled.stage).toBe('connect')
    expect(cancelled.message).toBe('已取消选择蓝牙设备')
  })
})

