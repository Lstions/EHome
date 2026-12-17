import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import { describe, expect, it } from 'vitest'

// 蓝牙本地管理页的入口可达性（方案 v0.2 §6.4 / §9.3）：
// 页面本身是“参数化详情路由 + 真实 BLE”，e2e 无法审计，因此用源码门禁钉住
// 「节点总览 → 蓝牙本地管理」这一跳与路由注册，防止后续改动把入口弄丢。
const overview = readFileSync(resolve(process.cwd(), 'src/views/node/NodeOverview.vue'), 'utf8')
const router = readFileSync(resolve(process.cwd(), 'src/router/index.ts'), 'utf8')

describe('节点页到蓝牙本地管理的入口', () => {
  it('路由已注册：NodeBleManage → views/device-ble/BluetoothManage.vue', () => {
    expect(router).toMatch(/name:\s*'NodeBleManage'/)
    expect(router).toMatch(/views\/device-ble\/BluetoothManage\.vue/)
  })

  it('节点总览页头提供“蓝牙本地管理”入口并跳转 NodeBleManage', () => {
    expect(overview).toContain('data-test="node-ble-entry"')
    expect(overview).toContain('蓝牙本地管理')
    expect(overview).toContain("router.push({ name: 'NodeBleManage', params: { id: serial } })")
  })
})
