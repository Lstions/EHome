import qrcode from 'qrcode-generator'

/**
 * 把 otpauth:// URI 渲染为二维码 data URL（GIF base64，可直接作为 <img src>）。
 * 使用 qrcode-generator（纯前端、无额外依赖）；CSP 的 img-src 已允许 data:。
 */
export function renderOtpauthQrDataUrl(uri: string, cellSize = 4, margin = 4): string {
  const text = uri.trim()
  if (!text) return ''
  const qr = qrcode(0, 'M')
  qr.addData(text)
  qr.make()
  return qr.createDataURL(cellSize, margin)
}
