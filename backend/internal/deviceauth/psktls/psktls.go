//go:build cgo

// Package psktls implements TLS 1.3 external PSK authentication with OpenSSL.
package psktls

/*
#cgo pkg-config: openssl
#cgo LDFLAGS: -lpthread
#include <stdlib.h>
#include "psk_openssl.h"
*/
import "C"

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"ehome/backend/internal/deviceauth"
)

// ciphersuites is the only TLS 1.3 suite offered: the firmware's mbedTLS 4.1
// build enables AES-GCM/SHA-256 (ChaCha20-Poly1305 is not compiled in), and
// external PSK in mbedTLS is bound to SHA-256.
const ciphersuites = "TLS_AES_128_GCM_SHA256"

const pollIn = 1
const pollOut = 2

// Authenticator is the psk strategy: TLS 1.3-only external PSK, no
// certificates and no session tickets.
type Authenticator struct {
	ctx      *C.psk_ctx
	keyCount int
}

// NewAuthenticator parses pskFile once and copies the keys into an immutable
// OpenSSL lookup table. Any parse/open failure is returned so startup fails
// closed; repeated identities/invalid lines are rejected by ParseKeys.
func NewAuthenticator(pskFile string) (*Authenticator, error) {
	keys, err := LoadKeyFile(pskFile)
	if err != nil {
		return nil, err
	}
	cs := C.CString(ciphersuites)
	defer C.free(unsafe.Pointer(cs))
	ctx := C.psk_ctx_new(cs)
	if ctx == nil {
		zeroKeys(keys)
		return nil, errors.New("psktls: create OpenSSL TLS 1.3 PSK context failed")
	}
	for id, key := range keys {
		cid := C.CString(id)
		rc := C.psk_ctx_add_key(ctx, cid, C.size_t(len(id)),
			(*C.uchar)(unsafe.Pointer(&key[0])), C.size_t(len(key)))
		C.free(unsafe.Pointer(cid))
		if rc != 0 {
			zeroKeys(keys)
			C.psk_ctx_free(ctx)
			return nil, errors.New("psktls: load PSK entry into OpenSSL context failed")
		}
	}
	n := len(keys)
	zeroKeys(keys)
	return &Authenticator{ctx: ctx, keyCount: n}, nil
}

func zeroKeys(keys map[string][]byte) {
	for _, k := range keys {
		for i := range k {
			k[i] = 0
		}
	}
}

// Mode returns ModePSK.
func (a *Authenticator) Mode() deviceauth.Mode { return deviceauth.ModePSK }

// KeyCount reports how many identities were loaded (for startup logging; no
// key material).
func (a *Authenticator) KeyCount() int {
	if a == nil {
		return 0
	}
	return a.keyCount
}

// Handshake runs the server side of the TLS 1.3 external PSK handshake on a
// duplicated socket fd, polling in short slices so ctx cancellation and the
// handshake deadline are honoured.
func (a *Authenticator) Handshake(ctx context.Context, raw net.Conn) (*deviceauth.Conn, error) {
	if a == nil || a.ctx == nil {
		return nil, errors.New("psktls: authenticator is not initialized")
	}
	sc, ok := raw.(syscall.Conn)
	if !ok {
		return nil, errors.New("psktls: connection does not expose a raw socket")
	}
	rawConn, err := sc.SyscallConn()
	if err != nil {
		return nil, fmt.Errorf("psktls: access socket: %w", err)
	}
	var dupfd C.int = -1
	var dupErr error
	if err := rawConn.Control(func(fd uintptr) {
		dupfd = C.psk_dup_fd(C.int(fd))
		if dupfd < 0 {
			dupErr = errors.New("psktls: dup socket failed")
		}
	}); err != nil {
		return nil, fmt.Errorf("psktls: access socket fd: %w", err)
	}
	if dupErr != nil {
		return nil, dupErr
	}
	cc := C.psk_conn_new(a.ctx, dupfd) // consumes dupfd even on failure
	if cc == nil {
		return nil, errors.New("psktls: create TLS connection failed")
	}
	conn := newSSLConn(raw, cc, int(dupfd))
	if err := conn.handshake(ctx); err != nil {
		conn.discardAfterHandshakeFailure()
		return nil, err
	}
	id := C.GoString(C.psk_conn_identity(cc))
	if id == "" {
		conn.discardAfterHandshakeFailure()
		return nil, errors.New("psktls: handshake completed without a PSK identity")
	}
	return deviceauth.NewConn(conn, deviceauth.AuthResult{
		Peer:          id,
		Authenticated: true,
		Method:        deviceauth.ModePSK,
	}), nil
}

// sslConn adapts an OpenSSL SSL object to net.Conn.
//
// OpenSSL calls are non-blocking and serialised by opMu; waiting happens
// outside that mutex via poll in short slices. Close marks the connection
// closed, shuts the socket down to wake any poller, waits for active
// operations to drain, and only then frees the SSL object and duplicated fd.
type sslConn struct {
	raw net.Conn
	c   *C.psk_conn
	fd  int

	opMu sync.Mutex

	stateMu sync.Mutex
	cond    *sync.Cond
	active  int
	closed  bool

	readMu  sync.Mutex
	writeMu sync.Mutex

	readDeadline  time.Time
	writeDeadline time.Time

	closeOnce sync.Once
	closeErr  error
}

func newSSLConn(raw net.Conn, c *C.psk_conn, fd int) *sslConn {
	s := &sslConn{raw: raw, c: c, fd: fd}
	s.cond = sync.NewCond(&s.stateMu)
	return s
}

func (s *sslConn) handshake(ctx context.Context) error {
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		s.opMu.Lock()
		r := C.psk_conn_accept(s.c)
		detail := ""
		if r == C.PSK_IO_ERROR {
			detail = s.lastErrorTextLocked()
		}
		s.opMu.Unlock()
		switch r {
		case C.PSK_IO_OK:
			return nil
		case C.PSK_IO_WANT_READ, C.PSK_IO_WANT_WRITE:
			events := C.int(pollIn)
			if r == C.PSK_IO_WANT_WRITE {
				events = C.int(pollOut)
			}
			if err := waitPollContext(ctx, s.fd, events); err != nil {
				return err
			}
		default:
			if detail != "" {
				return fmt.Errorf("psktls: handshake rejected: %s", detail)
			}
			return errors.New("psktls: handshake rejected")
		}
	}
}

// waitPollContext waits for socket readiness in 50 ms slices, checking ctx
// between slices so cancellation and deadlines are honoured promptly.
func waitPollContext(ctx context.Context, fd int, events C.int) error {
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		slice := 50 * time.Millisecond
		if dl, ok := ctx.Deadline(); ok {
			rem := time.Until(dl)
			if rem <= 0 {
				return context.DeadlineExceeded
			}
			if rem < slice {
				slice = rem
			}
		}
		ms := int(slice / time.Millisecond)
		if ms < 1 {
			ms = 1
		}
		r := C.psk_poll(C.int(fd), events, C.int(ms))
		if r < 0 {
			return errors.New("psktls: poll socket failed")
		}
		if r > 0 {
			return nil
		}
	}
}

func (s *sslConn) discardAfterHandshakeFailure() {
	s.opMu.Lock()
	if s.c != nil {
		C.psk_conn_free(s.c)
		s.c = nil
	}
	s.opMu.Unlock()
}

func (s *sslConn) lastErrorTextLocked() string {
	if s.c == nil {
		return "connection closed"
	}
	var buf [256]C.char
	C.psk_conn_last_err_text(s.c, &buf[0], C.size_t(len(buf)))
	text := C.GoString(&buf[0])
	code := uint64(C.psk_conn_last_err_code(s.c))
	if code != 0 {
		return fmt.Sprintf("%s (0x%X)", text, code)
	}
	return text
}

func (s *sslConn) enterOp() error {
	s.stateMu.Lock()
	defer s.stateMu.Unlock()
	if s.closed {
		return net.ErrClosed
	}
	s.active++
	return nil
}

func (s *sslConn) leaveOp() {
	s.stateMu.Lock()
	s.active--
	if s.active == 0 {
		s.cond.Broadcast()
	}
	s.stateMu.Unlock()
}

func (s *sslConn) checkClosed() error {
	s.stateMu.Lock()
	closed := s.closed
	s.stateMu.Unlock()
	if closed {
		return net.ErrClosed
	}
	return nil
}

func (s *sslConn) deadline(write bool) time.Time {
	s.stateMu.Lock()
	defer s.stateMu.Unlock()
	if write {
		return s.writeDeadline
	}
	return s.readDeadline
}

// waitIO polls until the socket is ready, the deadline expires, or Close is
// called. It runs outside opMu so Read and Write can interleave SSL calls.
func (s *sslConn) waitIO(write bool, events C.int) error {
	for {
		if err := s.checkClosed(); err != nil {
			return err
		}
		slice := 50 * time.Millisecond
		if dl := s.deadline(write); !dl.IsZero() {
			rem := time.Until(dl)
			if rem <= 0 {
				return os.ErrDeadlineExceeded
			}
			if rem < slice {
				slice = rem
			}
		}
		ms := int(slice / time.Millisecond)
		if ms < 1 {
			ms = 1
		}
		r := C.psk_poll(C.int(s.fd), events, C.int(ms))
		if r < 0 {
			return errors.New("psktls: poll socket failed")
		}
		if r > 0 {
			if err := s.checkClosed(); err != nil {
				return err
			}
			return nil
		}
	}
}

// Read reads decrypted bytes from the TLS stream.
func (s *sslConn) Read(b []byte) (int, error) {
	if len(b) == 0 {
		return 0, nil
	}
	if err := s.enterOp(); err != nil {
		return 0, err
	}
	defer s.leaveOp()
	s.readMu.Lock()
	defer s.readMu.Unlock()
	for {
		if err := s.checkClosed(); err != nil {
			return 0, err
		}
		if dl := s.deadline(false); !dl.IsZero() && !time.Now().Before(dl) {
			return 0, os.ErrDeadlineExceeded
		}
		s.opMu.Lock()
		n := C.psk_conn_read(s.c, unsafe.Pointer(&b[0]), C.size_t(len(b)))
		detail := ""
		if n == C.PSK_IO_ERROR {
			detail = s.lastErrorTextLocked()
		}
		s.opMu.Unlock()
		switch {
		case n > 0:
			return int(n), nil
		case n == 0:
			return 0, io.EOF
		case n == C.PSK_IO_ERROR:
			return 0, fmt.Errorf("psktls: read failed: %s", detail)
		}
		events := C.int(pollIn)
		if n == C.PSK_IO_WANT_WRITE {
			events = C.int(pollOut)
		}
		if err := s.waitIO(false, events); err != nil {
			return 0, err
		}
	}
}

// Write encrypts b; a timeout can return a partial count with an error, as
// net.Conn documents for deadlines.
func (s *sslConn) Write(b []byte) (int, error) {
	if len(b) == 0 {
		return 0, nil
	}
	if err := s.enterOp(); err != nil {
		return 0, err
	}
	defer s.leaveOp()
	s.writeMu.Lock()
	defer s.writeMu.Unlock()
	total := 0
	for total < len(b) {
		if err := s.checkClosed(); err != nil {
			return total, err
		}
		if dl := s.deadline(true); !dl.IsZero() && !time.Now().Before(dl) {
			return total, os.ErrDeadlineExceeded
		}
		s.opMu.Lock()
		n := C.psk_conn_write(s.c, unsafe.Pointer(&b[total]), C.size_t(len(b)-total))
		detail := ""
		if n == C.PSK_IO_ERROR {
			detail = s.lastErrorTextLocked()
		}
		s.opMu.Unlock()
		switch {
		case n > 0:
			total += int(n)
			continue
		case n == C.PSK_IO_ERROR:
			return total, fmt.Errorf("psktls: write failed: %s", detail)
		}
		events := C.int(pollIn)
		if n == C.PSK_IO_WANT_WRITE {
			events = C.int(pollOut)
		}
		if err := s.waitIO(true, events); err != nil {
			return total, err
		}
	}
	return total, nil
}

// Close is idempotent: it sends a best-effort close_notify, unblocks any
// waiter, frees the SSL object and duplicated fd, and closes the raw socket.
func (s *sslConn) Close() error {
	s.closeOnce.Do(func() {
		s.stateMu.Lock()
		s.closed = true
		s.stateMu.Unlock()
		C.psk_shutdown_fd(C.int(s.fd))
		s.stateMu.Lock()
		for s.active > 0 {
			s.cond.Wait()
		}
		s.stateMu.Unlock()
		s.opMu.Lock()
		if s.c != nil {
			C.psk_conn_shutdown(s.c)
			C.psk_conn_free(s.c)
			s.c = nil
		}
		s.opMu.Unlock()
		s.closeErr = s.raw.Close()
	})
	return s.closeErr
}

func (s *sslConn) LocalAddr() net.Addr  { return s.raw.LocalAddr() }
func (s *sslConn) RemoteAddr() net.Addr { return s.raw.RemoteAddr() }

func (s *sslConn) SetDeadline(t time.Time) error {
	s.stateMu.Lock()
	s.readDeadline = t
	s.writeDeadline = t
	s.stateMu.Unlock()
	return nil
}

func (s *sslConn) SetReadDeadline(t time.Time) error {
	s.stateMu.Lock()
	s.readDeadline = t
	s.stateMu.Unlock()
	return nil
}

func (s *sslConn) SetWriteDeadline(t time.Time) error {
	s.stateMu.Lock()
	s.writeDeadline = t
	s.stateMu.Unlock()
	return nil
}
