package transport

import (
	"context"
	"crypto/tls"
	"errors"
	"net"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/deviceauth"
	"ehome/backend/pkg/protoframe"
)

func tlsTestIdentify(h protoframe.Header, payload []byte) (string, error) {
	if h.Type != 0x01 {
		return "", errors.New("first frame is not Hello")
	}
	if len(payload) == 0 {
		return "", errors.New("empty node_id")
	}
	return string(payload), nil
}

func dialTLSNoClientCert(t *testing.T, pki *testPKI, addr string) *tls.Conn {
	t.Helper()
	conn, err := tls.Dial("tcp", addr, &tls.Config{
		RootCAs:    pki.pool,
		ServerName: "localhost",
	})
	if err != nil {
		t.Fatalf("tls dial: %v", err)
	}
	t.Cleanup(func() { _ = conn.Close() })
	return conn
}

func TestTLSModeUnauthenticatedSession(t *testing.T) {
	pki := newPKI(t)
	connects := make(chan string, 4)
	disconnects := make(chan string, 4)
	srv, addr, sink := startServer(t, pki, Config{
		Authenticator: pki.authenticator(t, deviceauth.ModeTLS),
		Identify:      tlsTestIdentify,
		OnConnect:     func(nodeID string, _ string) { connects <- nodeID },
		OnDisconnect:  func(nodeID string, _ error) { disconnects <- nodeID },
	})

	conn := dialTLSNoClientCert(t, pki, addr)
	if _, err := conn.Write(buildFrame(t, 0x01, 1, []byte("node-tls"))); err != nil {
		t.Fatalf("write first frame: %v", err)
	}
	nodes, frames := waitFrames(t, sink, 1)
	if nodes[0] != "node-tls" || string(frames[0]) != "node-tls" {
		t.Fatalf("first frame dispatched as node=%q payload=%q", nodes[0], frames[0])
	}
	select {
	case node := <-connects:
		if node != "node-tls" {
			t.Fatalf("OnConnect node = %q", node)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("OnConnect not fired for tls-mode session")
	}
	sess, ok := srv.Registry().Get("node-tls")
	if !ok {
		t.Fatal("tls-mode session was not registered")
	}
	wantAuth := deviceauth.AuthResult{Peer: "", Authenticated: false, Method: deviceauth.ModeTLS}
	if got := sess.Auth(); got != wantAuth {
		t.Fatalf("Session.Auth() = %+v, want %+v", got, wantAuth)
	}
	if got := srv.UnauthenticatedCount(); got != 1 {
		t.Fatalf("UnauthenticatedCount = %d, want 1", got)
	}

	// A second frame must reuse the self-reported node_id; Identify is only
	// for the first frame (a non-Hello second frame is accepted here).
	if _, err := conn.Write(buildFrame(t, 0x03, 2, []byte("data"))); err != nil {
		t.Fatalf("write second frame: %v", err)
	}
	nodes, frames = waitFrames(t, sink, 2)
	if nodes[1] != "node-tls" || string(frames[1]) != "data" {
		t.Fatalf("second frame dispatched as node=%q payload=%q", nodes[1], frames[1])
	}

	_ = conn.Close()
	select {
	case node := <-disconnects:
		if node != "node-tls" {
			t.Fatalf("OnDisconnect node = %q", node)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("OnDisconnect not fired for tls-mode session")
	}
	if _, ok := srv.Registry().Get("node-tls"); ok {
		t.Fatal("session still registered after disconnect")
	}
}

func TestTLSModeRejectsInvalidFirstFrame(t *testing.T) {
	cases := []struct {
		name     string
		identify func(protoframe.Header, []byte) (string, error)
		frame    []byte
	}{
		{
			name:     "non-Hello first frame",
			identify: tlsTestIdentify,
			frame:    buildFrame(t, 0x03, 1, []byte("not-hello")),
		},
		{
			name: "Identify error",
			identify: func(protoframe.Header, []byte) (string, error) {
				return "", errors.New("identify rejected")
			},
			frame: buildFrame(t, 0x01, 1, []byte("node-bad")),
		},
		{
			name: "Identify empty node_id",
			identify: func(protoframe.Header, []byte) (string, error) {
				return "", nil
			},
			frame: buildFrame(t, 0x01, 1, []byte("node-empty")),
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			pki := newPKI(t)
			connects := make(chan string, 4)
			disconnects := make(chan string, 4)
			srv, addr, sink := startServer(t, pki, Config{
				Authenticator: pki.authenticator(t, deviceauth.ModeTLS),
				Identify:      tc.identify,
				OnConnect:     func(nodeID string, _ string) { connects <- nodeID },
				OnDisconnect:  func(nodeID string, _ error) { disconnects <- nodeID },
			})
			conn := dialTLSNoClientCert(t, pki, addr)
			if _, err := conn.Write(tc.frame); err != nil {
				t.Fatalf("write: %v", err)
			}
			assertConnClosed(t, conn, tc.name)
			time.Sleep(100 * time.Millisecond)
			if _, frames := sink.snapshot(); len(frames) != 0 {
				t.Fatalf("rejected first frame was dispatched: %d frames", len(frames))
			}
			select {
			case node := <-connects:
				t.Fatalf("rejected connection fired OnConnect for %q", node)
			default:
			}
			select {
			case node := <-disconnects:
				t.Fatalf("rejected connection fired OnDisconnect for %q", node)
			default:
			}
			if ids := srv.Registry().Nodes(); len(ids) != 0 {
				t.Fatalf("rejected connection registered sessions: %v", ids)
			}
			if got := srv.UnauthenticatedCount(); got != 0 {
				t.Fatalf("UnauthenticatedCount = %d, want 0", got)
			}
		})
	}
}

func TestTLSModeFirstFrameTimeoutClosesWithoutSession(t *testing.T) {
	pki := newPKI(t)
	connects := make(chan string, 4)
	srv, addr, _ := startServer(t, pki, Config{
		Authenticator:    pki.authenticator(t, deviceauth.ModeTLS),
		Identify:         tlsTestIdentify,
		HandshakeTimeout: 120 * time.Millisecond,
		OnConnect:        func(nodeID string, _ string) { connects <- nodeID },
	})
	conn := dialTLSNoClientCert(t, pki, addr)
	// Complete TLS handshake but send no first frame.
	assertConnClosed(t, conn, "first-frame timeout")
	select {
	case node := <-connects:
		t.Fatalf("timed-out connection fired OnConnect for %q", node)
	default:
	}
	if ids := srv.Registry().Nodes(); len(ids) != 0 {
		t.Fatalf("timed-out connection registered sessions: %v", ids)
	}
	if got := srv.UnauthenticatedCount(); got != 0 {
		t.Fatalf("UnauthenticatedCount = %d, want 0", got)
	}
}

// 回归：首帧窗口必须是绝对截止时间。逐字节慢速滴入时，若每次 Read 都重置
// now+HandshakeTimeout，连接会被无限续命；这里断言它仍在初始窗口后关闭。
func TestTLSModeFirstFrameDeadlineNotExtendedBySlowBytes(t *testing.T) {
	pki := newPKI(t)
	srv, addr, _ := startServer(t, pki, Config{
		Authenticator:    pki.authenticator(t, deviceauth.ModeTLS),
		Identify:         tlsTestIdentify,
		HandshakeTimeout: 150 * time.Millisecond,
	})
	conn := dialTLSNoClientCert(t, pki, addr)
	// 每 40ms 写一个字节，间隔远小于 HandshakeTimeout；不构成首帧。
	stop := time.Now().Add(700 * time.Millisecond)
	for time.Now().Before(stop) {
		if _, err := conn.Write([]byte{0xAA}); err != nil {
			break
		}
		time.Sleep(40 * time.Millisecond)
	}
	// 读超时必须明显小于 HandshakeTimeout：旧逻辑每次读都会把截止时间往后推，
	// 若客户端等得比 HandshakeTimeout 久，停止写入后服务端仍会关闭连接而误判通过。
	_ = conn.SetReadDeadline(time.Now().Add(40 * time.Millisecond))
	buf := make([]byte, 1)
	n, err := conn.Read(buf)
	if err == nil {
		t.Fatalf("connection still open after first-frame timeout (read %d bytes)", n)
	}
	var ne net.Error
	if errors.As(err, &ne) && ne.Timeout() {
		t.Fatalf("first-frame deadline was extended by slow bytes: %v", err)
	}
	if ids := srv.Registry().Nodes(); len(ids) != 0 {
		t.Fatalf("timed-out slow connection registered sessions: %v", ids)
	}
}

func TestTLSModeRequiresIdentify(t *testing.T) {
	pki := newPKI(t)
	_, err := New(Config{
		Addr:          "127.0.0.1:0",
		Authenticator: pki.authenticator(t, deviceauth.ModeTLS),
		OnFrame:       func(string, protoframe.Header, []byte) error { return nil },
	})
	if err == nil || !strings.Contains(err.Error(), "Identify") {
		t.Fatalf("New without Identify = %v, want error naming Identify", err)
	}
}

type fakeAuth struct {
	mode deviceauth.Mode
	res  deviceauth.AuthResult
}

func (f *fakeAuth) Mode() deviceauth.Mode { return f.mode }
func (f *fakeAuth) Handshake(ctx context.Context, raw net.Conn) (*deviceauth.Conn, error) {
	return deviceauth.NewConn(raw, f.res), nil
}

func TestAuthResultInvariantsFailClosed(t *testing.T) {
	cases := []struct {
		name string
		auth deviceauth.Authenticator
	}{
		{
			name: "psk unauthenticated result",
			auth: &fakeAuth{mode: deviceauth.ModePSK, res: deviceauth.AuthResult{
				Peer: "node-1", Authenticated: false, Method: deviceauth.ModePSK,
			}},
		},
		{
			name: "psk authenticated but empty peer",
			auth: &fakeAuth{mode: deviceauth.ModePSK, res: deviceauth.AuthResult{
				Peer: "", Authenticated: true, Method: deviceauth.ModePSK,
			}},
		},
		{
			name: "mtls authenticated but empty peer",
			auth: &fakeAuth{mode: deviceauth.ModeMTLS, res: deviceauth.AuthResult{
				Peer: "", Authenticated: true, Method: deviceauth.ModeMTLS,
			}},
		},
		{
			name: "tls claims authenticated peer",
			auth: &fakeAuth{mode: deviceauth.ModeTLS, res: deviceauth.AuthResult{
				Peer: "node-1", Authenticated: true, Method: deviceauth.ModeTLS,
			}},
		},
		{
			name: "tls carries peer without authentication",
			auth: &fakeAuth{mode: deviceauth.ModeTLS, res: deviceauth.AuthResult{
				Peer: "node-1", Authenticated: false, Method: deviceauth.ModeTLS,
			}},
		},
		{
			name: "method mismatch",
			auth: &fakeAuth{mode: deviceauth.ModePSK, res: deviceauth.AuthResult{
				Peer: "node-1", Authenticated: true, Method: deviceauth.ModeMTLS,
			}},
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			srv, err := New(Config{
				Addr:          "127.0.0.1:0",
				Authenticator: tc.auth,
				Identify:      tlsTestIdentify,
				OnFrame:       func(string, protoframe.Header, []byte) error { return nil },
			})
			if err != nil {
				t.Fatalf("New: %v", err)
			}
			if err := srv.Listen(); err != nil {
				t.Fatalf("Listen: %v", err)
			}
			ctx, cancel := context.WithCancel(context.Background())
			defer func() { cancel(); _ = srv.Close() }()
			go func() { _ = srv.Serve(ctx) }()

			conn, err := net.Dial("tcp", srv.Addr().String())
			if err != nil {
				t.Fatalf("dial: %v", err)
			}
			defer conn.Close()
			_ = conn.SetReadDeadline(time.Now().Add(2 * time.Second))
			buf := make([]byte, 1)
			n, err := conn.Read(buf)
			if err == nil || n > 0 {
				t.Fatalf("server kept connection open for invalid auth result (n=%d err=%v)", n, err)
			}
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				t.Fatalf("server did not close invalid auth connection: %v", err)
			}
			if ids := srv.Registry().Nodes(); len(ids) != 0 {
				t.Fatalf("invalid auth connection registered sessions: %v", ids)
			}
		})
	}
}

func TestUnknownAuthenticatorModeRejected(t *testing.T) {
	_, err := New(Config{
		Addr:          "127.0.0.1:0",
		Authenticator: &fakeAuth{mode: "bogus"},
		OnFrame:       func(string, protoframe.Header, []byte) error { return nil },
	})
	if err == nil || !strings.Contains(err.Error(), "mode") {
		t.Fatalf("New with unknown mode = %v, want mode error", err)
	}
}
