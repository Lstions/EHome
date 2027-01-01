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

func TestParseKeysAllowEmpty(t *testing.T) {
	for _, data := range []string{"", "\n", "# only comments\n  # indented\n"} {
		keys, err := ParseKeysAllowEmpty([]byte(data))
		if err != nil {
			t.Fatalf("ParseKeysAllowEmpty(%q): %v", data, err)
		}
		if len(keys) != 0 {
			t.Fatalf("ParseKeysAllowEmpty(%q) got %d keys, want 0", data, len(keys))
		}
	}
	// 严格版语义保持不变：空文件仍必须报错。
	if _, err := ParseKeys(nil); err == nil {
		t.Fatal("ParseKeys accepted an empty file")
	}
	// 非空内容仍逐行严格校验；非法行不得被 allow-empty 放宽。
	if _, err := ParseKeysAllowEmpty([]byte("node-1=abcd\n")); err == nil {
		t.Fatal("ParseKeysAllowEmpty accepted a malformed key")
	}
}

func TestLoadKeyFileAllowEmpty(t *testing.T) {
	dir := t.TempDir()
	if _, err := LoadKeyFileAllowEmpty(filepath.Join(dir, "missing.keys")); err == nil {
		t.Fatal("missing key file accepted by LoadKeyFileAllowEmpty")
	}
	empty := filepath.Join(dir, "empty.keys")
	if err := os.WriteFile(empty, []byte("# 新部署尚无 PSK\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	keys, err := LoadKeyFileAllowEmpty(empty)
	if err != nil {
		t.Fatalf("LoadKeyFileAllowEmpty: %v", err)
	}
	if len(keys) != 0 {
		t.Fatalf("got %d keys, want 0", len(keys))
	}
	bad := filepath.Join(dir, "bad.keys")
	secret := "not-a-valid-key-value"
	if err := os.WriteFile(bad, []byte("node-1="+secret+"00\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := LoadKeyFileAllowEmpty(bad); err == nil {
		t.Fatal("malformed key file accepted by LoadKeyFileAllowEmpty")
	} else if strings.Contains(err.Error(), secret) {
		t.Fatalf("error leaks key material: %v", err)
	}
}

func TestValidateKeyIdentity(t *testing.T) {
	valid := []string{"F0F5BD02DD84", "node-1", "a", strings.Repeat("a", 32)}
	for _, id := range valid {
		if err := ValidateKeyIdentity(id); err != nil {
			t.Errorf("ValidateKeyIdentity(%q) = %v, want nil", id, err)
		}
	}
	invalid := []string{"", "a b", " a", "a\n", "a=b", "#a", "a#b", strings.Repeat("a", 33), "\x7f"}
	for _, id := range invalid {
		if err := ValidateKeyIdentity(id); err == nil {
			t.Errorf("ValidateKeyIdentity(%q) accepted invalid identity", id)
		}
	}
}
