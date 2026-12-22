package firmwarepkg

import (
	"archive/zip"
	"testing"

	"ehome/backend/internal/firmwareid"
)

// TestOpen_ValidationOrder 钉住上传 18 步中包校验的先后顺序：
// 步骤 3（条目/结构）→ 步骤 4（清单格式版本）→ 步骤 5（体积/压缩比上限）。
func TestOpen_ValidationOrder(t *testing.T) {
	bomb := make([]byte, 200<<10)
	manifest := testManifest("ehome_collector.bin", bomb, false, "c6-n8")

	t.Run("unsupported manifest version beats compression ratio bomb", func(t *testing.T) {
		m := *manifest
		m.FormatVersion = FormatVersion + 1
		_, err := openTestPackage(t, testPackageSpec{
			Artifact:         bomb,
			ArtifactMethod:   zip.Deflate,
			OverrideManifest: marshalTestManifest(t, &m),
		}, DefaultLimits())
		if got := firmwareid.Code(err); got != CodePkgUnsupported {
			t.Fatalf("code = %q, want %q (err: %v)", got, CodePkgUnsupported, err)
		}
	})

	t.Run("entry structure beats unsupported manifest version", func(t *testing.T) {
		m := *manifest
		m.FormatVersion = FormatVersion + 1
		_, err := openTestPackage(t, testPackageSpec{
			Artifact:         []byte("artifact"),
			OverrideManifest: marshalTestManifest(t, &m),
			ExtraEntries:     []pkgEntry{{Name: "extra.txt", Data: []byte("x"), Method: zip.Store}},
		}, DefaultLimits())
		if got := firmwareid.Code(err); got != CodePkgInvalid {
			t.Fatalf("code = %q, want %q (err: %v)", got, CodePkgInvalid, err)
		}
	})
}
