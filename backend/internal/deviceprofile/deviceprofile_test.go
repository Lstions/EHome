package deviceprofile

import (
	"encoding/csv"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

func TestDefaultCatalogSixProfiles(t *testing.T) {
	c := Default()
	list := c.List()
	if len(list) != 6 {
		t.Fatalf("catalog has %d profiles, want 6", len(list))
	}
	wantIDs := []string{"c6-n16", "c6-n8", "s3-n16", "s3-n8", "s3p-n16", "s3p-n8"}
	for i, p := range list {
		if p.ID != wantIDs[i] {
			t.Fatalf("profile[%d].ID = %q, want %q (sorted by id)", i, p.ID, wantIDs[i])
		}
	}

	p, ok := c.Lookup("s3p-n16")
	if !ok {
		t.Fatal("s3p-n16 missing from catalog")
	}
	if p.Chip != "esp32s3" || p.ChipID != 0x0009 || p.FlashMB != 16 || !p.PSRAM ||
		p.OtaSlotBytes != 0x680000 || p.PartitionTable != "partitions/ota_16m.csv" ||
		!p.BLEDefault || p.DisplayName != "ESP32-S3 16MB + PSRAM" {
		t.Fatalf("s3p-n16 = %+v", p)
	}
	c6, _ := c.Lookup("c6-n8")
	if c6.Chip != "esp32c6" || c6.ChipID != 0x000D || c6.FlashMB != 8 || c6.PSRAM || !c6.BLEDefault {
		t.Fatalf("c6-n8 = %+v", c6)
	}
	s3, _ := c.Lookup("s3-n16")
	if !s3.BLEDefault {
		t.Fatalf("s3-n16 ble_default = false, want true")
	}
	s3n8, _ := c.Lookup("s3-n8")
	if !s3n8.BLEDefault {
		t.Fatalf("s3-n8 ble_default = false, want true")
	}
	if _, ok := c.Lookup("unknown"); ok {
		t.Fatal("unknown must not be in catalog")
	}
	// List returns a copy: mutating the result must not poison the catalog.
	list[0].ID = "mutated"
	if got, _ := c.Lookup("c6-n16"); got.ID != "c6-n16" {
		t.Fatal("List returned shared storage")
	}
}

func TestSlotCapacityAndBuildProfile(t *testing.T) {
	if got, ok := SlotCapacity(8); !ok || got != 0x380000 {
		t.Fatalf("SlotCapacity(8) = (%d,%v), want (0x380000,true)", got, ok)
	}
	if got, ok := SlotCapacity(16); !ok || got != 0x680000 {
		t.Fatalf("SlotCapacity(16) = (%d,%v), want (0x680000,true)", got, ok)
	}
	if _, ok := SlotCapacity(4); ok {
		t.Fatal("SlotCapacity(4) must be unknown")
	}
	cases := []struct {
		chip  string
		flash uint16
		psram bool
		want  string
	}{
		{"esp32c6", 8, false, "c6-n8"},
		{"esp32c6", 16, false, "c6-n16"},
		{"esp32s3", 8, false, "s3-n8"},
		{"esp32s3", 16, false, "s3-n16"},
		{"esp32s3", 8, true, "s3p-n8"},
		{"esp32s3", 16, true, "s3p-n16"},
		{"esp32s3p", 16, true, "s3p-n16"},
		{"esp32c6", 8, true, ""},
		{"esp32s3", 4, false, ""},
		{"", 16, false, ""},
	}
	for _, tc := range cases {
		if got := BuildProfile(tc.chip, tc.flash, tc.psram); got != tc.want {
			t.Errorf("BuildProfile(%q,%d,%v) = %q, want %q", tc.chip, tc.flash, tc.psram, got, tc.want)
		}
	}
	if got := DeriveProfileID("esp32c6", 8, true); got != "c6p-n8" {
		t.Errorf("DeriveProfileID(c6 psram) = %q, want c6p-n8 (syntactic derivation)", got)
	}
}

func TestCanonicalChipNormalizesModel(t *testing.T) {
	cases := map[string]string{
		"esp32s3p":   "esp32s3",
		"esp32s3":    "esp32s3",
		"esp32c6":    "esp32c6",
		"ESP32S3P":   "esp32s3",
		" esp32c6 ":  "esp32c6",
		"s3p-n16":    "esp32s3",
		"esp32s3-n8": "esp32s3",
		"esp32-s3":   "esp32s3",
		"ESP32":      "",
		"esp32c3":    "",
		"":           "",
	}
	for in, want := range cases {
		if got := CanonicalChip(in); got != want {
			t.Errorf("CanonicalChip(%q) = %q, want %q", in, got, want)
		}
	}
	if LegacyPlatform("esp32c6") != "ESP32C6" || LegacyPlatform("esp32s3") != "ESP32S3" {
		t.Errorf("LegacyPlatform mapping wrong")
	}
}

func TestParseRejectsInvalidCatalog(t *testing.T) {
	valid := `[{"id":"c6-n8","chip":"esp32c6","chip_id":13,"flash_mb":8,"psram":false,"ota_slot_bytes":3670016,"partition_table":"partitions/ota_8m.csv","ble_default":true,"display_name":"ESP32-C6 8MB"}]`
	if _, err := Parse([]byte(valid)); err != nil {
		t.Fatalf("valid catalog rejected: %v", err)
	}
	bad := []string{
		`not json`,
		`[]`,
		`[{"id":"c6-n8","chip":"esp32c6","chip_id":9,"flash_mb":8,"psram":false,"ota_slot_bytes":3670016,"partition_table":"partitions/ota_8m.csv","ble_default":true,"display_name":"x"}]`,
		`[{"id":"c6-n8","chip":"esp32c6","chip_id":13,"flash_mb":8,"psram":false,"ota_slot_bytes":1,"partition_table":"partitions/ota_8m.csv","ble_default":true,"display_name":"x"}]`,
		`[{"id":"C6-N8","chip":"esp32c6","chip_id":13,"flash_mb":8,"psram":false,"ota_slot_bytes":3670016,"partition_table":"partitions/ota_8m.csv","ble_default":true,"display_name":"x"}]`,
		`[{"id":"c6-n8","chip":"esp32c6","chip_id":13,"flash_mb":8,"psram":false,"ota_slot_bytes":3670016,"partition_table":"../x.csv","ble_default":true,"display_name":"x"}]`,
		`[{"id":"s3p-n8","chip":"esp32s3","chip_id":9,"flash_mb":8,"psram":true,"ota_slot_bytes":3670016,"partition_table":"partitions/ota_8m.csv","ble_default":true,"display_name":"x"},{"id":"s3p-n8","chip":"esp32s3","chip_id":9,"flash_mb":8,"psram":true,"ota_slot_bytes":3670016,"partition_table":"partitions/ota_8m.csv","ble_default":true,"display_name":"y"}]`,
	}
	for i, raw := range bad {
		if _, err := Parse([]byte(raw)); err == nil {
			t.Errorf("bad catalog %d was accepted", i)
		}
	}
}

// TestCatalogMatchesPartitionTables 校验目录 ota_slot_bytes 与 esp32-collector
// 分区表 ota_0/ota_1 大小一致（§3.1 要求构建/测试阶段一致性校验）。
func TestCatalogMatchesPartitionTables(t *testing.T) {
	root := filepath.Join("..", "..", "..", "esp32-collector")
	tables := map[string]map[string]uint64{}
	for _, rel := range []string{"partitions/ota_8m.csv", "partitions/ota_16m.csv"} {
		sizes := map[string]uint64{}
		f, err := os.Open(filepath.Join(root, rel))
		if err != nil {
			t.Fatalf("open %s: %v", rel, err)
		}
		reader := csv.NewReader(f)
		reader.Comment = '#'
		rows, err := reader.ReadAll()
		_ = f.Close()
		if err != nil {
			t.Fatalf("parse %s: %v", rel, err)
		}
		for _, row := range rows {
			if len(row) < 5 {
				continue
			}
			name := strings.TrimSpace(row[0])
			sizeStr := strings.TrimSpace(row[4])
			if name != "ota_0" && name != "ota_1" {
				continue
			}
			if strings.HasPrefix(sizeStr, "0x") || strings.HasPrefix(sizeStr, "0X") {
				size, err := strconv.ParseUint(sizeStr[2:], 16, 64)
				if err != nil {
					t.Fatalf("%s %s size %q: %v", rel, name, sizeStr, err)
				}
				sizes[name] = size
			}
		}
		if sizes["ota_0"] == 0 || sizes["ota_0"] != sizes["ota_1"] {
			t.Fatalf("%s ota slots = %v, want equal non-zero ota_0/ota_1", rel, sizes)
		}
		tables[rel] = sizes
	}
	for _, p := range Default().List() {
		sizes, ok := tables[p.PartitionTable]
		if !ok {
			t.Errorf("profile %s references unknown partition table %q", p.ID, p.PartitionTable)
			continue
		}
		if p.OtaSlotBytes != sizes["ota_0"] {
			t.Errorf("profile %s ota_slot_bytes=%d != %s ota_0=%d", p.ID, p.OtaSlotBytes, p.PartitionTable, sizes["ota_0"])
		}
		wantTable := "partitions/ota_8m.csv"
		if p.FlashMB == 16 {
			wantTable = "partitions/ota_16m.csv"
		}
		if p.PartitionTable != wantTable {
			t.Errorf("profile %s partition_table = %q, want %q", p.ID, p.PartitionTable, wantTable)
		}
	}
}
