import { describe, expect, it } from 'vitest'
import source from '../components/FirmwareTable.vue?raw'
import manageSource from '../FirmwareManage.vue?raw'

describe('FirmwareTable · 档位/兼容性列契约（方案 §3.7 / §4.4）', () => {
  it('列 = 版本/硬件档位/渠道/身份状态/兼容性/大小/时间/操作，不再有 chip/flash/psram 列', () => {
    expect(source).toContain('label="硬件档位"')
    expect(source).toContain('label="兼容性"')
    expect(source).toContain('label="身份状态"')
    expect(source).not.toContain('label="chip"')
    expect(source).not.toContain('label="flash"')
    expect(source).not.toContain('label="psram"')
    expect(source).not.toContain('model_key / profile')
  })

  it('档位列以 profile 为准，旧行无 profile 显示未知档位；目录加载失败原样回退并标注', () => {
    expect(source).toContain('firmwareProfileLabel(fw(row).profile)')
    expect(source).toContain('profileText(fw(row))')
    expect(source).toContain('profileStore.error && !profileStore.catalogReady')
  })

  it('兼容性列仅当行数据带 compatible 时展示 compatible/reasons，否则显示 —', () => {
    expect(source).toContain('v-if="fw(row).compatible !== undefined"')
    expect(source).toContain('fw(row).compatible === true')
    expect(source).toContain('fw(row).compatible === false')
    expect(source).toContain('compatReasonText(fw(row))')
    expect(source).toContain('class="text-muted">—')
  })

  it('FirmwareManage 不再按输入中的 node_id 切换兼容性列', () => {
    expect(manageSource).not.toContain(':node-id=')
  })
})
