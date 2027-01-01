//go:build cgo

package psktls

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"sort"
	"sync"

	"ehome/backend/internal/deviceauth"
)

// ReloadableAuthenticator 包装一个可热切换的 PSK context。
//
// 每次 Handshake 先在读锁下取当前 keyState 并 retain，再在锁外执行握手；
// 切换时写锁下替换槽位并释放旧 owner 引用，旧 ctx 由最后一个在途握手释放，
// 从而避免热切换期间 UAF/泄漏。它实现 deviceauth.Authenticator。
type ReloadableAuthenticator struct {
	mu      sync.RWMutex
	current *keyState
}

// NewReloadableAuthenticator 接管 a 的 owner 引用（a 之后不可再 Close/使用）。
func NewReloadableAuthenticator(a *Authenticator) *ReloadableAuthenticator {
	r := &ReloadableAuthenticator{}
	if a != nil && a.state != nil {
		r.current = a.state
		a.state = nil // 所有权已转移
	}
	return r
}

// Mode returns ModePSK.
func (r *ReloadableAuthenticator) Mode() deviceauth.Mode { return deviceauth.ModePSK }

// KeyCount 返回当前认证器中的 identity 数量（不含密钥）。
func (r *ReloadableAuthenticator) KeyCount() int {
	if r == nil {
		return 0
	}
	r.mu.RLock()
	defer r.mu.RUnlock()
	if r.current == nil {
		return 0
	}
	return r.current.keyCount
}

// Handshake 对当前认证器执行 PSK 握手；在途握手持有 ctx 引用，不会被热切换打断。
func (r *ReloadableAuthenticator) Handshake(ctx context.Context, raw net.Conn) (*deviceauth.Conn, error) {
	if r == nil {
		return nil, errors.New("psktls: authenticator is not initialized")
	}
	r.mu.RLock()
	st := r.current
	if st == nil {
		r.mu.RUnlock()
		return nil, errors.New("psktls: authenticator is not initialized")
	}
	cctx, ok := st.retain()
	r.mu.RUnlock()
	if !ok {
		return nil, errors.New("psktls: authenticator is closed")
	}
	defer st.release()
	return handshakeWithCtx(ctx, raw, cctx)
}

// replace 接管新认证器并热切换；旧 ctx 等所有在途握手结束后再关闭。
func (r *ReloadableAuthenticator) replace(a *Authenticator) {
	if r == nil || a == nil || a.state == nil {
		return
	}
	st := a.state
	a.state = nil // 所有权已转移
	r.mu.Lock()
	old := r.current
	r.current = st
	r.mu.Unlock()
	if old != nil {
		old.close()
	}
}

// Close 释放当前 owner 引用；在途握手完成后才真正释放 C ctx。
func (r *ReloadableAuthenticator) Close() {
	if r == nil {
		return
	}
	r.mu.Lock()
	old := r.current
	r.current = nil
	r.mu.Unlock()
	if old != nil {
		old.close()
	}
}

// KeyManager 管理 link-psk.keys 的启动加载、按需生成、显式轮换与热切换。
//
//   - OpenKeyManager 仅在启动路径使用 allow-empty 解析；文件缺失/不可读/非法仍 fail-closed。
//   - EnsureKey 只增不改：已有 key 原样返回，不重写文件。
//   - RotateKey 显式强制生成新 key，原子写盘（临时文件+fsync+rename，0600）后热切换认证器。
//   - 写盘失败不会替换内存 key 与认证器（旧 key 继续可用）。
type KeyManager struct {
	path       string
	mu         sync.Mutex
	keys       map[string][]byte
	reloadable *ReloadableAuthenticator
	closed     bool
}

// OpenKeyManager 读取 key 文件并构造热切换认证器。空文件/仅注释合法（KeyCount=0），
// 后续由 EnsureKey 动态生成；缺失、不可读、格式非法返回错误，启动 fail-closed。
func OpenKeyManager(path string) (*KeyManager, error) {
	keys, err := LoadKeyFileAllowEmpty(path)
	if err != nil {
		return nil, err
	}
	auth, err := NewAuthenticatorFromKeys(keys)
	if err != nil {
		zeroKeys(keys)
		return nil, err
	}
	return &KeyManager{
		path:       path,
		keys:       keys,
		reloadable: NewReloadableAuthenticator(auth),
	}, nil
}

// Authenticator 返回可注入 transport 的热切换认证器（Close 后为 nil）。
func (k *KeyManager) Authenticator() *ReloadableAuthenticator {
	if k == nil {
		return nil
	}
	k.mu.Lock()
	defer k.mu.Unlock()
	return k.reloadable
}

// EnsureKey 返回 nodeID 的 32 字节 PSK（64 位小写 hex）。
// 已存在时原样返回（不生成、不写盘）；不存在时生成、原子落盘并热切换。
func (k *KeyManager) EnsureKey(nodeID string) (string, error) {
	if err := ValidateKeyIdentity(nodeID); err != nil {
		return "", fmt.Errorf("psktls: invalid node_id: %w", err)
	}
	if k == nil {
		return "", errors.New("psktls: key manager is not initialized")
	}
	k.mu.Lock()
	defer k.mu.Unlock()
	if k.closed {
		return "", errors.New("psktls: key manager is closed")
	}
	if key, ok := k.keys[nodeID]; ok {
		return hex.EncodeToString(key), nil
	}
	return k.generateAndStoreLocked(nodeID)
}

// RotateKey 强制为 nodeID 生成新 key（覆盖旧 key），原子落盘并热切换。
func (k *KeyManager) RotateKey(nodeID string) (string, error) {
	if err := ValidateKeyIdentity(nodeID); err != nil {
		return "", fmt.Errorf("psktls: invalid node_id: %w", err)
	}
	if k == nil {
		return "", errors.New("psktls: key manager is not initialized")
	}
	k.mu.Lock()
	defer k.mu.Unlock()
	if k.closed {
		return "", errors.New("psktls: key manager is closed")
	}
	return k.generateAndStoreLocked(nodeID)
}

func (k *KeyManager) generateAndStoreLocked(nodeID string) (string, error) {
	key := make([]byte, PSKLen)
	if _, err := rand.Read(key); err != nil {
		return "", fmt.Errorf("psktls: generate PSK: %w", err)
	}
	defer clear(key)
	newKeys := cloneKeysWith(k.keys, nodeID, key)
	auth, err := NewAuthenticatorFromKeys(newKeys)
	if err != nil {
		zeroKeys(newKeys)
		return "", err
	}
	if err := writeKeyFileAtomic(k.path, newKeys); err != nil {
		auth.Close()
		zeroKeys(newKeys)
		return "", fmt.Errorf("psktls: write psk file %q: %w", k.path, err)
	}
	oldKeys := k.keys
	k.keys = newKeys
	if oldKeys != nil && len(oldKeys) > 0 {
		zeroKeys(oldKeys)
	}
	if k.reloadable != nil {
		k.reloadable.replace(auth)
	} else {
		auth.Close()
	}
	return hex.EncodeToString(key), nil
}

// Close 释放 owner 引用并清零内存中的 key 副本；幂等。
func (k *KeyManager) Close() {
	if k == nil {
		return
	}
	k.mu.Lock()
	if k.closed {
		k.mu.Unlock()
		return
	}
	k.closed = true
	r := k.reloadable
	k.reloadable = nil
	if k.keys != nil {
		zeroKeys(k.keys)
		k.keys = nil
	}
	k.mu.Unlock()
	if r != nil {
		r.Close()
	}
}

// cloneKeysWith 深拷贝现有 key 集合并（可选）写入新条目；不修改源 map。
func cloneKeysWith(src map[string][]byte, nodeID string, key []byte) map[string][]byte {
	out := make(map[string][]byte, len(src)+1)
	for id, k := range src {
		cp := make([]byte, len(k))
		copy(cp, k)
		out[id] = cp
	}
	if nodeID != "" {
		cp := make([]byte, len(key))
		copy(cp, key)
		out[nodeID] = cp
	}
	return out
}

// writeKeyFileAtomic 把 key 集合写入同目录临时文件，fsync 后 rename 覆盖目标。
// 目标文件权限固定 0600；临时文件失败时清理，不留半写文件。
func writeKeyFileAtomic(path string, keys map[string][]byte) error {
	dir := filepath.Dir(path)
	tmp, err := os.CreateTemp(dir, ".link-psk.keys-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	ok := false
	defer func() {
		if !ok {
			_ = tmp.Close()
			_ = os.Remove(tmpName)
		}
	}()
	if err := tmp.Chmod(0o600); err != nil {
		return err
	}
	ids := make([]string, 0, len(keys))
	for id := range keys {
		ids = append(ids, id)
	}
	sort.Strings(ids)
	var buf bytes.Buffer
	for _, id := range ids {
		buf.WriteString(id)
		buf.WriteString("=")
		buf.WriteString(hex.EncodeToString(keys[id]))
		buf.WriteString("\n")
	}
	data := buf.Bytes()
	_, writeErr := tmp.Write(data)
	clear(data)
	if writeErr != nil {
		return writeErr
	}
	if err := tmp.Sync(); err != nil {
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		return err
	}
	ok = true
	// 尽力 fsync 目录，保证 rename 持久；不支持时忽略。
	if d, err := os.Open(dir); err == nil {
		_ = d.Sync()
		_ = d.Close()
	}
	return nil
}
