// Package deviceauth defines the authentication strategies for the
// device-facing transport.
//
// The transport only knows this interface: it accepts a raw TCP connection,
// hands it to an Authenticator for the handshake, and receives either an
// encrypted connection with an AuthResult or an error. It never imports
// crypto/tls, x509 or OpenSSL itself. The three strategies today are:
//
//   - psk  (default): TLS 1.3 external PSK through OpenSSL 3.x (internal/deviceauth/psktls);
//     the PSK identity is the node_id and is authenticated.
//   - tls:  server-only TLS via crypto/tls; the peer is NOT authenticated.
//     Identity comes from the first frame (self-reported) and is marked unauthenticated.
//   - mtls: server+client certificate TLS via crypto/tls; the client certificate
//     CN/SAN is the authenticated node_id.
package deviceauth

import (
	"context"
	"net"
)

// Mode selects how a device connection is authenticated.
type Mode string

const (
	// ModePSK uses TLS 1.3 external PSK; identity = node_id.
	ModePSK Mode = "psk"
	// ModeTLS uses a server certificate only; the device is not authenticated.
	ModeTLS Mode = "tls"
	// ModeMTLS requires and verifies a client certificate.
	ModeMTLS Mode = "mtls"
)

// Valid reports whether m is one of the supported authentication modes.
func (m Mode) Valid() bool {
	return m == ModePSK || m == ModeTLS || m == ModeMTLS
}

// AuthResult is the outcome of a successful handshake.
//
// Authenticated is true only for psk and mtls. ModeTLS is deliberately
// always {Peer: "", Authenticated: false, Method: ModeTLS}: any node id in
// that mode comes from the first protocol frame and must never be treated as
// verified identity.
type AuthResult struct {
	// Peer is the authenticated identity (psk: PSK identity; mtls: client
	// certificate node_id). Always empty for ModeTLS.
	Peer string
	// Authenticated is true only when the transport authenticated Peer.
	Authenticated bool
	// Method is the mode that produced this result.
	Method Mode
}

// Conn is an encrypted connection plus the authentication result.
type Conn struct {
	net.Conn
	auth AuthResult
}

// NewConn wraps an already-handshaken connection with its AuthResult.
func NewConn(conn net.Conn, auth AuthResult) *Conn {
	return &Conn{Conn: conn, auth: auth}
}

// Auth returns the authentication result of this connection.
func (c *Conn) Auth() AuthResult {
	return c.auth
}

// Authenticator performs the TLS handshake for one strategy.
type Authenticator interface {
	// Mode reports which authentication mode this strategy implements.
	Mode() Mode

	// Handshake completes the handshake on a freshly accepted plain TCP
	// connection. On failure it returns an error and the caller closes raw.
	// On success it returns an encrypted Conn carrying the AuthResult.
	// Implementations must honour ctx cancellation and any deadline it carries;
	// the caller also bounds the handshake via ctx.
	Handshake(ctx context.Context, raw net.Conn) (*Conn, error)
}
