//go:build cgo

package psktls

import (
	"context"
	"encoding/hex"
	"errors"
	"io"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"ehome/backend/internal/deviceauth"
)

func startAuthServer(t *testing.T, auth deviceauth.Authenticator) (string, <-chan acceptResult) {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	t.Cleanup(func() { _ = ln.Close() })
	results := make(chan acceptResult, 64)
	go func() {
		for {
			raw, err := ln.Accept()
			if err != nil {
				return
			}
			go func(raw net.Conn) {
				ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
				defer cancel()
				c, err := auth.Handshake(ctx, raw)
				if err != nil {
					_ = raw.Close()
					results <- acceptResult{err: err}
					return
				}
				results <- acceptResult{conn: c}
			}(raw)
		}
	}()
	return ln.Addr().String(), results
}

func waitClient(t *testing.T, ch <-chan clientResult, want string) {
	t.Helper()
	select {
	case cr := <-ch:
		if want != "" && !strings.Contains(cr.out, want) {
			t.Fatalf("openssl client output %q does not contain %q (err=%v)", cr.out, want, cr.err)
		}
	case <-time.After(6 * time.Second):
		t.Fatal("openssl client did not exit")
	}
}

func assertHandshakeOK(t *testing.T, addr string, results <-chan acceptResult, keyHex, identity string) {
	t.Helper()
	client := startOpenSSLClient(t, addr, sclientPSKFlags(keyHex, identity), "ping")
	r := waitResult(t, results, 5*time.Second)
	if r.err != nil {
		t.Fatalf("handshake for %s failed: %v", identity, r.err)
	}
	if r.conn.Auth().Peer != identity || !r.conn.Auth().Authenticated {
		t.Fatalf("AuthResult = %+v, want authenticated %s", r.conn.Auth(), identity)
	}
	buf := make([]byte, 4)
	if _, err := io.ReadFull(r.conn, buf); err != nil {
		t.Fatalf("server read: %v", err)
	}
	if string(buf) != "ping" {
		t.Fatalf("server read %q, want ping", buf)
	}
	if _, err := r.conn.Write([]byte("pong")); err != nil {
		t.Fatalf("server write: %v", err)
	}
	_ = r.conn.Close()
	waitClient(t, client, "pong")
}

func assertHandshakeRejected(t *testing.T, addr string, results <-chan acceptResult, keyHex, identity string) {
	t.Helper()
	client := startOpenSSLClient(t, addr, sclientPSKFlags(keyHex, identity), "")
	r := waitResult(t, results, 5*time.Second)
	if r.err == nil {
		_ = r.conn.Close()
		t.Fatalf("handshake for %s unexpectedly succeeded", identity)
	}
	if errors.Is(r.err, context.DeadlineExceeded) || strings.Contains(r.err.Error(), "deadline exceeded") {
		t.Fatalf("handshake timed out instead of being rejected: %v", r.err)
	}
	waitClient(t, client, "")
}

func writeEmptyKeyFile(t *testing.T, content string) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "link-psk.keys")
	if err := os.WriteFile(path, []byte(content), 0o600); err != nil {
		t.Fatal(err)
	}
	return path
}

func TestKeyManagerEmptyFileStartupAndEnsureKey(t *testing.T) {
	path := writeEmptyKeyFile(t, "# 新部署：空文件允许动态生成 PSK\n\n")
	km, err := OpenKeyManager(path)
	if err != nil {
		t.Fatalf("OpenKeyManager(empty file): %v", err)
	}
	defer km.Close()
	if got := km.Authenticator().KeyCount(); got != 0 {
		t.Fatalf("KeyCount = %d, want 0", got)
	}

	keyHex, err := km.EnsureKey("node-a")
	if err != nil {
		t.Fatalf("EnsureKey: %v", err)
	}
	if len(keyHex) != PSKLen*2 {
		t.Fatalf("key hex len = %d, want %d", len(keyHex), PSKLen*2)
	}
	if _, err := hex.DecodeString(keyHex); err != nil {
		t.Fatalf("key is not hex: %v", err)
	}
	if got := km.Authenticator().KeyCount(); got != 1 {
		t.Fatalf("KeyCount after EnsureKey = %d, want 1", got)
	}
	// 文件权限必须 0600，且内容可被严格 ParseKeys 读回。
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if perm := info.Mode().Perm(); perm != 0o600 {
		t.Fatalf("key file mode = %o, want 600", perm)
	}
	stored, err := LoadKeyFile(path)
	if err != nil {
		t.Fatalf("LoadKeyFile after EnsureKey: %v", err)
	}
	if hex.EncodeToString(stored["node-a"]) != keyHex {
		t.Fatal("stored key does not match EnsureKey result")
	}

	// EnsureKey 只增不改：重复调用原样返回，不重写文件。
	before, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	again, err := km.EnsureKey("node-a")
	if err != nil {
		t.Fatalf("EnsureKey(existing): %v", err)
	}
	if again != keyHex {
		t.Fatalf("EnsureKey changed existing key: %s -> %s", keyHex, again)
	}
	after, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if string(before) != string(after) {
		t.Fatal("EnsureKey rewrote the file for an existing key")
	}

	// 新增第二个 identity 不得丢已有条目。
	keyB, err := km.EnsureKey("node-b")
	if err != nil {
		t.Fatalf("EnsureKey(node-b): %v", err)
	}
	stored, err = LoadKeyFile(path)
	if err != nil {
		t.Fatalf("LoadKeyFile after second EnsureKey: %v", err)
	}
	if len(stored) != 2 || hex.EncodeToString(stored["node-a"]) != keyHex || hex.EncodeToString(stored["node-b"]) != keyB {
		t.Fatalf("unexpected key file contents: %d entries", len(stored))
	}

	// 生成后的 key 立即可用于热切换后的认证器握手。
	addr, results := startAuthServer(t, km.Authenticator())
	assertHandshakeOK(t, addr, results, keyHex, "node-a")
	assertHandshakeOK(t, addr, results, keyB, "node-b")
}

func TestKeyManagerOpenRejectsMissingAndMalformed(t *testing.T) {
	dir := t.TempDir()
	if _, err := OpenKeyManager(filepath.Join(dir, "missing.keys")); err == nil {
		t.Fatal("missing key file accepted")
	}
	bad := filepath.Join(dir, "bad.keys")
	secret := "not-a-valid-key-value"
	if err := os.WriteFile(bad, []byte("node-1="+secret+"00\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenKeyManager(bad); err == nil {
		t.Fatal("malformed key file accepted")
	} else if strings.Contains(err.Error(), secret) {
		t.Fatalf("error leaks key material: %v", err)
	}
}

func TestKeyManagerRotateKeyHotReloadPreservesOtherEntries(t *testing.T) {
	keyA := testKeyHex(0x11)
	keyB := testKeyHex(0x22)
	path := writeEmptyKeyFile(t, "node-a="+keyA+"\nnode-b="+keyB+"\n")
	km, err := OpenKeyManager(path)
	if err != nil {
		t.Fatalf("OpenKeyManager: %v", err)
	}
	defer km.Close()
	addr, results := startAuthServer(t, km.Authenticator())
	assertHandshakeOK(t, addr, results, keyA, "node-a")

	rotated, err := km.RotateKey("node-a")
	if err != nil {
		t.Fatalf("RotateKey: %v", err)
	}
	if rotated == keyA || len(rotated) != PSKLen*2 {
		t.Fatalf("RotateKey returned invalid/unchanged key (len=%d)", len(rotated))
	}
	// 其他节点条目保留，旧 key 被替换。
	stored, err := LoadKeyFile(path)
	if err != nil {
		t.Fatalf("LoadKeyFile: %v", err)
	}
	if hex.EncodeToString(stored["node-a"]) != rotated {
		t.Fatal("rotated key not persisted for node-a")
	}
	if hex.EncodeToString(stored["node-b"]) != keyB {
		t.Fatal("RotateKey dropped or changed another node's key")
	}
	// 热切换：新 key 可握手，旧 key 被拒绝，其他节点不受影响。
	assertHandshakeOK(t, addr, results, rotated, "node-a")
	assertHandshakeRejected(t, addr, results, keyA, "node-a")
	assertHandshakeOK(t, addr, results, keyB, "node-b")

	// 轮换 node-b 不改变 node-a 的已轮换 key。
	rotatedB, err := km.RotateKey("node-b")
	if err != nil {
		t.Fatalf("RotateKey(node-b): %v", err)
	}
	stored, err = LoadKeyFile(path)
	if err != nil {
		t.Fatalf("LoadKeyFile: %v", err)
	}
	if hex.EncodeToString(stored["node-a"]) != rotated || hex.EncodeToString(stored["node-b"]) != rotatedB {
		t.Fatal("second rotation did not preserve/update expected entries")
	}
}

func TestKeyManagerWriteFailureKeepsOldKeyAndAuthenticator(t *testing.T) {
	keyA := testKeyHex(0x33)
	path := writeEmptyKeyFile(t, "node-a="+keyA+"\n")
	km, err := OpenKeyManager(path)
	if err != nil {
		t.Fatalf("OpenKeyManager: %v", err)
	}
	defer km.Close()
	// 删除所在目录让后续原子写（临时文件创建）失败；已有内存/认证器不得被替换。
	if err := os.RemoveAll(filepath.Dir(path)); err != nil {
		t.Fatal(err)
	}
	if _, err := km.RotateKey("node-a"); err == nil {
		t.Fatal("RotateKey succeeded although the key directory is gone")
	}
	if _, err := km.EnsureKey("node-b"); err == nil {
		t.Fatal("EnsureKey succeeded although the key directory is gone")
	}
	got, err := km.EnsureKey("node-a")
	if err != nil {
		t.Fatalf("EnsureKey(node-a) after failed write: %v", err)
	}
	if got != keyA {
		t.Fatalf("memory key was replaced by a failed write: %s != %s", got, keyA)
	}
	addr, results := startAuthServer(t, km.Authenticator())
	assertHandshakeOK(t, addr, results, keyA, "node-a")
}

func TestKeyManagerInvalidNodeIDRejected(t *testing.T) {
	path := writeEmptyKeyFile(t, "")
	km, err := OpenKeyManager(path)
	if err != nil {
		t.Fatalf("OpenKeyManager: %v", err)
	}
	defer km.Close()
	for _, id := range []string{"", "a b", "a=b", "#a", "a\n", strings.Repeat("a", 33)} {
		if _, err := km.EnsureKey(id); err == nil {
			t.Errorf("EnsureKey(%q) accepted invalid node_id", id)
		}
		if _, err := km.RotateKey(id); err == nil {
			t.Errorf("RotateKey(%q) accepted invalid node_id", id)
		}
	}
	if size, err := os.Stat(path); err != nil {
		t.Fatal(err)
	} else if size.Size() != 0 {
		t.Fatalf("invalid node_id wrote to key file (size=%d)", size.Size())
	}
}

func TestKeyManagerCloseIsIdempotentAndFailsClosed(t *testing.T) {
	path := writeEmptyKeyFile(t, "")
	km, err := OpenKeyManager(path)
	if err != nil {
		t.Fatalf("OpenKeyManager: %v", err)
	}
	if _, err := km.EnsureKey("node-a"); err != nil {
		t.Fatalf("EnsureKey: %v", err)
	}
	auth := km.Authenticator()
	km.Close()
	km.Close()
	if km.Authenticator() != nil {
		t.Fatal("Authenticator() non-nil after Close")
	}
	if _, err := km.EnsureKey("node-b"); err == nil {
		t.Fatal("EnsureKey succeeded after Close")
	}
	c1, c2 := net.Pipe()
	defer c1.Close()
	defer c2.Close()
	if _, err := auth.Handshake(context.Background(), c1); err == nil {
		t.Fatal("Handshake on closed authenticator succeeded")
	}
}

func TestKeyManagerConcurrentEnsureAndRotateDuringHandshake(t *testing.T) {
	keyB := testKeyHex(0x55)
	path := writeEmptyKeyFile(t, "node-b="+keyB+"\n")
	km, err := OpenKeyManager(path)
	if err != nil {
		t.Fatalf("OpenKeyManager: %v", err)
	}
	defer km.Close()

	// 并发 EnsureKey 同一 node：串行化后只生成一个 key，所有调用返回一致。
	const ensureN = 8
	keys := make([]string, ensureN)
	errs := make([]error, ensureN)
	var wg sync.WaitGroup
	for i := 0; i < ensureN; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			keys[i], errs[i] = km.EnsureKey("node-concurrent")
		}(i)
	}
	wg.Wait()
	for i := 0; i < ensureN; i++ {
		if errs[i] != nil {
			t.Fatalf("concurrent EnsureKey[%d]: %v", i, errs[i])
		}
		if keys[i] != keys[0] {
			t.Fatalf("concurrent EnsureKey returned different keys: %s vs %s", keys[i], keys[0])
		}
	}

	addr, results := startAuthServer(t, km.Authenticator())
	// 先在途握持一个阻塞的旧 ctx 握手：客户端连上但不发 ClientHello。
	stalled, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	time.Sleep(80 * time.Millisecond)

	// 并发轮换 node-a 与多个 node-b 握手：热切换不得阻塞在途握手或破坏其他 identity。
	var clients []<-chan clientResult
	for i := 0; i < 4; i++ {
		clients = append(clients, startOpenSSLClient(t, addr, sclientPSKFlags(keyB, "node-b"), "ping"))
	}
	handled := make(chan error, 4)
	go func() {
		for i := 0; i < 4; i++ {
			select {
			case r := <-results:
				if r.err != nil {
					handled <- r.err
					continue
				}
				if r.conn.Auth().Peer != "node-b" {
					handled <- errors.New("unexpected peer " + r.conn.Auth().Peer)
					_ = r.conn.Close()
					continue
				}
				buf := make([]byte, 4)
				if _, err := io.ReadFull(r.conn, buf); err != nil {
					handled <- err
					_ = r.conn.Close()
					continue
				}
				_, _ = r.conn.Write([]byte("pong"))
				_ = r.conn.Close()
				handled <- nil
			case <-time.After(8 * time.Second):
				handled <- errors.New("timed out waiting for node-b handshake")
			}
		}
	}()
	lastKeyA := ""
	for i := 0; i < 10; i++ {
		keyA, rerr := km.RotateKey("node-a")
		if rerr != nil {
			t.Fatalf("RotateKey[%d]: %v", i, rerr)
		}
		lastKeyA = keyA
	}
	for i := 0; i < 4; i++ {
		if herr := <-handled; herr != nil {
			t.Fatalf("node-b handshake during rotation failed: %v", herr)
		}
	}
	for _, ch := range clients {
		select {
		case cr := <-ch:
			if !strings.Contains(cr.out, "pong") {
				t.Fatalf("node-b client failed during rotation: out=%q err=%v", cr.out, cr.err)
			}
		case <-time.After(8 * time.Second):
			t.Fatal("node-b client did not exit during rotation")
		}
	}
	// 结束阻塞握手：RotateKey 期间旧 ctx 仍被在途握手持有，结束才释放。
	_ = stalled.Close()
	_ = waitResult(t, results, 3*time.Second)

	// 最新 node-a key 生效。
	assertHandshakeOK(t, addr, results, lastKeyA, "node-a")
}

func TestNewAuthenticatorFromKeysDoesNotModifyCallerMap(t *testing.T) {
	key := make([]byte, PSKLen)
	for i := range key {
		key[i] = 0xAB
	}
	keys := map[string][]byte{"node-a": key}
	auth, err := NewAuthenticatorFromKeys(keys)
	if err != nil {
		t.Fatalf("NewAuthenticatorFromKeys: %v", err)
	}
	defer auth.Close()
	if len(keys) != 1 || len(keys["node-a"]) != PSKLen {
		t.Fatal("NewAuthenticatorFromKeys modified the caller map")
	}
	for i, b := range keys["node-a"] {
		if b != 0xAB {
			t.Fatalf("NewAuthenticatorFromKeys zeroed caller key at byte %d", i)
		}
	}
	if auth.KeyCount() != 1 {
		t.Fatalf("KeyCount = %d, want 1", auth.KeyCount())
	}
}
