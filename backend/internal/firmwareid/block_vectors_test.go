package firmwareid

import (
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"testing"

	"ehome/backend/internal/deviceprofile"
)

type identityVectorCases struct {
	BlockSize      int   `json:"block_size"`
	ScanChunkSizes []int `json:"scan_chunk_sizes"`
	Cases          []struct {
		Kind     string `json:"kind"`
		File     string `json:"file"`
		Size     int64  `json:"size"`
		Expect   string `json:"expect"`
		Offset   int64  `json:"offset"`
		Identity *struct {
			FormatVersion int    `json:"format_version"`
			Flags         int    `json:"flags"`
			ChipID        uint16 `json:"chip_id"`
			Chip          string `json:"chip"`
			FlashMB       uint16 `json:"flash_mb"`
			PSRAM         bool   `json:"psram"`
			Profile       string `json:"profile"`
			Version       string `json:"version"`
		} `json:"identity"`
	} `json:"cases"`
}

// TestIdentityBlockGoldenVectors 消费 protocol/firmware-identity/vectors/cases.json
// （与本仓 ESP32/Python/TS 共用同一批黄金向量，§3.2）。
func TestIdentityBlockGoldenVectors(t *testing.T) {
	dir := filepath.Join("..", "..", "..", "protocol", "firmware-identity", "vectors")
	raw, err := os.ReadFile(filepath.Join(dir, "cases.json"))
	if err != nil {
		t.Fatalf("read cases.json: %v", err)
	}
	var vc identityVectorCases
	if err := json.Unmarshal(raw, &vc); err != nil {
		t.Fatalf("parse cases.json: %v", err)
	}
	if vc.BlockSize != IdentityBlockSize {
		t.Fatalf("cases block_size = %d, want %d", vc.BlockSize, IdentityBlockSize)
	}
	if len(vc.Cases) == 0 {
		t.Fatal("cases.json has no cases")
	}
	for _, tc := range vc.Cases {
		tc := tc
		t.Run(tc.Kind+"/"+tc.File, func(t *testing.T) {
			data, err := os.ReadFile(filepath.Join(dir, tc.File))
			if err != nil {
				t.Fatalf("read vector: %v", err)
			}
			if tc.Size != 0 && int64(len(data)) != tc.Size {
				t.Fatalf("vector size = %d, want %d", len(data), tc.Size)
			}
			switch tc.Kind {
			case "block":
				block, err := ParseIdentityBlock(data)
				switch tc.Expect {
				case "ok":
					if err != nil {
						t.Fatalf("ParseIdentityBlock: %v", err)
					}
					checkVectorIdentity(t, block, tc.Identity)
				case "identity_invalid":
					if err == nil {
						t.Fatal("expected identity_invalid, got ok")
					}
					if got := Code(err); got != CodeIdentityInvalid {
						t.Fatalf("code = %q, want %q (err: %v)", got, CodeIdentityInvalid, err)
					}
				default:
					t.Fatalf("unknown block expect %q", tc.Expect)
				}
			case "image":
				for _, chunk := range vc.ScanChunkSizes {
					chunk := chunk
					block, err := ScanIdentityBlock(&chunkReader{data: data, max: chunk})
					switch tc.Expect {
					case "ok":
						if err != nil {
							t.Fatalf("chunk=%d ScanIdentityBlock: %v", chunk, err)
						}
						if block.Offset != tc.Offset {
							t.Fatalf("chunk=%d offset = %d, want %d", chunk, block.Offset, tc.Offset)
						}
						checkVectorIdentity(t, block, tc.Identity)
					case "no_identity":
						if err == nil {
							t.Fatalf("chunk=%d expected no_identity, got ok", chunk)
						}
						if got := Code(err); got != CodeIdentityMissing {
							t.Fatalf("chunk=%d code = %q, want %q (err: %v)", chunk, got, CodeIdentityMissing, err)
						}
					case "identity_invalid":
						if err == nil {
							t.Fatalf("chunk=%d expected identity_invalid, got ok", chunk)
						}
						if got := Code(err); got != CodeIdentityInvalid {
							t.Fatalf("chunk=%d code = %q, want %q (err: %v)", chunk, got, CodeIdentityInvalid, err)
						}
					default:
						t.Fatalf("unknown image expect %q", tc.Expect)
					}
				}
				// Full byte slice scan must agree with upload path's reader scan.
				if _, err := ScanIdentityBlockBytes(data); err != nil && tc.Expect == "ok" {
					t.Fatalf("ScanIdentityBlockBytes: %v", err)
				}
			default:
				t.Fatalf("unknown vector kind %q", tc.Kind)
			}
		})
	}
}

func checkVectorIdentity(t *testing.T, block IdentityBlock, want *struct {
	FormatVersion int    `json:"format_version"`
	Flags         int    `json:"flags"`
	ChipID        uint16 `json:"chip_id"`
	Chip          string `json:"chip"`
	FlashMB       uint16 `json:"flash_mb"`
	PSRAM         bool   `json:"psram"`
	Profile       string `json:"profile"`
	Version       string `json:"version"`
}) {
	t.Helper()
	if want == nil {
		t.Fatal("ok vector has no identity expectation")
	}
	if int(block.FormatVersion) != want.FormatVersion || int(block.Flags) != want.Flags ||
		block.ChipID != want.ChipID || block.FlashMB != want.FlashMB || block.PSRAM != want.PSRAM ||
		block.Profile != want.Profile || block.Version != want.Version {
		t.Fatalf("block = %+v, want %+v", block, want)
	}
	chip, ok := deviceprofile.ChipByID(block.ChipID)
	if !ok || chip != want.Chip {
		t.Fatalf("chip for chip_id 0x%04X = %q/%v, want %q", block.ChipID, chip, ok, want.Chip)
	}
}

type chunkReader struct {
	data []byte
	off  int
	max  int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.off >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if r.max > 0 && n > r.max {
		n = r.max
	}
	if rem := len(r.data) - r.off; n > rem {
		n = rem
	}
	copy(p[:n], r.data[r.off:r.off+n])
	r.off += n
	return n, nil
}
