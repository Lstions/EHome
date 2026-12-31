/**
 * 登录偏好持久化（「保持登录」+ 已记住的用户名）
 *
 * 为什么需要独立模块（而不是塞进 user store / loginLockout）：
 *   1. 语义不同：loginLockout 是**失败惩罚**状态（应随锁定解除而清空），
 *      本模块是**用户意愿**（勾了就一直是勾的），两者生命周期相反。
 *   2. 需要被登录页与 store 同时使用，且必须能在**没有后端**的情况下
 *      被单测直接覆盖（localStorage 在 happy-dom 下可用）。
 *
 * 2026-12-31 鉴权增强（方案 §6）：
 *   · 「记住我」→「保持登录」（keepLogin，30 天绝对过期）。
 *   · 勾选状态存 `keep_login`（新 key）；首次读取时一次性兼容旧 key `login_remember_me`
 *     并迁移，之后不再读取旧 key。
 *   · 令牌不再由前端存储（改 HttpOnly Cookie），本模块不碰任何令牌。
 */

const KEEP_LOGIN_KEY = 'keep_login'
const LEGACY_REMEMBER_KEY = 'login_remember_me'
const USERNAME_KEY = 'login_remembered_username'

/** localStorage 在隐私模式/被禁用时会抛错，全部读写都要兜住 —— 登录偏好绝不能阻塞登录 */
function safeGet(key: string): string | null {
  try {
    return localStorage.getItem(key)
  } catch {
    return null
  }
}

function safeSet(key: string, value: string): void {
  try {
    localStorage.setItem(key, value)
  } catch {
    /* 存储不可用：静默降级为「不保持」，不影响登录 */
  }
}

function safeRemove(key: string): void {
  try {
    localStorage.removeItem(key)
  } catch {
    /* 同上 */
  }
}

/**
 * 读取「保持登录」勾选状态（上次登录时的意愿）。
 * 新 key 缺失时读旧 key `login_remember_me` 并迁移一次（旧值 '1' → 保持登录）。
 */
export function isKeepLogin(): boolean {
  const current = safeGet(KEEP_LOGIN_KEY)
  if (current !== null) {
    // 新 key 已存在：旧 key 只是历史残留，顺手清理（不再参与判定）
    safeRemove(LEGACY_REMEMBER_KEY)
    return current === '1'
  }
  const legacy = safeGet(LEGACY_REMEMBER_KEY)
  if (legacy === '1') {
    safeSet(KEEP_LOGIN_KEY, '1')
  }
  if (legacy !== null) safeRemove(LEGACY_REMEMBER_KEY)
  return legacy === '1'
}

/** 读取上次记住的用户名；从未记住过则返回空串 */
export function getRememberedUsername(): string {
  return safeGet(USERNAME_KEY) ?? ''
}

/**
 * 持久化登录意愿。
 * · keepLogin=true  → 记住勾选 + 记住用户名（用户名便于下次预填）
 * · keepLogin=false → 一并清除（用户已明确表示不想被记住，不能残留 PII）
 */
export function persistLoginPreference(keepLogin: boolean, username?: string): void {
  if (!keepLogin) {
    clearLoginPreference()
    return
  }
  safeSet(KEEP_LOGIN_KEY, '1')
  safeRemove(LEGACY_REMEMBER_KEY)
  if (username !== undefined) {
    safeSet(USERNAME_KEY, username)
  }
}

/** 清除全部偏好（登出时**不**调用：登出 ≠ 不想被记住，见 stores/user.logout 说明） */
export function clearLoginPreference(): void {
  safeRemove(KEEP_LOGIN_KEY)
  safeRemove(LEGACY_REMEMBER_KEY)
  safeRemove(USERNAME_KEY)
}
