<template>
  <div class="inverter-detail dp-page">
    <!--
      统一页头内容（2026-10-21 用户要求「边缘设备顶部头要统一」）：
      三个设备页必须传同样维度的信息，否则同一组件在 BMS 页有标签+副标题、
      在逆变器/通用页只有一行名字 —— 视觉上就是「没统一」。
      这里与 BMS 页对齐：状态标签 + 类型标签、以及「节点 · 通道 · 设备号 · 固件」副标题。
    -->
    <DeviceHeader
      :device="device"
      :ws-connected="wsConnected"
      :syncing-h-a="syncingHA"
      :refreshing="refreshing"
      :title="device?.name || '逆变器详情'"
      :tags="headerTags"
      :subtitle="headerSubtitle"
      @back="goBack"
      @sync-to-h-a="handleSyncToHA"
      @refresh="handleRefresh"
      @updated="fetchDeviceDetail"
    />

    <section v-if="loading && !device" class="dp-card page-loading">
      <el-skeleton :rows="4" animated />
    </section>
    <template v-else-if="device">
      <DevicePageTabs v-model="activeTab" aria-label="逆变器页面" />
      <div v-show="activeTab === 'overview'" class="overview-pane">
      <DeviceInfoCard :device="device" />
      <!-- Core metrics：统一共享组件 MetricStatCard（透明底彩色图标 + 辅助槽恒占位等高 + 充放电方向语义色） -->
      <div class="inv-metrics">
        <div>
          <MetricStatCard label="PV输入" :value="formatPower(totalPvPower)" tone="warning">
            <template #icon><el-icon :size="20"><Sunrise /></el-icon></template>
          </MetricStatCard>
        </div>
        <div>
          <!--
            电池卡：显示电压 + 电量，方向由充/放电流两个独立字段判定。
            ⚠ 不能用 latestData.battery_current —— 后端没有这个字段，
            真实字段是 battery_charge_current / battery_discharge_current。
          -->
          <MetricStatCard
            label="电池"
            :value="batteryVoltageText"
            unit="V"
            tone="success"
            :direction="batteryDirection"
            :sub-text="`${formatNum(latestData?.battery_capacity, 0)}% · ${batteryCurrentText}`"
          >
            <template #icon><el-icon :size="20"><Lightning /></el-icon></template>
          </MetricStatCard>
        </div>
        <div>
          <MetricStatCard
            label="电网"
            :value="formatNum(latestData?.grid_voltage, 0)"
            unit="V"
            tone="primary"
            :sub-text="`${formatNum(latestData?.grid_frequency, 1)}Hz`"
          >
            <template #icon><el-icon :size="20"><Connection /></el-icon></template>
          </MetricStatCard>
        </div>
        <div>
          <!-- 负载卡：用 output_active_power（有功，W）。若同时有视在功率则作为副文本。 -->
          <MetricStatCard
            label="负载"
            :value="formatPower(num(latestData?.output_active_power))"
            tone="info"
            :sub-text="loadSubText"
          >
            <template #icon><el-icon :size="20"><HomeFilled /></el-icon></template>
          </MetricStatCard>
        </div>
      </div>

      <!-- Power flow diagram -->
      <section class="dp-card overview-card">
        <div class="dp-section-head"><div><h3>运行状态</h3></div></div>
        <div class="overview-card-body">
          <InverterPowerFlow
            :pv-power="totalPvPower"
            :load-power="num(latestData?.output_active_power)"
            :battery-voltage="num(latestData?.battery_voltage)"
            :battery-charge-current="num(latestData?.battery_charge_current)"
            :battery-discharge-current="num(latestData?.battery_discharge_current)"
            :battery-bms-current="bmsBatteryCurrent"
            :battery-capacity="num(latestData?.battery_capacity)"
            :grid-voltage="num(latestData?.grid_voltage)"
            :work-mode="numOrNull(latestData?.work_mode)"
            :apparent-power="num(latestData?.output_apparent_power)"
          />
        </div>
      </section>

      <!-- Status & alarms -->
      <section class="dp-card overview-card">
        <div class="dp-section-head">
          <div><h3>状态与告警</h3></div>
          <span v-if="hasAlarms" class="dp-tag danger">{{ alarmCount }}条告警</span>
        </div>
        <div class="overview-card-body"><InverterStatusGrid :latest-data="latestData" /></div>
      </section>

      <!-- MPPT details -->
      <section class="dp-card overview-card">
        <div class="dp-section-head"><div><h3>MPPT通道</h3></div></div>
        <div class="overview-card-body"><InverterMpptCard :data="latestData" /></div>
      </section>

      <!-- Temperature & fan -->
      <section class="dp-card overview-card">
        <div class="dp-section-head"><div><h3>温度与风扇</h3></div></div>
        <div class="overview-card-body"><InverterTempCard :latest-data="latestData" /></div>
      </section>

      <!-- Energy generation -->
      <section class="dp-card overview-card">
        <div class="dp-section-head"><div><h3>发电量统计</h3></div></div>
        <div class="overview-card-body"><InverterEnergyCard :latest-data="latestData" /></div>
      </section>

      <!-- 扩展读数：新增只读命令（H 扩展 / PI30）的实际回读；无数据时不渲染 -->
      <InverterExtraReadings :latest-data="latestData" />

      <!-- History chart -->
      <HistoryChartSection
        ref="historyChartRef"
        :device-id="deviceId"
        :device-type="device.device_type"
        :device-type-text="deviceTypeText"
        :online="device ? ((device.status === 'online' || device.status === 'active') ? 'online' : 'offline') : 'unknown'"
      />

      <!-- Command frequency -->
      <CommandFrequencySection
        :device-id="deviceId"
        :node-id="deviceNodeId"
        :max-polling-commands="device?.max_polling_commands"
      />

      <!-- Operations：与 BMS 共用分组受控操作 + 操作历史 -->
      <DeviceOpsHistorySection
        :total-ops="totalOps"
        :op-groups="opGroups"
        :open-groups="openGroups"
        :toggle-group="toggleGroup"
        :risk-count="riskCount"
        :op-state="opState"
        :op-busy="opBusy"
        :on-op-click="onOpClick"
        :catalog-error="catalogError"
        :catalog-loading="catalogLoading"
        :load-operations="loadOperations"
        :history-rows="historyRows"
        :history-collapse-summary="historyCollapseSummary"
        :collapse="collapse"
        :is-mobile-viewport="isMobileViewport"
      />
      </div>
      <DeviceSettingsPanel
        v-if="activeTab === 'settings'"
        :device-id="deviceId"
        :current-mode="inverterModeLabel"
        :pack-voltage="numOrNull(latestData?.battery_voltage)"
      />
    </template>
  </div>
</template>

<script setup lang="ts">
import { ref, computed, onMounted, onBeforeUnmount, watch } from 'vue'
import { useRouter, useRoute } from 'vue-router'
import { Sunrise, Lightning, Connection, HomeFilled } from '@element-plus/icons-vue'
import DeviceHeader from '../shared/DeviceHeader.vue'
import DevicePageTabs from '../shared/DevicePageTabs.vue'
import DeviceInfoCard from '../shared/DeviceInfoCard.vue'
import HistoryChartSection from '../shared/HistoryChartSection.vue'
import CommandFrequencySection from '../shared/CommandFrequencySection.vue'
import DeviceSettingsPanel from '../shared/DeviceSettingsPanel.vue'
import DeviceOpsHistorySection from '../shared/deviceOperations/DeviceOpsHistorySection.vue'
import { useDeviceOperations } from '../shared/deviceOperations/useDeviceOperations'
import { INVERTER_OP_GROUPS } from './inverterOperationGroups'
import { useControlAction } from '@/composables/useControlAction'
import { useDeviceOperationFeed } from '@/composables/useDeviceOperationFeed'
import { useCollapseState } from '@/composables/useCollapseState'
import InverterPowerFlow from './InverterPowerFlow.vue'
import InverterMpptCard from './InverterMpptCard.vue'
import InverterStatusGrid from './InverterStatusGrid.vue'
import { RUNNING_FLAG_KEYS } from './runningFlags'
import { batteryFlow } from './powerFlow'
import { useSiblingBattery } from './useSiblingBattery'
import InverterTempCard from './InverterTempCard.vue'
import InverterEnergyCard from './InverterEnergyCard.vue'
import InverterExtraReadings from './InverterExtraReadings.vue'
import MetricStatCard from '@/components/common/MetricStatCard.vue'
import { useDeviceData } from '@/composables/useDeviceData'
import { getDeviceTypeLabel } from '@/utils/deviceType'
import { formatPower } from '@/utils/format'
import { useBreadcrumbStore } from '@/stores/breadcrumb'

const router = useRouter()
const route = useRoute()
const deviceId = ref(Number(route.params.id) || 0)
const activeTab = ref<'overview' | 'settings'>(route.query?.tab === 'settings' ? 'settings' : 'overview')
watch(activeTab, (tab) => {
  // 设计稿：用 URL query 记住当前页签，刷新后不丢。
  if (typeof router.replace !== 'function') return
  const query = { ...(route.query ?? {}) }
  if (tab === 'settings') query.tab = 'settings'
  else delete query.tab
  void router.replace({ path: route.path || `/edge-device/${deviceId.value}`, query })
})

// 视口与折叠态：受控操作/历史组件与 BMS 页保持同一套窄屏行为。
const MOBILE_MAX = 768
const isMobileViewport = ref(
  typeof window !== 'undefined' && typeof window.matchMedia === 'function'
    ? window.matchMedia('(max-width: ' + MOBILE_MAX + 'px)').matches
    : false,
)
let mobileMql: MediaQueryList | null = null
const onMobileChange = (e: MediaQueryListEvent) => { isMobileViewport.value = e.matches }
const collapse = useCollapseState(() => deviceId.value)
const ca = useControlAction(() => deviceId.value)
const { lastError, dispatch, clearError } = ca
const opFeed = useDeviceOperationFeed()
const ops = useDeviceOperations({
  deviceId,
  isMobileViewport,
  dispatch,
  clearError,
  lastError,
  followCommand: opFeed.startFollow,
  groupDefs: INVERTER_OP_GROUPS,
  includeAction: (action) => !action.definition.setting,
  defaultOpenGroups: ['read'],
  historyTypeLabel: () => '受控操作',
})
const { opGroups, totalOps, openGroups, toggleGroup, riskCount, opState, opBusy, onOpClick, catalogError, catalogLoading, loadOperations, historyRows, historyCollapseSummary, resetOperations } = ops

const historyChartRef = ref<InstanceType<typeof HistoryChartSection> | null>(null)

const {
  device, loading, refreshing, syncingHA, wsConnected,
  latestData,
  fetchDeviceDetail, fetchLatestData,
  handleRefresh: composableHandleRefresh, handleSyncToHA,
} = useDeviceData(deviceId, { maxItems: 100, errorPrefix: '获取逆变器详情失败' })

const handleRefresh = () => composableHandleRefresh(() => historyChartRef.value?.fetchHistoryData())

/**
 * 同节点 BMS 的有符号电流（A，正=充电 / 负=放电）—— 电池支路的**兜底判向源**。
 *
 * 2026-11-19 用户报障现场：逆变器 HBAT 的充/放电电流连续数分钟都是 0（整安培
 * 分辨率 + 未接 BMS 通讯），而同节点 BMS 报 -1.96A，流向图却显示「静止」。
 * BMS 的电流是电池的直接测量，逆变器两路都为 0 时以它判向（见 ./powerFlow.ts）。
 * 没有 BMS / BMS 离线 / 读数过期 ⇒ null，判向完全退回逆变器自身读数。
 */
const { current: bmsBatteryCurrent } = useSiblingBattery(
  computed(() => device.value?.node_id ?? null),
  deviceId,
)

const deviceTypeText = computed(() => device.value ? getDeviceTypeLabel(device.value.device_type) : '逆变器')

/*
 * 顶部框架面包屑末段显示**设备名称**（2026-10-21 用户要求：不要「边缘设备详情」）。
 * 名称是异步拿到的，所以 watch 到就登记；卸载时清空，避免串到别的页面。
 */
const breadcrumbStore = useBreadcrumbStore()
watch(
  () => device.value?.name,
  (name) => breadcrumbStore.setLeafLabel(name || ''),
  { immediate: true },
)
onBeforeUnmount(() => breadcrumbStore.clearLeafLabel())

/**
 * 页头标签（与 BMS 页对齐）：状态 + 类型。
 * 用 DEVICE_STATUS 的口径（在线/离线/未知），不自己造一套文案。
 */
const headerTags = computed<Array<{ text: string; type: 'success' | 'info' | 'warning' | 'danger'; effect: 'plain' }>>(() => {
  const d = device.value
  if (!d) return []
  const online = d.status === 'online' || d.status === 'active'
  return [
    { text: online ? '在线' : d.status === 'offline' ? '离线' : '状态未知', type: online ? 'success' : 'info', effect: 'plain' },
    { text: deviceTypeText.value, type: 'info', effect: 'plain' },
  ]
})

/**
 * 页头副标题（与 BMS 页同维度）：节点 · 通道 · 设备号 · 固件。
 * 缺哪一项就跳过该项，不输出「—」占位（页头是身份区，占位符只会制造噪声）。
 */
const headerSubtitle = computed(() => {
  const d = device.value
  if (!d) return ''
  const parts: string[] = []
  const node = d.node?.name || d.node_id
  if (node) parts.push('节点 ' + node)
  if (d.channel?.hardware_id) parts.push('通道 ' + d.channel.hardware_id)
  if (d.id) parts.push('设备 #' + d.id)
  const fw = d.node?.firmware_version
  if (fw) parts.push('节点固件 ' + fw)
  return parts.join(' · ')
})

/**
 * 所属节点数值 id —— 透传给指令频率面板，用于保存后确认节点是否真的应用了新配置
 * （2026-10-15 报障：改前提示永久停在「正在同步到节点」，因为根本没有确认信号）。
 * 优先 device.node.id（后端 Node 关联），回退 node_id 序列号。
 */
const deviceNodeId = computed(() => device.value?.node?.id ?? device.value?.node_id)

// Calculate total PV power from multiple channels
const totalPvPower = computed(() => {
  if (!latestData.value) return 0
  let total = 0
  for (let i = 1; i <= 4; i++) {
    const p = latestData.value[`pv${i}_power`]
    if (typeof p === 'number') total += p
  }
  if (total === 0) {
    total = latestData.value.pv_power ?? latestData.value.solar_power ?? 0
  }
  return total
})

const INVERTER_MODE_LABELS: Record<number, string> = {
  0: '开机 Power-on',
  1: '待机 Standby',
  2: '市电 Line',
  3: '电池 Battery',
  4: '故障 Fault',
  5: '关机 Shutdown',
  6: '测试 Test',
}
/** 参数设置读取条 / 侧栏「运行模式」：来自既有实时数据（HSTS work_mode），不额外查询。 */
const inverterModeLabel = computed(() => {
  const mode = numOrNull(latestData.value?.work_mode)
  if (mode === null) return ''
  return INVERTER_MODE_LABELS[mode] ?? `未知(${mode})`
})

/**
 * 告警计数 —— 只数**真告警位**。
 *
 * ⚠ 不能再用 `key.startsWith('alarm_')` 扫全部字段：
 *   协议里 `alarm_output` / `alarm_pv_to_load` 是**运行状态位**（有输出 / PV 馈能在工作），
 *   而设备正常带载时它们恒为 1。2026-10-20 生产实测：work_mode=市电、fault_code=0，
 *   页面却因为 `alarm_output=1` 常驻「1 条告警」—— 假告警会让真告警失去可信度。
 *   状态位集合由 ./runningFlags.ts 单一真源提供，这里复用而不另写一份前缀判断。
 */
const alarmCount = computed(() => {
  if (!latestData.value) return 0
  let count = 0
  for (const [key, val] of Object.entries(latestData.value)) {
    if (RUNNING_FLAG_KEYS.has(key)) continue
    if (key.startsWith('alarm_') && (val === 1 || (val as any) > 0)) {
      count++
    }
  }
  const faultCode = latestData.value.fault_code ?? latestData.value.error_code
  if (faultCode && faultCode > 0) {
    count++
  }
  // HSTS 扩展状态串里的两项故障位（仅在固件上报该串时存在）。
  for (const key of ['status_bms_comm_fault', 'status_temp_sensor_fault']) {
    const v = latestData.value[key]
    if (typeof v === 'number' && v > 0) count++
  }
  return count
})

const hasAlarms = computed(() => alarmCount.value > 0)

function formatNum(v: number | undefined | null, digits: number = 1): string {
  if (v === undefined || v === null || isNaN(v)) return '—'
  return v.toFixed(digits)
}

/**
 * 把可能是字符串的传感器值收敛成 number，缺失时给 0。
 *
 * 为什么需要：latestData 的值有两个来源 —— /latest-values 给 number，
 * 而单条记录解析时 StringValue 优先（见 useDeviceData），字符串型读数
 * （如 BMS hardware_version="V19"）会以 string 形式落进来。直接参与
 * 算术会得到 "1231" 这种字符串拼接结果。
 */
function num(v: unknown): number {
  if (v === undefined || v === null || v === '') return 0
  const n = Number(v)
  return isNaN(n) ? 0 : n
}

/** 同 num，但"缺失"保持为 null —— 用于需要区分"0"与"没有"的展示（如工作模式）。 */
function numOrNull(v: unknown): number | null {
  if (v === undefined || v === null || v === '') return null
  const n = Number(v)
  return isNaN(n) ? null : n
}

/**
 * 带物理闸门的取值：超出 [min, max] 视为**无效**，返回 null。
 *
 * 为什么前端也要挡一道（后端已经修了解析器根因）：
 *   2026-10-19 实测，后端把 HBMS1 的 16 位二进制串当成电池电压，往库里
 *   写了 2087 条 1e12 伏特。根因修好后**历史数据仍在库**，而前端读的是
 *   "每个传感器的最新值" —— 只要最新一条是脏的，页面就显示 1000000000000.0V。
 *
 *   UI 是最后一道防线：显示"—"远好于显示一个荒谬的数字，后者会让人去查
 *   电池，而真相是上游认错了帧。
 */
function numSane(v: unknown, min: number, max: number): number | null {
  if (v === undefined || v === null || v === '') return null
  const n = Number(v)
  if (isNaN(n) || n < min || n > max) return null
  return n
}

/**
 * 电池方向/电流 —— 与功率流向**共用 powerFlow.batteryFlow 这一处判定**。
 *
 * 改前这里自己判一次（只看逆变器两路寄存器），流向图里再判一次，两处可以分别
 * 说错话。2026-11-19 的报障正是这种分裂的变体：INV 两路都是 0 ⇒ 卡片与图都写
 * 「静止」，而同节点 BMS 明明在放电（-1.96A）。现在 BMS 电流作为兜底输入一起进
 * batteryFlow：逆变器有读数就用逆变器，两路都为 0 才用 BMS，两源冲突则不猜。
 *
 * ⚠ 泰琪丰协议里充电与放电是**两个独立寄存器**（不是同一量的正负号），浮充/待机
 * 时两者都可能为 0 —— 不能用"小于 0 表示放电"去读逆变器的字段。
 */
const battery = computed(() => batteryFlow(
  num(latestData.value?.battery_charge_current),
  num(latestData.value?.battery_discharge_current),
  bmsBatteryCurrent.value,
))

const batteryDirection = computed<'charge' | 'discharge' | 'idle'>(() => {
  if (battery.value.cls === 'charging') return 'charge'
  if (battery.value.cls === 'discharging') return 'discharge'
  return 'idle'
})

/** 电池电压展示值，经物理闸门（0~1000V）；越界显示 "—" 而非原始数字。 */
const batteryVoltageText = computed(() => {
  const v = numSane(latestData.value?.battery_voltage, 0, 1000)
  return v === null ? '—' : v.toFixed(1)
})

/** 卡片副文本里的电流摘要：与流向图同源（含「·BMS」来源标注）。 */
const batteryCurrentText = computed(() => {
  const f = battery.value
  const suffix = f.source === 'bms' ? '·BMS' : ''
  if (f.cls === 'charging') return `充 ${f.amps.toFixed(1)}A${suffix}`
  if (f.cls === 'discharging') return `放 ${f.amps.toFixed(1)}A${suffix}`
  // 两源/两路读数矛盾：卡片上放不下并列的两个数，给结论 + 让用户去流向图看详情
  if (f.label !== '静止') return '读数矛盾'
  return '静止'
})

const loadSubText = computed(() => {
  const apparent = num(latestData.value?.output_apparent_power)
  const pct = num(latestData.value?.output_load_percent)
  const parts: string[] = []
  if (apparent > 0) parts.push(`${apparent.toFixed(0)}VA`)
  if (pct > 0) parts.push(`${pct.toFixed(0)}%`)
  return parts.join(' · ')
})

const goBack = () => router.back()

watch(deviceId, () => {
  resetOperations()
  opFeed.stopFollow()
  void loadOperations()
})

onMounted(() => {
  if (typeof window !== 'undefined' && typeof window.matchMedia === 'function') {
    mobileMql = window.matchMedia('(max-width: ' + MOBILE_MAX + 'px)')
    mobileMql.addEventListener('change', onMobileChange)
    isMobileViewport.value = mobileMql.matches
  }
  fetchDeviceDetail()
  fetchLatestData()
  void loadOperations()
})

onBeforeUnmount(() => {
  mobileMql?.removeEventListener('change', onMobileChange)
  mobileMql = null
  opFeed.stopFollow()
})
</script>

<style scoped>
/* 页面底部留白由 .dp-page（为固定应用条预留）统一提供，这里不再覆盖内距 */
.page-loading { padding: 18px; }
.overview-pane { min-width: 0; }
.overview-pane > .device-info-card { margin-bottom: 14px; }
.inv-metrics {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 12px;
  margin: 0 0 14px;
}
.inv-metrics > div { min-width: 0; display: flex; }
.inv-metrics :deep(.metric-card) {
  flex: 1;
  min-height: 86px;
  padding: 14px 16px;
  gap: 12px;
  border-radius: 10px;
  border: 1px solid var(--border-color);
  background: var(--card-bg);
  box-shadow: 0 2px 12px rgba(0, 0, 0, .06);
  transition: none;
}
.inv-metrics :deep(.metric-card:hover) { transform: none; box-shadow: 0 2px 12px rgba(0, 0, 0, .06); }
.inv-metrics :deep(.metric-icon) {
  width: 36px;
  height: 36px;
  border-radius: 9px;
  background: var(--el-color-primary-light-9);
  font-size: 18px;
}
.inv-metrics :deep(.metric-icon .el-icon) { font-size: 18px; }
.inv-metrics :deep(.metric-label) { font-size: 12px; color: var(--el-text-color-secondary); }
.inv-metrics :deep(.metric-value) { font-size: 20px; font-weight: 600; line-height: 28px; }
.inv-metrics :deep(.metric-unit) { font-size: 12px; font-weight: 400; color: var(--el-text-color-secondary); }
.inv-metrics :deep(.metric-sub) { font-size: 11px; color: var(--el-text-color-secondary); }
.overview-card { margin-bottom: 14px; }
.overview-card-body { padding: 0 16px 16px; }

.alarm-list { display: flex; flex-wrap: wrap; gap: 4px; }

/*
  指标卡等高（2026-10-20 二次复审 N2）：
  本页用 el-row/el-col 布局，el-col 默认 align-items:stretch ⇒ 列会被拉成同高，
  但 MetricStatCard 是 el-col 的**直接子元素**，不设 height:100% 时它按自身内容
  高度显示 ⇒ 实测 1024px 下电池卡（副文本折 5 行）127px、其余 110/181px，
  同排底边差最大 71px。

  ⚠ 不要改回固定辅助槽高度来"对齐" —— 那会把多行副文本裁掉（已被复审证伪）。
  正确做法是让卡片撑满列高，内容在卡内居中；高度由最高那张决定，信息完整。
*/
@media (max-width: 768px) {
  .inv-metrics { grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 8px; }
  .inv-metrics :deep(.metric-card) { min-height: 86px; padding: 12px; }
  .overview-card-body { padding: 0 12px 12px; }
}
</style>
