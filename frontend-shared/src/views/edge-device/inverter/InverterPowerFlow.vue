<template>
  <div class="rs-root">
    <!--
      运行状态（原「功率流向」）—— 2026-12-16 视觉重构。

      ⚠ 只改视觉与信息结构，**方向语义一行没动**：
        每条支路的 dir / active / 文案全部来自 ./powerFlow.ts 的纯函数（单一事实源），
        本组件只负责「把已经判好的结论画出来」。改版前后：
          · 节点配色、连线箭头、读屏摘要、BMS 标注 —— 同一个 flow 对象派生；
          · 桌面 SVG 与窄屏 DOM 两套结构 —— 共享同一批 computed，不各判一次。
      2026-10-23 的报障（「明明电池放电，方向却指向电池」）根因就是「两套判定各写一次」，
      这次重构没有重新引入那个形态。

      视觉语言（对齐 designs/inverter-settings-2026-12-16 与 devicePageDesign.css）：
        · 节点 = 白底圆角卡 + 语义色图标块 + 左侧强调条（活跃才有），数值 24px 等宽数字；
        · 中心「逆变器」= 主色浅底枢纽卡，显示工作模式（驱动 workModeMap 的字母+中文）；
        · 连线 = 语义色实线 + 终点箭头，活跃支路叠一条「能量脉冲」（尊重 prefers-reduced-motion）；
        · 已接入未使用 = 灰色虚线；未接入 = 更淡的点线；读数矛盾 = 橙色虚线（绝不猜方向）。
    -->
    <svg
      v-if="!isMobileViewport"
      class="rs-svg"
      viewBox="0 0 920 372"
      xmlns="http://www.w3.org/2000/svg"
      role="img"
      :aria-label="statusSummary"
    >
      <!-- 箭头头部按语义分色：方向是本组件的头号信息，箭头不能是最弱的一环 -->
      <defs>
        <marker
          id="rs-arrow-flow" viewBox="0 0 10 10" markerWidth="10" markerHeight="10"
          refX="9" refY="5" orient="auto" markerUnits="userSpaceOnUse"
        >
          <path class="rs-marker rs-marker--flow" d="M1,1 L9,5 L1,9 Z" />
        </marker>
        <marker
          id="rs-arrow-charge" viewBox="0 0 10 10" markerWidth="10" markerHeight="10"
          refX="9" refY="5" orient="auto" markerUnits="userSpaceOnUse"
        >
          <path class="rs-marker rs-marker--charge" d="M1,1 L9,5 L1,9 Z" />
        </marker>
        <marker
          id="rs-arrow-discharge" viewBox="0 0 10 10" markerWidth="10" markerHeight="10"
          refX="9" refY="5" orient="auto" markerUnits="userSpaceOnUse"
        >
          <path class="rs-marker rs-marker--discharge" d="M1,1 L9,5 L1,9 Z" />
        </marker>
      </defs>

      <!-- 连线（先画，节点卡压在上层，端头藏进卡片边） -->
      <g class="rs-links">
        <path
          v-for="link in desktopLinks"
          :key="link.key"
          class="rs-link"
          :class="link.cls"
          :d="link.d"
          :marker-end="link.marker"
        ><title>{{ link.text }}</title></path>
      </g>
      <!-- 能量脉冲：叠在实线上的短虚线，只表示「有能量在动」，方向仍由箭头承担 -->
      <g v-if="desktopPulses.length" class="rs-pulses" aria-hidden="true">
        <path
          v-for="link in desktopPulses"
          :key="link.key"
          class="rs-pulse"
          :class="link.cls"
          :d="link.d"
          pathLength="100"
        />
      </g>

      <!-- 四个支路节点 -->
      <g
        v-for="node in desktopNodes"
        :key="node.key"
        class="rs-node"
        :data-branch="node.key"
        :data-status="node.status"
        :class="node.cls"
      >
        <rect :x="node.x" :y="node.y" width="244" height="112" rx="16" class="rs-node__card" />
        <!-- 左侧强调条：活跃支路才有，颜色 = 该支路语义色（不靠颜色单通道，chip 与箭头同时表达方向） -->
        <rect :x="node.x" :y="node.y + 28" width="3.5" height="56" rx="1.75" class="rs-node__bar" />
        <rect :x="node.x + 16" :y="node.y + 18" width="36" height="36" rx="10" class="rs-node__icon-bg" />
        <svg
          class="rs-node__icon" :x="node.x + 24" :y="node.y + 26"
          width="20" height="20" viewBox="0 0 24 24" aria-hidden="true"
        >
          <path v-for="(d, i) in node.icon" :key="i" :d="d" />
        </svg>
        <text class="rs-node__label" :x="node.x + 62" :y="node.y + 41">{{ node.label }}</text>
        <text class="rs-node__chip" :class="'is-' + node.chipTone" :x="node.x + 228" :y="node.y + 41" text-anchor="end">{{ node.chip }}</text>
        <text class="rs-node__value" :x="node.x + 16" :y="node.y + 84">{{ node.valueNum }}<tspan class="rs-node__unit" dx="2">{{ node.valueUnit }}</tspan></text>
        <text class="rs-node__sub" :x="node.x + 16" :y="node.y + 104">{{ node.sub }}</text>
      </g>

      <!-- 逆变器枢纽：工作模式是「谁在供电」的判定依据（gridFlow 消费它），必须露在图上 -->
      <g class="rs-hub">
        <rect x="360" y="101" width="200" height="170" rx="28" class="rs-hub__bg" />
        <svg class="rs-hub__icon" x="442" y="126" width="36" height="36" viewBox="0 0 24 24" aria-hidden="true">
          <path d="M13 2 4 14h6l-1 8 9-12h-6l1-8z" />
        </svg>
        <text class="rs-hub__title" x="460" y="200" text-anchor="middle">逆变器</text>
        <text class="rs-hub__mode" x="460" y="224" text-anchor="middle">{{ workModeLabel }}</text>
      </g>
    </svg>

    <!--
      窄屏（≤768px）：DOM 版。
      为什么不用桌面那张 920 固有宽的 SVG 等比缩放：390px 视口下 scale≈0.4，
      24px 主值实显 10px、11px 副文本实显 4px —— 图表的意义就是读数，缩到读不出等于删掉。
      结构：上排 = 能量来源（光伏 / 电网），中间 = 逆变器枢纽，下排 = 用电与储能（负载 / 电池），
      连接位是**每列独立**的竖向导线 + 箭头（方向仍由 flow 派生，不写死）。
    -->
    <div
      v-else
      class="rs-mobile"
      data-testid="running-status-mobile"
      role="group"
      :aria-label="statusSummary"
    >
      <div class="rsm-row">
        <div
          v-for="node in mobileNodes.top"
          :key="node.key"
          class="rsm-node"
          :data-branch="node.key"
          :data-status="node.status"
          :class="node.cls"
        >
          <div class="rsm-node__head">
            <span class="rsm-node__icon">
              <svg viewBox="0 0 24 24" width="16" height="16" aria-hidden="true">
                <path v-for="(d, i) in node.icon" :key="i" :d="d" />
              </svg>
            </span>
            <span class="rsm-node__label">{{ node.label }}</span>
          </div>
          <div class="rsm-node__value">{{ node.valueNum }}<span class="rsm-node__unit">{{ node.valueUnit }}</span></div>
          <span class="rsm-node__chip" :class="'is-' + node.chipTone">{{ node.chip }}</span>
        </div>
      </div>

      <div class="rsm-wires">
        <div
          v-for="wire in mobileWires.top"
          :key="wire.key"
          class="rsm-wire"
          :class="wire.cls"
          :data-branch="wire.key"
          :data-arrow="wire.arrow"
          role="img"
          :aria-label="wire.label"
        >
          <span class="rsm-wire__track" aria-hidden="true" />
          <span class="rsm-wire__head" aria-hidden="true" />
        </div>
      </div>

      <div class="rsm-hub">
        <span class="rsm-hub__icon">
          <svg viewBox="0 0 24 24" width="18" height="18" aria-hidden="true">
            <path d="M13 2 4 14h6l-1 8 9-12h-6l1-8z" />
          </svg>
        </span>
        <span class="rsm-hub__title">逆变器</span>
        <span class="rsm-hub__mode">{{ workModeLabel }}</span>
      </div>

      <div class="rsm-wires">
        <div
          v-for="wire in mobileWires.bottom"
          :key="wire.key"
          class="rsm-wire"
          :class="wire.cls"
          :data-branch="wire.key"
          :data-arrow="wire.arrow"
          role="img"
          :aria-label="wire.label"
        >
          <span class="rsm-wire__track" aria-hidden="true" />
          <span class="rsm-wire__head" aria-hidden="true" />
        </div>
      </div>

      <div class="rsm-row">
        <div
          v-for="node in mobileNodes.bottom"
          :key="node.key"
          class="rsm-node"
          :data-branch="node.key"
          :data-status="node.status"
          :class="node.cls"
        >
          <div class="rsm-node__head">
            <span class="rsm-node__icon">
              <svg viewBox="0 0 24 24" width="16" height="16" aria-hidden="true">
                <path v-for="(d, i) in node.icon" :key="i" :d="d" />
              </svg>
            </span>
            <span class="rsm-node__label">{{ node.label }}</span>
          </div>
          <div class="rsm-node__value">{{ node.valueNum }}<span class="rsm-node__unit">{{ node.valueUnit }}</span></div>
          <span class="rsm-node__chip" :class="'is-' + node.chipTone">{{ node.chip }}</span>
        </div>
      </div>
    </div>

    <!--
      图例：不是装饰，是「读图规则」。语义必须保留（实测工作中 / 空闲 / 实线=能量流 /
      灰色虚线=已接入未使用 / 电网已接入但未使用 / 电网未接入 / 电池电流取自 BMS）。
      重排为等宽 chips + 说明行，比改前一行 12px 灰字更易扫读。
    -->
    <div class="rs-legend">
      <span class="rs-legend__item"><i class="rs-dot is-on" aria-hidden="true" />实测工作中</span>
      <span class="rs-legend__item"><i class="rs-dot is-idle" aria-hidden="true" />空闲</span>
      <span class="rs-legend__item"><i class="rs-swatch is-flow" aria-hidden="true" />实线 = 能量流</span>
      <span class="rs-legend__item"><i class="rs-swatch is-idle" aria-hidden="true" />灰色虚线 = 已接入未使用</span>
      <!-- 市电模式直接按工作模式判定为供电；电池/待机等才显示「已接入未使用」 -->
      <span v-if="grid.connected && !grid.active" class="rs-legend-note is-idle">
        电网已接入，当前{{ grid.status }}
      </span>
      <span v-else-if="!grid.connected" class="rs-legend-note">电网未接入（无电压）</span>
      <!--
        电池方向来自 BMS（逆变器自身两路电流均为 0）：把数据源写进图例。
        不写的后果是同一页顶部电池卡仍显示逆变器自己的 0A/静止 —— 用户会以为图错了。
      -->
      <span v-if="battery.source === 'bms'" class="rs-legend-note">
        电池电流取自 BMS（逆变器电池电流寄存器读 0A）
      </span>
    </div>
  </div>
</template>

<script setup lang="ts">
import { computed, onUnmounted, ref } from 'vue'
import { formatPower } from '@/utils/format'
import {
  batteryFlow, gridFlow, loadFlow, pvFlow,
  type BatteryFlow, type BranchDir, type BranchFlow, type GridFlow,
} from './powerFlow'

/**
 * 窄屏用 DOM 版布局（结构变化，CSS 媒体查询只能隐藏不能换结构）。
 * SSR/测试环境没有 matchMedia 时按桌面渲染，保证既有契约测试稳定。
 */
const MOBILE_MAX = 768
const isMobileViewport = ref(
  typeof window !== 'undefined' && typeof window.matchMedia === 'function'
    ? window.matchMedia(`(max-width: ${MOBILE_MAX}px)`).matches
    : false,
)
let mobileMql: MediaQueryList | null = null
const onMobileChange = (e: MediaQueryListEvent) => { isMobileViewport.value = e.matches }
if (typeof window !== 'undefined' && typeof window.matchMedia === 'function') {
  mobileMql = window.matchMedia(`(max-width: ${MOBILE_MAX}px)`)
  mobileMql.addEventListener('change', onMobileChange)
}
onUnmounted(() => {
  mobileMql?.removeEventListener('change', onMobileChange)
  mobileMql = null
})

const props = defineProps<{
  /** 光伏总功率（pv1_power + pv2_power + …） */
  pvPower: number
  /** 负载有功功率（output_active_power） */
  loadPower: number
  /** 电池电压（battery_voltage，单位 V） */
  batteryVoltage: number
  /** 电池充电电流（battery_charge_current，A）——“充电”= 该字段 > 0 */
  batteryChargeCurrent: number
  /** 电池放电电流（battery_discharge_current，A）——“放电”= 该字段 > 0 */
  batteryDischargeCurrent: number
  /**
   * 同节点 BMS 的**有符号**电流（A，正=充电 / 负=放电）；没有可用读数时传 null/undefined。
   *
   * 为什么需要：逆变器 HBAT 的充/放电电流是两个独立寄存器、整安培分辨率，实测会
   * 连续数分钟读 0，而电池正在放电 2A（2026-11-19 用户报障「BMS 都在放电了，
   * 流向图还显示静止」）。只凭逆变器自己的读数，等于把「没测到」显示成「静止」。
   *
   * 判定顺序见 powerFlow.ts batteryFlow：逆变器任一路 > 0 时用逆变器自己的测量，
   * 只有两路都为 0 才回退到 BMS；两源方向相反时仍不猜方向。
   */
  batteryBmsCurrent?: number | null
  /** 电池剩余容量（battery_capacity，%） */
  batteryCapacity: number
  /** 市电电压（grid_voltage，V） */
  gridVoltage: number
  /** 工作模式数值（work_mode）：中心节点文案 + 电网支路「是否参与供能」判定 */
  workMode: number | null
  /** 输出视在功率（output_apparent_power，VA），仅用于展示 */
  apparentPower?: number
}>()

/**
 * 工作模式解码 —— 与 InverterStatusGrid 同表。
 *
 * ⚠ 数值↔字母对应来自驱动（inverter_techfine.go:424 workModeMap）：
 *   P=0 S=1 L=2 B=3 F=4 D=5 X=6
 * 标签里带上字母是为了让"界面显示的模式"和"设备回的字符"能一眼对上 ——
 * 这类映射一旦漂移不会报错，只会静默说错话。
 */
const WORK_MODE_MAP: Record<number, string> = {
  0: '开机 Power-on', 1: '待机 Standby', 2: '市电 Line', 3: '电池 Battery',
  4: '故障 Fault', 5: '关机 Shutdown', 6: '测试 Test',
}

const workModeLabel = computed(() => {
  const m = props.workMode
  if (m === null || m === undefined || isNaN(Number(m))) return '—'
  return WORK_MODE_MAP[Number(m)] ?? `模式${m}`
})

/**
 * 每条支路的能量方向 —— 全部来自 powerFlow.ts 的**纯函数单一事实源**。
 *
 * 为什么不在组件里各判一次（改前的形态）：
 *   电池方向在标签里判了一次（读两个电流字段），箭头却在模板里写死成「逆变器 → 电池」。
 *   两套判定之间没有任何约束，于是出现「文字说放电、箭头指电池」的自相矛盾（用户报障）。
 *   现在方向只有一处结论，标签、节点配色、SVG 箭头、窄屏箭头全部由它派生。
 */
const pv = computed(() => pvFlow(props.pvPower))
const grid = computed(() => gridFlow(props.gridVoltage, props.workMode))
const load = computed(() => loadFlow(props.loadPower))
const battery = computed(() => batteryFlow(
  props.batteryChargeCurrent,
  props.batteryDischargeCurrent,
  props.batteryBmsCurrent,
))

/**
 * 图上电池标签：用 BMS 判向时注明读数来源。
 *
 * 不注明的后果是"页面自相矛盾"：逆变器电池卡（同一页顶部）仍显示它自己的 0A/静止，
 * 而流向图却在放电 —— 用户会以为是图错了。注明「BMS」把两个数据源的边界说清楚。
 */
const batteryLabel = computed(() =>
  battery.value.source === 'bms' ? `${battery.value.label} · BMS` : battery.value.label)

/* ─────────────────────────── 展示模型 ─────────────────────────── */

type NodeKind = 'pv' | 'grid' | 'load' | 'battery'
type ChipTone = 'success' | 'primary' | 'warning' | 'neutral' | 'muted'

interface NodeView {
  key: NodeKind
  label: string
  valueNum: string
  valueUnit: string
  sub: string
  chip: string
  chipTone: ChipTone
  x: number
  y: number
  icon: string[]
  cls: string[]
  status?: string
}

interface LinkView {
  key: NodeKind
  d: string
  marker?: string
  cls: string[]
  text: string
}

/** 24×24 描边图标（stroke=currentColor，fill=none 由 CSS 统一给）。 */
const ICONS: Record<NodeKind | 'hub', string[]> = {
  pv: [
    'M12 5.5a6.5 6.5 0 1 0 0 13 6.5 6.5 0 0 0 0-13z',
    'M12 2v2.2M12 19.8V22M2 12h2.2M19.8 12H22',
    'M4.9 4.9l1.6 1.6M17.5 17.5l1.6 1.6M19.1 4.9l-1.6 1.6M6.5 17.5l-1.6 1.6',
  ],
  grid: [
    'M5 21 12 3l7 18',
    'M12 3v18',
    'M8.2 8.4h7.6',
    'M6.8 13.2h10.4',
    'M8.6 17.4h6.8',
  ],
  load: [
    'M3 10.4 12 3l9 7.4',
    'M5.2 9.6V20a1 1 0 0 0 1 1h11.6a1 1 0 0 0 1-1V9.6',
    'M9.6 21v-6.2h4.8V21',
  ],
  battery: [
    'M3.6 8.2h13.2a1.6 1.6 0 0 1 1.6 1.6v4.4a1.6 1.6 0 0 1-1.6 1.6H3.6A1.6 1.6 0 0 1 2 14.2v-4.4a1.6 1.6 0 0 1 1.6-1.6z',
    'M21.6 10.6v2.8',
    'M6 10.2v3.6M9.4 10.2v3.6',
  ],
  hub: ['M13 2 4 14h6l-1 8 9-12h-6l1-8z'],
}

/** 桌面卡片坐标（viewBox 920×372，卡片 244×112）。 */
const POS: Record<NodeKind, { x: number; y: number }> = {
  pv: { x: 8, y: 20 },
  grid: { x: 8, y: 240 },
  load: { x: 668, y: 20 },
  battery: { x: 668, y: 240 },
}

/**
 * 连线路径：方向不同 ⇒ **起点/终点互换**（否则 marker-end 永远落在电池端，
 * 正是用户看到的"放电却指向电池"）。弧线控制点同步镜像，保证曲线形状不突变。
 * 端点离卡片边留 8px，箭头尖端不压边框。
 */
function linkPath(kind: NodeKind, dir: BranchDir): string {
  switch (kind) {
    case 'pv': return 'M252,76 C300,76 302,158 352,158'
    case 'grid': return 'M252,296 C300,296 302,214 352,214'
    case 'load': return 'M568,158 C620,158 618,76 668,76'
    case 'battery':
      return dir === 'in'
        ? 'M668,296 C618,296 620,214 568,214' // 放电：电池 → 逆变器
        : 'M568,214 C620,214 618,296 668,296' // 充电/静止：逆变器 → 电池
  }
}

/**
 * 支路视觉类：活跃 / 充电 / 放电 / 已接入未使用 / 未接入 / 读数矛盾。
 * 同一组类名同时用于 SVG 与窄屏 DOM，避免两端语义漂移。
 */
function flowCls(flow: BranchFlow, kind: NodeKind): string[] {
  const cls: string[] = []
  if (flow.active) cls.push('is-active')
  if (kind === 'battery') {
    const b = flow as BatteryFlow
    if (b.cls === 'charging') cls.push('is-charging')
    if (b.cls === 'discharging') cls.push('is-discharging')
  }
  if (kind === 'grid') {
    const g = flow as GridFlow
    if (!g.connected) cls.push('is-off')
    else if (!g.active) cls.push('is-idle')
  } else if (!flow.active) {
    cls.push('is-idle')
  }
  // 有读数但方向不可判定（充放电流同时非零 / 两源矛盾）：橙色虚线，不猜方向
  if (flow.active && flow.dir === 'none') cls.push('is-conflict')
  return cls
}

/**
 * 连线/导线的视觉类：语义色 + 空闲/未接入/矛盾三种弱化形态。
 * 与节点上的 flowCls 分开：节点讲「高亮」，连线讲「什么颜色」。
 */
function linkCls(flow: BranchFlow, kind: NodeKind): string[] {
  if (flow.active && flow.dir === 'none') return ['is-conflict']
  if (flow.dir === 'none') {
    if (kind === 'grid') return (flow as GridFlow).connected ? ['is-idle'] : ['is-off']
    return ['is-idle']
  }
  if (kind === 'battery') {
    return [(flow as BatteryFlow).cls === 'charging' ? 'is-charge' : 'is-discharge']
  }
  return ['is-flow']
}

/**
 * 只有「有可判定流动」的支路才画箭头；静止/矛盾读数不画，绝不猜方向。
 * 箭头头部与连线同色（充=primary、放=warning、其余流动=success）。
 */
function arrowMarker(flow: BranchFlow, kind: NodeKind): string | undefined {
  if (flow.dir === 'none') return undefined
  if (kind === 'battery') {
    return (flow as BatteryFlow).cls === 'charging' ? 'url(#rs-arrow-charge)' : 'url(#rs-arrow-discharge)'
  }
  return 'url(#rs-arrow-flow)'
}

/** 物理闸门：把不可能的读数当作"没有数据"（历史脏数据 1e12V 不得上图）。 */
function sane(v: number | undefined | null, min: number, max: number): number | null {
  if (v === undefined || v === null) return null
  const n = Number(v)
  if (isNaN(n) || n < min || n > max) return null
  return n
}

const capacityPct = computed(() => {
  const v = sane(props.batteryCapacity, 0, 100)
  return v === null ? '—' : v.toFixed(0)
})

function fmtPower(w: number | undefined | null): string {
  const v = sane(w, -20000, 20000)
  return v === null ? '—' : formatPower(v)
}

function fmtVolt(v: number | undefined | null): string {
  const n = sane(v, 0, 1000)
  return n === null ? '—' : `${n.toFixed(1)}V`
}

/** 视在功率（VA）—— 只在有合法读数时展示，避免给负载卡片编一个单位。 */
function fmtApparent(v: number | undefined | null): string {
  const n = sane(v, 0, 60000)
  if (n === null) return ''
  return n >= 1000 ? `${(n / 1000).toFixed(2)}kVA` : `${n.toFixed(0)}VA`
}

/** 「2.58kW」→ { num: '2.58', unit: 'kW' }：数值与单位分开排版，单位降一档字号。 */
function splitUnit(text: string): { num: string; unit: string } {
  const m = /^(-?[\d.,]+)(.*)$/.exec(text)
  if (!m) return { num: text, unit: '' }
  return { num: m[1], unit: m[2] }
}

function batteryChipTone(b: BatteryFlow): ChipTone {
  if (b.cls === 'charging') return 'primary'
  if (b.cls === 'discharging') return 'warning'
  if (b.active && b.dir === 'none') return 'warning'
  return 'neutral'
}

function gridChipTone(g: GridFlow): ChipTone {
  if (g.status === '供电') return 'success'
  if (g.status === '未接入') return 'muted'
  return 'neutral'
}

function buildNode(
  key: NodeKind,
  label: string,
  value: { num: string; unit: string },
  sub: string,
  flow: BranchFlow,
  chip: string,
  chipTone: ChipTone,
  status?: string,
): NodeView {
  return {
    key,
    label,
    valueNum: value.num,
    valueUnit: value.unit,
    sub,
    chip,
    chipTone,
    x: POS[key].x,
    y: POS[key].y,
    icon: ICONS[key],
    cls: flowCls(flow, key),
    status,
  }
}

const desktopNodes = computed<NodeView[]>(() => [
  buildNode('pv', '光伏 PV', splitUnit(fmtPower(props.pvPower)), '直流输入',
    pv.value, pv.value.active ? '工作中' : '空闲', pv.value.active ? 'success' : 'neutral'),
  buildNode('grid', '电网', splitUnit(fmtVolt(props.gridVoltage)), '交流输入',
    grid.value, grid.value.status, gridChipTone(grid.value), grid.value.status),
  buildNode('load', '负载', splitUnit(fmtPower(props.loadPower)),
    fmtApparent(props.apparentPower) ? `视在 ${fmtApparent(props.apparentPower)}` : '交流负载',
    load.value, load.value.active ? '用电中' : '空闲', load.value.active ? 'success' : 'neutral'),
  buildNode('battery', '电池', splitUnit(fmtVolt(props.batteryVoltage)), `剩余 ${capacityPct.value}%`,
    battery.value, batteryLabel.value, batteryChipTone(battery.value)),
])

const mobileNodes = computed(() => ({
  top: desktopNodes.value.filter((n) => n.key === 'pv' || n.key === 'grid'),
  bottom: desktopNodes.value.filter((n) => n.key === 'load' || n.key === 'battery'),
}))

const desktopLinks = computed<LinkView[]>(() => [
  { key: 'pv', d: linkPath('pv', pv.value.dir), marker: arrowMarker(pv.value, 'pv'), cls: linkCls(pv.value, 'pv'), text: pv.value.text },
  { key: 'grid', d: linkPath('grid', grid.value.dir), marker: arrowMarker(grid.value, 'grid'), cls: linkCls(grid.value, 'grid'), text: grid.value.text },
  { key: 'load', d: linkPath('load', load.value.dir), marker: arrowMarker(load.value, 'load'), cls: linkCls(load.value, 'load'), text: load.value.text },
  { key: 'battery', d: linkPath('battery', battery.value.dir), marker: arrowMarker(battery.value, 'battery'), cls: linkCls(battery.value, 'battery'), text: battery.value.text },
])

/** 只有真正在流动的支路才叠脉冲；静止/矛盾不画（矛盾时 dir 为 none 但 active 为 true，也不动）。 */
const PULSE_CLS = ['is-flow', 'is-charge', 'is-discharge']
const desktopPulses = computed(() =>
  desktopLinks.value.filter((l) => l.cls.some((c) => PULSE_CLS.includes(c))))

/* ── 窄屏：竖向导线 + 方向箭头（全部由 flow 派生，不写死） ── */

function wireArrow(flow: BranchFlow, side: 'top' | 'bottom'): 'down' | 'up' | 'none' {
  if (flow.dir === 'none') return 'none'
  // 上排节点在枢纽上方：流入 = 向下；下排节点在下方：流出 = 向下
  if (side === 'top') return flow.dir === 'in' ? 'down' : 'up'
  return flow.dir === 'out' ? 'down' : 'up'
}

function dirWord(flow: BranchFlow): string {
  if (flow.dir === 'in') return '流入逆变器'
  if (flow.dir === 'out') return '流出逆变器'
  return '无流动'
}

/** 电网的读屏摘要：市电模式直接说流入；电池/待机等说已接入未使用。 */
function gridLinkWord(flow: GridFlow): string {
  if (!flow.connected) return '未接入'
  if (flow.active) return '流入逆变器'
  return `已接入，${flow.status}`
}

function wireLabel(flow: BranchFlow, side: 'top' | 'bottom', name: string): string {
  if (flow.active && flow.dir === 'none') return `${name}：读数矛盾，不判定方向`
  if (flow.dir === 'none') return `${name}：无流动`
  const dir = side === 'top'
    ? (flow.dir === 'in' ? '向下流入逆变器' : '向上流出逆变器')
    : (flow.dir === 'out' ? '向下流出逆变器' : '向上流入逆变器')
  return `${name}：${dir}`
}

const mobileWires = computed(() => ({
  top: [
    { key: 'pv', arrow: wireArrow(pv.value, 'top'), cls: linkCls(pv.value, 'pv'), label: wireLabel(pv.value, 'top', '光伏') },
    // 电网的读屏文案要带上「接入 / 未使用 / 未接入」——「无流动」会丢掉"市电接着但没在供能"这个关键事实
    { key: 'grid', arrow: wireArrow(grid.value, 'top'), cls: linkCls(grid.value, 'grid'), label: `电网：${gridLinkWord(grid.value)}` },
  ],
  bottom: [
    { key: 'load', arrow: wireArrow(load.value, 'bottom'), cls: linkCls(load.value, 'load'), label: wireLabel(load.value, 'bottom', '负载') },
    { key: 'battery', arrow: wireArrow(battery.value, 'bottom'), cls: linkCls(battery.value, 'battery'), label: wireLabel(battery.value, 'bottom', '电池') },
  ],
}))

/** 读屏摘要（根节点 aria-label）：四条支路的方向一句话说清，不依赖颜色。 */
const statusSummary = computed(() =>
  `运行状态：光伏${dirWord(pv.value)}，电网${gridLinkWord(grid.value)}，`
  + `负载${dirWord(load.value)}，电池${batteryLabel.value}（${dirWord(battery.value)}）`)
</script>

<style scoped>
.rs-root {
  display: flex;
  flex-direction: column;
  align-items: center;
  width: 100%;
  min-width: 0;
  padding: 4px 0 2px;
}

/* ───────────── 桌面 SVG ───────────── */
.rs-svg {
  width: 100%;
  max-width: 1000px;
  height: auto;
  display: block;
  min-width: 0;
  font-family: inherit;
}

.rs-node__card {
  fill: var(--card-bg);
  stroke: var(--el-border-color-lighter);
  stroke-width: 1.5;
  transition: stroke 0.2s ease;
}
.rs-node.is-active .rs-node__card { stroke: var(--el-border-color); }

/* 强调条：活跃支路才亮，颜色由下方 data-branch 语义色接管 */
.rs-node__bar { fill: transparent; transition: fill 0.2s ease; }
.rs-node.is-active .rs-node__bar { fill: var(--rs-tone); }

.rs-node__icon-bg { fill: var(--rs-tone-soft); }
.rs-node__icon { color: var(--rs-tone); }
.rs-node__icon path {
  fill: none;
  stroke: currentColor;
  stroke-width: 1.7;
  stroke-linecap: round;
  stroke-linejoin: round;
}

.rs-node__label {
  font-size: 13px;
  font-weight: 600;
  fill: var(--el-text-color-primary);
}
.rs-node__value {
  font-size: 24px;
  font-weight: 600;
  fill: var(--el-text-color-primary);
  font-variant-numeric: tabular-nums;
  letter-spacing: -0.2px;
}
.rs-node__unit {
  font-size: 13px;
  font-weight: 500;
  fill: var(--el-text-color-secondary);
  letter-spacing: 0;
}
.rs-node__sub {
  font-size: 11.5px;
  fill: var(--el-text-color-secondary);
}
.rs-node__chip {
  font-size: 11px;
  font-weight: 600;
}
.rs-node__chip.is-success { fill: var(--el-color-success); }
.rs-node__chip.is-primary { fill: var(--el-color-primary); }
.rs-node__chip.is-warning { fill: var(--el-color-warning); }
.rs-node__chip.is-neutral { fill: var(--el-text-color-regular); }
.rs-node__chip.is-muted { fill: var(--el-text-color-placeholder); }

/* 支路语义色（亮/暗主题都由 token 自动切换） */
.rs-node[data-branch='pv'] { --rs-tone: var(--el-color-warning); --rs-tone-soft: var(--el-color-warning-light-9); }
.rs-node[data-branch='grid'] { --rs-tone: var(--el-color-primary); --rs-tone-soft: var(--el-color-primary-light-9); }
.rs-node[data-branch='load'] { --rs-tone: var(--el-color-info); --rs-tone-soft: var(--el-color-info-light-9); }
.rs-node[data-branch='battery'] { --rs-tone: var(--el-color-success); --rs-tone-soft: var(--el-color-success-light-9); }
.rs-node[data-branch='battery'].is-discharging { --rs-tone: var(--el-color-warning); --rs-tone-soft: var(--el-color-warning-light-9); }
.rs-node[data-branch='battery'].is-charging { --rs-tone: var(--el-color-primary); --rs-tone-soft: var(--el-color-primary-light-9); }
.rs-node.is-idle .rs-node__value,
.rs-node.is-off .rs-node__value { fill: var(--el-text-color-regular); }

/* 枢纽 */
.rs-hub__bg {
  fill: var(--el-color-primary-light-9);
  stroke: var(--el-color-primary-light-7);
  stroke-width: 1.5;
}
.rs-hub__icon {
  color: var(--el-color-primary);
  fill: currentColor;
  stroke: none;
}
.rs-hub__title {
  font-size: 15px;
  font-weight: 600;
  fill: var(--el-text-color-primary);
}
.rs-hub__mode {
  font-size: 12px;
  fill: var(--el-text-color-regular);
}

/* 连线 */
.rs-link {
  fill: none;
  stroke: var(--el-border-color);
  stroke-width: 2;
  stroke-linecap: round;
}
.rs-link.is-flow { stroke: var(--el-color-success); }
.rs-link.is-charge { stroke: var(--el-color-primary); }
.rs-link.is-discharge { stroke: var(--el-color-warning); }
.rs-link.is-idle { stroke: var(--el-text-color-secondary); stroke-dasharray: 3 5; opacity: 0.85; }
.rs-link.is-off { stroke: var(--el-border-color); stroke-dasharray: 2 6; opacity: 0.6; }
.rs-link.is-conflict { stroke: var(--el-color-warning); stroke-dasharray: 4 4; }

.rs-marker--flow { fill: var(--el-color-success); }
.rs-marker--charge { fill: var(--el-color-primary); }
.rs-marker--discharge { fill: var(--el-color-warning); }

/* 能量脉冲：用卡片底色在实线上「切」出一段流动的缺口 —— 亮暗主题都成立 */
.rs-pulse {
  fill: none;
  stroke: var(--card-bg);
  stroke-width: 2;
  stroke-linecap: round;
  stroke-dasharray: 5 100;
  animation: rs-pulse 1.8s linear infinite;
}
@keyframes rs-pulse {
  from { stroke-dashoffset: 0; }
  to { stroke-dashoffset: -105; }
}

/* ───────────── 图例 ───────────── */
.rs-legend {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: center;
  gap: 6px 14px;
  margin-top: 14px;
  font-size: 11.5px;
  color: var(--el-text-color-secondary);
  line-height: 18px;
}
.rs-legend__item {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  white-space: nowrap;
}
.rs-dot {
  width: 7px;
  height: 7px;
  border-radius: 50%;
  flex: none;
}
.rs-dot.is-on { background: var(--el-color-success); }
.rs-dot.is-idle { border: 1.5px solid var(--el-text-color-secondary); }
.rs-swatch {
  width: 16px;
  height: 0;
  flex: none;
}
.rs-swatch.is-flow { border-top: 2px solid var(--el-color-success); }
.rs-swatch.is-idle {
  height: 2px;
  border: 0;
  background: repeating-linear-gradient(90deg, var(--el-text-color-secondary) 0 3px, transparent 3px 6px);
}
/* 复核实测：placeholder #a8abb2 on #fff = 2.3:1（12px 正文要求 4.5:1）。
   说明行是有效信息，不允许低对比，故用 regular。 */
.rs-legend-note { color: var(--el-text-color-regular); }
/* 「已接入未使用/待机/不可判定」是中性事实，不是警告；用 regular 文字 + 灰边。 */
.rs-legend-note.is-idle {
  color: var(--el-text-color-regular);
  border-left: 2px solid var(--el-border-color);
  padding-left: 8px;
}

/* ───────────── 窄屏 DOM 版（≤768px）─────────────
   卡片内容宽实测 295~321px，两列各约 150px：图标 + 标签一行、主值一行、状态 chip 一行，
   全部是真实 DOM 文本（18px 主值 / 12px 标签 / 11px chip），零横向滚动。 */
.rs-mobile {
  display: flex;
  flex-direction: column;
  align-items: stretch;
  gap: 6px;
  width: 100%;
}
.rsm-row {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 8px;
}
.rsm-node {
  display: flex;
  flex-direction: column;
  gap: 6px;
  min-width: 0;
  padding: 10px 10px 10px 12px;
  border: 1px solid var(--el-border-color-lighter);
  border-radius: 10px;
  background: var(--card-bg);
}
.rsm-node.is-active { border-color: var(--el-border-color); }
.rsm-node__head {
  display: flex;
  align-items: center;
  gap: 6px;
  min-width: 0;
}
.rsm-node__icon {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  width: 22px;
  height: 22px;
  flex: none;
  border-radius: 6px;
  background: var(--rs-tone-soft);
  color: var(--rs-tone);
}
.rsm-node__icon path {
  fill: none;
  stroke: currentColor;
  stroke-width: 1.7;
  stroke-linecap: round;
  stroke-linejoin: round;
}
.rsm-node__label {
  font-size: 12px;
  color: var(--el-text-color-regular);
  /* 中文不逐字竖排；放不下就换行，不截断 */
  word-break: keep-all;
  overflow-wrap: anywhere;
}
.rsm-node__value {
  font-size: 18px;
  font-weight: 600;
  line-height: 1.2;
  color: var(--el-text-color-primary);
  font-variant-numeric: tabular-nums;
  overflow-wrap: anywhere;
}
.rsm-node.is-idle .rsm-node__value,
.rsm-node.is-off .rsm-node__value { color: var(--el-text-color-regular); }
.rsm-node__unit {
  font-size: 11px;
  font-weight: 500;
  color: var(--el-text-color-secondary);
  margin-left: 2px;
}
.rsm-node__chip {
  align-self: flex-start;
  max-width: 100%;
  padding: 1px 7px;
  border-radius: 999px;
  font-size: 11px;
  line-height: 16px;
  font-weight: 600;
  background: var(--el-fill-color-light);
  color: var(--el-text-color-regular);
  overflow-wrap: anywhere;
}
.rsm-node__chip.is-success { background: var(--el-color-success-light-9); color: var(--el-color-success); }
.rsm-node__chip.is-primary { background: var(--el-color-primary-light-9); color: var(--el-color-primary); }
.rsm-node__chip.is-warning { background: var(--el-color-warning-light-9); color: var(--el-color-warning); }
.rsm-node__chip.is-muted { background: var(--el-fill-color-lighter); color: var(--el-text-color-placeholder); }

/* 连接位：每列一条竖向导线 + 一个方向箭头（方向由 data-arrow 决定，不写死） */
.rsm-wires {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 8px;
}
.rsm-wire {
  position: relative;
  display: flex;
  justify-content: center;
  height: 22px;
  color: var(--el-text-color-secondary);
}
.rsm-wire__track {
  width: 2px;
  height: 100%;
  border-radius: 1px;
  background: currentColor;
  background-size: 2px 10px;
}
.rsm-wire.is-idle .rsm-wire__track,
.rsm-wire.is-off .rsm-wire__track {
  background: repeating-linear-gradient(180deg, currentColor 0 4px, transparent 4px 8px);
}
.rsm-wire.is-conflict .rsm-wire__track {
  background: repeating-linear-gradient(180deg, currentColor 0 3px, transparent 3px 6px);
}
.rsm-wire.is-flow .rsm-wire__track,
.rsm-wire.is-charge .rsm-wire__track,
.rsm-wire.is-discharge .rsm-wire__track {
  background-image: repeating-linear-gradient(180deg, transparent 0 5px, var(--card-bg) 5px 8px);
  animation: rsm-flow 1.1s linear infinite;
}
.rsm-wire.is-flow { color: var(--el-color-success); }
.rsm-wire.is-charge { color: var(--el-color-primary); }
.rsm-wire.is-discharge { color: var(--el-color-warning); }
.rsm-wire.is-conflict { color: var(--el-color-warning); }
.rsm-wire.is-off { color: var(--el-border-color); }
@keyframes rsm-flow {
  from { background-position-y: 0; }
  to { background-position-y: 10px; }
}
.rsm-wire__head {
  position: absolute;
  width: 6px;
  height: 6px;
  border-top: 2px solid currentColor;
  border-right: 2px solid currentColor;
}
.rsm-wire[data-arrow='down'] .rsm-wire__head { bottom: -1px; transform: rotate(135deg); }
.rsm-wire[data-arrow='up'] .rsm-wire__head { top: -1px; transform: rotate(-45deg); }
.rsm-wire[data-arrow='none'] .rsm-wire__head { display: none; }

/* 枢纽条 */
.rsm-hub {
  display: flex;
  align-items: center;
  justify-content: center;
  gap: 8px;
  padding: 9px 12px;
  border: 1px solid var(--el-color-primary-light-7);
  border-radius: 10px;
  background: var(--el-color-primary-light-9);
  min-width: 0;
}
.rsm-hub__icon {
  display: inline-flex;
  color: var(--el-color-primary);
  flex: none;
}
.rsm-hub__icon svg { fill: currentColor; }
.rsm-hub__title {
  font-size: 13px;
  font-weight: 600;
  color: var(--el-text-color-primary);
  white-space: nowrap;
}
.rsm-hub__mode {
  font-size: 12px;
  color: var(--el-text-color-regular);
  word-break: keep-all;
  overflow-wrap: anywhere;
}

/* 动效降级：能量脉冲/流动虚线是纯装饰，停掉不影响任何方向语义 */
@media (prefers-reduced-motion: reduce) {
  .rs-pulse { display: none; }
  .rsm-wire.is-flow .rsm-wire__track,
  .rsm-wire.is-charge .rsm-wire__track,
  .rsm-wire.is-discharge .rsm-wire__track { animation: none; }
}

/* 窄屏以上、1000px 以下：SVG 按容器等比缩放（卡片仍有 700px+，24px 主值实显 ≥18px） */
@media (max-width: 1000px) {
  .rs-legend { margin-top: 10px; gap: 4px 10px; }
}
</style>
