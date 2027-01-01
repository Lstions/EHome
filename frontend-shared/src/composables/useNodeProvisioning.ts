import { computed, onUnmounted, reactive, ref, watch } from 'vue'
import { useRouter } from 'vue-router'
import feedback from '@/utils/feedback'
import {
  deviceProvisioningApi,
  describeDeviceProvisioningError,
  extractAlreadyExistsNode,
  isNodeAlreadyExistsError,
  type ProvisioningBundle,
  type ProvisioningLookup,
} from '@/api/deviceProvisioning'
import {
  BleError,
  BLE_DEVICE_NAME_PREFIX,
  createProvisioningSession,
  detectBleEnvironment,
  fromHex,
  parseNodeIdFromDeviceName,
  validateLinkHost,
  validateLinkPort,
  validateWifiPassword,
  validateWifiSsid,
  PROVISIONING_STEPS,
  resolveProvisioningFailure,
  type ProvisioningSession,
  type ProvisioningStageKey,
} from '@/services/ble'

/** 节点上线轮询间隔与总等待上限（§任务：最多约 30s）。 */
export const NODE_ONLINE_POLL_INTERVAL_MS = 2000
export const NODE_ONLINE_TIMEOUT_MS = 30000

export type NodeProvisioningMode = 'add' | 'reprovision'

export interface NodeProvisioningProps {
  modelValue: boolean
  mode: NodeProvisioningMode
  nodeId?: string
}

export interface NodeProvisioningEmits {
  (e: 'update:modelValue', value: boolean): void
  (e: 'added', nodeId: string): void
  (e: 'reprovisioned', nodeId: string): void
}

/** 节点页「添加节点」/ 重配网弹窗的状态与动作（仅节点与配网会话，不含列表/多状态管理）。 */
export function useNodeProvisioning(
  props: NodeProvisioningProps,
  emit: NodeProvisioningEmits,
) {
  const router = useRouter()
  const environment = detectBleEnvironment()
  let session = createProvisioningSession()
  let defaultsSequence = 0
  let lookupSequence = 0
  /** 操作代际：打开/关闭/卸载时递增，在途异步操作据此丢弃过期结果，避免串扰新弹窗。 */
  let opSeq = 0

  const defaultsLoading = ref(false)
  const defaultsError = ref('')

  const selectedNodeId = ref('')
  const selectedDeviceName = ref('')
  /** 当前会话是否持有可用的已选设备（与 ProvisioningSession 同步；失败后会被清空）。 */
  const selectedDeviceReady = ref(false)
  /** 配网失败后清空缓存设备：需重新点击「选择蓝牙设备」再重试。 */
  const reselectRequired = ref(false)
  const lookup = ref<ProvisioningLookup | null>(null)
  const lookupLoading = ref(false)
  const lookupError = ref('')
  const deviceNameInput = ref('')
  const nodeExistsNotice = ref('')

  const wifiForm = reactive({ ssid: '', password: '' })
  const linkForm = reactive({ host: '', port: '' })
  const hostTouched = ref(false)
  const portTouched = ref(false)

  const busy = ref<'' | 'pick' | 'provision' | 'waiting'>('')
  const lastError = ref('')
  const provisionStage = ref('')
  const waitNotice = ref('')
  /** 等待节点上线超时：结果横幅改为“尚未上线”，不再写“正在等待节点上线”。 */
  const waitTimedOut = ref(false)
  const lastResult = ref<null | {
    nodeId: string
    applied: boolean
    rebootRequired: boolean
    mode: 'add' | 'node'
  }>(null)

  const provisioningSteps = PROVISIONING_STEPS
  const stepOrder = PROVISIONING_STEPS.map((step) => step.key)
  const activeStep = ref<ProvisioningStageKey | null>(null)
  const failedStep = ref<ProvisioningStageKey | null>(null)
  const completedSteps = ref<ProvisioningStageKey[]>([])

  const dialogTitle = computed(() => (props.mode === 'reprovision' ? '重新配网' : '添加节点'))
  const targetNodeId = computed(() =>
    props.mode === 'reprovision' ? (props.nodeId ?? '').trim() : selectedNodeId.value.trim(),
  )
  const showNodeExists = computed(
    () => props.mode === 'add' && (Boolean(nodeExistsNotice.value) || lookup.value?.state === 'node'),
  )
  const canShowForm = computed(() => {
    if (props.mode === 'reprovision') return true
    if (showNodeExists.value) return false
    if (lookup.value?.state === 'new') return true
    // 失败后已清空已选设备但保留表单输入：继续展示表单（提交按钮禁用），等待重新选择设备。
    return reselectRequired.value && !lookupLoading.value && !lookupError.value
  })
  const reselectHint = computed(() => {
    if (selectedDeviceReady.value) return ''
    if (props.mode === 'add' && !reselectRequired.value) return ''
    return reselectRequired.value
      ? '配网失败后已清除缓存设备：请点击「选择蓝牙设备」重新选择设备后重试（已填写内容已保留）。'
      : '请点击「选择蓝牙设备」选择对应设备后再重新配网。'
  })
  const viewNodeId = computed(() => lookup.value?.node?.node_id || selectedNodeId.value)
  const canSubmit = computed(() => {
    if (!environment.supported || busy.value || lastResult.value) return false
    if (!selectedDeviceReady.value) return false
    if (props.mode === 'reprovision') return Boolean((props.nodeId ?? '').trim())
    return Boolean(selectedNodeId.value) && lookup.value?.state === 'new'
  })

  function resetSteps(): void {
    activeStep.value = null
    failedStep.value = null
    completedSteps.value = []
  }

  function markStepActive(step: ProvisioningStageKey): void {
    activeStep.value = step
    if (failedStep.value === step) failedStep.value = null
  }

  function markAllStepsDone(): void {
    activeStep.value = null
    failedStep.value = null
    completedSteps.value = [...stepOrder]
  }

  function markStepFailed(step: ProvisioningStageKey): void {
    activeStep.value = step
    failedStep.value = step
    completedSteps.value = stepOrder.slice(0, Math.max(0, stepOrder.indexOf(step)))
  }

  function stepState(key: ProvisioningStageKey): 'pending' | 'active' | 'done' | 'failed' {
    if (failedStep.value === key) return 'failed'
    if (completedSteps.value.includes(key)) return 'done'
    if (activeStep.value) {
      const activeIndex = stepOrder.indexOf(activeStep.value)
      const index = stepOrder.indexOf(key)
      if (index < activeIndex) return 'done'
      if (index === activeIndex) return 'active'
    }
    return 'pending'
  }

  function failureOf(error: unknown): { stage: ProvisioningStageKey; message: string } {
    const failure = resolveProvisioningFailure(error)
    if (error instanceof BleError) return { stage: failure.stage, message: failure.message }
    return {
      stage: failure.stage,
      message: describeDeviceProvisioningError(error, failure.message),
    }
  }

  function setFailure(error: unknown): void {
    const failure = failureOf(error)
    lastError.value = failure.message
    feedback.error(failure.message)
  }

  function resetSession(): void {
    session.disconnect()
    session = createProvisioningSession()
    selectedDeviceReady.value = false
  }

  /** 失败后清空已选设备 UI（保留名称/WiFi/服务器表单输入）。 */
  function clearSelectionAfterFailure(): void {
    lookupSequence += 1
    selectedNodeId.value = ''
    selectedDeviceName.value = ''
    lookup.value = null
    lookupLoading.value = false
    lookupError.value = ''
    nodeExistsNotice.value = ''
    selectedDeviceReady.value = false
  }

  /** 失败后按会话真实状态同步选择 UI；返回是否已清空（需要用户重新选择设备）。 */
  function syncSelectionAfterFailure(nodeId: string, activeSession: ProvisioningSession): boolean {
    if (nodeId && activeSession.isSelectedForNode(nodeId)) {
      selectedDeviceReady.value = true
      return false
    }
    clearSelectionAfterFailure()
    reselectRequired.value = true
    return true
  }

  function openDialog(): void {
    opSeq += 1
    defaultsSequence += 1
    lookupSequence += 1
    resetSession()
    defaultsLoading.value = false
    defaultsError.value = ''
    selectedNodeId.value = ''
    selectedDeviceName.value = ''
    selectedDeviceReady.value = false
    reselectRequired.value = false
    lookup.value = null
    lookupLoading.value = false
    lookupError.value = ''
    deviceNameInput.value = ''
    nodeExistsNotice.value = ''
    wifiForm.ssid = ''
    wifiForm.password = ''
    linkForm.host = ''
    linkForm.port = ''
    hostTouched.value = false
    portTouched.value = false
    busy.value = ''
    lastError.value = ''
    provisionStage.value = ''
    waitNotice.value = ''
    waitTimedOut.value = false
    lastResult.value = null
    resetSteps()
    void loadDefaults()
  }

  function closeDialog(): void {
    // 配网下发进行中禁止关闭（X / ESC / 关闭按钮统一走这里）；等待上线阶段允许关闭并停止等待。
    if (busy.value === 'provision') return
    opSeq += 1
    lookupSequence += 1
    busy.value = ''
    session.disconnect()
    emit('update:modelValue', false)
  }

  watch(
    () => props.modelValue,
    (open) => {
      if (open) {
        openDialog()
      } else {
        opSeq += 1
        lookupSequence += 1
        session.disconnect()
        busy.value = ''
      }
    },
    { immediate: true },
  )

  onUnmounted(() => {
    opSeq += 1
    defaultsSequence += 1
    lookupSequence += 1
    session.disconnect()
  })

  async function loadDefaults(): Promise<void> {
    const sequence = ++defaultsSequence
    defaultsLoading.value = true
    defaultsError.value = ''
    try {
      const defaults = await deviceProvisioningApi.getDefaults()
      if (sequence !== defaultsSequence) return
      if (!hostTouched.value || !linkForm.host.trim()) {
        linkForm.host = defaults.link_host
        hostTouched.value = false
      }
      if (!portTouched.value || !String(linkForm.port).trim()) {
        linkForm.port = String(defaults.link_port)
        portTouched.value = false
      }
    } catch (error) {
      if (sequence !== defaultsSequence) return
      defaultsError.value = `无法读取默认服务器配置：${describeDeviceProvisioningError(error, '请稍后重试')}。可手动填写服务器地址与端口。`
    } finally {
      if (sequence === defaultsSequence) defaultsLoading.value = false
    }
  }

  async function refreshLookup(): Promise<void> {
    if (props.mode === 'reprovision') return
    const nodeId = selectedNodeId.value.trim()
    if (!nodeId) {
      lookup.value = null
      return
    }
    const sequence = ++lookupSequence
    lookupLoading.value = true
    lookupError.value = ''
    try {
      const result = await deviceProvisioningApi.lookup(nodeId)
      if (sequence !== lookupSequence) return
      lookup.value = result
      nodeExistsNotice.value = ''
    } catch (error) {
      if (sequence !== lookupSequence) return
      lookup.value = null
      lookupError.value = `查询设备状态失败：${describeDeviceProvisioningError(error, '请稍后重试')}`
      feedback.error(lookupError.value)
    } finally {
      if (sequence === lookupSequence) lookupLoading.value = false
    }
  }

  async function handlePickDevice(): Promise<void> {
    if (busy.value || lastResult.value) return
    if (!environment.supported) {
      feedback.warning(environment.reason ?? '当前环境不支持 Web Bluetooth')
      return
    }
    const generation = opSeq
    const activeSession = session
    busy.value = 'pick'
    lastError.value = ''
    lookupError.value = ''
    nodeExistsNotice.value = ''
    try {
      if (props.mode === 'reprovision') {
        const target = (props.nodeId ?? '').trim()
        if (!target) throw new BleError('invalid-argument', '缺少重新配网的节点 ID')
        const picked = await activeSession.pickDevice({ name: `${BLE_DEVICE_NAME_PREFIX}${target}` })
        if (generation !== opSeq) return
        if (!activeSession.isSelectedForNode(target)) {
          throw new BleError(
            'node-id-required',
            `所选设备名称不是 EHome-${target}（实际：${picked.deviceName ?? '(无名称)'}）`,
          )
        }
        selectedDeviceName.value = picked.deviceName ?? ''
        selectedNodeId.value = target
        selectedDeviceReady.value = true
        reselectRequired.value = false
        return
      }
      const picked = await activeSession.pickDevice({ namePrefix: BLE_DEVICE_NAME_PREFIX })
      if (generation !== opSeq) return
      const parsed = parseNodeIdFromDeviceName(picked.deviceName)
      if (!parsed) {
        throw new BleError(
          'node-id-required',
          `所选设备广播名不是 EHome-<node_id> 形式：${picked.deviceName ?? '(无名称)'}`,
        )
      }
      selectedDeviceName.value = picked.deviceName ?? ''
      selectedNodeId.value = parsed
      selectedDeviceReady.value = true
      reselectRequired.value = false
      lookup.value = null
      nodeExistsNotice.value = ''
      await refreshLookup()
    } catch (error) {
      if (generation !== opSeq) return
      // 用户取消系统选择器不算失败：不弹 toast、不写 lastError。
      if (error instanceof BleError && error.code === 'user-cancelled') {
        lastError.value = ''
        lookupError.value = ''
        return
      }
      setFailure(error)
    } finally {
      if (generation === opSeq) busy.value = ''
    }
  }

  async function ensureSelectedDevice(
    nodeId: string,
    activeSession: ProvisioningSession,
    generation: number,
  ): Promise<void> {
    if (activeSession.isSelectedForNode(nodeId)) return
    const picked = await activeSession.pickDevice({ name: `${BLE_DEVICE_NAME_PREFIX}${nodeId}` })
    if (generation !== opSeq) return
    selectedDeviceName.value = picked.deviceName ?? ''
    if (!activeSession.isSelectedForNode(nodeId)) {
      throw new BleError(
        'node-id-required',
        `所选设备名称不是 EHome-${nodeId}（实际：${picked.deviceName ?? '(无名称)'}）`,
      )
    }
  }

  function validateWifiForm(): boolean {
    const ssidError = validateWifiSsid(wifiForm.ssid)
    if (ssidError) {
      markStepFailed('params')
      lastError.value = ssidError
      feedback.warning(ssidError)
      return false
    }
    const passwordError = validateWifiPassword(wifiForm.password)
    if (passwordError) {
      markStepFailed('params')
      lastError.value = passwordError
      feedback.warning(passwordError)
      return false
    }
    return true
  }

  function linkFormError(): string | null {
    const hostError = validateLinkHost(linkForm.host)
    if (hostError) return hostError
    const portError = validateLinkPort(linkForm.port)
    if (portError) return portError
    return null
  }

  function validateForm(): boolean {
    if (!validateWifiForm()) return false
    const linkError = linkFormError()
    if (linkError) {
      markStepFailed('params')
      lastError.value = linkError
      feedback.warning(linkError)
      return false
    }
    return true
  }

  async function provisionWithBundle(
    bundle: ProvisioningBundle,
    nodeId: string,
    activeSession: ProvisioningSession,
    generation: number,
  ): Promise<{ applied: boolean; rebootRequired: boolean }> {
    if (generation !== opSeq) {
      throw new BleError('cancelled', '配网操作已取消')
    }
    const linkError = linkFormError()
    if (linkError) {
      markStepFailed('params')
      throw new BleError('invalid-argument', linkError, { detail: 'invalid_param' })
    }
    markStepActive('wifi')
    provisionStage.value = '连接设备并等待设备逐环节校验（WiFi → 服务器 → 写入并生效）'
    const result = await activeSession.provision({
      nodeId,
      wifiSsid: wifiForm.ssid,
      wifiPassword: wifiForm.password,
      linkHost: linkForm.host.trim(),
      linkPort: Number(linkForm.port),
      linkPsk: fromHex(bundle.link_psk),
      bleAuthKey: fromHex(bundle.ble_auth_key),
    })
    if (generation !== opSeq) {
      return { applied: result.applied, rebootRequired: result.rebootRequired }
    }
    provisionStage.value = result.applied
      ? result.rebootRequired
        ? '设备已确认配置，等待重启'
        : '配置已生效'
      : '设备未确认应用配置'
    return { applied: result.applied, rebootRequired: result.rebootRequired }
  }

  /**
   * PROVISION 失败后是否可以安全释放配网会话。
   * 仅在能确认设备未生效时释放：尚未进入配网下发直接释放；进入下发后，
   * disconnected / timeout 可能发生在设备已写盘/热生效之后（结果不确定），
   * 不释放（由后端 TTL 与设备上线 Hello 兜底）；其余明确失败（device-error 短码、
   * 连接/参数/握手失败、固件不支持等）设备配置未改变，可安全释放。
   */
  function canReleaseSessionOnFailure(error: unknown, provisionEntered: boolean): boolean {
    if (!provisionEntered) return true
    if (error instanceof BleError) {
      if (error.code === 'disconnected' || error.code === 'timeout') return false
      return true
    }
    // 非 BleError 的未知异常无法确认设备未生效，保守不释放。
    return false
  }

  async function releaseSessionQuietly(sessionId: number): Promise<void> {
    try {
      await deviceProvisioningApi.releaseSession(sessionId)
    } catch {
      // 失败自动释放尽力而为，不展示 UI；未释放的会话由后端 TTL 兜底。
    }
  }

  async function waitForNodeOnline(
    nodeId: string,
    generation: number,
  ): Promise<'online' | 'timeout' | 'cancelled'> {
    const deadline = Date.now() + NODE_ONLINE_TIMEOUT_MS
    for (;;) {
      if (generation !== opSeq || !props.modelValue) return 'cancelled'
      try {
        const result = await deviceProvisioningApi.lookup(nodeId)
        if (generation !== opSeq) return 'cancelled'
        if (result.state === 'node') return 'online'
      } catch {
        if (generation !== opSeq) return 'cancelled'
        // 节点可能尚在连接服务器：轮询失败继续直到超时
      }
      const remaining = deadline - Date.now()
      if (remaining <= 0) return 'timeout'
      await new Promise<void>((resolve) => {
        setTimeout(resolve, Math.min(NODE_ONLINE_POLL_INTERVAL_MS, remaining))
      })
    }
  }

  async function applyNodeExists(error: unknown, generation: number): Promise<void> {
    if (generation !== opSeq) return
    const node = extractAlreadyExistsNode(error)
    nodeExistsNotice.value = '该设备已是节点，可直接查看节点或重新配网。'
    if (node) {
      lookup.value = { state: 'node', node }
      return
    }
    await refreshLookup()
    if (generation !== opSeq) return
    if (lookup.value?.state !== 'node') lookup.value = { state: 'node' }
  }

  async function handleAddProvision(): Promise<void> {
    const nodeId = selectedNodeId.value.trim()
    if (busy.value || !environment.supported || !nodeId) return
    if (lookup.value?.state !== 'new') {
      feedback.warning('请先选择未配置的蓝牙设备')
      return
    }
    resetSteps()
    lastError.value = ''
    provisionStage.value = ''
    waitNotice.value = ''
    waitTimedOut.value = false
    lastResult.value = null
    if (!validateForm()) return
    const generation = opSeq
    const activeSession = session
    busy.value = 'provision'
    let sessionId: number | null = null
    let applied = false
    let provisionEntered = false
    try {
      markStepActive('connect')
      await ensureSelectedDevice(nodeId, activeSession, generation)
      if (generation !== opSeq) return
      provisionStage.value = '创建配网会话'
      const bundle = await deviceProvisioningApi.createSession(
        nodeId,
        deviceNameInput.value.trim() || undefined,
      )
      sessionId = bundle.session_id ?? null
      if (generation !== opSeq) {
        // 用户已关闭/重开弹窗：尚未发 PROVISION，释放刚创建的会话是安全的。
        if (sessionId !== null) {
          const staleSessionId = sessionId
          sessionId = null
          void releaseSessionQuietly(staleSessionId)
        }
        return
      }
      provisionEntered = true
      const result = await provisionWithBundle(bundle, nodeId, activeSession, generation)
      if (!result.applied) {
        throw new BleError('device-error', '设备未确认应用配网配置（applied=0），请重试', {
          detail: 'apply_failed',
        })
      }
      applied = true
      // 已 applied 的会话不释放（未上线由后端 TTL 兜底）
      sessionId = null
      if (generation !== opSeq) return
      markAllStepsDone()
      provisionStage.value = ''
      lastResult.value = {
        nodeId,
        applied: true,
        rebootRequired: result.rebootRequired,
        mode: 'add',
      }
      if (wifiForm.password) wifiForm.password = ''
      busy.value = 'waiting'
      provisionStage.value = '配置已生效，正在等待节点上线…'
      const online = await waitForNodeOnline(nodeId, generation)
      if (generation !== opSeq) return
      if (online === 'online') {
        feedback.success('节点已添加')
        emit('added', nodeId)
        closeDialog()
        return
      }
      if (online === 'timeout') {
        waitTimedOut.value = true
        waitNotice.value = '配置已生效但尚未上线：设备可能仍在连接服务器，请稍后在节点列表查看（无需重复配网）。'
        provisionStage.value = ''
      }
    } catch (error) {
      if (generation === opSeq) provisionStage.value = ''
      if (sessionId !== null && !applied && canReleaseSessionOnFailure(error, provisionEntered)) {
        const failedSessionId = sessionId
        sessionId = null
        void releaseSessionQuietly(failedSessionId)
      }
      if (generation !== opSeq) return
      if (isNodeAlreadyExistsError(error)) {
        resetSteps()
        await applyNodeExists(error, generation)
        return
      }
      const selectionCleared = syncSelectionAfterFailure(nodeId, activeSession)
      const failure = failureOf(error)
      markStepFailed(failure.stage)
      const message =
        selectionCleared && !failure.message.includes('重新选择设备')
          ? `${failure.message} 已清除缓存设备，请点击「选择蓝牙设备」重新选择设备后重试。`
          : failure.message
      lastError.value = message
      feedback.error(message)
    } finally {
      if (generation === opSeq) busy.value = ''
    }
  }

  async function handleReprovision(): Promise<void> {
    const nodeId = (props.nodeId ?? '').trim()
    if (busy.value || !environment.supported || !nodeId) return
    const generation = opSeq
    const activeSession = session
    if (!selectedDeviceReady.value || !activeSession.isSelectedForNode(nodeId)) {
      feedback.warning('请先点击「选择蓝牙设备」选择对应设备后再重新配网')
      return
    }
    resetSteps()
    lastError.value = ''
    provisionStage.value = ''
    waitNotice.value = ''
    waitTimedOut.value = false
    lastResult.value = null
    if (!validateForm()) return
    busy.value = 'provision'
    try {
      markStepActive('connect')
      await ensureSelectedDevice(nodeId, activeSession, generation)
      if (generation !== opSeq) return
      selectedNodeId.value = nodeId
      selectedDeviceReady.value = true
      provisionStage.value = '获取节点配网材料'
      const bundle = await deviceProvisioningApi.nodeBundle(nodeId)
      if (generation !== opSeq) return
      const result = await provisionWithBundle(bundle, nodeId, activeSession, generation)
      if (!result.applied) {
        throw new BleError('device-error', '设备未确认应用配网配置（applied=0），请重试', {
          detail: 'apply_failed',
        })
      }
      if (generation !== opSeq) return
      markAllStepsDone()
      provisionStage.value = ''
      lastResult.value = {
        nodeId,
        applied: true,
        rebootRequired: result.rebootRequired,
        mode: 'node',
      }
      if (wifiForm.password) wifiForm.password = ''
      feedback.success(
        result.rebootRequired
          ? '配置已下发，设备重启后将重新上线（节点记录保持不变）'
          : '配置已生效，设备正在上线（节点记录保持不变）',
      )
      emit('reprovisioned', nodeId)
      // 已成功完成：先清空 busy，再走统一关闭路径（关闭会拒绝 provision 进行中的弹窗）。
      busy.value = ''
      closeDialog()
    } catch (error) {
      if (generation === opSeq) provisionStage.value = ''
      if (generation !== opSeq) return
      if (isNodeAlreadyExistsError(error)) {
        resetSteps()
        await applyNodeExists(error, generation)
        return
      }
      const selectionCleared = syncSelectionAfterFailure(nodeId, activeSession)
      const failure = failureOf(error)
      markStepFailed(failure.stage)
      const message =
        selectionCleared && !failure.message.includes('重新选择设备')
          ? `${failure.message} 已清除缓存设备，请点击「选择蓝牙设备」重新选择设备后重试。`
          : failure.message
      lastError.value = message
      feedback.error(message)
    } finally {
      if (generation === opSeq) busy.value = ''
    }
  }

  function handleSubmit(): void {
    if (props.mode === 'reprovision') void handleReprovision()
    else void handleAddProvision()
  }

  function goNode(nodeId?: string): void {
    const id = (nodeId || viewNodeId.value || '').trim()
    if (!id) return
    closeDialog()
    void router.push(`/node/${encodeURIComponent(id)}`)
  }

  function handleDialogVisibleChange(value: boolean): void {
    if (!value) closeDialog()
  }

  const markHostTouched = (): void => {
    hostTouched.value = true
  }
  const markPortTouched = (): void => {
    portTouched.value = true
  }

  return {
    environment,
    dialogTitle,
    targetNodeId,
    defaultsLoading,
    defaultsError,
    selectedNodeId,
    selectedDeviceName,
    selectedDeviceReady,
    reselectRequired,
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
    failedStep,
    stepState,
    canShowForm,
    showNodeExists,
    viewNodeId,
    canSubmit,
    loadDefaults,
    refreshLookup,
    handlePickDevice,
    handleSubmit,
    goNode,
    closeDialog,
    handleDialogVisibleChange,
    markHostTouched,
    markPortTouched,
  }
}
