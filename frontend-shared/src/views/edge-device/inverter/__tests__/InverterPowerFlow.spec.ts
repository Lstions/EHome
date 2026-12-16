import { describe, expect, it } from 'vitest'
import { mount } from '@vue/test-utils'
import InverterPowerFlow from '../InverterPowerFlow.vue'

/**
 * 逆变器「运行状态」（原「功率流向」）组件测试。
 *
 * 2026-12-16 视觉重构：组件根、节点、图例全部换成 rs-/rsm- 命名，
 *   桌面 920×372 SVG（节点 = 圆角卡 + 语义色图标 + 强调条 + chip），
 *   窄屏 DOM（图标 + 名称 / 大号主值 / 状态 chip + 竖向导线箭头）。
 * 但**props 契约与数值口径逐字未变**：本文件继续用后端真实字段名喂值，
 *   并断言「未知/越界值显示 —」「0 就是 0」这些既有承诺。
 *
 * 旧版曾用 battery_current（后端不存在的字段）导致「测试绿、线上灰」，
 * 所以 props 一律写后端真实字段。
 */

interface FlowProps {
  pvPower: number
  loadPower: number
  batteryVoltage: number
  batteryChargeCurrent: number
  batteryDischargeCurrent: number
  batteryBmsCurrent?: number | null
  batteryCapacity: number
  gridVoltage: number
  workMode: number | null
  apparentPower?: number
}

function mountFlow(props: Partial<FlowProps> = {}) {
  return mount(InverterPowerFlow, {
    props: {
      pvPower: 0,
      loadPower: 0,
      batteryVoltage: 0,
      batteryChargeCurrent: 0,
      batteryDischargeCurrent: 0,
      batteryBmsCurrent: null,
      batteryCapacity: 0,
      gridVoltage: 0,
      workMode: null,
      ...props,
    },
  })
}

/** 节点选择器：桌面 SVG 与窄屏 DOM 都用 data-branch 定位（结构可换，语义钩子不变）。 */
const node = (branch: string) => `[data-branch="${branch}"]`

describe('InverterPowerFlow（运行状态）', () => {
  it('renders PV/grid/load/battery values from real backend field names', () => {
    const wrapper = mountFlow({
      pvPower: 3000,
      loadPower: 1500,
      batteryVoltage: 51.2,
      batteryCapacity: 83,
      gridVoltage: 226.3,
      workMode: 3,
    })
    expect(wrapper.find(node('pv') + ' .rs-node__value').text()).toBe('3.00kW')
    expect(wrapper.find(node('load') + ' .rs-node__value').text()).toBe('1.50kW')
    expect(wrapper.find(node('grid') + ' .rs-node__value').text()).toBe('226.3V')
    expect(wrapper.find(node('battery') + ' .rs-node__value').text()).toBe('51.2V')
    // 容量从「主值行」移到副文本行，信息没丢
    expect(wrapper.find(node('battery') + ' .rs-node__sub').text()).toBe('剩余 83%')
    // work_mode=3 对应驱动 workModeMap 的 'B' = Battery
    expect(wrapper.find('.rs-hub__mode').text()).toBe('电池 Battery')
  })

  it('每条支路都有名称 + 状态 chip（方向不只靠颜色）', () => {
    const wrapper = mountFlow({
      pvPower: 3000, loadPower: 1500, gridVoltage: 226.3, workMode: 2,
      batteryDischargeCurrent: 10,
    })
    expect(wrapper.find(node('pv') + ' .rs-node__label').text()).toBe('光伏 PV')
    expect(wrapper.find(node('pv') + ' .rs-node__chip').text()).toBe('工作中')
    expect(wrapper.find(node('grid') + ' .rs-node__chip').text()).toBe('供电')
    expect(wrapper.find(node('load') + ' .rs-node__chip').text()).toBe('用电中')
    expect(wrapper.find(node('battery') + ' .rs-node__chip').text()).toBe('放电 10.0A')
  })

  it('marks PV and load as active when they carry power（节点高亮 + 连线实线）', () => {
    const wrapper = mountFlow({ pvPower: 3000, loadPower: 1500 })
    expect(wrapper.find(node('pv')).classes()).toContain('is-active')
    expect(wrapper.find(node('load')).classes()).toContain('is-active')
    expect(wrapper.findAll('path.rs-link')[0].classes()).toContain('is-flow')
    expect(wrapper.findAll('path.rs-link')[2].classes()).toContain('is-flow')
  })

  it('reads charging from batteryChargeCurrent, not from a signed current', () => {
    const wrapper = mountFlow({ batteryVoltage: 51.2, batteryChargeCurrent: 5.5 })
    expect(wrapper.find(node('battery') + ' .rs-node__chip').text()).toBe('充电 5.5A')
    expect(wrapper.find(node('battery')).classes()).toContain('is-charging')
    expect(wrapper.find(node('battery')).classes()).not.toContain('is-discharging')
    // 充电方向：连线语义色 = primary
    expect(wrapper.findAll('path.rs-link')[3].classes()).toContain('is-charge')
  })

  it('reads discharging from batteryDischargeCurrent', () => {
    const wrapper = mountFlow({ batteryVoltage: 52.3, batteryDischargeCurrent: 6 })
    expect(wrapper.find(node('battery') + ' .rs-node__chip').text()).toBe('放电 6.0A')
    expect(wrapper.find(node('battery')).classes()).toContain('is-discharging')
    expect(wrapper.find(node('battery')).classes()).not.toContain('is-charging')
    expect(wrapper.findAll('path.rs-link')[3].classes()).toContain('is-discharge')
  })

  it('shows idle when both charge and discharge currents are zero', () => {
    const wrapper = mountFlow({ batteryVoltage: 52, batteryChargeCurrent: 0, batteryDischargeCurrent: 0 })
    expect(wrapper.find(node('battery') + ' .rs-node__chip').text()).toBe('静止')
    expect(wrapper.find(node('battery')).classes()).not.toContain('is-charging')
    expect(wrapper.find(node('battery')).classes()).not.toContain('is-discharging')
    expect(wrapper.findAll('path.rs-link')[3].attributes('marker-end')).toBeUndefined()
  })

  it('renders idle system without any active nodes', () => {
    const wrapper = mountFlow()
    expect(wrapper.find(node('pv') + ' .rs-node__value').text()).toBe('0W')
    expect(wrapper.find(node('load') + ' .rs-node__value').text()).toBe('0W')
    expect(wrapper.find(node('pv')).classes()).not.toContain('is-active')
    expect(wrapper.find(node('grid')).classes()).not.toContain('is-active')
    expect(wrapper.find(node('pv') + ' .rs-node__chip').text()).toBe('空闲')
  })

  it('shows placeholder for missing work mode instead of guessing', () => {
    const wrapper = mountFlow({ workMode: null })
    expect(wrapper.find('.rs-hub__mode').text()).toBe('—')
  })

  /** 物理闸门：越界读数不得上图（历史脏数据里出现过 1e12V）。 */
  it('shows — instead of implausible voltage values', () => {
    const wrapper = mountFlow({ batteryVoltage: 1e12, gridVoltage: 5000 })
    expect(wrapper.find(node('battery') + ' .rs-node__value').text()).toBe('—')
    expect(wrapper.find(node('grid') + ' .rs-node__value').text()).toBe('—')
  })

  it('formats power at the W/kW boundary and for negatives', () => {
    const small = mountFlow({ pvPower: 999, loadPower: 0.4 })
    expect(small.find(node('pv') + ' .rs-node__value').text()).toBe('999W')
    expect(small.find(node('load') + ' .rs-node__value').text()).toBe('0W')

    const large = mountFlow({ pvPower: 1000, loadPower: 12500 })
    expect(large.find(node('pv') + ' .rs-node__value').text()).toBe('1.00kW')
    expect(large.find(node('load') + ' .rs-node__value').text()).toBe('12.50kW')

    const negative = mountFlow({ pvPower: -1500, loadPower: -999 })
    expect(negative.find(node('pv') + ' .rs-node__value').text()).toBe('-1.50kW')
    expect(negative.find(node('load') + ' .rs-node__value').text()).toBe('-999W')
    // 负功率没有物理含义 ⇒ 不画箭头、不高亮（normalizePower 在 powerFlow.ts 里）
    expect(negative.find(node('pv')).classes()).not.toContain('is-active')
  })

  it('负载的视在功率作为副文本展示（apparentPower 有值才显示）', () => {
    const withVa = mountFlow({ loadPower: 612, apparentPower: 652 })
    expect(withVa.find(node('load') + ' .rs-node__sub').text()).toBe('视在 652VA')
    const withoutVa = mountFlow({ loadPower: 612 })
    expect(withoutVa.find(node('load') + ' .rs-node__sub').text()).toBe('交流负载')
  })

  /** 组件更名为「运行状态」：读屏根标签同步，不能还念「功率流向」。 */
  it('读屏根标签是「运行状态：…」并覆盖四条支路方向', () => {
    const wrapper = mountFlow({ pvPower: 1000, loadPower: 219, batteryDischargeCurrent: 6, gridVoltage: 231.5, workMode: 3 })
    const svg = wrapper.find('svg.rs-svg')
    expect(svg.attributes('role')).toBe('img')
    const label = svg.attributes('aria-label') ?? ''
    expect(label).toContain('运行状态：')
    expect(label).not.toContain('功率流向')
    expect(label).toContain('光伏流入逆变器')
    expect(label).toContain('负载流出逆变器')
    expect(label).toContain('电池放电 6.0A')
  })

  it('图例保留既有语义（实测工作中 / 空闲 / 实线=能量流 / 灰色虚线）', () => {
    const wrapper = mountFlow({ gridVoltage: 231.5, workMode: 3 })
    const text = wrapper.find('.rs-legend').text()
    expect(text).toContain('实测工作中')
    expect(text).toContain('空闲')
    expect(text).toContain('实线 = 能量流')
    expect(text).toContain('灰色虚线 = 已接入未使用')
    expect(text).toContain('电网已接入，当前未使用')
  })
})
