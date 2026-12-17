package transport

import (
	"testing"
	"time"
)

// session_replacement_test.go -- session ownership rules around reconnects and
// CERT_PUSH trial connects.
//
// Firmware evidence (2026-12-17): device_link_try_connect_with opens a SECOND
// mTLS connection with the same node certificate, completes the TLS handshake,
// and closes it without sending Hello. The old server registered that
// connection immediately, Closed the original main session, and the device's
// subsequent CERT_PUSH_ACK (sent on the main session) was lost. The push then
// timed out server-side while the device had actually activated the new
// certificate.
//
// The rule pinned here:
//   - a connection that finds no existing session for the node publishes itself
//     right after the handshake (historical behaviour, keeps first-connect
//     latency and HelloAck timing unchanged);
//   - a connection that finds an existing session is only a candidate until its
//     first complete frame (normally Hello) arrives; closing without a frame
//     leaves the main session untouched;
//   - once a candidate sends its first frame, it replaces and closes the old
//     session, and the old connection's cleanup must not evict the replacement.

func waitServerConnCount(t *testing.T, srv *Server, want int) {
	t.Helper()
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		srv.mu.Lock()
		n := len(srv.conns)
		srv.mu.Unlock()
		if n == want {
			return
		}
		time.Sleep(5 * time.Millisecond)
	}
	t.Fatalf("server connection count never reached %d", want)
}

// TestTrialTLSConnectionDoesNotReplaceMainSession mirrors the CERT_PUSH trial
// connect: a second same-node mTLS connection is handshaken and closed without
// sending a frame. The original session must stay registered, connected and
// usable for downlink; no connect/disconnect hooks may fire for the trial.
func TestTrialTLSConnectionDoesNotReplaceMainSession(t *testing.T) {
	pki := newPKI(t)
	connects := make(chan string, 8)
	disconnects := make(chan string, 8)
	cfg := Config{
		OnConnect:    func(nodeID string, remote string) { connects <- nodeID },
		OnDisconnect: func(nodeID string, err error) { disconnects <- nodeID },
	}
	srv, addr, _ := startServer(t, pki, cfg)

	mainConn := dialDevice(t, pki, addr, "node-trial")
	waitNodePresent(t, srv, "node-trial")
	select {
	case node := <-connects:
		if node != "node-trial" {
			t.Fatalf("OnConnect node = %q, want node-trial", node)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("main connection never fired OnConnect")
	}
	mainSession, ok := srv.Registry().Get("node-trial")
	if !ok {
		t.Fatal("main session missing from registry")
	}

	// Trial connection: TLS handshake only, no Hello/frame.
	trial := dialDevice(t, pki, addr, "node-trial")
	waitServerConnCount(t, srv, 2)
	// Give the server goroutine time to finish the handshake and reach either
	// the (buggy) immediate-registration path or the deferred read loop.
	time.Sleep(150 * time.Millisecond)

	if got, ok := srv.Registry().Get("node-trial"); !ok || got != mainSession {
		t.Fatalf("trial TLS handshake replaced the main session (got %p, want %p)", got, mainSession)
	}
	if !mainSession.Stats().Connected {
		t.Fatal("main session was closed by the trial handshake")
	}
	select {
	case node := <-connects:
		t.Fatalf("trial connection fired a spurious OnConnect for %q", node)
	case <-time.After(50 * time.Millisecond):
	}

	// The main socket must still receive downlinks: proves it was not closed.
	probe := buildFrame(t, 0x22, 11, []byte("main-still-alive"))
	if r := srv.Send("node-trial", probe); r != SendOK {
		t.Fatalf("Send on main session = %v, want SendOK", r)
	}
	if got := readFrame(t, mainConn); string(got) != string(probe) {
		t.Fatalf("main socket received %x, want %x", got, probe)
	}

	// Trial closes without ever sending a frame; main session must survive.
	_ = trial.Close()
	time.Sleep(150 * time.Millisecond)
	if got, ok := srv.Registry().Get("node-trial"); !ok || got != mainSession {
		t.Fatal("closing the trial connection changed/removed the main session")
	}
	select {
	case node := <-disconnects:
		t.Fatalf("trial connection fired a spurious OnDisconnect for %q", node)
	case <-time.After(50 * time.Millisecond):
	}
	probe2 := buildFrame(t, 0x22, 12, []byte("main-after-trial-close"))
	if r := srv.Send("node-trial", probe2); r != SendOK {
		t.Fatalf("Send after trial close = %v, want SendOK", r)
	}
	if got := readFrame(t, mainConn); string(got) != string(probe2) {
		t.Fatalf("main socket received %x, want %x", got, probe2)
	}
	if st := srv.Registry().Stats(); st.Live != 1 {
		t.Fatalf("Live = %d, want exactly 1 session for the node", st.Live)
	}
}

// TestReconnectWithFirstFrameReplacesOldSession -- a real reconnect sends a
// frame (Hello) on the new connection. The deferred candidate then replaces
// the old session, the old socket is closed, and the old connection's cleanup
// must not evict the new session.
func TestReconnectWithFirstFrameReplacesOldSession(t *testing.T) {
	pki := newPKI(t)
	srv, addr, _ := startServer(t, pki, Config{})

	first := dialDevice(t, pki, addr, "node-reconnect")
	waitNodePresent(t, srv, "node-reconnect")
	firstSession, ok := srv.Registry().Get("node-reconnect")
	if !ok {
		t.Fatal("first session missing from registry")
	}

	second := dialDevice(t, pki, addr, "node-reconnect")
	waitServerConnCount(t, srv, 2)
	time.Sleep(150 * time.Millisecond)
	// Before the first frame, the candidate must not have displaced the old
	// session (this is what protects a still-live main session during trial).
	if got, ok := srv.Registry().Get("node-reconnect"); !ok || got != firstSession {
		t.Fatal("candidate connection displaced the old session before sending its first frame")
	}

	if _, err := second.Write(buildFrame(t, 0x01, 1, []byte{0x01})); err != nil {
		t.Fatalf("write first frame on new connection: %v", err)
	}
	deadline := time.Now().Add(3 * time.Second)
	var newSession *Session
	for time.Now().Before(deadline) {
		if s, ok := srv.Registry().Get("node-reconnect"); ok && s != firstSession {
			newSession = s
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	if newSession == nil {
		t.Fatal("a first frame on the new connection did not replace the old session")
	}
	if firstSession.Stats().Connected {
		t.Fatal("old session is still marked connected after replacement")
	}
	if st := srv.Registry().Stats(); st.Live != 1 || st.Replaced != 1 {
		t.Fatalf("registry stats = %+v, want Live=1 Replaced=1", st)
	}

	// Old connection cleanup (client closes its socket; server goroutine may
	// have already finished) must not remove the new session.
	_ = first.Close()
	time.Sleep(150 * time.Millisecond)
	if got, ok := srv.Registry().Get("node-reconnect"); !ok || got != newSession {
		t.Fatal("old connection cleanup evicted the new session")
	}

	down := buildFrame(t, 0x22, 21, []byte("to-new-session"))
	if r := srv.Send("node-reconnect", down); r != SendOK {
		t.Fatalf("Send = %v, want SendOK", r)
	}
	if got := readFrame(t, second); string(got) != string(down) {
		t.Fatalf("new socket received %x, want %x", got, down)
	}
	_ = first.SetReadDeadline(time.Now().Add(200 * time.Millisecond))
	buf := make([]byte, 64)
	if n, err := first.Read(buf); err == nil && n > 0 {
		t.Fatalf("replaced connection received %x -- downlink went to old session", buf[:n])
	}
}
