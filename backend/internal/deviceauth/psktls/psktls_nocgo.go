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

// Mode returns ModePSK.
func (a *Authenticator) Mode() deviceauth.Mode { return deviceauth.ModePSK }

// KeyCount reports zero keys in the non-cgo stub.
func (a *Authenticator) KeyCount() int { return 0 }

// Handshake always fails closed without cgo.
func (a *Authenticator) Handshake(ctx context.Context, raw net.Conn) (*deviceauth.Conn, error) {
	return nil, errNoCGO
}
