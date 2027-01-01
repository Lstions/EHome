<template>
  <el-dialog
    :model-value="props.modelValue"
    :title="dialogTitle"
    width="640px"
    :close-on-click-modal="false"
    :show-close="busy !== 'provision'"
    :close-on-press-escape="busy !== 'provision'"
    data-test="np-dialog"
    @update:model-value="handleDialogVisibleChange"
  >
    <div class="np-body">
      <el-alert v-if="!environment.supported" type="warning" :closable="false" show-icon data-test="np-unsupported">
        <template #title>当前环境不支持 Web Bluetooth</template>
        <p class="np-hint">{{ environment.reason }}</p>
      </el-alert>

      <el-alert v-if="defaultsError" type="warning" :closable="false" show-icon data-test="np-defaults-error">
        <span>{{ defaultsError }}</span>
        <el-button link type="primary" size="small" data-test="np-defaults-retry" @click="loadDefaults">重试</el-button>
      </el-alert>
      <div v-else-if="defaultsLoading" class="np-hint" data-test="np-defaults-loading">正在读取当前服务器配置…</div>

      <div v-if="props.mode === 'reprovision'" class="np-node-line">
        节点 ID：<code>{{ targetNodeId || '—' }}</code>
      </div>

      <section class="np-section">
        <div class="np-actions">
          <el-button
            type="primary"
            data-test="np-pick-device"
            :loading="busy === 'pick'"
            :disabled="!environment.supported || busy !== '' || lastResult !== null"
            @click="handlePickDevice"
          >选择蓝牙设备</el-button>
          <span class="np-hint">在系统选择器中选择广播名 EHome-&lt;node_id&gt; 的蓝牙设备</span>
        </div>
        <div v-if="selectedNodeId" class="np-selected" data-test="np-selected-device">
          <span class="np-device-name">{{ selectedDeviceName || ('EHome-' + selectedNodeId) }}</span>
          <span class="np-node-id">node_id：{{ selectedNodeId }}</span>
        </div>
        <div v-if="reselectHint" class="np-hint np-reselect-hint" data-test="np-reselect-hint">
          {{ reselectHint }}
        </div>
        <div v-if="props.mode === 'add' && lookupLoading" class="np-hint" data-test="np-lookup-loading">正在查询设备状态…</div>
        <el-alert v-else-if="props.mode === 'add' && lookupError" type="error" :closable="false" data-test="np-lookup-error">
          <span>{{ lookupError }}</span>
          <el-button link type="primary" size="small" data-test="np-lookup-retry" @click="refreshLookup">重试查询</el-button>
        </el-alert>
        <el-alert v-if="showNodeExists" type="warning" :closable="false" data-test="np-node-exists">
          <span>{{ nodeExistsNotice || '该设备已是节点' }}</span>
          <span v-if="lookup?.node">：{{ lookup.node.name || lookup.node.node_id }}（{{ lookup.node.status === 'online' ? '在线' : lookup.node.status === 'offline' ? '离线' : (lookup.node.status || '状态未知') }}）</span>
          <el-button link type="primary" size="small" data-test="np-view-node" @click="goNode(viewNodeId)">查看节点</el-button>
        </el-alert>
      </section>

      <section v-if="canShowForm" class="np-form">
        <div v-if="props.mode === 'add'" class="np-field">
          <label class="np-label" for="np-name-input">设备名称（可选，上线后作为节点名称）</label>
          <el-input
            id="np-name-input"
            v-model="deviceNameInput"
            placeholder="留空则使用设备 ID"
            maxlength="64"
            clearable
            :disabled="busy !== ''"
          />
        </div>
        <div class="np-form-grid">
          <div class="np-field">
            <label class="np-label" for="np-wifi-ssid">WiFi 名称（SSID）</label>
            <el-input
              id="np-wifi-ssid"
              v-model="wifiForm.ssid"
              placeholder="请输入 WiFi 名称"
              clearable
              :disabled="busy !== ''"
            />
          </div>
          <div class="np-field">
            <label class="np-label" for="np-wifi-password">WiFi 密码</label>
            <el-input
              id="np-wifi-password"
              v-model="wifiForm.password"
              type="password"
              show-password
              placeholder="开放网络可留空"
              :disabled="busy !== ''"
            />
          </div>
          <div class="np-field">
            <label class="np-label" for="np-link-host">服务器地址（IPv4 或域名；默认当前服务器配置，可修改）</label>
            <el-input
              id="np-link-host"
              v-model="linkForm.host"
              placeholder="默认读取当前服务器配置"
              clearable
              :disabled="busy !== ''"
              @input="markHostTouched"
            />
          </div>
          <div class="np-field">
            <label class="np-label" for="np-link-port">服务器端口（默认当前服务器配置，可修改）</label>
            <el-input
              id="np-link-port"
              v-model="linkForm.port"
              placeholder="默认读取当前服务器配置"
              clearable
              :disabled="busy !== ''"
              @input="markPortTouched"
            />
          </div>
        </div>
      </section>

      <div v-if="lastError" class="np-error" data-test="np-last-error">{{ lastError }}</div>

      <div class="np-steps" data-test="np-steps">
        <div
          v-for="(step, index) in provisioningSteps"
          :key="step.key"
          class="np-step"
          :class="'is-' + stepState(step.key)"
          :data-test="'np-step-' + step.key"
        >
          <span class="np-step-index">{{ index + 1 }}</span>
          <span class="np-step-label">{{ step.label }}</span>
        </div>
      </div>

      <div v-if="(provisionStage && !lastResult) || busy === 'waiting'" class="np-progress" data-test="np-progress">
        {{ provisionStage || '配置已生效，正在等待节点上线…' }}
      </div>

      <div v-if="lastResult" class="np-result" data-test="np-result">
        <el-alert type="success" :closable="false">
          <template v-if="lastResult.mode === 'add'">
            <span v-if="lastResult.rebootRequired">配网配置已下发，设备将自动重启后上线。</span>
            <span v-else-if="waitTimedOut">配置已生效，无需重启，但尚未上线：设备可能仍在连接服务器，请稍后在节点列表查看（无需重复配网）。</span>
            <span v-else>配置已生效，无需重启，正在等待节点上线。</span>
          </template>
          <template v-else>
            <span v-if="lastResult.rebootRequired">配网配置已下发，设备重启后将重新上线（节点记录保持不变）。</span>
            <span v-else>配置已生效，设备正在上线（节点记录保持不变）。</span>
          </template>
        </el-alert>
      </div>

      <el-alert v-if="waitNotice" type="warning" :closable="false" show-icon data-test="np-online-timeout">
        {{ waitNotice }}
      </el-alert>
    </div>

    <template #footer>
      <el-button data-test="np-close" :disabled="busy === 'provision'" @click="closeDialog">关闭</el-button>
      <el-button
        v-if="!(props.mode === 'add' && showNodeExists)"
        type="primary"
        data-test="np-submit"
        :loading="busy === 'provision' || busy === 'waiting'"
        :disabled="!canSubmit"
        @click="handleSubmit"
      >{{ props.mode === 'reprovision' ? '重新配网' : '添加节点' }}</el-button>
    </template>
  </el-dialog>
</template>

<script setup lang="ts">
import { useNodeProvisioning, type NodeProvisioningEmits, type NodeProvisioningProps } from '../../composables/useNodeProvisioning'

/**
 * 节点页「添加节点」/ 已有节点「重新配网」弹窗。
 * 服务器地址/端口默认取后端当前服务器配置（可修改）；BLE 逐环节校验失败自动释放会话并保留输入可重试。
 */
const props = defineProps<NodeProvisioningProps>()
const emit = defineEmits<NodeProvisioningEmits>()

const {
  environment,
  dialogTitle,
  targetNodeId,
  defaultsLoading,
  defaultsError,
  selectedNodeId,
  selectedDeviceName,
  reselectHint,
  lookup,
  lookupLoading,
  lookupError,
  deviceNameInput,
  nodeExistsNotice,
  wifiForm,
  linkForm,
  busy,
  lastError,
  provisionStage,
  waitNotice,
  waitTimedOut,
  lastResult,
  provisioningSteps,
  showNodeExists,
  viewNodeId,
  canShowForm,
  canSubmit,
  stepState,
  loadDefaults,
  refreshLookup,
  handlePickDevice,
  handleSubmit,
  goNode,
  closeDialog,
  handleDialogVisibleChange,
  markHostTouched,
  markPortTouched,
} = useNodeProvisioning(props, emit)
</script>

<style scoped>
.np-body {
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.np-hint {
  margin: 4px 0;
  font-size: 12px;
  line-height: 1.6;
  color: var(--el-text-color-secondary);
}

.np-node-line {
  font-size: 13px;
  color: var(--el-text-color-secondary);
}

.np-section {
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.np-actions {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 8px;
}

.np-selected {
  display: flex;
  flex-wrap: wrap;
  align-items: baseline;
  gap: 8px;
  padding: 8px 12px;
  border: 1px solid var(--el-border-color);
  border-radius: 8px;
}

.np-device-name {
  font-weight: 600;
  color: var(--el-text-color-primary);
}

.np-node-id {
  font-size: 12px;
  color: var(--el-text-color-secondary);
}

.np-form-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(220px, 1fr));
  gap: 12px;
}

.np-field {
  margin-bottom: 8px;
}

.np-label {
  display: block;
  margin-bottom: 4px;
  font-size: 13px;
  color: var(--el-text-color-secondary);
}

.np-error {
  font-size: 13px;
  line-height: 1.5;
  color: var(--el-color-danger);
}

.np-steps {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
  margin-top: 4px;
}

.np-step {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 4px 10px;
  border: 1px solid var(--el-border-color);
  border-radius: 999px;
  font-size: 12px;
  color: var(--el-text-color-secondary);
}

.np-step-index {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  width: 18px;
  height: 18px;
  border-radius: 50%;
  background: var(--el-fill-color);
  font-size: 11px;
  color: var(--el-text-color-secondary);
}

.np-step.is-active {
  border-color: var(--el-color-primary);
  color: var(--el-color-primary);
}

.np-step.is-active .np-step-index {
  background: var(--el-color-primary-light-9);
  color: var(--el-color-primary);
}

.np-step.is-done {
  border-color: var(--el-color-success);
  color: var(--el-color-success);
}

.np-step.is-done .np-step-index {
  background: var(--el-color-success-light-9);
  color: var(--el-color-success);
}

.np-step.is-failed {
  border-color: var(--el-color-danger);
  color: var(--el-color-danger);
}

.np-step.is-failed .np-step-index {
  background: var(--el-color-danger-light-9);
  color: var(--el-color-danger);
}

.np-progress {
  font-size: 13px;
  color: var(--el-color-primary);
}

.np-result {
  margin-top: 2px;
}

@media (max-width: 768px) {
  .np-form-grid {
    grid-template-columns: 1fr;
  }
}
</style>
