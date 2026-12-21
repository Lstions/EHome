<template>
  <div class="fw-upgrade" data-test="ble-ota-panel">
    <el-alert
      v-if="!connected"
      class="fw-alert"
      type="info"
      :closable="false"
      show-icon
      data-test="ble-ota-need-connection"
    >
      <template #title>请先连接设备并完成握手</template>
      <p class="fw-hint-text">连接成功后选择设备裸固件镜像（.bin）进行本地升级。</p>
    </el-alert>

    <div class="fw-field">
      <label class="fw-label" for="ble-ota-file">固件文件（仅支持 .bin 裸镜像，不支持 .ehfw 解包）</label>
      <input
        id="ble-ota-file"
        class="fw-file"
        type="file"
        accept=".bin,application/octet-stream"
        :disabled="!connected || running"
        data-test="ble-ota-file"
        @change="onFileChange"
      />
    </div>

    <p v-if="fileError" class="fw-error" data-test="ble-ota-file-error">{{ fileError }}</p>

    <dl v-if="file" class="fw-kv" data-test="ble-ota-file-info">
      <div><dt>文件名</dt><dd data-test="ble-ota-file-name">{{ file.name }}</dd></div>
      <div><dt>大小</dt><dd data-test="ble-ota-file-size">{{ formatBytes(file.size) }}（{{ file.size }} 字节）</dd></div>
      <div><dt>SHA-256</dt><dd data-test="ble-ota-sha">{{ sha256 || shaError || (hashing ? '计算中…' : '—') }}</dd></div>
      <div><dt>设备当前版本</dt><dd data-test="ble-ota-current-version">{{ fwVersion || '—' }}</dd></div>
    </dl>

    <el-progress
      v-if="running || progress"
      class="fw-progress"
      :percentage="progress?.percent ?? 0"
      :status="progressStatus"
      data-test="ble-ota-progress"
    />

    <dl v-if="progress" class="fw-kv" data-test="ble-ota-progress-info">
      <div><dt>已写入 / 总量</dt><dd data-test="ble-ota-bytes">{{ formatBytes(progress.bytesWritten) }} / {{ formatBytes(progress.totalBytes) }}</dd></div>
      <div><dt>速度</dt><dd data-test="ble-ota-speed">{{ formatSpeed(progress.speedBps) }}</dd></div>
      <div><dt>耗时</dt><dd data-test="ble-ota-elapsed">{{ formatElapsed(progress.elapsedMs) }}</dd></div>
    </dl>

    <p v-if="statusText" class="fw-hint" data-test="ble-ota-status">{{ statusText }}</p>
    <p v-if="errorText" class="fw-error" data-test="ble-ota-error">{{ errorText }}</p>

    <el-alert
      v-if="completed"
      class="fw-alert"
      type="success"
      :closable="false"
      show-icon
      data-test="ble-ota-success"
    >
      <template #title>固件校验通过，需要重启生效</template>
      <p class="fw-hint-text">
        设备返回版本 {{ completed.end.version || '—' }}，已写入 {{ formatBytes(completed.bytesWritten) }}，
        耗时 {{ formatElapsed(completed.elapsedMs) }}。重启后请等待约 30 秒稳定运行以确认新固件；本页不会自动重连。
      </p>
    </el-alert>

    <div class="fw-actions">
      <el-button
        v-if="!running && !completed"
        type="primary"
        :loading="starting"
        :disabled="!connected || !file || hashing || !!fileError || !sha256"
        data-test="ble-ota-start"
        @click="handleStart"
      >开始升级</el-button>
      <el-button
        v-if="running"
        type="danger"
        :loading="cancelling"
        data-test="ble-ota-cancel"
        @click="handleCancel"
      >取消升级</el-button>
      <el-button
        v-if="completed"
        type="warning"
        :disabled="rebootSent || running"
        data-test="ble-ota-reboot"
        @click="handleReboot"
      >{{ rebootSent ? '已下发重启' : '重启设备生效' }}</el-button>
    </div>

    <p class="fw-hint">
      开始前会二次确认；升级期间禁用 WiFi、服务器地址、证书、恢复出厂与重启操作。
      请保持页面在前台、不要关闭页面或断电；失败或取消时旧固件继续运行，可重新开始。
    </p>
  </div>
</template>

<script setup lang="ts">
import { computed, onBeforeUnmount, ref } from 'vue'
import feedback from '@/utils/feedback'
import {
  BleError,
  computeFirmwareSha256,
  validateFirmwareFile,
  type BleClient,
  type OtaPhase,
  type OtaProgress,
  type OtaUploadResult,
} from '@/services/ble'

/**
 * 固件升级（BLE OTA）面板。
 *
 * 协议/流控/校验都在 services/ble（ota.ts + BleClient）内完成并有单测覆盖；
 * 本组件只负责：选文件（仅 .bin）→ 展示文件名/大小/SHA-256 → 二次确认 →
 * 进度/速度/耗时 → 取消（AbortSignal → OTA_ABORT）→ 成功后提示重启（调用现有 REBOOT，
 * 不自动重连）。升级期间通过 upgrading 事件让父页面禁用其它管理操作。
 */
const props = defineProps<{
  client: BleClient | null
  connected: boolean
  fwVersion?: string
}>()

const emit = defineEmits<{
  (e: 'upgrading', value: boolean): void
}>()

const file = ref<File | null>(null)
const fileError = ref('')
const hashing = ref(false)
const sha256 = ref('')
const shaError = ref('')
const running = ref(false)
const starting = ref(false)
const cancelling = ref(false)
const progress = ref<OtaProgress | null>(null)
const statusText = ref('')
const errorText = ref('')
const completed = ref<OtaUploadResult | null>(null)
const rebootSent = ref(false)

let abortController: AbortController | null = null
let hashRequestId = 0

const PHASE_LABELS: Record<OtaPhase, string> = {
  begin: '准备升级…',
  transfer: '正在传输固件…',
  verify: '设备校验固件…',
  done: '校验通过',
  aborted: '已取消升级',
  error: '升级失败',
}

const progressStatus = computed<'success' | 'exception' | undefined>(() => {
  if (completed.value) return 'success'
  if (errorText.value && !running.value) return 'exception'
  return undefined
})

function errorTextOf(error: unknown): string {
  if (error instanceof BleError) return error.message
  if (error instanceof Error && error.message) return error.message
  return String(error)
}

function formatBytes(value: number): string {
  if (!Number.isFinite(value) || value <= 0) return '0 B'
  if (value < 1024) return `${value} B`
  const kb = value / 1024
  if (kb < 1024) return `${kb.toFixed(1)} KB`
  return `${(kb / 1024).toFixed(2)} MB`
}

function formatSpeed(bps: number): string {
  if (!Number.isFinite(bps) || bps <= 0) return '—'
  if (bps < 1024) return `${Math.round(bps)} B/s`
  const kbps = bps / 1024
  if (kbps < 1024) return `${kbps.toFixed(1)} KB/s`
  return `${(kbps / 1024).toFixed(2)} MB/s`
}

function formatElapsed(ms: number): string {
  if (!Number.isFinite(ms) || ms <= 0) return '0.0 秒'
  const seconds = ms / 1000
  if (seconds < 60) return `${seconds.toFixed(1)} 秒`
  const minutes = Math.floor(seconds / 60)
  return `${minutes} 分 ${Math.floor(seconds % 60)} 秒`
}

async function onFileChange(event: Event): Promise<void> {
  const input = event.target as HTMLInputElement
  const selected = input.files?.[0] ?? null
  hashRequestId += 1
  const requestId = hashRequestId
  fileError.value = ''
  sha256.value = ''
  shaError.value = ''
  hashing.value = false
  progress.value = null
  statusText.value = ''
  errorText.value = ''
  completed.value = null
  rebootSent.value = false

  if (!selected) {
    file.value = null
    return
  }
  const validation = validateFirmwareFile(selected)
  if (validation) {
    file.value = null
    fileError.value = validation
    input.value = ''
    return
  }
  file.value = selected
  hashing.value = true
  try {
    const hex = await computeFirmwareSha256(selected)
    if (requestId !== hashRequestId) return
    sha256.value = hex
  } catch (error) {
    if (requestId !== hashRequestId) return
    shaError.value = `计算 SHA-256 失败：${errorTextOf(error)}`
  } finally {
    if (requestId === hashRequestId) hashing.value = false
  }
}

async function handleStart(): Promise<void> {
  const selected = file.value
  if (!selected || running.value || starting.value) return
  if (!props.connected || !props.client?.isAuthenticated) {
    feedback.warning('请先连接设备并完成握手')
    return
  }
  const validation = validateFirmwareFile(selected)
  if (validation) {
    fileError.value = validation
    return
  }
  if (!sha256.value) {
    feedback.warning('正在计算固件 SHA-256，请稍候')
    return
  }
  const confirmed = await feedback.confirmDanger(
    `即将升级固件：\n文件：${selected.name}\n大小：${formatBytes(selected.size)}（${selected.size} 字节）\nSHA-256：${sha256.value}\n设备当前版本：${props.fwVersion || '未知'}\n\n升级期间不要关闭页面、不要断开蓝牙或断电，完成后设备将重启。`,
    { title: '确认固件升级', confirmText: '开始升级' },
  )
  if (!confirmed) return
  const client = props.client
  if (!client || !props.connected || !client.isAuthenticated) {
    feedback.warning('蓝牙连接已断开，无法开始升级')
    return
  }
  running.value = true
  starting.value = true
  cancelling.value = false
  errorText.value = ''
  statusText.value = ''
  progress.value = null
  completed.value = null
  rebootSent.value = false
  emit('upgrading', true)
  const controller = new AbortController()
  abortController = controller
  try {
    const result = await client.uploadFirmware(selected, {
      signal: controller.signal,
      onProgress: (value) => {
        progress.value = value
      },
      onPhase: (phase) => {
        statusText.value = PHASE_LABELS[phase] ?? phase
      },
    })
    completed.value = result
    progress.value = {
      bytesSent: result.bytesSent,
      bytesReceived: result.totalSize,
      bytesWritten: result.bytesWritten,
      totalBytes: result.totalSize,
      percent: 100,
      speedBps:
        result.elapsedMs > 0 ? Math.round((result.bytesWritten * 1000) / result.elapsedMs) : 0,
      elapsedMs: result.elapsedMs,
    }
    statusText.value = '校验通过，需要重启生效'
    feedback.success('固件升级完成，请重启设备生效')
  } catch (error) {
    const cancelled =
      controller.signal.aborted || (error instanceof BleError && error.code === 'cancelled')
    if (cancelled) {
      statusText.value = '升级已取消'
      errorText.value = ''
      feedback.info('已取消固件升级，设备将继续运行旧固件')
    } else {
      const message = errorTextOf(error)
      statusText.value = ''
      errorText.value = message
      feedback.error(`固件升级失败：${message}`)
    }
  } finally {
    running.value = false
    starting.value = false
    cancelling.value = false
    abortController = null
    emit('upgrading', false)
  }
}

function handleCancel(): void {
  if (!running.value) return
  cancelling.value = true
  statusText.value = '正在取消…'
  abortController?.abort()
}

async function handleReboot(): Promise<void> {
  const client = props.client
  if (!client || !client.isAuthenticated) {
    feedback.warning('蓝牙连接已断开，无法重启设备，请重新连接后手动重启')
    return
  }
  if (running.value || rebootSent.value) return
  const confirmed = await feedback.confirmDanger(
    '设备将重启以运行新固件，蓝牙连接会断开；请重新连接确认新版本，并稳定运行约 30 秒完成新固件确认。',
    { title: '重启设备生效', confirmText: '重启' },
  )
  if (!confirmed) return
  try {
    await client.reboot()
    rebootSent.value = true
    statusText.value = '重启命令已下发，设备正在重启；请等待约 30 秒后重新连接确认新版本（本页不会自动重连）'
    feedback.success('重启命令已下发，设备正在重启')
  } catch (error) {
    const message = errorTextOf(error)
    errorText.value = message
    feedback.error(`重启设备失败：${message}`)
  }
}

onBeforeUnmount(() => {
  abortController?.abort()
})
</script>

<style scoped>
.fw-alert {
  margin-bottom: 12px;
}

.fw-hint-text {
  margin: 4px 0 0;
  line-height: 1.6;
}

.fw-field {
  margin-bottom: 12px;
}

.fw-label {
  display: block;
  margin-bottom: 6px;
  font-size: 13px;
  color: var(--el-text-color-secondary);
}

.fw-file {
  width: 100%;
  font-size: 13px;
}

.fw-kv {
  display: grid;
  grid-template-columns: 1fr;
  gap: 8px;
  margin: 0 0 12px;
}

.fw-kv > div {
  display: flex;
  justify-content: space-between;
  gap: 12px;
  padding-bottom: 6px;
  border-bottom: 1px dashed var(--el-border-color-lighter);
}

.fw-kv dt {
  margin: 0;
  font-size: 13px;
  color: var(--el-text-color-secondary);
  white-space: nowrap;
}

.fw-kv dd {
  margin: 0;
  font-size: 13px;
  color: var(--el-text-color-primary);
  text-align: right;
  word-break: break-all;
}

.fw-progress {
  margin-bottom: 12px;
}

.fw-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
  margin-bottom: 12px;
}

.fw-hint {
  margin: 8px 0 0;
  font-size: 12px;
  line-height: 1.6;
  color: var(--el-text-color-secondary);
}

.fw-error {
  margin: 8px 0 0;
  font-size: 12px;
  line-height: 1.6;
  color: var(--el-color-danger);
}
</style>
