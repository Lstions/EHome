import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import {
  FW_IDENTITY_BLOCK_SIZE,
  FwIdentityScanner,
  crc32Ieee,
  parseFirmwareImageHeader,
  parseIdentityBlock,
  precheckFirmwareIdentity,
  scanFirmwareIdentity,
} from '../fwIdentity'

/**
 * 固件身份块（EHOMEID1）黄金向量测试（方案 §3.2 / §4.4）。
 *
 * 唯一契约来自 protocol/firmware-identity/vectors/cases.json（Go/Python/C/TS 共用）；
 * 用例断言一律从 cases.json 读取，不手抄常量，新增格式规则时四端同步。
 */
const VECTOR_DIR = resolve(process.cwd(), '..', 'protocol', 'firmware-identity', 'vectors')

interface GoldenIdentity {
  format_version: number
  flags: number
  chip_id: number
  chip: string
  flash_mb: number
  psram: boolean
  profile: string
  version: string
}

interface GoldenCase {
  kind: 'block' | 'image'
  file: string
  size: number
  expect: 'ok' | 'no_identity' | 'identity_invalid'
  note?: string
  offset?: number
  identity?: GoldenIdentity
}

interface GoldenCases {
  block_size: number
  magic: string
  scan_chunk_sizes: number[]
  cases: GoldenCase[]
}

const cases = JSON.parse(readFileSync(resolve(VECTOR_DIR, 'cases.json'), 'utf8')) as GoldenCases
const bytesOf = (file: string) => new Uint8Array(readFileSync(resolve(VECTOR_DIR, file)))

function expectIdentity(actual: ReturnType<typeof parseIdentityBlock>, expected: GoldenIdentity) {
  expect(actual.ok).toBe(true)
  if (!actual.ok) return
  expect(actual.identity).toMatchObject({
    formatVersion: expected.format_version,
    flags: expected.flags,
    chipId: expected.chip_id,
    chip: expected.chip,
    flashMb: expected.flash_mb,
    psram: expected.psram,
    profile: expected.profile,
    version: expected.version,
  })
}

describe('固件身份块 · 黄金向量（protocol/firmware-identity/vectors）', () => {
  it('cases.json 契约完整：块大小/魔数/切块大小/用例数量', () => {
    expect(cases.block_size).toBe(FW_IDENTITY_BLOCK_SIZE)
    expect(cases.magic).toBe('EHOMEID1')
    expect(cases.scan_chunk_sizes).toEqual([1, 5, 64, 71, 1024])
    expect(cases.cases.filter(c => c.kind === 'block').length).toBeGreaterThanOrEqual(13)
    expect(cases.cases.filter(c => c.kind === 'image').length).toBeGreaterThanOrEqual(9)
  })

  it('CRC-32 IEEE 与 zlib 一致（123456789 → 0xCBF43926）', () => {
    expect(crc32Ieee(new TextEncoder().encode('123456789'))).toBe(0xcbf43926)
  })

  it('块级向量：合法块解析出 identity，非法块全部判 identity_invalid', () => {
    const blockCases = cases.cases.filter(c => c.kind === 'block')
    for (const c of blockCases) {
      const bytes = bytesOf(c.file)
      expect(bytes.length, c.file + ' 文件长度').toBe(c.size)
      const result = parseIdentityBlock(bytes)
      if (c.expect === 'ok') {
        expect(result.ok, c.file + ' 应为合法块').toBe(true)
        expectIdentity(result, c.identity!)
      } else {
        expect(result.ok, c.file + ' 应为非法块').toBe(false)
        if (!result.ok) expect(result.reason.length, c.file + ' 需给出原因').toBeGreaterThan(0)
      }
    }
  })

  it('镜像向量：整镜像扫描与所有 scan_chunk_sizes 切块结果一致', () => {
    const chunkSizes = [...cases.scan_chunk_sizes, 1000, 4096]
    for (const c of cases.cases.filter(item => item.kind === 'image')) {
      const bytes = bytesOf(c.file)
      expect(bytes.length, c.file + ' 文件长度').toBe(c.size)
      for (const chunkSize of chunkSizes) {
        const result = scanFirmwareIdentity(bytes, { chunkSize })
        if (c.expect === 'ok') {
          expect(result.status, c.file + '@' + chunkSize + ' 应为 ok').toBe('ok')
          if (result.status === 'ok') {
            expect(result.offset, c.file + ' 偏移').toBe(c.offset)
            expect(result.identity).toMatchObject({
              formatVersion: c.identity!.format_version,
              flags: c.identity!.flags,
              chipId: c.identity!.chip_id,
              chip: c.identity!.chip,
              flashMb: c.identity!.flash_mb,
              psram: c.identity!.psram,
              profile: c.identity!.profile,
              version: c.identity!.version,
            })
          }
        } else if (c.expect === 'no_identity') {
          expect(result.status, c.file + '@' + chunkSize + ' 应为 no_identity').toBe('no_identity')
        } else {
          expect(result.status, c.file + '@' + chunkSize + ' 应为 identity_invalid').toBe('identity_invalid')
          if (result.status === 'identity_invalid') {
            expect(result.reason.length, c.file + ' 需给出损坏原因').toBeGreaterThan(0)
          }
        }
      }
    }
  })

  it('流式扫描器逐字节 feed 与整镜像结果一致（跨块边界/EOF 截断）', () => {
    for (const c of cases.cases.filter(item => item.kind === 'image')) {
      const bytes = bytesOf(c.file)
      const scanner = new FwIdentityScanner()
      for (let i = 0; i < bytes.length; i += 1) {
        const result = scanner.feed(bytes.subarray(i, i + 1))
        if (result) break
      }
      const final = scanner.finish()
      if (c.expect === 'ok') {
        expect(final.status, c.file).toBe('ok')
        if (final.status === 'ok') expect(final.offset).toBe(c.offset)
      } else if (c.expect === 'no_identity') {
        expect(final.status, c.file).toBe('no_identity')
      } else {
        expect(final.status, c.file).toBe('identity_invalid')
      }
    }
  })

  it('镜像头/app descriptor 交叉核对：合法块通过；无块/坏块给出明确错误类型', () => {
    const ok = precheckFirmwareIdentity(bytesOf('image_ok.bin'))
    expect(ok.ok).toBe(true)
    expect(ok).toMatchObject({
      profile: 's3p-n16',
      version: '3.1.0',
      chipId: 9,
      flashMb: 16,
      psram: true,
      offset: 256,
    })
    expect(ok.header?.elfSha256).toMatch(/^[0-9a-f]{64}$/)

    // 结构合法的目录外占位块（profile=unknown）在扫描/预检层仍是 ok，目录归属由页面/服务端判定
    const unknown = precheckFirmwareIdentity(bytesOf('image_unknown_profile.bin'))
    expect(unknown.ok).toBe(true)
    expect(unknown.profile).toBe('unknown')

    const missing = precheckFirmwareIdentity(bytesOf('image_no_identity.bin'))
    expect(missing).toMatchObject({ ok: false, issue: 'no_identity' })
    expect(missing.message).toContain('缺少身份块')

    for (const file of ['image_bad_crc.bin', 'image_decoy_magic.bin', 'image_multi_block.bin', 'image_truncated_block.bin', 'image_bad_nul.bin']) {
      const result = precheckFirmwareIdentity(bytesOf(file))
      expect(result, file).toMatchObject({ ok: false, issue: 'identity_invalid' })
      expect(result.message, file).toContain('身份块损坏')
    }
  })
})

describe('固件身份块 · 交叉核对失败与镜像头错误', () => {
  const okImage = () => bytesOf('image_ok.bin').slice()

  it('镜像头 version / chip_id / flash 与身份块不一致 → identity_conflict', () => {
    const versionImage = okImage()
    versionImage.fill(0, 0x30, 0x50)
    versionImage.set(new TextEncoder().encode('9.9.9'), 0x30)
    const v = precheckFirmwareIdentity(versionImage)
    expect(v).toMatchObject({ ok: false, issue: 'identity_conflict' })
    expect(v.message).toContain('version')

    const chipImage = okImage()
    new DataView(chipImage.buffer).setUint16(0x0c, 13, true) // C6 vs 块内 S3
    const c = precheckFirmwareIdentity(chipImage)
    expect(c).toMatchObject({ ok: false, issue: 'identity_conflict' })
    expect(c.message).toContain('chip_id')

    const flashImage = okImage()
    flashImage[3] = (3 << 4) & 0xf0 // 8MB vs 块内 16MB
    const f = precheckFirmwareIdentity(flashImage)
    expect(f).toMatchObject({ ok: false, issue: 'identity_conflict' })
    expect(f.message).toContain('flash_mb')
  })

  it('镜像头非法：magic/project/截断 → image_invalid；解析头需要 0xD0 字节', () => {
    const magic = okImage()
    magic[0] = 0x00
    expect(precheckFirmwareIdentity(magic)).toMatchObject({ ok: false, issue: 'image_invalid' })
    expect(parseFirmwareImageHeader(magic)).toMatchObject({ ok: false })

    const project = okImage()
    project.fill(0, 0x50, 0x70)
    project.set(new TextEncoder().encode('other_project'), 0x50)
    const p = precheckFirmwareIdentity(project)
    expect(p).toMatchObject({ ok: false, issue: 'image_invalid' })
    expect(p.message).toContain('project')

    const short = okImage().slice(0, 100)
    expect(precheckFirmwareIdentity(short)).toMatchObject({ ok: false, issue: 'image_invalid' })
    expect(parseFirmwareImageHeader(short)).toMatchObject({ ok: false })
  })

  it('块级解析要求恰好 72 字节；魔数不符/长度不符均非法', () => {
    const block = bytesOf('block_ok.bin')
    expect(parseIdentityBlock(block.slice(0, 71)).ok).toBe(false)
    expect(parseIdentityBlock(new Uint8Array(72)).ok).toBe(false)
    const badMagic = block.slice()
    badMagic[0] = 0x00
    expect(parseIdentityBlock(badMagic).ok).toBe(false)
  })
})
