import { describe, it, expect } from 'vitest'
import { renderOtpauthQrDataUrl } from '@/utils/otpauthQr'

describe('otpauth 二维码渲染', () => {
  it('返回 data URL（可在 CSP img-src data: 下作为 <img src>）', () => {
    const url = renderOtpauthQrDataUrl('otpauth://totp/EHomeSystem:admin?secret=BASE32SECRET&issuer=EHomeSystem')
    expect(url.startsWith('data:image/')).toBe(true)
    expect(url.length).toBeGreaterThan(100)
  })

  it('同一 URI 输出稳定、不同 URI 输出不同', () => {
    const a = renderOtpauthQrDataUrl('otpauth://totp/EHomeSystem:admin?secret=AAAA')
    const b = renderOtpauthQrDataUrl('otpauth://totp/EHomeSystem:admin?secret=AAAA')
    const c = renderOtpauthQrDataUrl('otpauth://totp/EHomeSystem:admin?secret=BBBB')
    expect(a).toBe(b)
    expect(a).not.toBe(c)
  })

  it('空串返回空串（不抛错）', () => {
    expect(renderOtpauthQrDataUrl('   ')).toBe('')
  })
})
