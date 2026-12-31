<template>
  <el-card class="security-card session-list">
    <template #header>
      <div class="card-header">
        <span>登录设备</span>
        <el-button
          type="danger"
          plain
          size="small"
          :loading="logoutAllSubmitting"
          data-testid="logout-all"
          @click="handleLogoutAll"
        >退出全部设备</el-button>
      </div>
    </template>

    <div v-if="loading" class="panel-loading">正在读取登录设备…</div>
    <div v-else-if="loadError" class="panel-error">
      <span>{{ loadError }}</span>
      <el-button size="small" @click="loadSessions">重试</el-button>
    </div>
    <div v-else-if="sessions.length === 0" class="empty-hint">暂无登录设备记录</div>
    <div v-else class="session-items">
      <div
        v-for="session in sessions"
        :key="session.id"
        class="session-item"
        :data-session-id="session.id"
      >
        <div class="session-head">
          <div class="session-tags">
            <el-tag v-if="session.current" type="success" size="small" data-testid="session-current">当前设备</el-tag>
            <el-tag type="info" size="small" data-testid="session-kind">{{ kindLabel(session.kind) }}</el-tag>
            <el-tag type="info" size="small" effect="plain" data-testid="session-method">{{ methodLabel(session.login_method) }}</el-tag>
          </div>
          <el-button
            type="danger"
            link
            size="small"
            class="session-revoke"
            data-testid="session-revoke"
            :loading="revokingId === session.id"
            @click="handleRevoke(session)"
          >{{ session.current ? '退出此设备' : '撤销' }}</el-button>
        </div>
        <div class="session-meta">
          <span>IP：{{ session.ip || UNKNOWN }}</span>
          <span>客户端：{{ session.user_agent || UNKNOWN }}</span>
          <span>登录时间：{{ formatTime(session.created_at) }}</span>
          <span>最近活动：{{ formatTime(session.last_seen_at) }}</span>
          <span>有效期：{{ expiresLabel(session) }}</span>
        </div>
      </div>
    </div>
  </el-card>
</template>

<script setup lang="ts">
import { ref, onMounted } from 'vue'
import { useRouter } from 'vue-router'
import { authApi, type LoginSessionItem } from '@/api/auth'
import { useUserStore } from '@/stores/user'
import feedback from '@/utils/feedback'
import { formatTime, UNKNOWN } from '@/utils/format'
import { describeAuthError } from '@/utils/authErrorMessages'

const router = useRouter()
const userStore = useUserStore()

const sessions = ref<LoginSessionItem[]>([])
const loading = ref(true)
const loadError = ref('')
const logoutAllSubmitting = ref(false)
const revokingId = ref<string | null>(null)

const kindLabel = (kind: string): string => {
  if (kind === 'trusted') return '2FA 可信设备'
  if (kind === 'keep_login') return '保持登录（30 天）'
  return '普通登录（24 小时）'
}

const methodLabel = (method: string): string => {
  if (method === 'password_2fa') return '密码 + 两步验证'
  if (method === 'recovery_code') return '恢复码登录'
  return '密码登录'
}

const expiresLabel = (session: LoginSessionItem): string =>
  session.expires_at ? formatTime(session.expires_at) : '长期有效'

const loadSessions = async () => {
  loading.value = sessions.value.length === 0
  loadError.value = ''
  try {
    sessions.value = await authApi.sessions()
  } catch (error) {
    loadError.value = describeAuthError(error, '读取登录设备失败')
  } finally {
    loading.value = false
  }
}

const handleRevoke = async (session: LoginSessionItem) => {
  if (revokingId.value) return
  const ok = await feedback.confirmDanger(
    session.current
      ? '确定要退出当前设备的登录吗？退出后需要重新登录。'
      : '确定要撤销该设备的登录吗？该设备将立即被退出。',
    {
      title: session.current ? '退出当前设备' : '撤销登录设备',
      confirmText: session.current ? '退出' : '撤销',
    }
  )
  if (!ok) return
  revokingId.value = session.id
  try {
    await authApi.revokeSession(session.id)
    if (session.current) {
      userStore.clearLocalSession()
      feedback.success('当前设备已退出登录')
      await router.push('/login')
    } else {
      feedback.success('已撤销该设备的登录')
      await loadSessions()
    }
  } catch (error) {
    feedback.handleError(error, '撤销登录设备失败')
  } finally {
    revokingId.value = null
  }
}

const handleLogoutAll = async () => {
  if (logoutAllSubmitting.value) return
  const ok = await feedback.confirmDanger(
    '确定要退出全部设备吗？所有已登录设备都将需要重新登录。',
    { title: '退出全部设备', confirmText: '全部退出' }
  )
  if (!ok) return
  logoutAllSubmitting.value = true
  try {
    await userStore.logoutAll()
    feedback.success('已退出全部设备')
    await router.push('/login')
  } catch (error) {
    feedback.handleError(error, '退出全部设备失败')
  } finally {
    logoutAllSubmitting.value = false
  }
}

onMounted(loadSessions)

defineExpose({
  reload: loadSessions,
})
</script>

<style scoped>
.card-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
}
.panel-loading,
.panel-error {
  display: flex;
  align-items: center;
  gap: 12px;
  font-size: 13px;
  color: var(--text-color-secondary);
}
.empty-hint {
  font-size: 13px;
  color: var(--text-color-secondary);
}
.session-items {
  display: flex;
  flex-direction: column;
  gap: 12px;
}
.session-item {
  padding: 12px 14px;
  border: 1px solid var(--el-border-color-lighter);
  border-radius: 6px;
  background: var(--el-fill-color-blank);
}
.session-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
}
.session-tags {
  display: flex;
  align-items: center;
  gap: 8px;
  flex-wrap: wrap;
}
.session-meta {
  display: flex;
  flex-direction: column;
  gap: 4px;
  margin-top: 10px;
  font-size: 12px;
  line-height: 1.6;
  color: var(--text-color-secondary);
  word-break: break-word;
}
</style>
