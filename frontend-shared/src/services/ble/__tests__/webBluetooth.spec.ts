import { describe, expect, it, vi } from 'vitest'
import {
  GATT_BUSY_RETRY_DELAYS_MS,
  WebBluetoothTransport,
  isGattBusyError,
  type BluetoothCharacteristicLike,
  type BluetoothLike,
} from '../webBluetooth'
import { BLE_GATT } from '../types'

/**
 * Web Bluetooth 传输层 GATT 串行/重试与错误映射门禁。
 *
 * Chrome/BlueZ 同一时刻只允许一个 GATT 操作：
 *   · 并发操作（如 Promise.all 同时 getCharacteristic）会抛 NetworkError
 *     "GATT operation already in progress"，连接却并未断开；
 *   · 服务发现/startNotifications 刚结束后的首次写入也可能瞬时 busy，重试可恢复。
 * 传输层必须严格顺序 await，且只对明确的 busy 文案做有限重试。
 */

function networkError(message: string): Error {
  const error = new Error(message)
  ;(error as { name?: string }).name = 'NetworkError'
  return error
}

function nameError(name: string, message: string): Error {
  const error = new Error(message)
  ;(error as { name?: string }).name = name
  return error
}

const ZERO_DELAYS = [0, 0, 0]

function makeSleepSpy() {
  return vi.fn(async (_ms: number) => {})
}

function makeFakeBluetooth(writeImpl: () => Promise<void>) {
  const characteristic: BluetoothCharacteristicLike = {
    value: null,
    writeValueWithResponse: vi.fn(writeImpl),
    startNotifications: vi.fn(async () => characteristic),
    stopNotifications: vi.fn(async () => characteristic),
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }
  const server = {
    connected: true,
    connect: async () => {
      server.connected = true
      return server
    },
    disconnect: vi.fn(() => {
      server.connected = false
    }),
    getPrimaryService: async () => ({ getCharacteristic: async () => characteristic }),
  }
  const device = {
    id: 'dev-1',
    name: 'EHome-node-test',
    gatt: server,
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }
  return {
    bluetooth: { requestDevice: async () => device } as BluetoothLike,
    server,
    characteristic,
  }
}

async function connectTransport(
  writeImpl: () => Promise<void>,
  options: { retryDelaysMs?: number[]; sleep?: (ms: number) => Promise<void> } = {},
) {
  const fake = makeFakeBluetooth(writeImpl)
  const transport = new WebBluetoothTransport({
    bluetooth: fake.bluetooth,
    retryDelaysMs: options.retryDelaysMs ?? ZERO_DELAYS,
    sleep: options.sleep,
  })
  await transport.connect()
  return { ...fake, transport }
}

type GattOp = 'connect' | 'service' | 'rx' | 'tx' | 'bulk' | 'notify' | 'write'

interface TrackedFixtureOptions {
  /** 每个操作在成功前先抛 busy 的次数 */
  busy?: Partial<Record<GattOp, number>>
  /** 该操作每次都抛该错误（非 busy，用于验证不重试） */
  fail?: Partial<Record<GattOp, Error>>
  /** 依次注入到 write 调用中的错误（用完后成功） */
  writeFailures?: Error[]
  /** BULK writeValueWithoutResponse 超过该长度时按 MTU 拒绝（模拟协商 MTU 上限） */
  rejectBulkOver?: number
}

/**
 * 模拟 Chrome 的单 GATT 操作限制：同一时刻有并发操作时抛 busy；
 * 记录调用顺序与最大并发数，用于验证 connect 全流程串行。
 */
function makeTrackedBluetooth(options: TrackedFixtureOptions = {}) {
  const remainingBusy: Partial<Record<GattOp, number>> = { ...options.busy }
  const writeFailures = [...(options.writeFailures ?? [])]
  const events: GattOp[] = []
  let active = 0
  let maxActive = 0

  async function op<T>(name: GattOp, fn: () => Promise<T>): Promise<T> {
    events.push(name)
    active += 1
    maxActive = Math.max(maxActive, active)
    try {
      // 让出微任务：若上层并发发起多个 GATT 操作，会在此处同时处于 active 状态。
      await Promise.resolve()
      if (active > 1) throw networkError('GATT operation already in progress')
      const busyLeft = remainingBusy[name] ?? 0
      if (busyLeft > 0) {
        remainingBusy[name] = busyLeft - 1
        throw networkError('GATT operation already in progress')
      }
      const failure = options.fail?.[name]
      if (failure) throw failure
      return await fn()
    } finally {
      active -= 1
    }
  }

  const rx: BluetoothCharacteristicLike = {
    value: null,
    writeValueWithResponse: vi.fn(() =>
      op('write', async () => {
        const failure = writeFailures.shift()
        if (failure) throw failure
      }),
    ),
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }
  const tx: BluetoothCharacteristicLike = {
    value: null,
    startNotifications: vi.fn(() => op('notify', async () => tx)),
    stopNotifications: vi.fn(async () => tx),
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }
  const bulkWrites: number[] = []
  const bulk: BluetoothCharacteristicLike = {
    value: null,
    writeValueWithoutResponse: vi.fn(async (value: BufferSource) => {
      const bytes =
        value instanceof Uint8Array ? value : new Uint8Array(value as ArrayBuffer)
      bulkWrites.push(bytes.length)
      if (options.rejectBulkOver !== undefined && bytes.length > options.rejectBulkOver) {
        throw nameError(
          'NotSupportedError',
          'GATT operation failed for unknown reason: Invalid Attribute Value Length',
        )
      }
    }),
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }
  const service = {
    getCharacteristic: vi.fn((uuid: string) =>
      uuid === BLE_GATT.rx
        ? op('rx', async () => rx)
        : uuid === BLE_GATT.bulk
          ? op('bulk', async () => bulk)
          : op('tx', async () => tx),
    ),
  }
  const server = {
    connected: true,
    connect: vi.fn(() =>
      op('connect', async () => {
        server.connected = true
        return server
      }),
    ),
    disconnect: vi.fn(() => {
      server.connected = false
    }),
    getPrimaryService: vi.fn((_uuid: string) => op('service', async () => service)),
  }
  const device = {
    id: 'dev-1',
    name: 'EHome-node-test',
    gatt: server,
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }
  const bluetooth = { requestDevice: vi.fn(async () => device) } as unknown as BluetoothLike
  return {
    bluetooth,
    server,
    device,
    rx,
    tx,
    bulk,
    bulkWrites,
    events,
    get maxActive() {
      return maxActive
    },
  }
}

async function connectTracked(
  fixture: ReturnType<typeof makeTrackedBluetooth>,
  options: { retryDelaysMs?: number[]; sleep?: (ms: number) => Promise<void> } = {},
) {
  const transport = new WebBluetoothTransport({
    bluetooth: fixture.bluetooth,
    retryDelaysMs: options.retryDelaysMs ?? ZERO_DELAYS,
    sleep: options.sleep,
  })
  await transport.connect()
  return transport
}

describe('WebBluetoothTransport 写入错误映射', () => {
  it('GATT operation already in progress（连接仍在）→ write-failed/busy，不报断开', async () => {
    const { transport, server, characteristic } = await connectTransport(async () => {
      throw networkError('GATT operation already in progress')
    })
    expect(server.connected).toBe(true)
    await expect(transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'write-failed',
      detail: 'busy',
    })
    // 默认最多重试 3 次（合计 4 次尝试）后仍失败，不误报断开。
    expect(characteristic.writeValueWithResponse).toHaveBeenCalledTimes(4)
  })

  it('错误明确 GATT Server is disconnected → disconnected', async () => {
    const { transport } = await connectTransport(async () => {
      throw networkError('GATT Server is disconnected. Cannot perform GATT operations.')
    })
    await expect(transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'disconnected',
    })
  })

  it('transport 已断开（gatt.connected=false）时写入失败 → disconnected', async () => {
    const { transport, server } = await connectTransport(async () => {
      throw networkError('GATT operation already in progress')
    })
    server.connected = false
    await expect(transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'disconnected',
    })
  })

  it('成功写入走 writeValueWithResponse；其它 NetworkError 保留原文案且不重试', async () => {
    const ok = await connectTransport(async () => {})
    await expect(ok.transport.write(new Uint8Array([1]))).resolves.toBeUndefined()
    expect(ok.characteristic.writeValueWithResponse).toHaveBeenCalledTimes(1)

    const sleep = makeSleepSpy()
    const failed = await connectTransport(
      async () => {
        throw networkError('GATT operation failed for unknown reason')
      },
      { sleep },
    )
    await expect(failed.transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'write-failed',
      message: expect.stringContaining('GATT operation failed for unknown reason'),
    })
    expect(failed.characteristic.writeValueWithResponse).toHaveBeenCalledTimes(1)
    expect(sleep).not.toHaveBeenCalled()
  })
})

describe('GATT busy 识别', () => {
  it('默认退避为 80/160/320ms', () => {
    expect(GATT_BUSY_RETRY_DELAYS_MS).toEqual([80, 160, 320])
  })

  it.each([
    'GATT operation already in progress',
    'Already has a pending command',
    'GATT operation in progress',
  ])('识别明确 busy 文案：%s', (message) => {
    expect(isGattBusyError(networkError(message))).toBe(true)
  })

  it.each([
    'GATT Server is disconnected. Cannot perform GATT operations.',
    'GATT operation failed for unknown reason',
    'Bluetooth device is no longer in range',
  ])('不把其它错误当 busy：%s', (message) => {
    expect(isGattBusyError(networkError(message))).toBe(false)
  })
})

describe('WebBluetoothTransport connect 串行化', () => {
  it('connect / service / rx / tx / startNotifications 严格顺序执行，无并发 GATT 操作', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = await connectTracked(fixture)
    expect(fixture.events).toEqual(['connect', 'service', 'rx', 'tx', 'bulk', 'notify'])
    expect(fixture.maxActive).toBe(1)
    expect(transport.connected).toBe(true)
  })
})

describe('WebBluetoothTransport 通知重订阅与监听时序（Chrome/BlueZ 重连兼容）', () => {
  it('setNotificationHandler 在 startNotifications 前绑定；每次 connect 先 stopNotifications 再 startNotifications', async () => {
    const fixture = makeTrackedBluetooth()
    const order: string[] = []
    const originalStart = fixture.tx.startNotifications!.bind(fixture.tx)
    fixture.tx.startNotifications = vi.fn(async () => {
      order.push('start')
      return originalStart()
    })
    fixture.tx.stopNotifications = vi.fn(async () => {
      order.push('stop')
      return fixture.tx
    })
    fixture.tx.addEventListener = vi.fn((type: string) => {
      order.push('listener:' + type)
    })
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    transport.setNotificationHandler(() => {})
    await transport.connect()
    expect(order).toEqual(['listener:characteristicvaluechanged', 'stop', 'start'])

    transport.disconnect()
    order.length = 0
    transport.setNotificationHandler(() => {})
    await transport.connect({ reuseDevice: true })
    expect(order).toEqual(['listener:characteristicvaluechanged', 'stop', 'start'])
  })

  it('stopNotifications 调用特征 stopNotifications，失败不抛出', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    await transport.connect()
    const callsBefore = (fixture.tx.stopNotifications as ReturnType<typeof vi.fn>).mock.calls.length
    await transport.stopNotifications()
    expect((fixture.tx.stopNotifications as ReturnType<typeof vi.fn>).mock.calls.length).toBe(callsBefore + 1)
    fixture.tx.stopNotifications = vi.fn(async () => {
      throw networkError('Not notifying')
    })
    await expect(transport.stopNotifications()).resolves.toBeUndefined()
  })
})

describe('WebBluetoothTransport 瞬时 busy 重试', () => {
  it('connect 前两次 busy 后成功（退避 80/160ms）', async () => {
    const fixture = makeTrackedBluetooth({ busy: { connect: 2 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).resolves.toMatchObject({ deviceId: 'dev-1' })
    expect(fixture.events.filter((e) => e === 'connect')).toHaveLength(3)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160])
    expect(fixture.maxActive).toBe(1)
  })

  it('getPrimaryService 前两次 busy 后成功', async () => {
    const fixture = makeTrackedBluetooth({ busy: { service: 2 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).resolves.toMatchObject({ deviceId: 'dev-1' })
    expect(fixture.events.filter((e) => e === 'service')).toHaveLength(3)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160])
  })

  it('getCharacteristic(rx) 前两次 busy 后成功', async () => {
    const fixture = makeTrackedBluetooth({ busy: { rx: 2 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).resolves.toMatchObject({ deviceId: 'dev-1' })
    expect(fixture.events.filter((e) => e === 'rx')).toHaveLength(3)
    expect(fixture.events.indexOf('rx')).toBeLessThan(fixture.events.indexOf('tx'))
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160])
  })

  it('getCharacteristic(tx) 前两次 busy 后成功', async () => {
    const fixture = makeTrackedBluetooth({ busy: { tx: 2 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).resolves.toMatchObject({ deviceId: 'dev-1' })
    expect(fixture.events.filter((e) => e === 'tx')).toHaveLength(3)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160])
  })

  it('startNotifications 前两次 busy 后成功', async () => {
    const fixture = makeTrackedBluetooth({ busy: { notify: 2 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).resolves.toMatchObject({ deviceId: 'dev-1' })
    expect(fixture.events.filter((e) => e === 'notify')).toHaveLength(3)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160])
  })

  it('write 前两次 busy 后成功（拒绝的操作不会重复执行）', async () => {
    const fixture = makeTrackedBluetooth({
      writeFailures: [
        networkError('GATT operation already in progress'),
        networkError('Already has a pending command'),
      ],
    })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await transport.connect()
    await expect(transport.write(new Uint8Array([1, 2, 3]))).resolves.toBeUndefined()
    expect(fixture.rx.writeValueWithResponse).toHaveBeenCalledTimes(3)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160])
  })

  it('write 持续 busy 耗尽后报 write-failed/busy，不报断开', async () => {
    const fixture = makeTrackedBluetooth({
      writeFailures: [
        networkError('GATT operation in progress'),
        networkError('GATT operation in progress'),
        networkError('GATT operation in progress'),
        networkError('GATT operation in progress'),
      ],
    })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await transport.connect()
    await expect(transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'write-failed',
      detail: 'busy',
      message: expect.stringContaining('蓝牙正在处理上一条 GATT 操作'),
    })
    expect(fixture.rx.writeValueWithResponse).toHaveBeenCalledTimes(4)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160, 320])
  })

  it('startNotifications 持续 busy 耗尽后报 connect-failed/busy', async () => {
    const fixture = makeTrackedBluetooth({ busy: { notify: 10 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).rejects.toMatchObject({
      code: 'connect-failed',
      detail: 'busy',
      message: expect.stringContaining('蓝牙正在处理上一条操作'),
    })
    expect(fixture.events.filter((e) => e === 'notify')).toHaveLength(4)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160, 320])
  })

  it('getPrimaryService 持续 busy 耗尽后报 connect-failed/busy', async () => {
    const fixture = makeTrackedBluetooth({ busy: { service: 10 } })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).rejects.toMatchObject({
      code: 'connect-failed',
      detail: 'busy',
      message: expect.stringContaining('蓝牙正在处理上一条操作'),
    })
    expect(fixture.events.filter((e) => e === 'service')).toHaveLength(4)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80, 160, 320])
  })
})

describe('WebBluetoothTransport 非 busy 不重试', () => {
  it('getPrimaryService NotFoundError 立即失败，不重试', async () => {
    const fixture = makeTrackedBluetooth({
      fail: { service: nameError('NotFoundError', 'Service not found') },
    })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).rejects.toMatchObject({ code: 'service-not-found' })
    expect(fixture.events.filter((e) => e === 'service')).toHaveLength(1)
    expect(sleep).not.toHaveBeenCalled()
  })

  it('getCharacteristic NotFoundError 立即失败，不重试', async () => {
    const fixture = makeTrackedBluetooth({
      fail: { tx: nameError('NotFoundError', 'Characteristic not found') },
    })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await expect(transport.connect()).rejects.toMatchObject({ code: 'service-not-found' })
    expect(fixture.events.filter((e) => e === 'tx')).toHaveLength(1)
    expect(fixture.events.filter((e) => e === 'notify')).toHaveLength(0)
    expect(sleep).not.toHaveBeenCalled()
  })

  it('write 真实断开文案不重试', async () => {
    const fixture = makeTrackedBluetooth({
      fail: { write: networkError('GATT Server is disconnected. Cannot perform GATT operations.') },
    })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await transport.connect()
    await expect(transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'disconnected',
    })
    expect(fixture.rx.writeValueWithResponse).toHaveBeenCalledTimes(1)
    expect(sleep).not.toHaveBeenCalled()
  })

  it('write 其它 NetworkError 不重试并保留原文案', async () => {
    const fixture = makeTrackedBluetooth({
      fail: { write: networkError('GATT operation failed for unknown reason') },
    })
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await transport.connect()
    await expect(transport.write(new Uint8Array([1]))).rejects.toMatchObject({
      code: 'write-failed',
      message: expect.stringContaining('GATT operation failed for unknown reason'),
    })
    expect(fixture.rx.writeValueWithResponse).toHaveBeenCalledTimes(1)
    expect(sleep).not.toHaveBeenCalled()
  })
})

describe('WebBluetoothTransport 复用已选设备（用户手势约束）', () => {
  it('首次 connect 调用 requestDevice；disconnect 清理 GATT/通知；reuseDevice 重连不重复 requestDevice', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    await transport.connect()
    expect(fixture.bluetooth.requestDevice).toHaveBeenCalledTimes(1)
    transport.subscribe(() => {})
    transport.disconnect()
    expect(transport.connected).toBe(false)
    expect(fixture.server.disconnect).toHaveBeenCalledTimes(1)
    expect(fixture.device.removeEventListener).toHaveBeenCalledWith(
      'gattserverdisconnected',
      expect.any(Function),
    )
    expect(fixture.tx.removeEventListener).toHaveBeenCalledWith(
      'characteristicvaluechanged',
      expect.any(Function),
    )
    await transport.connect({ reuseDevice: true })
    expect(fixture.bluetooth.requestDevice).toHaveBeenCalledTimes(1)
    expect(transport.connected).toBe(true)
    await expect(transport.write(new Uint8Array([1]))).resolves.toBeUndefined()
    // 复用重连重新执行 GATT 连接/服务发现/特征发现/订阅
    expect(fixture.events.filter((event) => event === 'connect')).toHaveLength(2)
    expect(fixture.events.filter((event) => event === 'notify')).toHaveLength(2)
  })

  it('reuseDevice 但没有已选设备：失败且不调用 requestDevice（不能绕过用户手势）', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    await expect(transport.connect({ reuseDevice: true })).rejects.toMatchObject({
      code: 'connect-failed',
      detail: 'no-device',
    })
    expect(fixture.bluetooth.requestDevice).not.toHaveBeenCalled()
    expect(fixture.server.connect).not.toHaveBeenCalled()
  })

  it('新建 transport（页面新建 client）仍需重新 requestDevice，不能复用其它实例已选设备', async () => {
    const fixture = makeTrackedBluetooth()
    const first = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    await first.connect()
    first.disconnect()
    const second = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    await expect(second.connect({ reuseDevice: true })).rejects.toMatchObject({
      detail: 'no-device',
    })
    await second.connect()
    expect(fixture.bluetooth.requestDevice).toHaveBeenCalledTimes(2)
  })

  it('GATT connect 失败后清理连接，reuseDevice 重连同一设备成功', async () => {
    const fixture = makeTrackedBluetooth()
    let failOnce = true
    const original = fixture.server.connect.getMockImplementation()
    fixture.server.connect.mockImplementation(() => {
      if (failOnce) {
        failOnce = false
        return Promise.reject(networkError('GATT operation failed for unknown reason'))
      }
      return original ? original() : Promise.resolve(fixture.server)
    })
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    await expect(transport.connect()).rejects.toMatchObject({ code: 'connect-failed' })
    expect(transport.connected).toBe(false)
    expect(fixture.server.disconnect).toHaveBeenCalled()
    await transport.connect({ reuseDevice: true })
    expect(fixture.bluetooth.requestDevice).toHaveBeenCalledTimes(1)
    expect(transport.connected).toBe(true)
  })

  it('onStage 上报 request-device/gatt-connect/discover/subscribe；复用重连不重复 request-device', async () => {
    const fixture = makeTrackedBluetooth()
    const stages: string[] = []
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth })
    transport.onStage = (stage) => stages.push(stage)
    await transport.connect()
    expect(stages).toEqual(['request-device', 'gatt-connect', 'discover', 'subscribe'])
    transport.disconnect()
    stages.length = 0
    await transport.connect({ reuseDevice: true })
    expect(stages).toEqual(['gatt-connect', 'discover', 'subscribe'])
  })
})

describe('WebBluetoothTransport BULK 特征与可写长度探测（OTA）', () => {
  it('connect 发现 BULK 特征；浏览器不支持 writeValueWithoutResponse 时 probe/writeBulk 给出明确 unsupported', async () => {
    const { transport } = await connectTransport(async () => {})
    expect(transport.bulkSupported).toBe(false)
    await expect(transport.probeBulkChunk()).rejects.toMatchObject({
      code: 'unsupported',
      message: expect.stringContaining('Write Without Response'),
    })
    await expect(transport.writeBulk(new Uint8Array([0, 0, 0, 0, 1]))).rejects.toMatchObject({
      code: 'unsupported',
    })
  })

  it('设备缺少 BULK 特征（NotFoundError）时普通管理连接不受影响，仅 OTA 明确报错', async () => {
    const fixture = makeTrackedBluetooth({
      fail: { bulk: nameError('NotFoundError', 'Characteristic not found') },
    })
    const transport = await connectTracked(fixture)
    expect(transport.connected).toBe(true)
    expect(transport.bulkSupported).toBe(false)
    await expect(transport.probeBulkChunk()).rejects.toMatchObject({
      code: 'service-not-found',
      message: expect.stringContaining('BULK'),
    })
    await expect(transport.writeBulk(new Uint8Array([0, 0, 0, 0, 1]))).rejects.toMatchObject({
      code: 'service-not-found',
    })
  })

  it('探测可写长度从 253 开始，成功后缓存且只写一次探测包', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = await connectTracked(fixture)
    expect(transport.bulkSupported).toBe(true)
    await expect(transport.probeBulkChunk()).resolves.toBe(253)
    expect(fixture.bulkWrites).toEqual([253])
    await expect(transport.probeBulkChunk()).resolves.toBe(253)
    expect(fixture.bulkWrites).toEqual([253])
    expect(fixture.rx.writeValueWithResponse).not.toHaveBeenCalled()
  })

  it('写失败（载荷过长）时取更小候选并缓存：253/247 被拒 → 244 成功', async () => {
    const fixture = makeTrackedBluetooth({ rejectBulkOver: 244 })
    const transport = await connectTracked(fixture)
    await expect(transport.probeBulkChunk()).resolves.toBe(244)
    expect(fixture.bulkWrites).toEqual([253, 247, 244])
    await expect(transport.probeBulkChunk()).resolves.toBe(244)
    expect(fixture.bulkWrites).toEqual([253, 247, 244])
  })

  it('所有候选均被拒时报 write-failed 且尝试完整候选列表', async () => {
    const fixture = makeTrackedBluetooth({ rejectBulkOver: 10 })
    const transport = await connectTracked(fixture)
    await expect(transport.probeBulkChunk()).rejects.toMatchObject({
      code: 'write-failed',
      message: expect.stringContaining('探测 BULK 可写长度失败'),
    })
    expect(fixture.bulkWrites).toEqual([253, 247, 244, 240, 224, 208, 192, 176, 160, 144, 128, 112, 96, 80, 64, 48, 40, 32, 24, 20])
  })

  it('writeBulk 走 writeValueWithoutResponse 且拒绝超过已探测长度的包', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = await connectTracked(fixture)
    await transport.probeBulkChunk()
    const packet = new Uint8Array(253)
    await expect(transport.writeBulk(packet)).resolves.toBeUndefined()
    expect(fixture.bulk.writeValueWithoutResponse).toHaveBeenCalledTimes(2)
    expect(fixture.rx.writeValueWithResponse).not.toHaveBeenCalled()
    await expect(transport.writeBulk(new Uint8Array(254))).rejects.toMatchObject({
      code: 'write-failed',
      detail: 'mtu',
    })
    expect(fixture.bulk.writeValueWithoutResponse).toHaveBeenCalledTimes(2)
  })

  it('writeBulk 遇到瞬时 busy 会有限重试后成功', async () => {
    const fixture = makeTrackedBluetooth()
    const sleep = makeSleepSpy()
    const transport = new WebBluetoothTransport({ bluetooth: fixture.bluetooth, sleep })
    await transport.connect()
    const mocked = fixture.bulk.writeValueWithoutResponse as ReturnType<typeof vi.fn>
    mocked.mockRejectedValueOnce(networkError('GATT operation already in progress'))
    await expect(transport.writeBulk(new Uint8Array([0, 0, 0, 0, 1]))).resolves.toBeUndefined()
    expect(mocked).toHaveBeenCalledTimes(2)
    expect(sleep.mock.calls.map(([ms]) => ms)).toEqual([80])
  })

  it('重连后清空探测缓存，按新连接重新探测', async () => {
    const fixture = makeTrackedBluetooth()
    const transport = await connectTracked(fixture)
    await expect(transport.probeBulkChunk()).resolves.toBe(253)
    transport.disconnect()
    await transport.connect({ reuseDevice: true })
    await expect(transport.probeBulkChunk()).resolves.toBe(253)
    expect(fixture.bulkWrites).toEqual([253, 253])
  })
})

describe('WebBluetoothTransport.pickDevice（未配置配网在点击手势内先选设备）', () => {
  function makePickFixture(deviceName = 'EHome-node-2') {
    const fake = makeFakeBluetooth(async () => {})
    // makeFakeBluetooth 默认 server.connected=true（模拟已连接）；pickDevice 不建立连接。
    fake.server.connected = false
    const device = {
      id: 'dev-2',
      name: deviceName,
      gatt: fake.server,
      addEventListener: vi.fn(),
      removeEventListener: vi.fn(),
    }
    const requestDevice = vi.fn(async (_options: unknown) => device)
    const transport = new WebBluetoothTransport({
      bluetooth: { requestDevice } as unknown as BluetoothLike,
    })
    return { transport, requestDevice, device }
  }

  it('默认按 namePrefix=EHome- 过滤并保存所选设备（不建立 GATT 连接）', async () => {
    const { transport, requestDevice } = makePickFixture()
    const picked = await transport.pickDevice()
    expect(requestDevice).toHaveBeenCalledWith({
      filters: [{ namePrefix: 'EHome-' }],
      optionalServices: [BLE_GATT.service],
    })
    expect(picked).toEqual({ deviceId: 'dev-2', deviceName: 'EHome-node-2' })
    expect(transport.connected).toBe(false)
  })

  it('继续配网用精确 name 过滤（EHome-<node_id>）', async () => {
    const { transport, requestDevice } = makePickFixture('EHome-node-2')
    await transport.pickDevice({ name: 'EHome-node-2' })
    expect(requestDevice).toHaveBeenCalledWith({
      filters: [{ name: 'EHome-node-2' }],
      optionalServices: [BLE_GATT.service],
    })
  })

  it('选完设备后 connect({reuseDevice:true}) 复用同一设备，不再 requestDevice；disconnect 保留已选设备', async () => {
    const { transport, requestDevice } = makePickFixture()
    await transport.pickDevice({ namePrefix: 'EHome-' })
    const connection = await transport.connect({ reuseDevice: true })
    expect(connection.deviceName).toBe('EHome-node-2')
    expect(requestDevice).toHaveBeenCalledTimes(1)
    transport.disconnect()
    await transport.connect({ reuseDevice: true })
    expect(requestDevice).toHaveBeenCalledTimes(1)
  })

  it('用户取消选择（NotFoundError）收敛为 user-cancelled，且没有保存设备', async () => {
    const requestDevice = vi.fn(async () => {
      throw nameError('NotFoundError', 'User cancelled the requestDevice() chooser.')
    })
    const transport = new WebBluetoothTransport({
      bluetooth: { requestDevice } as unknown as BluetoothLike,
    })
    await expect(transport.pickDevice()).rejects.toMatchObject({ code: 'user-cancelled' })
    await expect(transport.connect({ reuseDevice: true })).rejects.toMatchObject({
      detail: 'no-device',
    })
  })
})
