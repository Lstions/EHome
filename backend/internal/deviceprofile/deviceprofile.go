// Package deviceprofile 是节点硬件档位的唯一机器可读目录（叶子包，不依赖 backend 其他包）。
//
// 权威设计：docs/设计/固件OTA.md（硬件档位目录、兼容闸门与固件身份）。
//
// profiles.json 由 go:embed 编入；解析失败在包初始化阶段直接 panic，拒绝启动。
// firmwareid / ota / dbschema / api / ehomectl 全部经本包读取档位事实，不再各自维护
// chipByID、flashMBBySpiSize、SlotCapacity、BuildProfile 等第二份表。
package deviceprofile

import (
	_ "embed"
	"encoding/json"
	"fmt"
	"regexp"
	"sort"
	"strings"
)

// 芯片平台（只描述 SoC，不是产品型号）。
const (
	ChipS3 = "esp32s3"
	ChipC6 = "esp32c6"
)

// 身份块/镜像头的 chip_id 取值（沿用 ESP-IDF 镜像头映射）。
const (
	ChipIDS3 uint16 = 0x0009
	ChipIDC6 uint16 = 0x000D
)

// 支持的 Flash 容量档位（MB）。
const (
	FlashMB8  uint16 = 8
	FlashMB16 uint16 = 16
)

// 与 partitions/ota_8m.csv / partitions/ota_16m.csv 的 ota_0/ota_1 大小一致。
// Parse 用它校验目录自身，测试另读分区表 CSV 做同源核对。
const (
	SlotBytes8MB  uint64 = 0x380000
	SlotBytes16MB uint64 = 0x680000
)

// Profile 是目录中的一条硬件档位。
type Profile struct {
	ID             string `json:"id"`      // c6-n8
	Chip           string `json:"chip"`    // esp32c6
	ChipID         uint16 `json:"chip_id"` // 0x000D
	FlashMB        uint16 `json:"flash_mb"`
	PSRAM          bool   `json:"psram"`
	OtaSlotBytes   uint64 `json:"ota_slot_bytes"`
	PartitionTable string `json:"partition_table"`
	BLEDefault     bool   `json:"ble_default"`
	DisplayName    string `json:"display_name"`
}

// profileIDPattern 与身份块 profile 字段规则一致（1–15 字符，小写字母/数字/连字符）。
var profileIDPattern = regexp.MustCompile(`^[a-z0-9][a-z0-9-]{0,14}$`)

//go:embed profiles.json
var profilesJSON []byte

// Catalog 是已校验的档位目录（不可变）。
type Catalog struct {
	profiles []Profile
	byID     map[string]Profile
}

// defaultCatalog 在包初始化时解析嵌入目录：失败直接 panic，拒绝启动。
var defaultCatalog = mustParse(profilesJSON)

// Default 返回嵌入目录的只读视图。
func Default() *Catalog {
	return defaultCatalog
}

// Parse 解析并校验目录 JSON（数组）。非法目录返回错误。
func Parse(data []byte) (*Catalog, error) {
	var raw []Profile
	if err := json.Unmarshal(data, &raw); err != nil {
		return nil, fmt.Errorf("deviceprofile: parse profiles.json: %w", err)
	}
	if len(raw) == 0 {
		return nil, fmt.Errorf("deviceprofile: profiles.json is empty")
	}
	byID := make(map[string]Profile, len(raw))
	seenFacts := make(map[string]string, len(raw))
	prod := make([]Profile, 0, len(raw))
	for i, p := range raw {
		if err := validateProfile(p); err != nil {
			return nil, fmt.Errorf("deviceprofile: profile #%d %q: %w", i, p.ID, err)
		}
		if _, dup := byID[p.ID]; dup {
			return nil, fmt.Errorf("deviceprofile: duplicate profile id %q", p.ID)
		}
		factKey := fmt.Sprintf("%s/%d/%t", p.Chip, p.FlashMB, p.PSRAM)
		if prev, dup := seenFacts[factKey]; dup {
			return nil, fmt.Errorf("deviceprofile: profiles %q and %q describe the same hardware facts", prev, p.ID)
		}
		seenFacts[factKey] = p.ID
		byID[p.ID] = p
		prod = append(prod, p)
	}
	sort.Slice(prod, func(i, j int) bool { return prod[i].ID < prod[j].ID })
	return &Catalog{profiles: prod, byID: byID}, nil
}

// Load 是 Parse 的别名（方案 §4.2：Catalog 负责 Load/List/Lookup）。
func Load(data []byte) (*Catalog, error) {
	return Parse(data)
}

// List 返回默认嵌入目录的档位副本（按 id 升序）。
func List() []Profile {
	return Default().List()
}

func mustParse(data []byte) *Catalog {
	c, err := Parse(data)
	if err != nil {
		panic(err)
	}
	return c
}

func validateProfile(p Profile) error {
	if !profileIDPattern.MatchString(p.ID) {
		return fmt.Errorf("id must match %s", profileIDPattern.String())
	}
	chipID, ok := chipIDForChip(p.Chip)
	if !ok {
		return fmt.Errorf("chip %q is not supported", p.Chip)
	}
	if p.ChipID != chipID {
		return fmt.Errorf("chip_id 0x%04X does not match chip %q (want 0x%04X)", p.ChipID, p.Chip, chipID)
	}
	if p.FlashMB != FlashMB8 && p.FlashMB != FlashMB16 {
		return fmt.Errorf("flash_mb %d is not 8 or 16", p.FlashMB)
	}
	if p.FlashMB == FlashMB8 && p.OtaSlotBytes != SlotBytes8MB {
		return fmt.Errorf("ota_slot_bytes %d does not match 8MB slot %d", p.OtaSlotBytes, SlotBytes8MB)
	}
	if p.FlashMB == FlashMB16 && p.OtaSlotBytes != SlotBytes16MB {
		return fmt.Errorf("ota_slot_bytes %d does not match 16MB slot %d", p.OtaSlotBytes, SlotBytes16MB)
	}
	if p.PartitionTable == "" || strings.HasPrefix(p.PartitionTable, "/") || strings.Contains(p.PartitionTable, "..") {
		return fmt.Errorf("partition_table %q must be a relative path under esp32-collector", p.PartitionTable)
	}
	if strings.TrimSpace(p.DisplayName) == "" {
		return fmt.Errorf("display_name is required")
	}
	if want := DeriveProfileID(p.Chip, p.FlashMB, p.PSRAM); p.ID != want {
		return fmt.Errorf("id %q does not match hardware facts (want %q)", p.ID, want)
	}
	return nil
}

// List 返回按 id 升序排列的目录副本。
func (c *Catalog) List() []Profile {
	if c == nil {
		return nil
	}
	out := make([]Profile, len(c.profiles))
	copy(out, c.profiles)
	return out
}

// Lookup 按 id 查找档位；未命中返回 false，不猜值。
func (c *Catalog) Lookup(id string) (Profile, bool) {
	if c == nil {
		return Profile{}, false
	}
	p, ok := c.byID[id]
	return p, ok
}

// LookupFacts 按芯片/容量/PSRAM 事实查找档位；未命中返回 false。
func (c *Catalog) LookupFacts(chip string, flashMB uint16, psram bool) (Profile, bool) {
	if c == nil {
		return Profile{}, false
	}
	canon := CanonicalChip(chip)
	if canon == "" {
		return Profile{}, false
	}
	id := DeriveProfileID(canon, flashMB, psram)
	p, ok := c.byID[id]
	if !ok {
		return Profile{}, false
	}
	return p, true
}

// Known 报告 profile id 是否在目录内。
func Known(id string) bool {
	_, ok := Default().Lookup(id)
	return ok
}

// Lookup 在默认目录上按 id 查找。
func Lookup(id string) (Profile, bool) {
	return Default().Lookup(id)
}

// DisplayName 返回档位显示名；目录外返回空串。
func DisplayName(id string) string {
	if p, ok := Default().Lookup(id); ok {
		return p.DisplayName
	}
	return ""
}

// ValidProfileID 检查 id 是否满足身份块/目录格式（不要求属于目录）。
func ValidProfileID(id string) bool {
	return profileIDPattern.MatchString(id)
}

// DeriveProfileID 由芯片、容量、PSRAM 推导规范档位 id（如 s3p-n16）。
// 它只做命名推导，不判断是否在目录内；目录校验用 Lookup/BuildProfile。
func DeriveProfileID(chip string, flashMB uint16, psram bool) string {
	canon := CanonicalChip(chip)
	if canon == "" || flashMB == 0 {
		return ""
	}
	var short string
	switch canon {
	case ChipS3:
		short = "s3"
	case ChipC6:
		short = "c6"
	default:
		return ""
	}
	if psram {
		short += "p"
	}
	return fmt.Sprintf("%s-n%d", short, flashMB)
}

// BuildProfile 由芯片/容量/PSRAM 经目录反推档位 id；不在目录内返回 ""。
func BuildProfile(chip string, flashMB uint16, psram bool) string {
	if p, ok := Default().LookupFacts(chip, flashMB, psram); ok {
		return p.ID
	}
	return ""
}

// SlotCapacity 返回该 Flash 容量档位的应用槽上限（目录唯一来源）；未知返回 false。
func SlotCapacity(flashMB uint16) (uint64, bool) {
	for _, p := range Default().List() {
		if p.FlashMB == flashMB {
			return p.OtaSlotBytes, true
		}
	}
	return 0, false
}

// chipIDForChip 返回芯片对应的镜像头 chip_id。
func chipIDForChip(chip string) (uint16, bool) {
	switch CanonicalChip(chip) {
	case ChipS3:
		return ChipIDS3, true
	case ChipC6:
		return ChipIDC6, true
	default:
		return 0, false
	}
}

// ChipID 返回芯片的 chip_id。
func ChipID(chip string) (uint16, bool) {
	return chipIDForChip(chip)
}

// ChipByID 由镜像头 chip_id 取芯片名。
func ChipByID(id uint16) (string, bool) {
	switch id {
	case ChipIDS3:
		return ChipS3, true
	case ChipIDC6:
		return ChipC6, true
	default:
		return "", false
	}
}

// FlashMBBySpiSize 把镜像头 spi_size（高 4 位）映射为 Flash 容量（MB）。
// 支持范围由目录的 flash_mb 集合决定（当前 8/16 → spi_size 3/4）。
func FlashMBBySpiSize(spiSize uint8) (uint16, bool) {
	var mb uint16
	switch spiSize {
	case 3:
		mb = FlashMB8
	case 4:
		mb = FlashMB16
	default:
		return 0, false
	}
	for _, p := range Default().List() {
		if p.FlashMB == mb {
			return mb, true
		}
	}
	return 0, false
}

// CanonicalChip 规范化模型/平台串为目录芯片名：
// 剥离 esp32 前缀与首段分隔符后的尾部 p（esp32s3p→esp32s3、esp32s3→esp32s3、
// esp32c6→esp32c6）；未知返回 ""（不猜）。
func CanonicalChip(name string) string {
	s := strings.ToLower(strings.TrimSpace(name))
	if s == "" {
		return ""
	}
	s = strings.TrimPrefix(s, "esp32")
	s = strings.TrimLeft(s, "-_")
	if idx := strings.IndexAny(s, "-_"); idx >= 0 {
		s = s[:idx]
	}
	s = strings.TrimSuffix(s, "p")
	switch s {
	case "s3":
		return ChipS3
	case "c6":
		return ChipC6
	default:
		return ""
	}
}

// LegacyPlatform 返回目录芯片在旧 platform 列中的既有大写形式（兼容投影）。
func LegacyPlatform(chip string) string {
	switch CanonicalChip(chip) {
	case ChipS3:
		return "ESP32S3"
	case ChipC6:
		return "ESP32C6"
	default:
		return ""
	}
}

// Feature 返回目录中某个档位的 BLE 默认开关（供测试/脚本核对，运行时由 Profile 自带）。
func (p Profile) FeatureBLEDefault() bool { return p.BLEDefault }
