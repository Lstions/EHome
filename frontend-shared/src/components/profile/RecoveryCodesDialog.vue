<template>
  <el-dialog
    :model-value="modelValue"
    :title="title || '恢复码'"
    width="520px"
    append-to-body
    :close-on-click-modal="false"
    :close-on-press-escape="false"
    :show-close="false"
    @update:model-value="(visible: boolean) => emit('update:modelValue', visible)"
  >
    <el-alert type="warning" :closable="false" show-icon>
      <template #title>恢复码仅显示一次，请立即妥善保存</template>
      <div>每个恢复码只能使用一次；无法使用身份验证器时，可使用恢复码登录或关闭两步验证。</div>
    </el-alert>
    <div class="recovery-codes" data-testid="recovery-codes">
      <code v-for="code in codes" :key="code" class="recovery-code">{{ code }}</code>
    </div>
    <div class="recovery-actions">
      <el-button size="small" data-testid="recovery-copy" @click="copyCodes">复制全部恢复码</el-button>
      <el-checkbox v-model="saved" data-testid="recovery-saved">我已保存这些恢复码</el-checkbox>
    </div>
    <template #footer>
      <el-button type="primary" :disabled="!saved" data-testid="recovery-confirm" @click="confirm">已完成</el-button>
    </template>
  </el-dialog>
</template>

<script setup lang="ts">
import { ref, watch } from 'vue'
import feedback from '@/utils/feedback'

const props = defineProps<{
  modelValue: boolean
  codes: string[]
  title?: string
}>()

const emit = defineEmits<{
  (e: 'update:modelValue', value: boolean): void
  (e: 'confirmed'): void
}>()

const saved = ref(false)

watch(() => props.modelValue, (visible) => {
  if (visible) saved.value = false
})

const copyCodes = async () => {
  try {
    if (!navigator.clipboard?.writeText) throw new Error('clipboard unavailable')
    await navigator.clipboard.writeText(props.codes.join('\n'))
    feedback.success('恢复码已复制')
  } catch {
    feedback.error('复制失败，请手动记录恢复码')
  }
}

const confirm = () => {
  if (!saved.value) return
  emit('confirmed')
  emit('update:modelValue', false)
}
</script>

<style scoped>
.recovery-codes {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 8px;
  margin: 16px 0;
}
.recovery-code {
  display: block;
  padding: 8px 10px;
  border-radius: 4px;
  background: var(--el-fill-color-light);
  font-family: monospace;
  font-size: 14px;
  letter-spacing: 1px;
  text-align: center;
  color: var(--text-color-primary);
}
.recovery-actions {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
}
</style>
