<template>
  <!-- 仅在确实有新增只读回读时渲染；不占位、不伪造默认值。 -->
  <section v-if="groups.length" class="dp-card overview-card inverter-extra-readings">
    <div class="dp-section-head">
      <div>
        <h3>扩展读数</h3>
        <div class="extra-desc">新增只读命令（H 系列扩展 / PI30）的实际回读，仅在对应命令已启用并收到数据时显示。</div>
      </div>
    </div>
    <div class="overview-card-body">
      <div v-for="g in groups" :key="g.id" class="extra-group">
        <div class="extra-group-title">{{ g.title }}</div>
        <div class="extra-grid">
          <div v-for="item in g.items" :key="item.key" class="extra-item">
            <span class="extra-label">{{ item.label }}</span>
            <span class="extra-value">{{ item.value }}<span v-if="item.unit" class="extra-unit">{{ item.unit }}</span></span>
          </div>
        </div>
      </div>
    </div>
  </section>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import { readingLabel, readingUnit, formatReadingValue } from '@/utils/deviceReadings'

const props = defineProps<{
  latestData: Record<string, any> | null
}>()

interface GroupSpec {
  id: string
  title: string
  keys: string[]
}

/** 只列新增读数的展示层分组；label/unit 来自 utils/sensor.ts 单一事实源。 */
const GROUP_SPECS: GroupSpec[] = [
  {
    id: 'device',
    title: '设备与能力',
    keys: ['machine_type', 'rated_inverter_power', 'rated_mppt_power', 'ac_power_capability', 'fourth_power_value'],
  },
  {
    id: 'output',
    title: '输出扩展（HOP）',
    keys: ['output_dc_component', 'output_internal_power', 'output_inductor_current'],
  },
  {
    id: 'grid',
    title: '电网保护点（HGRID）',
    keys: ['grid_loss_voltage_high', 'grid_loss_voltage_low', 'grid_loss_frequency_high', 'grid_loss_frequency_low'],
  },
  {
    id: 'gridTie',
    title: '并网设置（HEEP1）',
    keys: ['eeprom_grid_tie_current', 'eeprom_grid_tie_function'],
  },
  {
    id: 'eeprom2',
    title: '第二组设置（HEEP2）',
    keys: [
      'eeprom2_dual_output_mode', 'eeprom2_second_output_off_voltage', 'eeprom2_second_output_off_soc',
      'eeprom2_battery_low_alarm_voltage', 'eeprom2_mains_return_voltage', 'eeprom2_battery_return_voltage',
      'eeprom2_balance_mode', 'eeprom2_balance_voltage', 'eeprom2_balance_time', 'eeprom2_balance_timeout',
      'eeprom2_balance_interval_days', 'eeprom2_second_output_delay', 'eeprom2_second_output_recovery_voltage',
    ],
  },
  {
    id: 'bms2',
    title: 'BMS 第二组（HBMS2）',
    keys: [
      'bms2_remaining_capacity', 'bms2_nominal_capacity', 'bms2_display_mode',
      'bms2_max_cell_voltage', 'bms2_max_cell_position', 'bms2_min_cell_voltage', 'bms2_min_cell_position',
    ],
  },
  {
    id: 'pi30',
    title: 'PI30 实时状态',
    keys: [
      'pi30_work_mode', 'pi30_alarm_active', 'pi30_alarm_active_count',
      'pi30_grid_voltage', 'pi30_grid_frequency',
      'pi30_output_voltage', 'pi30_output_frequency', 'pi30_output_apparent_power',
      'pi30_output_active_power', 'pi30_output_load_percent',
      'pi30_bus_voltage', 'pi30_battery_voltage', 'pi30_battery_charge_current',
      'pi30_battery_discharge_current', 'pi30_battery_capacity',
      'pi30_inverter_temp', 'pi30_pv_input_voltage', 'pi30_pv_input_current',
      'pi30_pv_input_power', 'pi30_scc_battery_voltage',
    ],
  },
  {
    id: 'pi30Beqi',
    title: 'PI30 电池均衡（QBEQI）',
    keys: [
      'pi30_beqi_enabled', 'pi30_beqi_active', 'pi30_beqi_elapsed_h', 'pi30_beqi_duration_min',
      'pi30_beqi_period_days', 'pi30_beqi_max_current', 'pi30_beqi_voltage', 'pi30_beqi_timeout_min',
    ],
  },
]

const MACHINE_TYPE_LABELS: Record<number, string> = {
  0: '未知', 1: 'A', 2: 'B', 3: 'C', 4: 'D', 5: 'F',
}

/** 后端 boolean 传感器在 latest-values 里是 0/1 数值。 */
const BOOLEAN_KEYS = new Set([
  'eeprom_grid_tie_function',
  'eeprom2_dual_output_mode',
  'pi30_alarm_active', 'pi30_beqi_enabled', 'pi30_beqi_active',
])

function hasValue(v: unknown): boolean {
  return v !== undefined && v !== null && v !== ''
}

function displayValue(key: string, raw: unknown): string {
  if (key === 'machine_type') {
    const code = Number(raw)
    return MACHINE_TYPE_LABELS[code] ?? `未知(${String(raw)})`
  }
  if (BOOLEAN_KEYS.has(key)) return Number(raw) > 0 ? '开启' : '关闭'
  return formatReadingValue(key, raw)
}

const groups = computed(() => {
  const data = props.latestData
  if (!data) return []
  return GROUP_SPECS
    .map((spec) => ({
      id: spec.id,
      title: spec.title,
      items: spec.keys
        .filter((key) => hasValue(data[key]))
        .map((key) => ({
          key,
          label: readingLabel(key),
          value: displayValue(key, data[key]),
          unit: readingUnit(key),
        })),
    }))
    .filter((g) => g.items.length > 0)
})
</script>

<style scoped>
.extra-desc {
  margin-top: 4px;
  font-size: 12px;
  color: var(--el-text-color-secondary);
}
.extra-group + .extra-group {
  margin-top: 14px;
}
.extra-group-title {
  margin-bottom: 8px;
  font-size: 13px;
  font-weight: 600;
  color: var(--el-text-color-regular);
}
.extra-grid {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(160px, 1fr));
  gap: 8px 12px;
}
.extra-item {
  display: flex;
  flex-direction: column;
  gap: 2px;
  min-width: 0;
  padding: 8px 10px;
  border: 1px solid var(--border-color);
  border-radius: 8px;
  background: var(--el-fill-color-lighter);
}
.extra-label {
  font-size: 12px;
  color: var(--el-text-color-secondary);
}
.extra-value {
  font-size: 14px;
  font-weight: 600;
  color: var(--el-text-color-primary);
  overflow-wrap: anywhere;
}
.extra-unit {
  margin-left: 4px;
  font-size: 12px;
  font-weight: 400;
  color: var(--el-text-color-secondary);
}
</style>
