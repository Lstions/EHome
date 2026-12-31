import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { flushPromises, mount } from '@vue/test-utils'
import { nextTick } from 'vue'
import { ElDialog, ElInput } from 'element-plus'
import type { SearchItem, SearchProvider } from '@/search'
import CommandPaletteDialog from '../components/CommandPaletteDialog.vue'

const { mockPush } = vi.hoisted(() => ({ mockPush: vi.fn() }))
vi.mock('vue-router', () => ({ useRouter: () => ({ push: mockPush }) }))

vi.mock('@/search', () => ({
  createDefaultSearchProviders: (): SearchProvider[] => [
    { group: 'page', search: async () => [{ id: 'p1', group: 'page', kind: 'page', title: '节点', to: { path: '/node' } } as SearchItem] },
    { group: 'action', search: async () => [] },
    { group: 'node', search: async () => [] },
    { group: 'device', search: async () => [] },
  ],
}))

const flushRealRaf = async () => {
  await nextTick()
  await new Promise<void>(resolve => setTimeout(resolve, 80))
  await new Promise<void>(resolve => requestAnimationFrame(() => resolve()))
  await flushPromises()
  await new Promise<void>(resolve => setTimeout(resolve, 50))
  await nextTick()
}

describe("真实 ElDialog/ElFocusTrap 下的命令面板键盘链路", () => {
  beforeEach(() => {
    vi.clearAllMocks()
    document.body.innerHTML = ''
  })

  afterEach(() => {
    document.body.innerHTML = ''
  })

  it('打开后焦点真正落在 input（不被 FocusTrap 抢回容器），可在 document.activeElement 上直接输入并按 Enter 跳转', async () => {
    const wrapper = mount(CommandPaletteDialog, {
      props: { modelValue: true },
      attachTo: document.body,
      global: { components: { ElDialog, ElInput } },
    })
    await flushRealRaf()

    const input = document.querySelector<HTMLInputElement>(".command-palette-dialog input.el-input__inner")
    expect(input).not.toBeNull()
    expect(document.activeElement).toBe(input)

    input!.value = '节点'
    input!.dispatchEvent(new Event('input', { bubbles: true }))
    await flushPromises()

    const down = new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true, cancelable: true })
    document.activeElement!.dispatchEvent(down)
    await nextTick()
    const enter = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
    document.activeElement!.dispatchEvent(enter)
    await flushPromises()

    // 只有 1 个候选（query 非空另有 2 个兜底），ArrowDown 后高亮落到兜底第 1 项 /node?search=节点
    expect(mockPush).toHaveBeenCalled()
    expect(wrapper.emitted('update:modelValue')?.some(args => args[0] === false)).toBe(true)
    wrapper.unmount()
    await flushPromises()
  })
})
