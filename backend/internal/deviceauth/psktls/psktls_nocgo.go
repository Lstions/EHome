//go:build !cgo

// Package psktls implements TLS 1.3 external PSK authentication with OpenSSL.
//
// Without cgo the PSK strategy cannot run; this stub keeps non-cgo builds
// compiling (transport/deviceauth stay pure Go) while startup of auth_mode=psk
// fails closed with a clear error.
package psktls

import (
	"context"
	"errors"
	"net"

	"ehome/backend/internal/deviceauth"
)

var errNoCGO = errors.New("psktls: PSK authenticator requires cgo/OpenSSL (rebuild with CGO_ENABLED=1)")

// Authenticator is unavailable without cgo.
type Authenticator struct{}

// NewAuthenticator fails closed when cgo is disabled.
func NewAuthenticator(pskFile string) (*Authenticator, error) {
	return nil, errNoCGO
}

// NewAuthenticatorFromKeys fails closed when cgo is disabled.
func NewAuthenticatorFromKeys(keys map[string][]byte) (*Authenticator, error) {
	return nil, errNoCGO
}

// Close is a no-op for the unavailable stub.
func (a *Authenticator) Close() {}

// Mode returns ModePSK.
func (a *Authenticator) Mode() deviceauth.Mode { return deviceauth.ModePSK }

// KeyCount reports zero keys in the non-cgo stub.
func (a *Authenticator) KeyCount() int { return 0 }

// Handshake always fails closed without cgo.
func (a *Authenticator) Handshake(ctx context.Context, raw net.Conn) (*deviceauth.Conn, error) {
	return nil, errNoCGO
}

// ReloadableAuthenticator is unavailable without cgo; it still implements
// deviceauth.Authenticator so non-cgo builds compile and fail closed at handshake.
type ReloadableAuthenticator struct{}

// NewReloadableAuthenticator returns a stub that fails every handshake.
func NewReloadableAuthenticator(a *Authenticator) *ReloadableAuthenticator {
	return &ReloadableAuthenticator{}
}

// Mode returns ModePSK.
func (r *ReloadableAuthenticator) Mode() deviceauth.Mode { return deviceauth.ModePSK }

// KeyCount reports zero keys in the non-cgo stub.
func (r *ReloadableAuthenticator) KeyCount() int { return 0 }

// Handshake always fails closed without cgo.
func (r *ReloadableAuthenticator) Handshake(ctx context.Context, raw net.Conn) (*deviceauth.Conn, error) {
	return nil, errNoCGO
}

// Close is a no-op for the unavailable stub.
func (r *ReloadableAuthenticator) Close() {}

// KeyManager is unavailable without cgo; opening fails closed so auth_mode=psk
// refuses to start instead of silently accepting no devices.
type KeyManager struct{}

// OpenKeyManager fails closed when cgo is disabled.
func OpenKeyManager(path string) (*KeyManager, error) {
	return nil, errNoCGO
}

// Authenticator returns nil in the non-cgo stub.
func (k *KeyManager) Authenticator() *ReloadableAuthenticator { return nil }

// EnsureKey fails closed when cgo is disabled.
func (k *KeyManager) EnsureKey(nodeID string) (string, error) { return "", errNoCGO }

// RotateKey fails closed when cgo is disabled.
func (k *KeyManager) RotateKey(nodeID string) (string, error) { return "", errNoCGO }

// Close is a no-op for the unavailable stub.
func (k *KeyManager) Close() {}
