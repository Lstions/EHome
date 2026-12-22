import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { deviceProfileApi, type DeviceProfile } from '@/api/deviceProfile'
import { registerSessionCacheClearer } from '@/utils/sessionCache'
import { deviceProfileLoadErrorText, findDeviceProfile } from '@/utils/deviceIdentity'

/**
 * 硬件档位目录 store（方案 §4.4）：登录后按会话加载并缓存，会话清理时一并清空。
 *
 * 失败语义（不能静默当成「目录为空」）：
 *   · `error` 记录可展示的错误，`catalogReady=false`；
 *   · 页面档位下拉禁用并给出重试入口（不是空下拉）；
 *   · 档位显示原样回退并标注「未知档位」，不隐藏节点/固件行。
 */
export const useDeviceProfileStore = defineStore('deviceProfile', () => {
  const profiles = ref<DeviceProfile[]>([])
  const loaded = ref(false)
  const loading = ref(false)
  const error = ref('')

  let sessionGeneration = 0
  let requestSequence = 0
  let inFlight: Promise<void> | null = null

  /** 目录可用：成功加载且非空（空目录同样视为不可用，页面保持禁用 + 重试）。 */
  const catalogReady = computed(() => loaded.value && !error.value && profiles.value.length > 0)

  async function load(force = false): Promise<void> {
    if (!force && loaded.value && !error.value && profiles.value.length > 0) return
    if (inFlight && !force) return inFlight
    loading.value = true
    if (force) error.value = ''
    const sequence = ++requestSequence
    const generation = sessionGeneration
    const task = (async () => {
      try {
        const list = await deviceProfileApi.list()
        if (generation !== sessionGeneration || sequence !== requestSequence) return
        profiles.value = list
        loaded.value = true
        error.value = list.length > 0 ? '' : '档位目录为空'
      } catch (err) {
        if (generation !== sessionGeneration || sequence !== requestSequence) return
        error.value = deviceProfileLoadErrorText(err)
      } finally {
        if (generation === sessionGeneration && sequence === requestSequence) {
          loading.value = false
          inFlight = null
        }
      }
    })()
    inFlight = task
    return task
  }

  /** 页面挂载时调用：已加载/已失败不再自动重复请求，失败后的重试走 retry()。 */
  function ensureLoaded(): Promise<void> {
    if (loaded.value || error.value) return inFlight ?? Promise.resolve()
    if (inFlight) return inFlight
    return load()
  }

  /** 失败后的显式重试（重新请求并清除旧错误）。 */
  function retry(): Promise<void> {
    return load(true)
  }

  function findProfile(id?: string | null): DeviceProfile | undefined {
    return findDeviceProfile(profiles.value, id)
  }

  function clearCache(): void {
    sessionGeneration++
    requestSequence++
    profiles.value = []
    loaded.value = false
    loading.value = false
    error.value = ''
    inFlight = null
  }

  return {
    profiles,
    loaded,
    loading,
    error,
    catalogReady,
    ensureLoaded,
    retry,
    load,
    findProfile,
    clearCache,
  }
})

registerSessionCacheClearer(() => useDeviceProfileStore().clearCache())
