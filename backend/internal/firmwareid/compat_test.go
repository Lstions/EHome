package firmwareid

import (
	"encoding/json"
	"errors"
	"sort"
	"strings"
	"testing"
)

// compatibleRequest 是「全部通过」的基线：c6-n8；固件 c6-n8；2.7.0 → 2.8.0。
func compatibleRequest() CompatRequest {
	return CompatRequest{
		Node: NodeHardware{
			NodeID:   "F0F5BD02F35C",
			Profile:  "c6-n8",
			HwSource: HwSourceReported,
			Platform: "ESP32C6",
			FlashMB:  8,
			Psram:    PSRAMNo,
		},
		Firmware: FirmwareFacts{
			ID:            12,
			Profile:       "c6-n8",
			ModelKey:      "esp32c6-n8",
			Chip:          ChipC6,
			FlashMB:       8,
			Psram:         PSRAMNo,
			Version:       "2.8.0",
			SizeBytes:     1024 * 1024,
			IdentityState: IdentityVerified,
		},
		CurrentVersion: "2.7.0",
	}
}

type branchCase struct {
	name        string
	mutate      func(*CompatRequest)
	branch      int
	code        string
	forceable   bool
	fixContains string
	fixEmpty    bool
}

func branchCases(t *testing.T) []branchCase {
	t.Helper()
	cap8, ok := SlotCapacity(8)
	if !ok {
		t.Fatal("SlotCapacity(8) must be known")
	}
	return []branchCase{
		{
			name:   "UT-CP-01 withdrawn",
			mutate: func(r *CompatRequest) { r.Firmware.Withdrawn = true },
			branch: BranchWithdrawn, code: GateWithdrawn,
		},
		{
			name:   "UT-CP-02 firmware not verified",
			mutate: func(r *CompatRequest) { r.Firmware.IdentityState = "legacy" },
			branch: BranchFirmwareUnverified, code: GateFirmwareUnverified,
		},
		{
			name:   "UT-CP-02b firmware profile missing",
			mutate: func(r *CompatRequest) { r.Firmware.Profile = "" },
			branch: BranchFirmwareUnverified, code: GateFirmwareUnverified,
		},
		{
			name:   "UT-CP-02c firmware profile outside catalog",
			mutate: func(r *CompatRequest) { r.Firmware.Profile = "unknown" },
			branch: BranchFirmwareUnverified, code: GateFirmwareUnverified,
		},
		{
			name:   "UT-CP-03 node hardware unknown (source unknown)",
			mutate: func(r *CompatRequest) { r.Node.HwSource = HwSourceUnknown },
			branch: BranchHardwareUnknown, code: GateHardwareUnknown,
			fixContains: "--profile",
		},
		{
			name:   "UT-CP-03b node profile incomplete",
			mutate: func(r *CompatRequest) { r.Node.Profile = "" },
			branch: BranchHardwareUnknown, code: GateHardwareUnknown,
			fixContains: "ehomectl node hw set --id F0F5BD02F35C --profile",
		},
		{
			name: "UT-CP-03c node hardware mismatch has no remote fix",
			mutate: func(r *CompatRequest) {
				r.Node.HwSource = HwSourceMismatch
				r.Node.Profile = ""
			},
			branch: BranchHardwareUnknown, code: GateHardwareUnknown, fixEmpty: true,
		},
		{
			name: "UT-CP-04 chip mismatch",
			mutate: func(r *CompatRequest) {
				r.Firmware.Profile = "s3-n8"
			},
			branch: BranchModelMismatch, code: GateModelMismatch,
		},
		{
			name: "UT-CP-05 flash mismatch",
			mutate: func(r *CompatRequest) {
				r.Firmware.Profile = "c6-n16"
			},
			branch: BranchFlashMismatch, code: GateFlashMismatch,
		},
		{
			name: "UT-CP-06 psram required",
			mutate: func(r *CompatRequest) {
				r.Node.Profile = "s3-n16"
				r.Firmware.Profile = "s3p-n16"
			},
			branch: BranchPsramRequired, code: GatePsramRequired,
		},
		{
			name: "UT-CP-07 psram mismatch",
			mutate: func(r *CompatRequest) {
				r.Node.Profile = "s3p-n16"
				r.Firmware.Profile = "s3-n16"
			},
			branch: BranchPsramMismatch, code: GatePsramMismatch,
		},
		{
			name:   "UT-CP-08 image too large",
			mutate: func(r *CompatRequest) { r.Firmware.SizeBytes = cap8 + 1 },
			branch: BranchImageTooLarge, code: GateImageTooLarge,
		},
		{
			name:   "UT-CP-09 same version is not an upgrade",
			mutate: func(r *CompatRequest) { r.Firmware.Version = r.CurrentVersion },
			branch: BranchNotAnUpgrade, code: GateNotAnUpgrade, forceable: true,
		},
		{
			name:   "UT-CP-10 below min from version",
			mutate: func(r *CompatRequest) { r.Firmware.MinFromVersion = "2.7.5" },
			branch: BranchBelowMinVersion, code: GateBelowMinVersion, forceable: true,
		},
	}
}

func TestCheckCompatBaselineCompatible(t *testing.T) {
	for _, source := range []string{HwSourceReported, HwSourceManual, HwSourceBackfill} {
		req := compatibleRequest()
		req.Node.HwSource = source
		got := CheckCompat(req)
		if !got.Compatible {
			t.Fatalf("source %s: baseline must be compatible, got branch=%d code=%s (%s)", source, got.Branch, got.Code, got.Message)
		}
		if got.Branch != BranchNone {
			t.Errorf("compatible result branch = %d, want %d", got.Branch, BranchNone)
		}
		if got.GateError() != nil {
			t.Error("compatible result must not produce a GateError")
		}
	}
}

func TestCheckCompatBranches(t *testing.T) {
	for _, tc := range branchCases(t) {
		t.Run(tc.name, func(t *testing.T) {
			req := compatibleRequest()
			tc.mutate(&req)

			got := CheckCompat(req)
			if got.Compatible {
				t.Fatalf("expected incompatible, got compatible")
			}
			if got.Branch != tc.branch {
				t.Errorf("branch = %d, want %d", got.Branch, tc.branch)
			}
			if got.Code != tc.code {
				t.Errorf("code = %q, want %q", got.Code, tc.code)
			}
			if len(got.Reasons) != 1 || got.Reasons[0] != tc.code {
				t.Errorf("reasons = %v, want [%s]", got.Reasons, tc.code)
			}
			if got.Forceable != tc.forceable {
				t.Errorf("forceable = %v, want %v", got.Forceable, tc.forceable)
			}
			if got.Message == "" {
				t.Error("blocked result must carry a human-readable message")
			}
			if tc.fixEmpty && got.Fix != "" {
				t.Errorf("fix = %q, want empty (mismatch is not remotely fixable)", got.Fix)
			}
			if tc.fixContains != "" && !strings.Contains(got.Fix, tc.fixContains) {
				t.Errorf("fix = %q, want it to contain %q", got.Fix, tc.fixContains)
			}

			gateErr := got.GateError()
			if gateErr == nil {
				t.Fatal("blocked result must produce a GateError")
			}
			if gateErr.Code != tc.code || gateErr.Branch != tc.branch {
				t.Errorf("GateError = %s (branch %d), want %s (branch %d)",
					gateErr.Code, gateErr.Branch, tc.code, tc.branch)
			}
			var target *GateError
			if !errors.As(gateErr, &target) {
				t.Error("GateError must be reachable through errors.As")
			}
		})
	}
}

func TestCheckCompatForceOnlyForVersionDirection(t *testing.T) {
	for _, tc := range branchCases(t) {
		req := compatibleRequest()
		tc.mutate(&req)
		got := CheckCompat(req)
		wantForceable := tc.branch == BranchNotAnUpgrade || tc.branch == BranchBelowMinVersion
		if got.Forceable != wantForceable {
			t.Errorf("%s: forceable = %v, want %v", tc.name, got.Forceable, wantForceable)
		}
	}
}

func TestCheckCompatFirstHitWins(t *testing.T) {
	req := compatibleRequest()
	req.Firmware.Withdrawn = true
	req.Firmware.Profile = "s3-n8"
	if got := CheckCompat(req); got.Branch != BranchWithdrawn {
		t.Errorf("withdrawn + chip mismatch: branch = %d, want %d", got.Branch, BranchWithdrawn)
	}

	req = compatibleRequest()
	req.Firmware.IdentityState = "legacy"
	req.Node.HwSource = HwSourceUnknown
	if got := CheckCompat(req); got.Branch != BranchFirmwareUnverified {
		t.Errorf("unverified + hardware unknown: branch = %d, want %d", got.Branch, BranchFirmwareUnverified)
	}

	req = compatibleRequest()
	req.Node.HwSource = HwSourceUnknown
	req.Firmware.Profile = "s3-n8"
	if got := CheckCompat(req); got.Branch != BranchHardwareUnknown {
		t.Errorf("hardware unknown + chip mismatch: branch = %d, want %d", got.Branch, BranchHardwareUnknown)
	}
}

func TestCheckCompatMismatchSourceAlwaysBlocked(t *testing.T) {
	// mismatch 即使用目录内档位也拒绝，且 fix 为空（不可远程修复）。
	req := compatibleRequest()
	req.Node.HwSource = HwSourceMismatch
	got := CheckCompat(req)
	if got.Branch != BranchHardwareUnknown || got.Fix != "" {
		t.Fatalf("mismatch source: branch=%d fix=%q, want branch %d / empty fix", got.Branch, got.Fix, BranchHardwareUnknown)
	}
	if !strings.Contains(got.Message, "reflash") {
		t.Errorf("mismatch message should explain reflash on site, got %q", got.Message)
	}
	// 空 source 按 unknown 拒绝。
	req = compatibleRequest()
	req.Node.HwSource = ""
	if got := CheckCompat(req); got.Branch != BranchHardwareUnknown {
		t.Errorf("empty hw_source: branch=%d, want %d", got.Branch, BranchHardwareUnknown)
	}
}

func TestCheckCompatSlotCapacityBoundary(t *testing.T) {
	cap8, _ := SlotCapacity(8)
	cap16, _ := SlotCapacity(16)
	for _, tc := range []struct {
		name   string
		flash  uint16
		size   uint64
		branch int
	}{
		{"8MB exactly at capacity", 8, cap8, BranchNone},
		{"8MB one byte over", 8, cap8 + 1, BranchImageTooLarge},
		{"16MB exactly at capacity", 16, cap16, BranchNone},
		{"16MB one byte over", 16, cap16 + 1, BranchImageTooLarge},
	} {
		t.Run(tc.name, func(t *testing.T) {
			req := compatibleRequest()
			profileID := "c6-n8"
			if tc.flash == 16 {
				profileID = "c6-n16"
			}
			req.Node.Profile = profileID
			req.Firmware.Profile = profileID
			req.Firmware.SizeBytes = tc.size
			got := CheckCompat(req)
			if got.Branch != tc.branch {
				t.Errorf("branch = %d, want %d (code=%s)", got.Branch, tc.branch, got.Code)
			}
		})
	}
}

func TestCheckCompatSystemSourceSkipsVersionDirection(t *testing.T) {
	req := compatibleRequest()
	req.Firmware.Version = "1.9.0"
	if got := CheckCompat(req); got.Branch != BranchNotAnUpgrade {
		t.Fatalf("user source: branch = %d, want %d", got.Branch, BranchNotAnUpgrade)
	}
	req.Source = SourceSystem
	if got := CheckCompat(req); !got.Compatible {
		t.Fatalf("system source must skip branch 9, got %s", got.Code)
	}

	req = compatibleRequest()
	req.Firmware.MinFromVersion = "2.9.0"
	if got := CheckCompat(req); got.Branch != BranchBelowMinVersion {
		t.Fatalf("user source: branch = %d, want %d", got.Branch, BranchBelowMinVersion)
	}
	req.Source = SourceSystem
	if got := CheckCompat(req); !got.Compatible {
		t.Fatalf("system source must skip branch 10, got %s", got.Code)
	}

	req = compatibleRequest()
	req.Source = SourceSystem
	req.Firmware.Profile = "s3-n16"
	if got := CheckCompat(req); got.Branch != BranchModelMismatch {
		t.Errorf("system source must still enforce hardware, got branch %d", got.Branch)
	}
}

func TestCheckCompatVersionDirectionEdges(t *testing.T) {
	for _, version := range []string{"2.7.1", "2.8.0", "3.0.0"} {
		req := compatibleRequest()
		req.Firmware.Version = version
		if got := CheckCompat(req); !got.Compatible {
			t.Errorf("version %s over 2.7.0 must be an upgrade, got %s", version, got.Code)
		}
	}
	req := compatibleRequest()
	req.Firmware.Version = "2.6.9"
	if got := CheckCompat(req); got.Branch != BranchNotAnUpgrade {
		t.Errorf("downgrade: branch = %d, want %d", got.Branch, BranchNotAnUpgrade)
	}
	req = compatibleRequest()
	req.Firmware.MinFromVersion = "2.7.0"
	if got := CheckCompat(req); !got.Compatible {
		t.Errorf("min_from == current must be allowed, got %s", got.Code)
	}
	req = compatibleRequest()
	req.CurrentVersion = ""
	if got := CheckCompat(req); !got.Compatible {
		t.Errorf("empty current version must not be treated as not-an-upgrade, got %s", got.Code)
	}
	req = compatibleRequest()
	req.CurrentVersion = ""
	req.Firmware.MinFromVersion = "2.7.0"
	if got := CheckCompat(req); got.Branch != BranchBelowMinVersion {
		t.Errorf("unknown current below min: branch = %d, want %d", got.Branch, BranchBelowMinVersion)
	}
}

func TestCheckCompatHardwareFixCommand(t *testing.T) {
	req := compatibleRequest()
	req.Node.HwSource = HwSourceUnknown
	req.Node.Profile = ""
	got := CheckCompat(req)
	if got.Fix != "ehomectl node hw set --id F0F5BD02F35C --profile <id>" {
		t.Errorf("fix = %q", got.Fix)
	}
	// 节点 ID 缺失时占位。
	got = CheckCompat(CompatRequest{
		Node:     NodeHardware{HwSource: HwSourceUnknown},
		Firmware: compatibleRequest().Firmware,
	})
	if got.Fix != "ehomectl node hw set --id <node_id> --profile <id>" {
		t.Errorf("empty node id fix = %q", got.Fix)
	}
}

func TestGateErrorDataJSONShape(t *testing.T) {
	req := compatibleRequest()
	req.Node.HwSource = HwSourceUnknown
	gateErr := CheckCompat(req).GateError()
	if gateErr == nil {
		t.Fatal("expected a GateError")
	}
	encoded, err := json.Marshal(gateErr.Data())
	if err != nil {
		t.Fatalf("marshal data: %v", err)
	}
	var payload map[string]json.RawMessage
	if err := json.Unmarshal(encoded, &payload); err != nil {
		t.Fatalf("unmarshal data: %v", err)
	}
	if got, want := sortedKeys(payload), []string{"firmware", "fix", "forceable", "node_hw", "reasons"}; !equalStrings(got, want) {
		t.Errorf("data keys = %v, want %v (json=%s)", got, want, encoded)
	}
	var reasons []string
	if err := json.Unmarshal(payload["reasons"], &reasons); err != nil {
		t.Fatalf("reasons: %v", err)
	}
	if !equalStrings(reasons, []string{GateHardwareUnknown}) {
		t.Errorf("reasons = %v, want [%s]", reasons, GateHardwareUnknown)
	}
	var forceable bool
	_ = json.Unmarshal(payload["forceable"], &forceable)
	if forceable {
		t.Error("hardware gate must not be forceable")
	}
	var nodeHW map[string]json.RawMessage
	if err := json.Unmarshal(payload["node_hw"], &nodeHW); err != nil {
		t.Fatalf("node_hw: %v", err)
	}
	if got, want := sortedKeys(nodeHW), []string{"chip", "flash_mb", "hw_source", "profile", "psram"}; !equalStrings(got, want) {
		t.Errorf("node_hw keys = %v, want %v", got, want)
	}
	var firmware map[string]json.RawMessage
	if err := json.Unmarshal(payload["firmware"], &firmware); err != nil {
		t.Fatalf("firmware: %v", err)
	}
	if got, want := sortedKeys(firmware), []string{"chip", "flash_mb", "model_key", "profile", "psram", "size_bytes", "version"}; !equalStrings(got, want) {
		t.Errorf("firmware keys = %v, want %v", got, want)
	}
	var fix string
	_ = json.Unmarshal(payload["fix"], &fix)
	if !strings.Contains(fix, "ehomectl node hw set --id F0F5BD02F35C --profile") {
		t.Errorf("fix = %q", fix)
	}
	if !strings.Contains(gateErr.Error(), GateHardwareUnknown) {
		t.Errorf("Error() = %q, want code", gateErr.Error())
	}
}

func TestCompatResultDataMatchesGateError(t *testing.T) {
	req := compatibleRequest()
	req.Firmware.Profile = "s3-n8"
	result := CheckCompat(req)
	fromResult, _ := json.Marshal(result.Data())
	fromError, _ := json.Marshal(result.GateError().Data())
	if string(fromResult) != string(fromError) {
		t.Errorf("Data() mismatch:\n result=%s\n error =%s", fromResult, fromError)
	}
}

func TestCompareVersion(t *testing.T) {
	cases := []struct {
		a, b string
		want int
	}{
		{"1.0.0", "1.0.0", 0},
		{"1.0.0", "1.0.1", -1},
		{"2.8.0", "2.7.9", 1},
		{"2.10.0", "2.9.9", 1},
		{"3", "2.9.9", 1},
		{"", "1.0.0", -1},
		{"", "", 0},
		{"2.8.0-beta", "2.8.0", 0},
	}
	for _, tc := range cases {
		if got := CompareVersion(tc.a, tc.b); got != tc.want {
			t.Errorf("CompareVersion(%q, %q) = %d, want %d", tc.a, tc.b, got, tc.want)
		}
	}
}

func sortedKeys(m map[string]json.RawMessage) []string {
	keys := make([]string, 0, len(m))
	for key := range m {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	return keys
}

func equalStrings(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
