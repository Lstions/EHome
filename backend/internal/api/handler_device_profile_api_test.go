package api

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"
	"ehome/backend/internal/nodemgr"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

func TestDeviceProfilesEndpoint(t *testing.T) {
	r, _, _ := setupOTATest(t)

	// JWT protected.
	w := httptest.NewRecorder()
	r.ServeHTTP(w, httptest.NewRequest(http.MethodGet, "/api/v1/device-profiles", nil))
	if w.Code != http.StatusUnauthorized {
		t.Fatalf("without auth: status=%d, want 401", w.Code)
	}

	w = httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodGet, "/api/v1/device-profiles", nil)
	req.Header.Set("Authorization", authHeader(t))
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("status=%d body=%s", w.Code, w.Body.String())
	}
	if cc := w.Header().Get("Cache-Control"); cc != "private, max-age=300" {
		t.Errorf("Cache-Control = %q, want private, max-age=300", cc)
	}
	var env struct {
		Data []struct {
			ID             string `json:"id"`
			Chip           string `json:"chip"`
			ChipID         uint16 `json:"chip_id"`
			FlashMB        uint16 `json:"flash_mb"`
			PSRAM          bool   `json:"psram"`
			OtaSlotBytes   uint64 `json:"ota_slot_bytes"`
			PartitionTable string `json:"partition_table"`
			BLEDefault     bool   `json:"ble_default"`
			DisplayName    string `json:"display_name"`
		} `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
		t.Fatalf("decode: %v", err)
	}
	if len(env.Data) != 6 {
		t.Fatalf("profiles = %d, want 6", len(env.Data))
	}
	want := []string{"c6-n16", "c6-n8", "s3-n16", "s3-n8", "s3p-n16", "s3p-n8"}
	for i, p := range env.Data {
		if p.ID != want[i] {
			t.Errorf("profile[%d] = %q, want %q (sorted by id)", i, p.ID, want[i])
		}
		if p.DisplayName == "" || p.OtaSlotBytes == 0 || p.PartitionTable == "" {
			t.Errorf("profile %s missing fields: %+v", p.ID, p)
		}
	}
	if env.Data[4].ID != "s3p-n16" || env.Data[4].ChipID != 0x0009 || env.Data[4].DisplayName != "ESP32-S3 16MB + PSRAM" || !env.Data[4].BLEDefault {
		t.Errorf("s3p-n16 DTO = %+v", env.Data[4])
	}
}

func TestFirmwareList_ProfileFilterAndRecommended(t *testing.T) {
	t.Setenv("EHOME_EXTERNAL_HOST", "firmware-list-test.local")
	r, db, _ := setupOTATest(t)
	node := seedGateHTTPNode(t, db, "NODE-REC", "0.9.0")

	base := time.Now().UTC().Add(-6 * time.Hour).Truncate(time.Second)
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "2.9.0", Elf: strings.Repeat("1", 64), CreatedAt: base})
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "2.10.0", Elf: strings.Repeat("2", 64), CreatedAt: base.Add(time.Hour)})
	tieA := seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "2.10.0", Elf: strings.Repeat("3", 64), CreatedAt: base.Add(2 * time.Hour)})
	tieB := seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "2.10.0", Elf: strings.Repeat("4", 64), CreatedAt: base.Add(2 * time.Hour)})
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "3.0.0", Elf: strings.Repeat("5", 64), Withdrawn: true})
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "4.0.0", Elf: strings.Repeat("6", 64), Channel: models.FirmwareChannelBeta})
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "5.0.0", Chip: firmwareid.ChipS3, FlashMB: 16, Elf: strings.Repeat("7", 64)})
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "6.0.0", Elf: strings.Repeat("8", 64), IdentityState: "legacy"})
	// Different profile same version for profile filter check.
	seedGateHTTPFirmware(t, db, gateFirmwareSeed{Version: "2.9.0", Chip: firmwareid.ChipS3, FlashMB: 16, Elf: strings.Repeat("9", 64)})

	type row struct {
		ID          uint   `json:"id"`
		Version     string `json:"version"`
		Profile     string `json:"profile"`
		Compatible  *bool  `json:"compatible"`
		Recommended *bool  `json:"recommended"`
	}
	list := func(query string) []row {
		t.Helper()
		w := httptest.NewRecorder()
		r.ServeHTTP(w, gateRequestNoBody(t, http.MethodGet, "/api/v1/firmwares?"+query))
		if w.Code != http.StatusOK {
			t.Fatalf("list %q status=%d: %s", query, w.Code, w.Body.String())
		}
		var env struct {
			Data []row `json:"data"`
		}
		if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
			t.Fatalf("decode list: %v", err)
		}
		return env.Data
	}

	// profile filter (catalog id; invalid -> 400).
	c6rows := list("profile=c6-n8")
	if len(c6rows) != 6 {
		t.Fatalf("profile=c6-n8 rows = %d, want 6", len(c6rows))
	}
	for _, r := range c6rows {
		if r.Profile != "c6-n8" {
			t.Errorf("profile filter returned %q", r.Profile)
		}
	}
	w := httptest.NewRecorder()
	r.ServeHTTP(w, gateRequestNoBody(t, http.MethodGet, "/api/v1/firmwares?profile=foo"))
	if w.Code != http.StatusBadRequest {
		t.Errorf("invalid profile status = %d, want 400", w.Code)
	}

	// Without node_id: no compatible/recommended.
	plain := list("")
	for _, r := range plain {
		if r.Compatible != nil || r.Recommended != nil {
			t.Errorf("row %d without node_id must omit compatible/recommended: %+v", r.ID, r)
		}
	}

	// With node_id: recommended is the highest numeric stable verified compatible version;
	// version tie resolved by latest created_at then largest id.
	rows := list("node_id=" + node.NodeID + "&include_withdrawn=true")
	recommendedCount := 0
	var recommendedID uint
	for _, r := range rows {
		if r.Recommended == nil {
			t.Fatalf("row %d missing recommended with node_id", r.ID)
		}
		if *r.Recommended {
			recommendedCount++
			recommendedID = r.ID
		}
	}
	if recommendedCount != 1 {
		t.Fatalf("recommended true count = %d, want 1", recommendedCount)
	}
	if recommendedID != tieB.ID {
		t.Errorf("recommended id = %d, want %d (2.10.0 tie: latest created_at then largest id; tieA=%d)", recommendedID, tieB.ID, tieA.ID)
	}

	// Filtering to beta leaves no stable candidate -> recommended=false on all rows.
	betaRows := list("node_id=" + node.NodeID + "&channel=beta")
	for _, r := range betaRows {
		if r.Recommended != nil && *r.Recommended {
			t.Errorf("beta filtered list must not recommend row %d", r.ID)
		}
	}
}

func TestNodeList_ProfileFilterSearchAndFields(t *testing.T) {
	db := setupTestDB(t)
	r := setupRouter()
	v1 := r.Group("/api/v1")
	v1.Use(JWTAuth())
	registerNodeRoutes(v1, db, nodemgr.NewManager(db, nil, nil, nil, nil))

	now := time.Now().UTC()
	nodes := []models.Node{
		{NodeID: "N-REPORTED", Name: "reported", Model: "esp32c6", Platform: "ESP32C6", HwProfile: "c6-n8", HwSource: "reported", HwReportedAt: &now, FwElfSHA256: "ab", HwFlashMB: 8, HwPsram: "no"},
		{NodeID: "N-MANUAL", Name: "manual", Model: "esp32c6", Platform: "ESP32C6", HwProfile: "c6-n8", HwSource: "manual", HwFlashMB: 8, HwPsram: "no"},
		{NodeID: "N-MISMATCH", Name: "mismatch", Model: "esp32c6p", Platform: "ESP32C6", HwProfile: "c6-n8", HwSource: "mismatch", HwReportedAt: &now},
		{NodeID: "N-UNKNOWN", Name: "unknown", Model: "esp32s3", Platform: "ESP32S3", HwProfile: "", HwSource: "unknown"},
		{NodeID: "N-OUTSIDE", Name: "outside", Model: "esp32c6p", Platform: "ESP32C6", HwProfile: "c6p-n8", HwSource: "mismatch"},
		{NodeID: "N-OLD-MODEL", Name: "oldmodel", Model: "OLD-MODEL-X", Platform: "ESP32", HwProfile: "s3p-n16", HwSource: "reported", HwFlashMB: 16, HwPsram: "yes"},
	}
	for i := range nodes {
		if err := db.Create(&nodes[i]).Error; err != nil {
			t.Fatalf("seed node %s: %v", nodes[i].NodeID, err)
		}
	}
	type nodeRow struct {
		NodeID       string     `json:"node_id"`
		HwProfile    string     `json:"hw_profile"`
		HwSource     string     `json:"hw_source"`
		HwReportedAt *time.Time `json:"hw_reported_at"`
		FwElfSHA256  string     `json:"fw_elf_sha256"`
		HwFlashMB    uint16     `json:"hw_flash_mb"`
		HwPsram      string     `json:"hw_psram"`
	}
	list := func(query string) (int, []nodeRow) {
		t.Helper()
		w := httptest.NewRecorder()
		req := httptest.NewRequest(http.MethodGet, "/api/v1/nodes?"+query, nil)
		req.Header.Set("Authorization", authHeader(t))
		r.ServeHTTP(w, req)
		var env struct {
			Data struct {
				Items []nodeRow `json:"items"`
				Total int64     `json:"total"`
			} `json:"data"`
		}
		if w.Code == http.StatusOK {
			if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
				t.Fatalf("decode nodes: %v", err)
			}
		}
		return w.Code, env.Data.Items
	}

	code, rows := list("profile=c6-n8")
	if code != http.StatusOK || len(rows) != 3 {
		t.Fatalf("profile=c6-n8 code=%d rows=%d, want 200/3", code, len(rows))
	}
	byID := map[string]nodeRow{}
	for _, row := range rows {
		byID[row.NodeID] = row
	}
	if row, ok := byID["N-MISMATCH"]; !ok || row.HwSource != "mismatch" {
		t.Errorf("mismatch node with catalog profile must match profile filter with hw_source=mismatch: %+v", byID)
	}
	if row := byID["N-REPORTED"]; row.HwReportedAt == nil || row.FwElfSHA256 != "ab" || row.HwFlashMB != 8 || row.HwPsram != "no" {
		t.Errorf("new/legacy node fields = %+v", row)
	}

	code, rows = list("profile=unknown")
	if code != http.StatusOK || len(rows) != 2 {
		t.Fatalf("profile=unknown code=%d rows=%d, want 200/2", code, len(rows))
	}
	unknownSet := map[string]bool{}
	for _, row := range rows {
		unknownSet[row.NodeID] = true
	}
	if !unknownSet["N-UNKNOWN"] || !unknownSet["N-OUTSIDE"] {
		t.Errorf("profile=unknown rows = %+v, want N-UNKNOWN and N-OUTSIDE", unknownSet)
	}

	if code, _ := list("profile=not-a-profile"); code != http.StatusBadRequest {
		t.Errorf("invalid profile status=%d, want 400", code)
	}

	// search covers name/node_id/hw_profile/raw model.
	for query, wantID := range map[string]string{
		"search=N-MANUAL":  "N-MANUAL",
		"search=c6p-n8":    "N-OUTSIDE",
		"search=OLD-MODEL": "N-OLD-MODEL",
		"search=s3p-n16":   "N-OLD-MODEL",
		"search=manual":    "N-MANUAL",
	} {
		code, rows := list(query)
		if code != http.StatusOK || len(rows) != 1 || rows[0].NodeID != wantID {
			t.Errorf("query %q: code=%d rows=%+v, want [%s]", query, code, rows, wantID)
		}
	}
	// Legacy model param still accepted in compat window.
	code, rows = list("model=" + url.QueryEscape("OLD-MODEL-X"))
	if code != http.StatusOK || len(rows) != 1 || rows[0].NodeID != "N-OLD-MODEL" {
		t.Errorf("legacy model param: code=%d rows=%+v", code, rows)
	}
}

var _ = gorm.ErrRecordNotFound
var _ = gin.TestMode
