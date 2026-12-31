<template>
  <div class="login-container">
    <!-- 动态背景粒子 -->
    <div class="login-bg">
      <div class="bg-circle c1"></div>
      <div class="bg-circle c2"></div>
      <div class="bg-circle c3"></div>
    </div>

    <div class="login-box">
      <!-- 品牌 Logo -->
      <div class="brand">
        <img src="/favicon.svg" alt="EHomeSystem" class="brand-logo" />
        <div class="brand-text">
          <h1 class="brand-name">EHomeSystem</h1>
          <p class="brand-desc">家庭数字化 · IoT 数据采集平台</p>
        </div>
      </div>

      <!-- 锁定提示 -->
      <el-alert
        v-if="lockSeconds > 0"
        type="warning"
        :closable="false"
        show-icon
        style="margin-bottom: 16px;"
      >
        <template #title>
          登录已锁定，请 <strong>{{ lockSeconds }}</strong> 秒后重试
        </template>
      </el-alert>

      <!-- 错误提示 -->
      <el-alert
        v-if="errorMsg"
        :title="errorMsg"
        type="error"
        show-icon
        :closable="true"
        style="margin-bottom: 16px"
        @close="errorMsg = ''"
      />

      <!-- 首次运行成功提示 -->
      <el-alert
        v-if="successMsg"
        :title="successMsg"
        type="success"
        show-icon
        :closable="false"
        style="margin-bottom: 16px"
      />

      <!-- 首次运行管理员设置 -->
      <InitializeAdminForm
        v-if="authState === 'uninitialized'"
        ref="initializeFormRef"
        @submit="handleInitialize"
      />

      <!-- 登录表单（2FA 步骤期间隐藏但保留已填状态） -->
      <LoginForm
        v-else
        v-show="loginStep === 'password'"
        ref="loginFormRef"
        :disabled="lockSeconds > 0"
        @success="handleLogin"
        @error="handleError"
      />

      <!-- 2FA 验证步骤：同一页面内的内存状态（不落 storage） -->
      <div v-if="authState !== 'uninitialized' && loginStep === 'mfa'" class="mfa-step" data-testid="mfa-step">
        <h2 class="mfa-title">两步验证</h2>
        <p class="mfa-desc">
          {{ mfaMode === 'totp' ? '请输入身份验证器中的 6 位验证码。' : '请输入一个恢复码（格式 XXXXX-XXXXX）。' }}
        </p>
        <el-input
          v-model="mfaCode"
          :maxlength="mfaMode === 'totp' ? 6 : 12"
          size="large"
          :placeholder="mfaMode === 'totp' ? '6 位验证码' : '恢复码'"
          data-testid="mfa-code"
          :disabled="mfaSubmitting"
          @keyup.enter="handleVerifyMfa"
        />
        <div v-if="mfaRemaining > 0" class="mfa-expire">
          验证有效期剩余 {{ formatCountdown(mfaRemaining) }}
        </div>
        <div class="mfa-actions">
          <el-button
            type="primary"
            size="large"
            :loading="mfaSubmitting"
            data-testid="mfa-submit"
            style="width: 100%;"
            @click="handleVerifyMfa"
          >
            {{ mfaSubmitting ? '验证中...' : '验证并登录' }}
          </el-button>
        </div>
        <div class="mfa-links">
          <button type="button" class="mfa-link mfa-link--primary" data-testid="mfa-mode-toggle" @click="toggleMfaMode">
            {{ mfaMode === 'totp' ? '使用恢复码' : '使用身份验证器验证码' }}
          </button>
          <button type="button" class="mfa-link" data-testid="mfa-back" @click="handleBackToPassword">返回密码登录</button>
        </div>
      </div>

      <!-- 底部信息 -->
      <div class="login-footer">
        <span class="version">v{{ appVersion }}</span>
      </div>
    </div>

    <!-- 登录成功后的全屏品牌过渡层：掩盖懒加载 chunk（echarts/element 等）下载期间的空窗 -->
    <div v-if="showTransition" class="login-transition" aria-live="polite">
      <img src="/favicon.svg" alt="" class="login-transition__logo" />
      <p class="login-transition__text">正在进入系统</p>
      <div class="login-transition__track">
        <div class="login-transition__bar" />
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
import { ref, computed, onMounted, onUnmounted } from 'vue'
import { useRouter, useRoute } from 'vue-router'
import { useUserStore } from '@/stores/user'
import { useAppUpdateStore } from '@/stores/appUpdate'
import { authApi, type AuthState, type InitializeRequest } from '@/api/auth'
import { getRemainingLockSeconds } from '@/utils/loginLockout'
import LoginForm from '@/components/forms/LoginForm.vue'
import InitializeAdminForm from '@/components/forms/InitializeAdminForm.vue'
// 登录后待跳转主框架的懒加载 chunk 预取：与 router 懒加载同一 chunk，
// 登录成功后立即 hot 命中缓存，大幅缩短主界面首帧等待。
// P0-A：首跳 chunk 预取（字面量路径与 router 懒加载定义一致，详见 utils/prefetch.ts）
import { prefetchMainLayout, prefetchDashboard } from '@/utils/prefetch'

const router = useRouter()
const route = useRoute()
const userStore = useUserStore()
const loginFormRef = ref()
const initializeFormRef = ref()
const errorMsg = ref('')
const successMsg = ref('')
const showTransition = ref(false)
const authState = ref<AuthState | null>(null)
const lockSeconds = ref(0)
let lockTimer: ReturnType<typeof setInterval> | null = null
const loginStep = ref<'password' | 'mfa'>('password')
const mfaMode = ref<'totp' | 'recovery'>('totp')
const mfaCode = ref('')
const mfaSubmitting = ref(false)
const mfaRemaining = ref(0)
let mfaTimer: ReturnType<typeof setInterval> | null = null

/**
 * 登录前也要显示真实版本（T2.4）：`/system/version` 是**公开**端点，App 层已在
 * 挂载时拉取一次，故这里直接读 store —— 与侧栏版本同源，缺失时显示「未知」。
 * 不再回退到写死的 2.0.0（那是与镜像无关的常量，属于「永远正确又永远无用」）。
 */
const appUpdateStore = useAppUpdateStore()
const appVersion = computed(() => appUpdateStore.displayVersion)

const refreshLock = () => {
  lockSeconds.value = getRemainingLockSeconds()
  if (lockSeconds.value <= 0 && lockTimer) {
    clearInterval(lockTimer)
    lockTimer = null
  }
}

const statusMessages: Record<AuthState, string> = {
  initialized: '',
  migration_required: '系统认证状态异常，请通过本机运维流程恢复。',
  uninitialized: '系统尚未初始化，请先使用本机初始化凭据完成初始化。',
  disabled: '系统认证已被禁用，请联系管理员。',
}

onMounted(() => {
  // 会话过期回跳的原因提示：client.ts 的 401 分支会带 reason=session_expired
  // 硬跳回登录页。不解释的话，用户体感就是"莫名其妙被踢出登录"，并且会误以为
  // 「记住我」失效（实际多半是那个 token 本身就到期了）。
  if (route.query.reason === 'session_expired') {
    errorMsg.value = '登录状态已过期，请重新登录。勾选「保持登录」可保持 30 天；开启 2FA 后通过验证的设备将一直保持登录。'
    const q = { ...route.query }
    delete q.reason
    void router.replace({ path: route.path, query: q })
  }
  void authApi.initialization().then((status) => {
    authState.value = status.state
    if (status.state !== 'initialized' && status.state !== 'uninitialized') {
      errorMsg.value = statusMessages[status.state]
    }
  }).catch(() => {
    errorMsg.value = '无法读取系统认证状态，请检查开发后端。'
  })
  refreshLock()
  if (lockSeconds.value > 0) {
    lockTimer = setInterval(refreshLock, 1000)
  }
  // 非阻塞预取：target=nextIdle 保证不抢登录页首帧；catch 兜底避免拆包缺失时抛错。
  // 测试环境（happy-dom）无 requestIdleCallback，回退到宏任务仍能覆盖行为。
  const prefetch = () => {
    prefetchMainLayout().catch(() => {})
    prefetchDashboard().catch(() => {})
  }
  if (typeof window.requestIdleCallback === 'function') {
    window.requestIdleCallback(prefetch)
  } else {
    setTimeout(prefetch, 0)
  }
})

onUnmounted(() => {
  if (lockTimer) clearInterval(lockTimer)
  stopMfaTimer()
})

const completeLogin = async () => {
  // 跳转到 redirect 参数或首页
  const redirect = (route.query.redirect as string) || '/dashboard'
  // 先展示全屏过渡层，再触发路由跳转：懒加载 chunk 下载期间用户看到的
  // 是品牌过渡动画而非冻结的登录表单。
  showTransition.value = true
  try {
    await router.push(redirect)
    // 导航成功后显式收起过渡层：正常流程中组件会随路由切换卸载，
    // 此处兜底「push 已 resolve 但页面尚未卸载」的边界场景，保证不冻结。
    showTransition.value = false
  } catch (navigateError) {
    // chunk 加载失败等导航错误：收起过渡层并提示重试，避免白屏卡死。
    // 登录凭据已通过，此处不再复用外层凭据错误分支（return 终止），
    // 避免外层 catch 用 error.message 覆盖导航失败提示。
    showTransition.value = false
    errorMsg.value = '页面加载失败，请刷新重试'
  }
}

const handleLogin = async (username: string, password: string, keepLogin: boolean) => {
  // 1. 先清空前序错误，避免旧状态误导用户
  errorMsg.value = ''
  // 2. 锁定检查
  if (lockSeconds.value > 0) {
    loginFormRef.value?.setLoading?.(false)
    return
  }
  // 3. 系统未就绪时直接给出明确提示，不调用登录 API
  if (authState.value && authState.value !== 'initialized') {
    errorMsg.value = statusMessages[authState.value]
    loginFormRef.value?.setLoading?.(false)
    return
  }

  try {
    const result = await userStore.login(username, password, keepLogin)
    if (result?.mfaRequired) {
      // 2FA：同一页面进入验证码步骤（挑战 token 仅存 store 内存，不落 storage）
      enterMfaStep(result.expiresIn ?? 300)
      return
    }
    await completeLogin()
  } catch (error: any) {
    const status = Number(error?.status ?? error?.response?.status ?? error?.code)

    // 服务端限流不是凭据错误，不应继续累加浏览器端失败次数。
    if (status === 429) {
      const retryAfter = Number(error?.retryAfterSeconds)
      errorMsg.value = retryAfter > 0
        ? `登录尝试过于频繁，请 ${formatRetryAfter(retryAfter)}后重试。`
        : '登录尝试过于频繁，请稍后重试。'
      return
    }

    // 只有明确的 401 凭据错误才计入前端失败次数。网络错误、500 等
    // 服务异常应直接反馈原因，避免误导用户修改正确密码。
    if (status !== 401) {
      errorMsg.value = getLoginErrorMessage(error, status)
      return
    }

    // 记录凭据失败次数
    const result = userStore.recordLoginFailure()
    if (result.locked) {
      errorMsg.value = `连续 ${result.attempts} 次登录失败，已锁定 ${Math.ceil(result.remainingSeconds / 60)} 分钟`
      lockSeconds.value = result.remainingSeconds
      lockTimer = setInterval(refreshLock, 1000)
    } else {
      const remaining = 5 - result.attempts
      errorMsg.value = remaining > 0
        ? `用户名或密码错误，还剩 ${remaining} 次机会`
        : error.message || '登录失败'
    }
  } finally {
    loginFormRef.value?.setLoading?.(false)
  }
}

const stopMfaTimer = () => {
  if (mfaTimer) {
    clearInterval(mfaTimer)
    mfaTimer = null
  }
}

const enterMfaStep = (expiresIn: number) => {
  stopMfaTimer()
  errorMsg.value = ''
  mfaMode.value = 'totp'
  mfaCode.value = ''
  mfaSubmitting.value = false
  loginStep.value = 'mfa'
  mfaRemaining.value = Math.max(0, Math.ceil(expiresIn))
  mfaTimer = setInterval(() => {
    mfaRemaining.value -= 1
    if (mfaRemaining.value > 0) return
    stopMfaTimer()
    if (loginStep.value !== 'mfa') return
    // 挑战本地倒计时归零：回到密码步骤（服务端同样会以 410 拒绝过期挑战）
    userStore.cancelMfa?.()
    loginStep.value = 'password'
    mfaSubmitting.value = false
    mfaCode.value = ''
    errorMsg.value = '验证已超时，请重新输入用户名和密码登录。'
  }, 1000)
}

const handleChallengeLost = (message: string) => {
  stopMfaTimer()
  userStore.cancelMfa?.()
  loginStep.value = 'password'
  mfaCode.value = ''
  mfaSubmitting.value = false
  errorMsg.value = message
}

const handleBackToPassword = () => {
  stopMfaTimer()
  userStore.cancelMfa?.()
  loginStep.value = 'password'
  mfaMode.value = 'totp'
  mfaCode.value = ''
  errorMsg.value = ''
}

const toggleMfaMode = () => {
  mfaMode.value = mfaMode.value === 'totp' ? 'recovery' : 'totp'
  mfaCode.value = ''
  errorMsg.value = ''
}

const handleVerifyMfa = async () => {
  if (mfaSubmitting.value) return
  const code = mfaCode.value.trim()
  if (!code) {
    errorMsg.value = mfaMode.value === 'totp' ? '请输入 6 位验证码' : '请输入恢复码'
    return
  }
  if (mfaMode.value === 'totp' && !/^\d{6}$/.test(code)) {
    errorMsg.value = '请输入 6 位数字验证码'
    return
  }
  errorMsg.value = ''
  mfaSubmitting.value = true
  try {
    await userStore.verifyMfa(code)
    stopMfaTimer()
    loginStep.value = 'password'
    mfaCode.value = ''
    await completeLogin()
  } catch (error: any) {
    const errorCode = error?.errorCode
    const status = Number(error?.status ?? error?.response?.status ?? 0)
    if (errorCode === 'MFA_CHALLENGE_EXPIRED') {
      handleChallengeLost('验证已过期，请重新输入用户名和密码登录。')
    } else if (errorCode === 'MFA_CHALLENGE_LOCKED') {
      handleChallengeLost('验证码错误次数过多，请重新登录。')
    } else if (status === 429) {
      errorMsg.value = '验证尝试过于频繁，请稍后重试。'
    } else if (errorCode === 'MFA_INVALID_CODE' || status === 401 || status === 422) {
      errorMsg.value = error?.message || '验证码错误，请重新输入'
    } else {
      errorMsg.value = getLoginErrorMessage(error, status)
    }
  } finally {
    mfaSubmitting.value = false
  }
}

const formatCountdown = (seconds: number): string => {
  const safe = Math.max(0, Math.floor(seconds))
  const mm = String(Math.floor(safe / 60)).padStart(2, '0')
  const ss = String(safe % 60).padStart(2, '0')
  return `${mm}:${ss}`
}

const formatRetryAfter = (seconds: number): string => {
  if (seconds >= 60) return `${Math.ceil(seconds / 60)} 分钟`
  return `${Math.max(1, Math.ceil(seconds))} 秒`
}

const getLoginErrorMessage = (error: any, status: number): string => {
  if (error?.code === 'ERR_NETWORK' || error?.message === 'Network Error') {
    return '无法连接服务器，请检查网络连接后重试。'
  }
  if (error?.code === 'ECONNABORTED' || error?.code === 'ETIMEDOUT') {
    return '登录请求超时，请稍后重试。'
  }
  if (status >= 500) {
    return '服务器暂时不可用，请稍后重试。'
  }
  return error?.message || '登录失败，请稍后重试。'
}

const handleError = (error: any) => {
  errorMsg.value = error.message || '登录失败'
}

const handleInitialize = async (request: InitializeRequest) => {
  errorMsg.value = ''
  successMsg.value = ''

  try {
    await authApi.initialize(request)
    authState.value = 'initialized'
    successMsg.value = '管理员账号创建成功，请使用新账号登录。'
    initializeFormRef.value?.resetForm?.()
  } catch (error: any) {
    errorMsg.value = error?.message || '初始化失败，请检查初始化凭据后重试。'
  } finally {
    initializeFormRef.value?.setLoading?.(false)
  }
}
</script>

<style scoped>
.login-container {
  display: flex;
  justify-content: center;
  align-items: center;
  min-height: 100vh;
  /* 审计 #17：品牌渐变走 token（--login-bg-gradient，亮暗同值是由设计决定的）。
     fallback 保留原字面量，仅在 token 层缺失时生效 —— 与 F16 侧栏渐变同一形态。 */
  background: var(--login-bg-gradient, linear-gradient(135deg, #1a1f2e 0%, #2d3548 50%, #1a1f2e 100%));
  overflow: hidden;
  position: relative;
}

/* 动态背景 */
.login-bg {
  position: absolute;
  inset: 0;
  overflow: hidden;
  pointer-events: none;
}
.bg-circle {
  position: absolute;
  border-radius: 50%;
  filter: blur(80px);
  opacity: 0.15;
}
.c1 {
  width: 400px; height: 400px;
  background: var(--el-color-primary);
  top: -100px; right: -80px;
  animation: float1 12s ease-in-out infinite;
}
.c2 {
  width: 300px; height: 300px;
  background: var(--el-color-success);
  bottom: -60px; left: -40px;
  animation: float2 15s ease-in-out infinite;
}
.c3 {
  width: 200px; height: 200px;
  background: var(--el-color-warning);
  top: 50%; left: 50%;
  transform: translate(-50%, -50%);
  animation: float3 10s ease-in-out infinite;
}
@keyframes float1 {
  0%, 100% { transform: translate(0, 0); }
  50% { transform: translate(-30px, 30px); }
}
@keyframes float2 {
  0%, 100% { transform: translate(0, 0); }
  50% { transform: translate(20px, -20px); }
}
@keyframes float3 {
  0%, 100% { transform: translate(-50%, -50%) scale(1); }
  50% { transform: translate(-50%, -50%) scale(1.2); }
}

.login-box {
  width: min(420px, calc(100vw - 24px));
  padding: 48px 40px 32px;
  background: color-mix(in srgb, var(--card-bg) 97%, transparent);
  border-radius: 16px;
  box-shadow: var(--shadow-lg);
  z-index: 1;
  position: relative;
  box-sizing: border-box;
}

@media (max-width: 480px) {
  .login-box {
    padding: 32px 20px 24px;
  }
  /* 2026-10-21 审计实测：登录页输入框高 38px、「保持登录」32px、「忘记密码？」32px，
     均 <44px 触控档位（手机单手操作易点偏）。这里把热区撑到 44px，视觉高度不变。 */
  .login-box :deep(.el-input__wrapper) {
    min-height: 44px;
  }
  .login-box :deep(.el-checkbox) {
    min-height: 44px;
    align-items: center;
  }
  .login-box :deep(.el-link) {
    min-height: 44px;
    display: inline-flex;
    align-items: center;
  }
  .brand {
    gap: 12px;
    margin-bottom: 24px;
  }
  .brand-logo {
    width: 44px;
    height: 44px;
  }
  .brand-name {
    font-size: 20px;
  }
}

.brand {
  display: flex;
  align-items: center;
  gap: 16px;
  margin-bottom: 36px;
}
.brand-logo {
  width: 52px;
  height: 52px;
  flex-shrink: 0;
}
.brand-text {
  flex: 1;
}
.brand-name {
  margin: 0;
  font-size: 24px;
  font-weight: 700;
  color: var(--text-color-primary);
  letter-spacing: -0.5px;
}
.brand-desc {
  margin: 4px 0 0;
  font-size: 13px;
  color: var(--el-text-color-secondary);
  letter-spacing: 0.5px;
}

.login-footer {
  margin-top: 24px;
  text-align: center;
}
.version {
  font-size: 12px;
  color: var(--el-text-color-placeholder);
}

/* 登录成功后的全屏品牌过渡层 */
.login-transition {
  position: fixed;
  inset: 0;
  z-index: 5000; /* 高于顶部进度条 (4000) */
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 24px;
  /* 同 --login-bg-gradient（#17）：过渡层与登录页共享同一品牌底，避免两处各写一份。 */
  background: var(--login-bg-gradient, linear-gradient(135deg, #1a1f2e 0%, #2d3548 50%, #1a1f2e 100%));
}
.login-transition__logo {
  width: 72px;
  height: 72px;
  animation: transitionPulse 1.6s ease-in-out infinite;
}
.login-transition__text {
  margin: 0;
  font-size: 16px;
  letter-spacing: 4px;
  color: rgba(255, 255, 255, 0.85);
}
.login-transition__track {
  width: min(220px, 60vw);
  height: 3px;
  border-radius: 3px;
  background: rgba(255, 255, 255, 0.15);
  overflow: hidden;
}
.login-transition__bar {
  height: 100%;
  border-radius: 3px;
  /* 不定长循环：中段往返扩张，视觉上始终在加载 */
  background: linear-gradient(90deg, var(--el-color-primary-light-5), var(--el-color-primary));
  animation: transitionBar 1.4s ease-in-out infinite;
}
@keyframes transitionPulse {
  0%, 100% { transform: scale(1); opacity: 0.9; }
  50% { transform: scale(1.06); opacity: 1; }
}
@keyframes transitionBar {
  0% { width: 0%; margin-left: 0; }
  40% { width: 45%; margin-left: 5%; }
  100% { width: 55%; margin-left: 100%; }
}

/* 2FA 验证步骤（与密码表单同页，内存态） */
.mfa-step {
  display: flex;
  flex-direction: column;
  gap: 12px;
}
.mfa-title {
  margin: 0;
  font-size: 18px;
  font-weight: 600;
  color: var(--text-color-primary);
}
.mfa-desc {
  margin: 0;
  font-size: 13px;
  line-height: 1.6;
  color: var(--el-text-color-secondary);
}
.mfa-expire {
  font-size: 12px;
  color: var(--el-text-color-secondary);
}
.mfa-actions {
  margin-top: 4px;
}
.mfa-links {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
  flex-wrap: wrap;
}
.mfa-link {
  padding: 0;
  border: none;
  background: transparent;
  color: var(--el-color-primary);
  font-size: 14px;
  cursor: pointer;
}
.mfa-link:hover {
  text-decoration: underline;
}
</style>
