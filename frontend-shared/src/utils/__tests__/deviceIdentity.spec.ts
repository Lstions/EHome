import { describe, expect, it } from 'vitest'
import {
  NODE_HW_MISMATCH_HINT,
  NODE_PROFILE_PENDING_LABEL,
  NODE_PROFILE_UNKNOWN_FILTER_LABEL,
  chipPlatformText,
  compareVersionNumbers,
  deviceProfileLoadErrorText,
  findDeviceProfile,
  firmwareProfileLabel,
  firmwareVersionRelation,
  hwSourceTagType,
  hwSourceText,
  isExecutableFixCommand,
  isHwSourceUsable,
  isKnownDeviceProfile,
  isUnknownNodeProfile,
  nodeChipPlatformText,
  nodeHardwareIssue,
  nodeProfileLabel,
  profileOptionLabel,
  versionLabel,
} from '../deviceIdentity'
import type { DeviceProfile } from '@/api/deviceProfile'

const PROFILES: DeviceProfile[] = [
  { id: 'c6-n8', chip: 'esp32c6', chip_id: 13, flash_mb: 8, psram: false, ota_slot_bytes: 3670016, partition_table: 'partitions/ota_8m.csv', ble_default: true, display_name: 'ESP32-C6 8MB' },
  { id: 's3p-n16', chip: 'esp32s3', chip_id: 9, flash_mb: 16, psram: true, ota_slot_bytes: 6815744, partition_table: 'partitions/ota_16m.csv', ble_default: true, display_name: 'ESP32-S3 16MB + PSRAM' },
]

describe('deviceIdentity · 档位来源/档位/芯片映射', () => {
  it('hw_source 映射：reported=设备上报 / manual=人工设置 / backfill=历史回填 / mismatch=档位不一致 / unknown/空=待识别', () => {
    expect(hwSourceText('reported')).toBe('设备上报')
    expect(hwSourceText('manual')).toBe('人工设置')
    expect(hwSourceText('backfill')).toBe('历史回填')
    expect(hwSourceText('mismatch')).toBe('档位不一致')
    expect(hwSourceText('unknown')).toBe('待识别')
    expect(hwSourceText('')).toBe('待识别')
    expect(hwSourceText(undefined)).toBe('待识别')
    expect(hwSourceTagType('reported')).toBe('success')
    expect(hwSourceTagType('mismatch')).toBe('danger')
    expect(isHwSourceUsable('reported')).toBe(true)
    expect(isHwSourceUsable('manual')).toBe(true)
    expect(isHwSourceUsable('backfill')).toBe(true)
    expect(isHwSourceUsable('unknown')).toBe(false)
    expect(isHwSourceUsable('mismatch')).toBe(false)
  })

  it('芯片平台展示：esp32c6/esp32s3（含 esp32s3p 归一）→ 规范名，未知原样', () => {
    expect(chipPlatformText('esp32c6')).toBe('ESP32-C6')
    expect(chipPlatformText('ESP32C6')).toBe('ESP32-C6')
    expect(chipPlatformText('esp32s3')).toBe('ESP32-S3')
    expect(chipPlatformText('esp32s3p')).toBe('ESP32-S3')
    expect(chipPlatformText('esp32')).toBe('ESP32')
    expect(chipPlatformText('custom-chip')).toBe('custom-chip')
    expect(chipPlatformText('')).toBe('—')
  })

  it('档位目录查找/选项文案/回退：目录外原样并标注未知档位，空档位=待识别/未知档位', () => {
    expect(findDeviceProfile(PROFILES, 'c6-n8')?.display_name).toBe('ESP32-C6 8MB')
    expect(isKnownDeviceProfile('c6-n8', PROFILES)).toBe(true)
    expect(isKnownDeviceProfile('unknown', PROFILES)).toBe(false)
    expect(profileOptionLabel(PROFILES[0])).toBe('c6-n8 · ESP32-C6 8MB')
    expect(profileOptionLabel({ ...PROFILES[0], display_name: 'c6-n8' })).toBe('c6-n8')
    expect(nodeProfileLabel('c6-n8', PROFILES)).toBe('c6-n8')
    expect(nodeProfileLabel('', PROFILES)).toBe(NODE_PROFILE_PENDING_LABEL)
    expect(nodeProfileLabel('other-x', PROFILES)).toBe('other-x（未知档位）')
    // 目录加载中（profiles 为空且无错误）：原样回退显示；加载失败（catalogUnavailable）标注未知档位
    expect(nodeProfileLabel('c6-n8', [])).toBe('c6-n8')
    expect(nodeProfileLabel('c6-n8', [], { catalogUnavailable: true })).toBe('c6-n8（未知档位）')
    expect(firmwareProfileLabel('')).toBe('未知档位')
    expect(firmwareProfileLabel('s3p-n16')).toBe('s3p-n16')
    expect(NODE_PROFILE_UNKNOWN_FILTER_LABEL).toBe('待识别（unknown）')
  })

  it('节点芯片平台优先取目录 chip，其次 platform 兼容投影', () => {
    expect(nodeChipPlatformText({ hw_profile: 's3p-n16', platform: 'ESP32' }, PROFILES)).toBe('ESP32-S3')
    expect(nodeChipPlatformText({ hw_profile: 'other', platform: 'esp32c6' }, PROFILES)).toBe('ESP32-C6')
    expect(nodeChipPlatformText({ hw_profile: '', platform: '' }, PROFILES)).toBe('—')
    expect(nodeChipPlatformText(null, PROFILES)).toBe('—')
  })

  it('unknown 筛选判定：hw_profile 为空或不在目录', () => {
    expect(isUnknownNodeProfile({ hw_profile: '' }, PROFILES)).toBe(true)
    expect(isUnknownNodeProfile({ hw_profile: 'not-in-catalog' }, PROFILES)).toBe(true)
    expect(isUnknownNodeProfile({ hw_profile: 'c6-n8' }, PROFILES)).toBe(false)
  })

  it('节点硬件闸门提示与后端第 3 条同口径', () => {
    expect(nodeHardwareIssue('c6-n8', 'mismatch', PROFILES)).toBe(NODE_HW_MISMATCH_HINT)
    expect(nodeHardwareIssue('c6-n8', 'unknown', PROFILES)).toContain('待识别')
    expect(nodeHardwareIssue('', 'reported', PROFILES)).toContain('待识别')
    expect(nodeHardwareIssue('bogus', 'reported', PROFILES)).toContain('不在当前档位目录')
    expect(nodeHardwareIssue('c6-n8', 'reported', PROFILES)).toBe('')
    expect(nodeHardwareIssue('c6-n8', 'manual', PROFILES)).toBe('')
    expect(nodeHardwareIssue('c6-n8', 'backfill', PROFILES)).toBe('')
    // 目录接口失败（profiles 为空）不误拦：由服务端闸门最终判定
    expect(nodeHardwareIssue('c6-n8', 'reported', [])).toBe('')
  })

  it('fix 仅识别可执行 ehomectl 命令', () => {
    expect(isExecutableFixCommand('ehomectl node hw set --id N1 --profile c6-n8')).toBe(true)
    expect(isExecutableFixCommand('  ehomectl node hw backfill')).toBe(true)
    expect(isExecutableFixCommand('')).toBe(false)
    expect(isExecutableFixCommand('请现场重刷')).toBe(false)
    expect(isExecutableFixCommand('sudo ehomectl')).toBe(false)
  })
})

describe('deviceIdentity · 版本与错误文案', () => {
  it('版本比较（三段数字，非数字段按 0）与关系', () => {
    expect(compareVersionNumbers('3.1.0', '3.0.9')).toBe(1)
    expect(compareVersionNumbers('3.1.0', '3.1.0')).toBe(0)
    expect(compareVersionNumbers('2.10.0', '2.9.9')).toBe(1)
    expect(compareVersionNumbers('v3.1.0', '3.1.0')).toBe(-1)
    expect(compareVersionNumbers('3.x.0', '3.0.0')).toBe(0)
    expect(firmwareVersionRelation('3.1.0', '2.10.0')).toBe('upgrade')
    expect(firmwareVersionRelation('2.10.0', '2.10.0')).toBe('same')
    expect(firmwareVersionRelation('2.0.0', '2.10.0')).toBe('downgrade')
    expect(firmwareVersionRelation('2.0.0', '')).toBe('unknown')
    expect(versionLabel('3.1.0')).toBe('v3.1.0')
    expect(versionLabel('v3.1.0')).toBe('v3.1.0')
    expect(versionLabel('')).toBe('—')
  })

  it('档位目录加载失败文案保留原始错误', () => {
    expect(deviceProfileLoadErrorText(new Error('Request failed with status code 404'))).toBe('档位目录加载失败：Request failed with status code 404')
    expect(deviceProfileLoadErrorText('')).toBe('档位目录加载失败')
    expect(deviceProfileLoadErrorText(null)).toBe('档位目录加载失败')
  })
})
