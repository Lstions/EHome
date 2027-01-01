<template>
  <div class="ble-page">
    <PageHeader
      title="蓝牙本地管理"
      subtitle="通过 Web Bluetooth 直连设备：配网、修改服务器地址与运维操作（不依赖设备到后端链路）"
    />

    <!-- 环境不支持：必须给出可执行的原因与替代路径，而不是让用户点按钮后看“未知错误”。
         iOS Safari 不支持 Web Bluetooth，且浏览器限制只能用 HTTPS 安全上下文。 -->
    <el-alert
      v-if="!environment.supported"
      class="ble-alert"
      type="warning"
      :closable="false"
      show-icon
      data-test="ble-unsupported"
    >
      <template #title>当前环境不支持 Web Bluetooth</template>
      <p class="ble-alert-text">{{ environment.reason }}</p>
      <ul class="ble-alert-list">
        <li>页面必须通过 <strong>HTTPS</strong>（或 localhost）访问：Web Bluetooth 与握手加密都要求安全上下文。</li>
        <li>支持浏览器：Chrome / Edge（Android、Windows、macOS、Linux、ChromeOS）。</li>
        <li>iOS 上的所有浏览器都不支持 Web Bluetooth，请使用 EHome App（原生蓝牙）。</li>
      </ul>
    </el-alert>

    <el-alert
      v-else
      class="ble-alert"
      type="info"
      :closable="false"
      show-icon
      data-test="ble-https-note"
    >
      <template #title>使用前提</template>
      <p class="ble-alert-text">
        页面需通过 HTTPS 访问；点击「扫描并连接」后浏览器会弹出设备选择框，请选择广播名为
        <code>EHome-&lt;node_id&gt;</code> 的设备。连接后自动完成双向握手，无需按键、PIN 或配对码。
      </p>
    </el-alert>

    <el-alert
      v-if="otaActive"
      class="ble-alert"
      type="warning"
      :closable="false"
      show-icon
      data-test="ble-ota-lock"
    >
      <template #title>固件升级进行中</template>
      <p class="ble-alert-text">
        升级期间已禁用 WiFi、服务器地址、证书推送（旧证书固件）、恢复出厂与重启操作；仅保留升级进度与取消。请保持页面在前台、不要断电。
      </p>
    </el-alert>

    <div class="ble-grid">
      <!-- 连接 -->
      <el-card class="ble-card" shadow="never" data-test="ble-connection-card">
        <template #header>
          <div class="ble-card-header">
            <span>连接</span>
            <el-tag :type="stateTagType" size="small" data-test="ble-state">{{ stateLabel }}</el-tag>
          </div>
        </template>
        <div class="ble-field">
          <label class="ble-label" for="ble-node-id">节点 ID 或数字 ID（仅用于请求 BLE 鉴权密钥 API）</label>
          <el-input
            id="ble-node-id"
            v-model="nodeId"
            placeholder="如 node-1a2b3c 或数字 ID；握手的 node_id 以后端/广播为准"
            :disabled="connected || otaActive"
            clearable
          />
        </div>
        <div class="ble-actions">
          <el-button
            type="primary"
            :loading="busy === 'connect'"
            :disabled="!environment.supported || connected || otaActive"
            data-test="ble-connect"
            @click="handleConnect"
          >扫描并连接</el-button>
          <el-button :disabled="!client || otaActive" data-test="ble-disconnect" @click="handleDisconnect">断开</el-button>
        </div>
        <dl class="ble-kv">
          <div><dt>设备名称</dt><dd>{{ deviceName || '—' }}</dd></div>
          <div><dt>GATT 分片</dt><dd>{{ fragmentBytes }} 字节/片（MTU − 3 − 8）</dd></div>
          <div><dt>握手</dt><dd>{{ authenticated ? '已完成' : '未完成' }}</dd></div>
        </dl>
        <p v-if="stateDetail" class="ble-hint" data-test="ble-state-detail">{{ stateDetail }}</p>
        <p v-if="diagnosticText" class="ble-hint" data-test="ble-diagnostic">{{ diagnosticText }}</p>
        <p v-if="lastError" class="ble-error" data-test="ble-last-error">{{ lastError }}</p>
      </el-card>

      <!-- 设备信息 -->
      <el-card class="ble-card" shadow="never" data-test="ble-info-card">
        <template #header>
          <div class="ble-card-header">
            <span>设备信息</span>
            <el-button size="small" :disabled="!connected || otaActive" data-test="ble-refresh-info" @click="refreshInfo">刷新</el-button>
          </div>
        </template>
        <el-empty v-if="!info" description="连接并握手后自动读取" :image-size="60" />
        <dl v-else class="ble-kv">
          <div><dt>节点 ID</dt><dd>{{ info.nodeId || '—' }}</dd></div>
          <div><dt>芯片平台</dt><dd data-test="ble-chip-platform">{{ deviceChipText }}</dd></div>
          <div><dt>硬件档位</dt><dd data-test="ble-hw-profile">{{ deviceProfileText }}</dd></div>
          <div><dt>固件版本</dt><dd>{{ info.fwVersion || '—' }}</dd></div>
          <div><dt>运行构建 SHA-256</dt><dd data-test="ble-fw-elf-sha256" class="ble-elf-sha">{{ info.fwElfSha256 || '未上报' }}</dd></div>
          <div><dt>运行时长</dt><dd>{{ formatDuration(info.uptimeSec) }}</dd></div>
          <div><dt>WiFi 状态</dt><dd>#{{ info.wifiState }}（设备状态码）</dd></div>
          <div><dt>链路状态</dt><dd>#{{ info.linkState }}（设备状态码）</dd></div>
          <!-- 纯 PSK 固件不再上报证书槽字段（GET_INFO 16/17），该行隐藏。 -->
          <div v-if="legacyCertInfo"><dt>证书槽 / epoch（旧证书固件）</dt><dd>{{ certSlotLabel(legacyCertInfo.slot) }} / {{ legacyCertInfo.epoch }}</dd></div>
          <div><dt>NVS 余量</dt><dd>{{ info.nvsFreeEntries }} 条</dd></div>
        </dl>
      </el-card>

      <!-- 运行状态 -->
      <el-card class="ble-card" shadow="never" data-test="ble-status-card">
        <template #header>
          <div class="ble-card-header">
            <span>运行状态</span>
            <el-button size="small" :disabled="!connected || otaActive" data-test="ble-refresh-status" @click="refreshStatus">刷新</el-button>
          </div>
        </template>
        <el-empty v-if="!status" description="连接并握手后自动读取" :image-size="60" />
        <dl v-else class="ble-kv">
          <div><dt>空闲堆</dt><dd>{{ formatBytes(status.freeHeap) }}</dd></div>
          <div><dt>历史最小堆</dt><dd>{{ formatBytes(status.minHeap) }}</dd></div>
          <div><dt>WiFi 信号</dt><dd>{{ status.wifiRssi }} dBm</dd></div>
          <div><dt>服务器链路</dt><dd>{{ status.linkConnected ? '已连接' : '未连接' }}</dd></div>
          <div><dt>最近错误码</dt><dd>{{ status.lastError }}</dd></div>
        </dl>
      </el-card>

      <!-- WiFi 配置 -->
      <el-card class="ble-card" shadow="never" data-test="ble-wifi-card">
        <template #header>
          <div class="ble-card-header">
            <span>WiFi 配置</span>
            <el-button size="small" :loading="wifiScanning" :disabled="!connected || otaActive" data-test="ble-wifi-scan" @click="handleWifiScan">扫描周边 WiFi</el-button>
          </div>
        </template>
        <div class="ble-field">
          <label class="ble-label" for="ble-wifi-ssid">WiFi 名称（SSID）</label>
          <el-input id="ble-wifi-ssid" v-model="wifiForm.ssid" placeholder="请输入 SSID" clearable :disabled="!connected || otaActive" />
        </div>
        <div v-if="wifiAps.length" class="ble-field">
          <label class="ble-label" for="ble-wifi-ap">扫描结果（点击选择）</label>
          <el-select id="ble-wifi-ap" v-model="wifiForm.ssid" placeholder="选择扫描到的 AP" :disabled="!connected || otaActive">
            <el-option
              v-for="ap in wifiAps"
              :key="ap.ssid + ap.rssi"
              :label="ap.ssid + '（' + ap.rssi + ' dBm）'"
              :value="ap.ssid"
            />
          </el-select>
        </div>
        <div class="ble-field">
          <label class="ble-label" for="ble-wifi-password">WiFi 密码</label>
          <el-input id="ble-wifi-password" v-model="wifiForm.password" type="password" show-password placeholder="开放网络可留空" :disabled="!connected || otaActive" />
        </div>
        <div class="ble-actions">
          <el-button type="primary" :loading="busy === 'wifi'" :disabled="!connected || otaActive" data-test="ble-wifi-save" @click="handleWifiSave">保存并重连</el-button>
        </div>
        <p class="ble-hint">保存后设备立即重连 WiFi；连接失败不会回滚配置，可再次通过蓝牙修改。</p>
      </el-card>

      <!-- 服务器连接信息 -->
      <el-card class="ble-card" shadow="never" data-test="ble-link-card">
        <template #header>
          <div class="ble-card-header">
            <span>服务器连接信息</span>
            <el-button size="small" :disabled="!connected || otaActive" data-test="ble-refresh-link" @click="refreshLink">读取</el-button>
          </div>
        </template>
        <p v-if="linkConfig" class="ble-hint" data-test="ble-link-source">
          当前来源：{{ linkConfig.source === LINK_CFG_SOURCE.NVS ? 'NVS 覆盖值' : '编译期默认值' }}
        </p>
        <div class="ble-field">
          <label class="ble-label" for="ble-link-host">服务器地址（IPv4 或域名）</label>
          <el-input id="ble-link-host" v-model="linkForm.host" placeholder="如 ehome.example.com" clearable :disabled="!connected || otaActive" />
        </div>
        <div class="ble-field">
          <label class="ble-label" for="ble-link-port">端口</label>
          <el-input id="ble-link-port" v-model="linkForm.port" placeholder="如 8883" clearable :disabled="!connected || otaActive" />
        </div>
        <div class="ble-actions">
          <el-button type="primary" :loading="busy === 'link'" :disabled="!connected || otaActive" data-test="ble-link-save" @click="handleSaveLink">保存并重连</el-button>
        </div>
        <p class="ble-hint">保存前会校验地址与端口；保存后设备按新地址重连，失败时仍可通过蓝牙再次修改。</p>
      </el-card>

      <!-- 证书推送仅旧证书固件：GET_INFO 上报字段 16/17；纯 PSK 固件省略这些字段且不处理 CERT_* -->
      <el-card v-if="legacyCertInfo" class="ble-card" shadow="never" data-test="ble-cert-card">
        <template #header>
          <div class="ble-card-header"><span>证书推送（CA / 设备证书 / 私钥，仅旧证书固件）</span></div>
        </template>
        <div class="ble-field">
          <label class="ble-label" for="ble-cert-ca">CA 证书（PEM）</label>
          <input id="ble-cert-ca" class="ble-file" type="file" accept=".pem,.crt,.cer,text/plain" :disabled="!connected || otaActive" @change="onCertFileChange('ca', $event)" />
        </div>
        <div class="ble-field">
          <label class="ble-label" for="ble-cert-device">设备证书（PEM）</label>
          <input id="ble-cert-device" class="ble-file" type="file" accept=".pem,.crt,.cer,text/plain" :disabled="!connected || otaActive" @change="onCertFileChange('cert', $event)" />
        </div>
        <div class="ble-field">
          <label class="ble-label" for="ble-cert-key">设备私钥（PEM）</label>
          <input id="ble-cert-key" class="ble-file" type="file" accept=".pem,.key,text/plain" :disabled="!connected || otaActive" @change="onCertFileChange('key', $event)" />
        </div>
        <el-progress
          v-if="busy === 'cert' || certProgress > 0"
          class="ble-progress"
          :percentage="certProgress"
          :status="certResult ? 'success' : undefined"
          data-test="ble-cert-progress"
        />
        <div class="ble-actions">
          <el-button type="primary" :loading="busy === 'cert'" :disabled="!connected || otaActive" data-test="ble-push-cert" @click="handleCertPush">推送证书</el-button>
        </div>
        <p v-if="certResult" class="ble-hint" data-test="ble-cert-result">
          推送成功：激活槽 {{ certSlotLabel(certResult.activeSlot) }}，epoch {{ certResult.epoch }}。
        </p>
        <p class="ble-hint">证书包写入非激活槽 → 校验 → 试连 → 激活；失败自动回滚，不会影响当前 ACTIVE 槽。纯 PSK 固件隐藏此区域且不处理证书推送。</p>
      </el-card>

      <!-- 固件升级（BLE OTA） -->
      <el-card class="ble-card" shadow="never" data-test="ble-ota-card">
        <template #header>
          <div class="ble-card-header"><span>固件升级（BLE OTA）</span></div>
        </template>
        <FirmwareUpgrade
          :client="client"
          :connected="connected"
          :fw-version="info?.fwVersion ?? ''"
          :hw-profile="info?.hwProfile ?? ''"
          :fw-elf-sha256="info?.fwElfSha256 ?? ''"
          @upgrading="onOtaUpgrading"
        />
      </el-card>

      <!-- 运维操作 -->
      <el-card class="ble-card" shadow="never" data-test="ble-ops-card">
        <template #header>
          <div class="ble-card-header"><span>运维操作</span></div>
        </template>
        <div class="ble-actions">
          <el-button :loading="busy === 'reboot'" :disabled="!connected || otaActive" data-test="ble-reboot" @click="handleReboot">重启设备</el-button>
          <el-button type="danger" :loading="busy === 'factory'" :disabled="!connected || otaActive" data-test="ble-factory-reset" @click="handleFactoryReset">恢复出厂</el-button>
          <el-button :loading="resolvingProvisioning" :disabled="!nodeId.trim() || otaActive || resolvingProvisioning || busy !== ''" data-test="ble-reprovision-entry" @click="openReprovisionDialog">重新配网</el-button>
        </div>
        <p class="ble-hint">
          恢复出厂会清除设备的 WiFi、服务器地址、链路 PSK 与 BLE 鉴权密钥并重启设备；重启后需重新配网（可在节点页「添加节点」或本页「重新配网」）。固件与 eFuse 密钥保留；旧证书固件的证书槽也不清除。
        </p>
      </el-card>
    </div>

    <NodeProvisioningDialog
      v-model="reprovisionDialogVisible"
      mode="reprovision"
      :node-id="reprovisionNodeId"
    />
  </div>
</template>

<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, reactive, ref, shallowRef } from 'vue'
import { useRoute } from 'vue-router'
import PageHeader from '@/components/common/PageHeader.vue'
import NodeProvisioningDialog from '@/components/node/NodeProvisioningDialog.vue'
import FirmwareUpgrade from './components/FirmwareUpgrade.vue'
import feedback from '@/utils/feedback'
import { isBleAuthKeyHex, nodeBleAuthKeyApi } from '@/api/nodeBleAuthKey'
import { nodeApi } from '@/api/node'
import { useDeviceProfileStore } from '@/stores/deviceProfile'
import {
  chipPlatformText,
  findDeviceProfile,
  nodeProfileLabel,
} from '@/utils/deviceIdentity'
import {
  BleError,
  CERT_SLOT_NONE,
  CERT_SLOT_STATE,
  LINK_CFG_SOURCE,
  MAX_CONNECT_ATTEMPTS,
  createBleClient,
  detectBleEnvironment,
  encodeCertBundle,
  fromHex,
  parseNodeIdFromDeviceName,
  type BleAuthKeyMaterial,
  type BleClient,
  type BleConnectionState,
  type BleDiagnostic,
  type BleDiagnosticStage,
  type CertCommitResult,
  type DeviceInfo,
  type DeviceStatus,
  type LinkConfig,
  type WifiAp,
} from '@/services/ble'

/**
 * 蓝牙本地管理页（方案 v0.2 §6 / §9.3）。
 *
 * 为什么整页只依赖 services/ble 一个入口：协议编解码、分片、握手都在 services 层
 * 单测覆盖（GATT 无法在 CI 里跑），页面只做“状态 → 视图”映射与用户确认，
 * 避免把可测逻辑写进 SFC 后只能靠真机验证。
 */

const route = useRoute()
const environment = detectBleEnvironment()

const nodeId = ref(typeof route.params.id === 'string' ? route.params.id : '')
const client = shallowRef<BleClient | null>(null)
const connectionState = ref<BleConnectionState>('idle')
const stateDetail = ref('')
const deviceName = ref('')
const fragmentBytes = ref(20)
const authenticated = ref(false)
const busy = ref('')
const resolvingProvisioning = ref(false)
const reprovisionDialogVisible = ref(false)
const reprovisionNodeId = ref('')
const otaActive = ref(false)
const lastError = ref('')
const lastDiagnostic = ref<BleDiagnostic | null>(null)

const info = ref<DeviceInfo | null>(null)
const status = ref<DeviceStatus | null>(null)
const linkConfig = ref<LinkConfig | null>(null)

const profileStore = useDeviceProfileStore()
const deviceProfileText = computed(() => {
  const hwProfile = info.value?.hwProfile
  if (!hwProfile) return '未上报（旧固件）'
  return nodeProfileLabel(hwProfile, profileStore.profiles, { catalogUnavailable: Boolean(profileStore.error) })
})
const deviceChipText = computed(() => {
  const profile = findDeviceProfile(profileStore.profiles, info.value?.hwProfile)
  if (profile?.chip) return chipPlatformText(profile.chip)
  if (info.value?.hwModel) return chipPlatformText(info.value.hwModel)
  return '—'
})
/** 仅旧证书固件在 GET_INFO 上报字段 16/17；纯 PSK 固件缺失，用于隐藏证书相关 UI。 */
const legacyCertInfo = computed(() => {
  const value = info.value
  if (!value || value.certActiveSlot === undefined || value.certEpoch === undefined) return null
  return { slot: value.certActiveSlot, epoch: value.certEpoch }
})

const wifiAps = ref<WifiAp[]>([])
const wifiScanning = ref(false)
const wifiForm = reactive({ ssid: '', password: '' })
const linkForm = reactive({ host: '', port: '' })

const certFiles = reactive<{ ca: File | null; cert: File | null; key: File | null }>({
  ca: null,
  cert: null,
  key: null,
})
const certProgress = ref(0)
const certResult = ref<CertCommitResult | null>(null)

const STATE_LABELS: Record<BleConnectionState, string> = {
  idle: '未连接',
  requesting: '选择设备…',
  connecting: '连接中…',
  discovering: '发现服务…',
  authenticating: '握手鉴权…',
  connected: '已连接',
  disconnected: '已断开',
  error: '连接失败',
}

const STATE_TAG_TYPES: Record<BleConnectionState, 'info' | 'success' | 'warning' | 'danger'> = {
  idle: 'info',
  requesting: 'info',
  connecting: 'warning',
  discovering: 'warning',
  authenticating: 'warning',
  connected: 'success',
  disconnected: 'info',
  error: 'danger',
}

const DIAGNOSTIC_STAGE_LABELS: Record<BleDiagnosticStage, string> = {
  'request-device': '选择设备',
  'gatt-connect': '建立 GATT 连接',
  discover: '发现服务',
  subscribe: '订阅通知',
  handshake: '握手鉴权',
  retry: '准备重试',
}

const CERT_SLOT_LABELS: Record<number, string> = {
  [CERT_SLOT_STATE.EMPTY]: '空',
  [CERT_SLOT_STATE.PROVISIONAL]: '待激活',
  [CERT_SLOT_STATE.ACTIVE]: '已激活',
  [CERT_SLOT_STATE.STANDBY]: '备用',
}

const connected = computed(() => connectionState.value === 'connected' && authenticated.value)
const stateLabel = computed(() => STATE_LABELS[connectionState.value])
const stateTagType = computed(() => STATE_TAG_TYPES[connectionState.value])
/** 连接状态栏：显示当前阶段/重试次数（来自 onDiagnostic），不依赖大量 toast。 */
const diagnosticText = computed(() => {
  const diagnostic = lastDiagnostic.value
  if (!diagnostic) return ''
  if (diagnostic.stage === 'retry') {
    return `重试中：${diagnostic.message ?? `第 ${diagnostic.attempt + 1}/${MAX_CONNECT_ATTEMPTS} 次尝试`}`
  }
  const stage = DIAGNOSTIC_STAGE_LABELS[diagnostic.stage] ?? diagnostic.stage
  const attemptInfo = `第 ${diagnostic.attempt}/${MAX_CONNECT_ATTEMPTS} 次尝试`
  return `当前阶段：${stage} · ${attemptInfo}${diagnostic.message ? ` · ${diagnostic.message}` : ''}`
})

/**
 * 平台下发的 BLE 鉴权密钥（hex → 16 字节）与设备真实 node_id；失败时给出可执行原因。
 * 入参 id 是路由参数/已知标识，只用于请求 API（可能是数字 DB id）；
 * 握手 HMAC 身份用响应里的 data.node_id（缺省时由客户端退回设备广播完整 node_id）。
 */
const authKeyProvider = async (id: string): Promise<BleAuthKeyMaterial> => {
  try {
    const result = await nodeBleAuthKeyApi.get(id)
    if (!result || typeof result.ble_auth_key !== 'string') {
      throw new BleError('api-error', '后端未返回 BLE 鉴权密钥（接口可能尚未就绪）')
    }
    if (!isBleAuthKeyHex(result.ble_auth_key)) {
      throw new BleError('api-error', '后端返回的 BLE 鉴权密钥格式非法（应为 32 位十六进制）')
    }
    let apiNodeId: string | undefined
    if (result.node_id !== undefined && result.node_id !== null) {
      if (typeof result.node_id !== 'string' || !result.node_id.trim()) {
        throw new BleError('api-error', '后端返回的节点 ID（node_id）格式非法')
      }
      apiNodeId = result.node_id.trim()
    }
    return { key: fromHex(result.ble_auth_key), nodeId: apiNodeId }
  } catch (error) {
    if (error instanceof BleError) throw error
    throw new BleError('api-error', `获取 BLE 鉴权密钥失败：${errorText(error)}`, { cause: error })
  }
}

function errorText(error: unknown): string {
  if (error instanceof BleError) return error.message
  if (error instanceof Error && error.message) return error.message
  return String(error)
}

function reportError(error: unknown, context: string): void {
  const message = errorText(error)
  lastError.value = message
  feedback.error(`${context}：${message}`)
}

function formatBytes(value: number): string {
  if (!Number.isFinite(value) || value <= 0) return '—'
  if (value < 1024) return `${value} B`
  const kb = value / 1024
  if (kb < 1024) return `${kb.toFixed(1)} KB`
  return `${(kb / 1024).toFixed(2)} MB`
}

function formatDuration(seconds: number): string {
  if (!Number.isFinite(seconds) || seconds <= 0) return '—'
  const days = Math.floor(seconds / 86400)
  const hours = Math.floor((seconds % 86400) / 3600)
  const minutes = Math.floor((seconds % 3600) / 60)
  const parts: string[] = []
  if (days) parts.push(`${days} 天`)
  if (hours) parts.push(`${hours} 小时`)
  if (!days && (minutes || !hours)) parts.push(`${minutes} 分`)
  return parts.join(' ')
}

function certSlotLabel(slot: number): string {
  if (slot === CERT_SLOT_NONE) return '无证书'
  return CERT_SLOT_LABELS[slot] ?? `#${slot}`
}

function requireClient(): BleClient {
  const instance = client.value
  if (!instance || !instance.isAuthenticated) {
    throw new BleError('unauthorized', '请先连接设备并完成握手')
  }
  return instance
}

function onOtaUpgrading(value: boolean): void {
  otaActive.value = value
}

async function refreshInfo(): Promise<void> {
  if (!client.value?.isAuthenticated || otaActive.value) return
  try {
    info.value = await requireClient().getInfo()
  } catch (error) {
    reportError(error, '读取设备信息失败')
  }
}

async function refreshStatus(): Promise<void> {
  if (!client.value?.isAuthenticated || otaActive.value) return
  try {
    status.value = await requireClient().getStatus()
  } catch (error) {
    reportError(error, '读取运行状态失败')
  }
}

async function refreshLink(): Promise<void> {
  if (!client.value?.isAuthenticated || otaActive.value) return
  try {
    const config = await requireClient().getLinkConfig()
    linkConfig.value = config
    linkForm.host = config.host
    linkForm.port = config.port > 0 ? String(config.port) : ''
  } catch (error) {
    reportError(error, '读取服务器连接信息失败')
  }
}

async function handleConnect(): Promise<void> {
  if (!environment.supported) {
    feedback.warning(environment.reason ?? '当前浏览器不支持 Web Bluetooth')
    return
  }
  if (busy.value || otaActive.value) return
  busy.value = 'connect'
  lastError.value = ''
  stateDetail.value = ''
  lastDiagnostic.value = null
  try {
    const instance = createBleClient({
      nodeId: nodeId.value.trim() || undefined,
      authKeyProvider,
    })
    instance.onStateChange = (state, detail) => {
      connectionState.value = state
      if (detail) stateDetail.value = detail
    }
    instance.onDiagnostic = (diagnostic) => {
      lastDiagnostic.value = diagnostic
    }
    instance.onCertProgress = (progress) => {
      certProgress.value = progress.percent
    }
    client.value = instance
    // 必须在用户手势中调用：requestDevice() 需要用户激活。
    await instance.connect()
    lastDiagnostic.value = null
    authenticated.value = instance.isAuthenticated
    deviceName.value = instance.deviceName ?? ''
    fragmentBytes.value = instance.fragmentBytes
    nodeId.value = instance.nodeId ?? nodeId.value
    feedback.success('蓝牙连接与握手完成')
    await Promise.all([refreshInfo(), refreshStatus(), refreshLink()])
  } catch (error) {
    lastDiagnostic.value = null
    reportError(error, '连接蓝牙设备失败')
    // connect() 内部已在失败路径 teardown；这里若再调 disconnect() 会把状态
    // 从 error 改写成 disconnected，用户会看不到“连接失败”的状态标签。
    client.value = null
    authenticated.value = false
  } finally {
    busy.value = ''
  }
}

/** 断开并复位本页 BLE 连接状态（不弹提示，供「断开」与「重新配网」共用）。 */
function resetBleConnection(): void {
  const instance = client.value
  client.value = null
  if (instance) {
    if (typeof instance.disconnectGracefully === 'function') void instance.disconnectGracefully()
    else instance.disconnect()
  }
  authenticated.value = false
  lastDiagnostic.value = null
  stateDetail.value = ''
  deviceName.value = ''
  info.value = null
  status.value = null
  linkConfig.value = null
  wifiAps.value = []
  certProgress.value = 0
  certResult.value = null
}

function handleDisconnect(): void {
  if (otaActive.value) return
  resetBleConnection()
  feedback.info('已断开蓝牙连接')
}

async function handleWifiScan(): Promise<void> {
  if (!client.value?.isAuthenticated || otaActive.value) return
  wifiScanning.value = true
  try {
    const result = await requireClient().wifiScan()
    wifiAps.value = result.aps
    feedback.success(`扫描到 ${result.aps.length} 个 WiFi`)
  } catch (error) {
    reportError(error, '扫描 WiFi 失败')
  } finally {
    wifiScanning.value = false
  }
}

async function handleWifiSave(): Promise<void> {
  if (!client.value?.isAuthenticated) return
  if (busy.value || otaActive.value) return
  busy.value = 'wifi'
  try {
    await requireClient().wifiSet(wifiForm.ssid, wifiForm.password)
    feedback.success('WiFi 配置已保存，设备正在重连')
    await refreshInfo()
  } catch (error) {
    reportError(error, '保存 WiFi 配置失败')
  } finally {
    busy.value = ''
  }
}

async function handleSaveLink(): Promise<void> {
  if (!client.value?.isAuthenticated) return
  if (busy.value || otaActive.value) return
  busy.value = 'link'
  try {
    const result = await requireClient().setLinkConfig(linkForm.host, linkForm.port)
    feedback.success(result.applied ? '服务器地址已保存，设备正在按新地址重连' : '配置已提交（设备未确认应用）')
    await Promise.all([refreshLink(), refreshInfo()])
  } catch (error) {
    reportError(error, '保存服务器连接信息失败')
  } finally {
    busy.value = ''
  }
}

function onCertFileChange(kind: 'ca' | 'cert' | 'key', event: Event): void {
  const input = event.target as HTMLInputElement
  certFiles[kind] = input.files?.[0] ?? null
}

async function handleCertPush(): Promise<void> {
  if (!client.value?.isAuthenticated) return
  if (otaActive.value) return
  if (!legacyCertInfo.value) {
    feedback.warning('当前固件不支持证书推送（纯 PSK 固件不需要证书）')
    return
  }
  if (!certFiles.ca || !certFiles.cert || !certFiles.key) {
    feedback.warning('请选择 CA 证书、设备证书与设备私钥（PEM）')
    return
  }
  const confirmed = await feedback.confirmDanger(
    '证书会写入非激活槽并试连，失败自动回滚；推送过程中请保持页面在前台且不要断开蓝牙。',
    { title: '推送证书', confirmText: '开始推送' },
  )
  if (!confirmed) return
  if (busy.value) return
  busy.value = 'cert'
  certProgress.value = 0
  certResult.value = null
  try {
    const [caPem, certPem, keyPem] = await Promise.all([
      certFiles.ca.text(),
      certFiles.cert.text(),
      certFiles.key.text(),
    ])
    const bundle = encodeCertBundle({ caPem, certPem, keyPem })
    certResult.value = await requireClient().pushCertificate(bundle)
    feedback.success(
      `证书推送成功（激活槽 ${certSlotLabel(certResult.value.activeSlot)}，epoch ${certResult.value.epoch}）`,
    )
    await refreshInfo()
  } catch (error) {
    reportError(error, '推送证书失败')
  } finally {
    busy.value = ''
  }
}

async function handleReboot(): Promise<void> {
  if (!client.value?.isAuthenticated) return
  if (otaActive.value) return
  const confirmed = await feedback.confirmDanger('设备将立即重启，蓝牙连接会断开。', {
    title: '重启设备',
    confirmText: '重启',
  })
  if (!confirmed) return
  if (busy.value) return
  busy.value = 'reboot'
  try {
    await requireClient().reboot()
    feedback.success('重启命令已下发，设备正在重启')
  } catch (error) {
    reportError(error, '重启设备失败')
  } finally {
    busy.value = ''
  }
}

async function handleFactoryReset(): Promise<void> {
  if (!client.value?.isAuthenticated) return
  if (otaActive.value) return
  const confirmed = await feedback.confirmDanger(
    '将清除设备的 WiFi、服务器地址、链路 PSK 与 BLE 鉴权密钥并重启设备，之后需重新配网（可在节点页「添加节点」或本页「重新配网」）。此操作不可撤销。',
    { title: '恢复出厂设置', confirmText: '恢复出厂' },
  )
  if (!confirmed) return
  if (busy.value) return
  busy.value = 'factory'
  try {
    await requireClient().factoryReset()
    feedback.success('恢复出厂命令已下发，设备将重启')
  } catch (error) {
    reportError(error, '恢复出厂失败')
  } finally {
    busy.value = ''
  }
}

/** 解析真实 node_id：优先已连接设备的握手身份/GET_INFO/广播名，否则用节点详情 API 解析数字 DB id。 */
async function resolveProvisioningNodeId(raw: string): Promise<string | null> {
  const fromClient = client.value?.nodeId?.trim()
  if (fromClient) return fromClient
  const fromInfo = info.value?.nodeId?.trim()
  if (fromInfo) return fromInfo
  const fromName = parseNodeIdFromDeviceName(client.value?.deviceName ?? deviceName.value)
  if (fromName) return fromName
  try {
    const node = await nodeApi.getDetail(raw)
    const resolved = typeof node?.node_id === 'string' ? node.node_id.trim() : ''
    return resolved || null
  } catch {
    return null
  }
}

/** 已配置节点重新配网：解析真实 node_id，静默断开并复位本页已有 BLE 连接后在本页打开重新配网弹窗。 */
async function openReprovisionDialog(): Promise<void> {
  if (otaActive.value || resolvingProvisioning.value || busy.value) return
  const raw = nodeId.value.trim()
  if (!raw) {
    feedback.warning('请先填写节点 ID 或数字 ID')
    return
  }
  resolvingProvisioning.value = true
  try {
    const resolved = await resolveProvisioningNodeId(raw)
    if (!resolved) {
      feedback.warning('无法解析真实 node_id：请先连接设备或确认节点 ID 后重试')
      return
    }
    // 配网会话会独占蓝牙适配器：打开弹窗前先静默断开并复位本页连接，避免两套连接互相争用。
    resetBleConnection()
    reprovisionNodeId.value = resolved
    reprovisionDialogVisible.value = true
  } finally {
    resolvingProvisioning.value = false
  }
}

onMounted(() => {
  void profileStore.ensureLoaded()
})

onBeforeUnmount(() => {
  const instance = client.value
  client.value = null
  if (instance) {
    if (typeof instance.disconnectGracefully === 'function') void instance.disconnectGracefully()
    else instance.disconnect()
  }
})
</script>

<style scoped>
.ble-page {
  padding: 0 24px 24px;
}

.ble-alert {
  margin-bottom: 16px;
}

.ble-alert-text {
  margin: 4px 0 0;
  line-height: 1.6;
}

.ble-alert-list {
  margin: 8px 0 0;
  padding-left: 20px;
  line-height: 1.7;
}

.ble-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(340px, 1fr));
  gap: 16px;
  align-items: start;
}

.ble-card-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
}

.ble-field {
  margin-bottom: 12px;
}

.ble-label {
  display: block;
  margin-bottom: 6px;
  font-size: 13px;
  color: var(--el-text-color-secondary);
}

.ble-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
  margin-bottom: 12px;
}

.ble-kv {
  display: grid;
  grid-template-columns: 1fr;
  gap: 8px;
  margin: 0;
}

.ble-elf-sha {
  word-break: break-all;
}

.ble-kv > div {
  display: flex;
  justify-content: space-between;
  gap: 12px;
  padding-bottom: 6px;
  border-bottom: 1px dashed var(--el-border-color-lighter);
}

.ble-kv dt {
  margin: 0;
  font-size: 13px;
  color: var(--el-text-color-secondary);
}

.ble-kv dd {
  margin: 0;
  font-size: 13px;
  color: var(--el-text-color-primary);
  text-align: right;
  word-break: break-all;
}

.ble-hint {
  margin: 8px 0 0;
  font-size: 12px;
  line-height: 1.6;
  color: var(--el-text-color-secondary);
}

.ble-error {
  margin: 8px 0 0;
  font-size: 12px;
  line-height: 1.6;
  color: var(--el-color-danger);
}

.ble-file {
  width: 100%;
  font-size: 13px;
}

.ble-progress {
  margin-bottom: 12px;
}

@media (max-width: 768px) {
  .ble-page {
    padding: 0 0 16px;
  }

  .ble-grid {
    grid-template-columns: 1fr;
  }
}
</style>
