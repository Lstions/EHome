package psktls

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func dummyHex(b byte) string {
	const digits = "0123456789abcdef"
	out := make([]byte, 64)
	for i := range out {
		if i%2 == 0 {
			out[i] = digits[b>>4]
		} else {
			out[i] = digits[b&0x0f]
		}
	}
	return string(out)
}

func TestParseKeysValid(t *testing.T) {
	data := "# comment\n" +
		"\n" +
		"DD84=" + dummyHex(0xAB) + "\n" +
		"  # indented comment\n" +
		"node-2=" + strings.ToUpper(dummyHex(0xCD)) + "\r\n"
	keys, err := ParseKeys([]byte(data))
	if err != nil {
		t.Fatalf("ParseKeys: %v", err)
	}
	if len(keys) != 2 {
		t.Fatalf("got %d keys, want 2", len(keys))
	}
	for _, id := range []string{"DD84", "node-2"} {
		if len(keys[id]) != PSKLen {
			t.Fatalf("%s key len = %d, want %d", id, len(keys[id]), PSKLen)
		}
	}
}

func TestParseKeysRejectsInvalid(t *testing.T) {
	validKey := dummyHex(0x11)
	cases := []struct {
		name string
		data string
	}{
		{"empty", ""},
		{"comments only", "# nothing\n\n"},
		{"missing equals", "DD84 " + validKey + "\n"},
		{"empty identity", "=" + validKey + "\n"},
		{"identity with space", "DD 84=" + validKey + "\n"},
		{"identity too long", strings.Repeat("a", 65) + "=" + validKey + "\n"},
		{"key too short", "DD84=" + validKey[:62] + "\n"},
		{"key too long", "DD84=" + validKey + "0\n"},
		{"key non hex", "DD84=" + strings.Repeat("z", 64) + "\n"},
		{"trailing space", "DD84=" + validKey + " \n"},
		{"duplicate identity", "DD84=" + validKey + "\nDD84=" + dummyHex(0x22) + "\n"},
		{"blank key", "DD84=\n"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := ParseKeys([]byte(tc.data)); err == nil {
				t.Fatal("invalid key data accepted")
			}
		})
	}
}

func TestParseKeysErrorHasNoKeyMaterial(t *testing.T) {
	secret := "not-a-valid-key-value"
	_, err := ParseKeys([]byte("DD84=" + secret + "00\n"))
	if err == nil {
		t.Fatal("over-long key accepted")
	}
	if strings.Contains(err.Error(), secret) {
		t.Fatalf("error leaks key material: %v", err)
	}
}

func TestLoadKeyFile(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "link-psk.keys")
	if _, err := LoadKeyFile(fieldpath(dir, "missing.keys")); err == nil {
		t.Fatal("missing key file accepted")
	}
	if err := os.WriteFile(path, []byte("node-1="+dummyHex(0x33)+"\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	keys, err := LoadKeyFile(path)
	if err != nil {
		t.Fatalf("LoadKeyFile: %v", err)
	}
	if len(keys) != 1 || len(keys["node-1"]) != PSKLen {
		t.Fatalf("unexpected keys: %d", len(keys))
	}
	if err := os.WriteFile(path, []byte("\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := LoadKeyFile(path); err == nil {
		t.Fatal("empty key file accepted")
	}
}

func fieldpath(parts ...string) string { return filepath.Join(parts...) }
