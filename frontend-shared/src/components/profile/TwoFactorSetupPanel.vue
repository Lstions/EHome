<template>
  <el-card class="security-card two-factor-panel">
    <template #header>
      <div class="card-header">
        <span>两步验证（2FA）</span>
        <el-tag
          v-if="!loading && !loadError && status"
          :type="status.enabled ? 'success' : 'info'"
          data-testid="2fa-status-tag"
        >
          {{ status.enabled ? '已开启' : '未开启' }}
        </el-tag>
      </div>
    </template>

    <div v-if="loading" class="panel-loading">正在读取两步验证状态…</div>
    <div v-else-if="loadError" class="panel-error">
      <span>{{ loadError }}</span>
      <el-button size="small" @click="loadStatus">重试</el-button>
    </div>
    <template v-else-if="status">
      <template v-if="!status.enabled">
        <p class="panel-desc">
          开启两步验证后，登录时除密码外还需输入身份验证器生成的 6 位动态验证码；通过验证的设备将一直保持登录。
          开启时会同时撤销其他设备上的登录会话。
        </p>
        <el-button type="primary" data-testid="2fa-enable-open" @click="openEnableDialog">开启两步验证</el-button>
      </template>
      <template v-else>
        <div class="status-lines">
          <div>状态：<strong>已开启</strong></div>
          <div>开启时间：{{ formatTime(status.confirmed_at) }}</div>
          <div>剩余恢复码：<strong data-testid="recovery-codes-remaining">{{ status.recovery_codes_remaining }}</strong> 个</div>
        </div>
        <div class="panel-actions">
          <el-button data-testid="2fa-regenerate-open" @click="openRegenerateDialog">重新生成恢复码</el-button>
          <el-button type="danger" plain data-testid="2fa-disable-open" @click="openDisableDialog">关闭两步验证</el-button>
        </div>
      </template>
    </template>

    <!-- 开启向导：当前密码 → 二维码/手动密钥 → 验证码确认 → 一次性恢复码 -->
    <el-dialog
      v-model="enableVisible"
      title="开启两步验证"
      width="520px"
      append-to-body
      :close-on-click-modal="false"
      @closed="resetEnableFlow"
    >
      <div v-if="enableStep === 'password'">
        <p class="dialog-desc">请输入当前密码以开始设置两步验证。密码仅用于本次验证，不会被保存。</p>
        <el-input
          v-model="enablePassword"
          type="password"
          show-password
          autocomplete="current-password"
          data-testid="2fa-setup-password"
          @keyup.enter="submitEnablePassword"
        />
      </div>
      <div v-else-if="setupResult">
        <p class="dialog-desc">请用身份验证器应用（如 Google Authenticator、Microsoft Authenticator）扫描二维码，或手动输入密钥。</p>
        <div class="qr-block">
          <img v-if="setupQrDataUrl" :src="setupQrDataUrl" alt="两步验证二维码" class="qr-image" data-testid="2fa-qr" />
          <div class="secret-block">
            <div class="secret-label">手动密钥</div>
            <code class="secret-value" data-testid="2fa-secret">{{ setupResult.secret }}</code>
            <div class="secret-actions">
              <el-button size="small" @click="copyText(setupResult.secret, '密钥已复制')">复制密钥</el-button>
              <el-button size="small" @click="copyText(setupResult.otpauth_uri, 'URI 已复制')">复制 URI</el-button>
            </div>
            <div class="secret-uri" data-testid="2fa-otpauth-uri">{{ setupResult.otpauth_uri }}</div>
            <div class="secret-expire">设置有效期至：{{ formatTime(setupResult.expires_at) }}</div>
          </div>
        </div>
        <el-input
          v-model="enableCode"
          maxlength="6"
          data-testid="2fa-enable-code"
          placeholder="请输入身份验证器中的 6 位数字验证码"
          @keyup.enter="submitEnableCode"
        />
      </div>
      <div v-if="enableError" class="dialog-error" data-testid="2fa-enable-error">{{ enableError }}</div>
      <template #footer>
        <el-button @click="enableVisible = false">取消</el-button>
        <el-button
          v-if="enableStep === 'password'"
          type="primary"
          :loading="enableSubmitting"
          data-testid="2fa-setup-next"
          @click="submitEnablePassword"
        >下一步</el-button>
        <el-button
          v-else
          type="primary"
          :loading="enableSubmitting"
          data-testid="2fa-enable-submit"
          @click="submitEnableCode"
        >确认开启</el-button>
      </template>
    </el-dialog>

    <!-- 关闭两步验证：当前密码 + 验证码（TOTP 或恢复码） -->
    <el-dialog v-model="disableVisible" title="关闭两步验证" width="440px" append-to-body :close-on-click-modal="false">
      <p class="dialog-desc">关闭后登录将只校验密码；当前设备会话会降级为普通/保持登录会话，其他可信设备会话将被撤销。</p>
      <el-input
        v-model="disablePassword"
        type="password"
        show-password
        autocomplete="current-password"
        data-testid="2fa-disable-password"
        placeholder="请输入当前密码"
      />
      <el-input
        v-model="disableCode"
        data-testid="2fa-disable-code"
        placeholder="6 位验证码或恢复码"
        style="margin-top: 12px;"
        @keyup.enter="submitDisable"
      />
      <div v-if="disableError" class="dialog-error" data-testid="2fa-disable-error">{{ disableError }}</div>
      <template #footer>
        <el-button @click="disableVisible = false">取消</el-button>
        <el-button type="danger" :loading="disableSubmitting" data-testid="2fa-disable-submit" @click="submitDisable">确认关闭</el-button>
      </template>
    </el-dialog>

    <!-- 重新生成恢复码：当前密码 + 当前 TOTP 码 -->
    <el-dialog v-model="regenerateVisible" title="重新生成恢复码" width="440px" append-to-body :close-on-click-modal="false">
      <p class="dialog-desc">重新生成后旧恢复码立即全部失效，请准备保存新的 10 个恢复码。请输入当前密码与身份验证器当前的 6 位验证码。</p>
      <el-input
        v-model="regeneratePassword"
        type="password"
        show-password
        autocomplete="current-password"
        data-testid="2fa-regenerate-password"
        placeholder="请输入当前密码"
      />
      <el-input
        v-model="regenerateCode"
        maxlength="6"
        data-testid="2fa-regenerate-code"
        placeholder="身份验证器 6 位验证码"
        style="margin-top: 12px;"
        @keyup.enter="submitRegenerate"
      />
      <div v-if="regenerateError" class="dialog-error" data-testid="2fa-regenerate-error">{{ regenerateError }}</div>
      <template #footer>
        <el-button @click="regenerateVisible = false">取消</el-button>
        <el-button type="primary" :loading="regenerateSubmitting" data-testid="2fa-regenerate-submit" @click="submitRegenerate">重新生成</el-button>
      </template>
    </el-dialog>

    <RecoveryCodesDialog
      :model-value="recoveryVisible"
      :codes="recoveryCodes"
      :title="recoveryTitle"
      @update:model-value="handleRecoveryDialogVisibility"
    />
  </el-card>
</template>

<script setup lang="ts">
import { ref, onMounted } from 'vue'
import {
  authApi,
  type MfaSetupResult,
  type MfaStatus,
} from '@/api/auth'
import { describeAuthError } from '@/utils/authErrorMessages'
import { formatTime } from '@/utils/format'
import { renderOtpauthQrDataUrl } from '@/utils/otpauthQr'
import feedback from '@/utils/feedback'
import RecoveryCodesDialog from '@/components/profile/RecoveryCodesDialog.vue'

const emit = defineEmits<{
  (e: 'changed'): void
}>()

const status = ref<MfaStatus | null>(null)
const loading = ref(true)
const loadError = ref('')

const loadStatus = async () => {
  loading.value = status.value === null
  loadError.value = ''
  try {
    status.value = await authApi.mfaStatus()
  } catch (error) {
    loadError.value = describeAuthError(error, '读取两步验证状态失败')
  } finally {
    loading.value = false
  }
}

onMounted(loadStatus)

// ── 一次性恢复码展示（开启成功 / 重新生成后共用） ──────────────
const recoveryVisible = ref(false)
const recoveryCodes = ref<string[]>([])
const recoveryTitle = ref('恢复码')
const recoveryPending = ref(false)

const openRecoveryDialog = (codes: string[], title: string) => {
  recoveryCodes.value = codes
  recoveryTitle.value = title
  recoveryPending.value = true
  recoveryVisible.value = true
}

/** 对话框关闭（确认或放弃）：明文恢复码只展示一次，关闭即从内存丢弃并刷新状态 */
const handleRecoveryDialogVisibility = (visible: boolean) => {
  recoveryVisible.value = visible
  if (visible) return
  recoveryCodes.value = []
  if (!recoveryPending.value) return
  recoveryPending.value = false
  void loadStatus()
  emit('changed')
}

// ── 开启向导 ──────────────────────────────────────────────
const enableVisible = ref(false)
const enableStep = ref<'password' | 'confirm'>('password')
const enablePassword = ref('')
const enableCode = ref('')
const enableError = ref('')
const enableSubmitting = ref(false)
const setupResult = ref<MfaSetupResult | null>(null)
const setupQrDataUrl = ref('')

const resetEnableFlow = () => {
  enableStep.value = 'password'
  enablePassword.value = ''
  enableCode.value = ''
  enableError.value = ''
  enableSubmitting.value = false
  setupResult.value = null
  setupQrDataUrl.value = ''
}

const openEnableDialog = () => {
  resetEnableFlow()
  enableVisible.value = true
}

const submitEnablePassword = async () => {
  if (enableSubmitting.value) return
  if (!enablePassword.value) {
    enableError.value = '请输入当前密码'
    return
  }
  enableSubmitting.value = true
  enableError.value = ''
  try {
    const result = await authApi.mfaSetup(enablePassword.value)
    setupResult.value = result
    try {
      setupQrDataUrl.value = renderOtpauthQrDataUrl(result.otpauth_uri)
    } catch {
      setupQrDataUrl.value = ''
    }
    enablePassword.value = ''
    enableStep.value = 'confirm'
  } catch (error) {
    enableError.value = describeAuthError(error, '开始设置两步验证失败')
  } finally {
    enableSubmitting.value = false
  }
}

const submitEnableCode = async () => {
  if (enableSubmitting.value) return
  const code = enableCode.value.trim()
  if (!/^\d{6}$/.test(code)) {
    enableError.value = '请输入身份验证器中的 6 位数字验证码'
    return
  }
  enableSubmitting.value = true
  enableError.value = ''
  try {
    const codes = await authApi.mfaEnable(code)
    // 2FA 已启用：服务端升级当前会话并撤销其他会话；关闭向导并一次性展示恢复码
    enableVisible.value = false
    openRecoveryDialog(codes, '恢复码')
  } catch (error) {
    const errorCode = (error as { errorCode?: string } | null)?.errorCode
    if (errorCode === 'MFA_SETUP_EXPIRED') {
      enableStep.value = 'password'
      setupResult.value = null
      setupQrDataUrl.value = ''
      enableCode.value = ''
      enableError.value = '设置已过期，请重新输入密码开始设置。'
    } else {
      enableError.value = describeAuthError(error, '确认开启两步验证失败')
    }
  } finally {
    enableSubmitting.value = false
  }
}

// ── 关闭 2FA ──────────────────────────────────────────────
const disableVisible = ref(false)
const disablePassword = ref('')
const disableCode = ref('')
const disableError = ref('')
const disableSubmitting = ref(false)

const resetDisable = () => {
  disablePassword.value = ''
  disableCode.value = ''
  disableError.value = ''
  disableSubmitting.value = false
}
const openDisableDialog = () => {
  resetDisable()
  disableVisible.value = true
}

const submitDisable = async () => {
  if (disableSubmitting.value) return
  if (!disablePassword.value) { disableError.value = '请输入当前密码'; return }
  if (!disableCode.value.trim()) { disableError.value = '请输入验证码或恢复码'; return }
  disableSubmitting.value = true
  disableError.value = ''
  try {
    await authApi.mfaDisable({ password: disablePassword.value, code: disableCode.value.trim() })
    disableVisible.value = false
    resetDisable()
    feedback.success('两步验证已关闭')
    await loadStatus()
    emit('changed')
  } catch (error) {
    disableError.value = describeAuthError(error, '关闭两步验证失败')
  } finally {
    disableSubmitting.value = false
  }
}

// ── 重新生成恢复码 ─────────────────────────────────────────
const regenerateVisible = ref(false)
const regeneratePassword = ref('')
const regenerateCode = ref('')
const regenerateError = ref('')
const regenerateSubmitting = ref(false)

const resetRegenerate = () => {
  regeneratePassword.value = ''
  regenerateCode.value = ''
  regenerateError.value = ''
  regenerateSubmitting.value = false
}
const openRegenerateDialog = () => {
  resetRegenerate()
  regenerateVisible.value = true
}

const submitRegenerate = async () => {
  if (regenerateSubmitting.value) return
  if (!regeneratePassword.value) { regenerateError.value = '请输入当前密码'; return }
  const code = regenerateCode.value.trim()
  if (!/^\d{6}$/.test(code)) { regenerateError.value = '请输入身份验证器当前的 6 位数字验证码'; return }
  regenerateSubmitting.value = true
  regenerateError.value = ''
  try {
    const codes = await authApi.mfaRegenerateRecoveryCodes({ password: regeneratePassword.value, code })
    regenerateVisible.value = false
    resetRegenerate()
    openRecoveryDialog(codes, '新的恢复码')
  } catch (error) {
    regenerateError.value = describeAuthError(error, '重新生成恢复码失败')
  } finally {
    regenerateSubmitting.value = false
  }
}

const copyText = async (text: string, successMessage: string) => {
  try {
    if (!navigator.clipboard?.writeText) throw new Error('clipboard unavailable')
    await navigator.clipboard.writeText(text)
    feedback.success(successMessage)
  } catch {
    feedback.error('复制失败，请手动选择文本复制')
  }
}
</script>

<style scoped>
.card-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
}
.panel-desc {
  margin: 0 0 16px;
  font-size: 13px;
  line-height: 1.7;
  color: var(--text-color-secondary);
}
.panel-loading,
.panel-error {
  display: flex;
  align-items: center;
  gap: 12px;
  font-size: 13px;
  color: var(--text-color-secondary);
}
.status-lines {
  display: flex;
  flex-direction: column;
  gap: 8px;
  font-size: 13px;
  color: var(--text-color-primary);
}
.panel-actions {
  display: flex;
  gap: 12px;
  flex-wrap: wrap;
  margin-top: 16px;
}
.dialog-desc {
  margin: 0 0 12px;
  font-size: 13px;
  line-height: 1.7;
  color: var(--text-color-secondary);
}
.dialog-error {
  margin-top: 12px;
  font-size: 13px;
  color: var(--el-color-danger);
}
.qr-block {
  display: flex;
  gap: 16px;
  align-items: flex-start;
  margin: 12px 0 16px;
  flex-wrap: wrap;
}
.qr-image {
  width: 180px;
  height: 180px;
  image-rendering: pixelated;
  border: 1px solid var(--el-border-color-lighter);
  border-radius: 4px;
  background: #fff;
}
.secret-block {
  flex: 1 1 220px;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: 8px;
}
.secret-label {
  font-size: 12px;
  color: var(--text-color-secondary);
}
.secret-value {
  display: block;
  padding: 6px 8px;
  border-radius: 4px;
  background: var(--el-fill-color-light);
  font-family: monospace;
  font-size: 13px;
  word-break: break-all;
  color: var(--text-color-primary);
}
.secret-actions {
  display: flex;
  gap: 8px;
  flex-wrap: wrap;
}
.secret-uri {
  font-size: 12px;
  word-break: break-all;
  color: var(--text-color-secondary);
}
.secret-expire {
  font-size: 12px;
  color: var(--text-color-secondary);
}
@media (max-width: 480px) {
  .qr-block {
    align-items: center;
    justify-content: center;
  }
}
</style>
