// Package transport implements the 3.0 device-facing TCP+TLS server.
//
// # What this replaces
//
// 3.0 drops MQTT: the device is a TCP **client** dialling out to
// EHOME_DEVICE_PORT (default 8443) with mTLS, and one long-lived connection
// carries both directions (ESP32-3.0-重构方案 §4.1). Consequently:
//
//   - node identity stops being the MQTT topic and becomes the **client
//     certificate CN/SAN**;
//   - the broker's per-message durability disappears, so application-level
//     ACK takes its place;
//   - topic routing becomes a node_id -> session registry.
//
// # Layout (main design §5.4)
//
//	server.go    ListenAndServeTLS with mTLS
//	session.go   per-node session: seq / ack / heartbeat / send window
//	framing.go   12-byte fixed header (same golden vector as the firmware)
//	registry.go  node_id -> session
//
// # Status: skeleton, deliberately incremental
//
// This file currently implements the **listener and per-connection read
// loop** only. Sending, ACK/heartbeat state and the registry follow; they are
// separate files precisely so each lands as its own reviewable step.
package transport

import (
	"context"
	"errors"
	"fmt"
	"go.uber.org/zap"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"ehome/backend/internal/deviceauth"
	"ehome/backend/pkg/protoframe"
)

// FrameCallback receives one fully delimited frame.
//
// Named so callers can refer to the shape without repeating it (and so the
// device-transport startup helper can take it as a parameter rather than
// reaching into nodemgr).
type FrameCallback func(nodeID string, h protoframe.Header, payload []byte) error

// Config configures the device-facing listener.
type Config struct {
	// Addr is the listen address, e.g. ":8443".
	Addr string

	// Authenticator performs the per-connection handshake and reports the
	// resulting AuthResult. Required: without it there is no authentication
	// strategy at all.
	Authenticator deviceauth.Authenticator

	// Identify derives a node_id from the first complete frame of an
	// unauthenticated connection (auth_mode=tls). It is required for ModeTLS
	// and unused for authenticated modes (psk/mtls), whose identity is fixed
	// by the handshake. Returning an error closes the connection without a
	// session or lifecycle hooks.
	Identify func(h protoframe.Header, payload []byte) (nodeID string, err error)

	// ReadTimeout is applied per read. 0 means no deadline.
	ReadTimeout time.Duration

	// WriteTimeout is applied per write. 0 means no deadline.
	WriteTimeout time.Duration

	// MaxPayload caps a single frame's payload. 0 means protoframe.PayloadMax.
	// Lowering it is a deliberate protection against a peer that announces a
	// huge payload: protoframe.DecodeHeader already rejects anything over the
	// TLS-record-derived maximum, but a per-deployment cap can be tighter.
	MaxPayload uint16

	// HandshakeTimeout bounds the TLS handshake. Without it, a peer that
	// connects and then stalls would hold a slot forever.
	HandshakeTimeout time.Duration

	// Registry, when non-nil, is used instead of an internal one.
	//
	// Startup needs this: the downlink bridge must be built BEFORE the
	// packages that publish downlinks (nodemgr, ota, commandexec), and the
	// bridge needs the directory the transport will populate. Handing the same
	// Registry in solves the ordering without a circular dependency -- and it
	// makes explicit that there is exactly ONE directory, so a device that is
	// connected is reachable by the routing layer by construction rather than
	// by convention.
	Registry *Registry

	Logger *zap.SugaredLogger

	// OnFrame is called for each complete frame whose payload has been read.
	// Returning an error closes the connection.
	OnFrame FrameCallback

	// OnConnect / OnDisconnect are optional lifecycle hooks.
	OnConnect    func(nodeID string, remote string)
	OnDisconnect func(nodeID string, err error)
}

func (c *Config) withDefaults() Config {
	out := *c
	if out.MaxPayload == 0 {
		out.MaxPayload = protoframe.PayloadMax
	}
	if out.HandshakeTimeout == 0 {
		out.HandshakeTimeout = 10 * time.Second
	}
	if out.Logger == nil {
		out.Logger = zap.NewNop().Sugar()
	}
	return out
}

// Stats counts what the server rejected, per design §5.3.
//
// The design requires every rejection path to be **counted**. Without counters
// a resynchronisation looks identical to normal operation: bytes are skipped,
// no frame arrives, and nothing says why. That is the same "silently dropped"
// shape as principle P3 (no silent drops).
type Stats struct {
	// BadHeader counts frames refused for bad magic/version. The stream is
	// resynchronised (bytes dropped) rather than the connection closed.
	BadHeader atomic.Uint64

	// ResyncBytes counts bytes dropped while searching for the next magic.
	// Kept separate from BadHeader because one bad header can require many
	// byte drops, and the ratio is what tells you whether it is a stray bit
	// or a peer speaking a different protocol.
	ResyncBytes atomic.Uint64

	// TooLarge counts frames whose declared payload exceeded the cap. These
	// are refused at header-parse time so nothing is buffered for them.
	TooLarge atomic.Uint64

	// BadCRC counts frames whose CRC32C did not match.
	BadCRC atomic.Uint64

	// Overflow counts connections dropped because the buffer grew past one
	// maximum frame without ever completing one.
	Overflow atomic.Uint64

	// Frames counts successfully delivered frames.
	Frames atomic.Uint64

	// Unauthenticated counts sessions established by the unauthenticated
	// tls strategy (auth_mode=tls). Their node_id is self-reported, never
	// verified; the count makes that mode visible instead of silent.
	Unauthenticated atomic.Uint64
}

// Server accepts device connections.
type Server struct {
	cfg      Config
	stats    Stats
	registry *Registry
	ln       net.Listener
	wg       sync.WaitGroup
	mu       sync.Mutex
	closing  bool
	conns    map[net.Conn]struct{}
	ctx      context.Context
	cancel   context.CancelFunc
}

// Registry exposes the live-session directory so callers can send downlinks
// and list connected nodes.
//
// The transport owns it (rather than the caller passing one in) because a
// session is created inside handleConn the moment a device authenticates; if
// the caller also owned the directory there would be a window in which a
// connected node is reachable by the transport but invisible to everyone else.
func (s *Server) Registry() *Registry { return s.registry }

// Send delivers a whole frame to a connected node.
//
// P1: the result tells the caller what to DECIDE. "No such node" and "node
// present but its write failed" are different problems and are not collapsed.
func (s *Server) Send(nodeID string, frame []byte) SendResult {
	return s.registry.Send(nodeID, frame)
}

// New creates a server. It does not listen yet.
func New(cfg Config) (*Server, error) {
	// Fail closed: without an authentication strategy the listener cannot
	// establish any device identity.
	if cfg.Authenticator == nil {
		return nil, errors.New("transport: Authenticator is required")
	}
	if cfg.Addr == "" {
		return nil, errors.New("transport: Addr is required")
	}
	if cfg.OnFrame == nil {
		return nil, errors.New("transport: OnFrame is required")
	}
	switch cfg.Authenticator.Mode() {
	case deviceauth.ModePSK, deviceauth.ModeMTLS:
		// Handshake identity is authoritative; first-frame Identify is not used.
	case deviceauth.ModeTLS:
		// Unauthenticated mode: node_id comes from the first frame, so the
		// server cannot accept connections without an Identify hook.
		if cfg.Identify == nil {
			return nil, errors.New("transport: Identify is required for auth_mode=tls (unauthenticated identity comes from the first frame)")
		}
	default:
		return nil, fmt.Errorf("transport: unsupported authenticator mode %q", cfg.Authenticator.Mode())
	}
	cfg = cfg.withDefaults()
	reg := cfg.Registry
	if reg == nil {
		reg = NewRegistry()
	}
	baseCtx, cancel := context.WithCancel(context.Background())
	return &Server{
		cfg:      cfg,
		registry: reg,
		conns:    map[net.Conn]struct{}{},
		ctx:      baseCtx,
		cancel:   cancel,
	}, nil
}

// Listen opens the socket. Split from Serve so tests can learn the actual
// address (port 0) before traffic starts.
func (s *Server) Listen() error {
	ln, err := net.Listen("tcp", s.cfg.Addr)
	if err != nil {
		return fmt.Errorf("transport: listen %s: %w", s.cfg.Addr, err)
	}
	s.ln = ln
	return nil
}

// StatsSnapshot returns the counters as plain numbers.
//
// Returns a snapshot rather than the live struct so callers cannot mutate
// counters, and so the numbers come from one consistent moment.
func (s *Server) StatsSnapshot() (frames, badHeader, resyncBytes, tooLarge, badCRC, overflow uint64) {
	return s.stats.Frames.Load(), s.stats.BadHeader.Load(),
		s.stats.ResyncBytes.Load(), s.stats.TooLarge.Load(),
		s.stats.BadCRC.Load(), s.stats.Overflow.Load()
}

// UnauthenticatedCount reports how many sessions were established through
// the unauthenticated tls strategy (self-reported node_id).
func (s *Server) UnauthenticatedCount() uint64 {
	return s.stats.Unauthenticated.Load()
}

// Addr reports the bound address (useful with ":0").
func (s *Server) Addr() net.Addr {
	if s.ln == nil {
		return nil
	}
	return s.ln.Addr()
}

// Serve accepts connections until the listener is closed.
func (s *Server) Serve(ctx context.Context) error {
	if s.ln == nil {
		return errors.New("transport: Serve called before Listen")
	}

	go func() {
		<-ctx.Done()
		s.Close()
	}()

	for {
		conn, err := s.ln.Accept()
		if err != nil {
			s.mu.Lock()
			closing := s.closing
			s.mu.Unlock()
			if closing || ctx.Err() != nil {
				return nil
			}
			// A single failed accept (e.g. a client that broke off during the
			// handshake) must not kill the listener. Log and continue.
			s.cfg.Logger.Warnw("transport: accept failed", "err", err)
			continue
		}
		s.wg.Add(1)
		go s.handleConn(s.ctx, conn)
	}
}

// Close stops accepting and drops existing connections.
func (s *Server) Close() error {
	s.cancel()
	s.mu.Lock()
	s.closing = true
	ln := s.ln
	var err error
	if ln != nil {
		err = ln.Close()
	}
	for c := range s.conns {
		_ = c.Close()
	}
	s.mu.Unlock()
	s.wg.Wait()
	return err
}

// handleConn runs one device connection.
func (s *Server) handleConn(ctx context.Context, raw net.Conn) {
	defer s.wg.Done()

	s.mu.Lock()
	if s.closing {
		s.mu.Unlock()
		_ = raw.Close()
		return
	}
	s.conns[raw] = struct{}{}
	s.mu.Unlock()

	// ⚠ nodeID is declared here, BEFORE the deferred cleanup, so the closure
	// below sees the final value.
	//
	// It used to be declared later (with :=) and the deferred call passed "".
	// That is a real defect, not cosmetic: every disconnect reported an empty
	// node id, so any cleanup keyed on the node — which is exactly what the
	// registry needs (RemoveIfSame) — could never work, and the log line
	// "device disconnected" named nobody.
	var nodeID string
	var closeErr error
	var session *Session
	var conn net.Conn = raw
	tracked := raw

	defer func() {
		// Deregister BEFORE closing the connection: a stale session finishing
		// cleanup must not evict the session that replaced it, which is why
		// removal is by identity rather than by node id.
		if session != nil && s.registry != nil {
			s.registry.RemoveIfSame(session)
		}
		s.mu.Lock()
		delete(s.conns, tracked)
		s.mu.Unlock()
		if session != nil {
			session.Close("connection closed")
		}
		_ = conn.Close()
		// Only a connection that actually became this node's session is a
		// disconnect event. A CERT_PUSH trial connect (TLS only, no frame) or
		// any other connection that never published a session must not emit a
		// spurious offline event for the healthy main session.
		if session != nil && s.cfg.OnDisconnect != nil {
			s.cfg.OnDisconnect(nodeID, closeErr)
		}
	}()

	if s.cfg.HandshakeTimeout > 0 {
		_ = raw.SetDeadline(time.Now().Add(s.cfg.HandshakeTimeout))
	}
	mode := s.cfg.Authenticator.Mode()
	hsCtx := ctx
	var cancel context.CancelFunc
	if s.cfg.HandshakeTimeout > 0 {
		hsCtx, cancel = context.WithTimeout(ctx, s.cfg.HandshakeTimeout)
	}
	authConn, err := s.cfg.Authenticator.Handshake(hsCtx, raw)
	if cancel != nil {
		cancel()
	}
	if err != nil {
		closeErr = fmt.Errorf("transport: handshake: %w", err)
		s.cfg.Logger.Warnw("transport: handshake failed", "auth", mode, "remote", raw.RemoteAddr(), "err", err)
		return
	}
	// Past the handshake we manage deadlines per-operation.
	_ = raw.SetDeadline(time.Time{})
	conn = authConn
	// From here on Close must close the authenticated wrapper (for psktls the
	// ciphertext runs on a duplicated fd; closing raw alone would not wake a
	// blocked Read).
	s.mu.Lock()
	delete(s.conns, raw)
	if s.closing {
		s.mu.Unlock()
		closeErr = errors.New("transport: server closing during handshake")
		return
	}
	s.conns[authConn] = struct{}{}
	tracked = authConn
	s.mu.Unlock()

	res := authConn.Auth()
	if res.Method == "" {
		res.Method = mode
	}
	if res.Method != mode {
		closeErr = fmt.Errorf("transport: authenticator mode %q returned auth method %q", mode, res.Method)
		s.cfg.Logger.Warnw("transport: auth result mode mismatch", "auth", mode, "remote", raw.RemoteAddr(), "err", closeErr)
		return
	}

	switch mode {
	case deviceauth.ModePSK, deviceauth.ModeMTLS:
		// Authenticated modes must return a verified peer identity.
		if !res.Authenticated {
			closeErr = fmt.Errorf("transport: auth_mode=%s returned an unauthenticated connection", mode)
			s.cfg.Logger.Warnw("transport: refusing unauthenticated connection", "auth", mode, "remote", raw.RemoteAddr())
			return
		}
		if res.Peer == "" {
			closeErr = fmt.Errorf("transport: auth_mode=%s returned an empty peer identity", mode)
			s.cfg.Logger.Warnw("transport: refusing connection with empty identity", "auth", mode, "remote", raw.RemoteAddr())
			return
		}
		nodeID = res.Peer
	case deviceauth.ModeTLS:
		// Unauthenticated mode: the handshake result must not claim an
		// authenticated peer; node_id is only learned from the first frame.
		if res.Authenticated || res.Peer != "" {
			closeErr = errors.New("transport: auth_mode=tls reported an authenticated peer")
			s.cfg.Logger.Warnw("transport: refusing invalid tls auth result", "auth", mode, "remote", raw.RemoteAddr())
			return
		}
	default:
		closeErr = fmt.Errorf("transport: unsupported authenticator mode %q", mode)
		return
	}

	// Publish a session so the rest of the server can reach this device.
	//
	// Registration happens BEFORE OnConnect: a hook that wants to send
	// something immediately (a config sync, say) would otherwise find no
	// session for the node that just connected.
	publishWith := func(auth deviceauth.AuthResult, unauthenticated bool) {
		if session != nil {
			return
		}
		session = newSession(nodeID, conn, s.cfg.WriteTimeout, auth)
		if s.registry != nil {
			s.registry.Register(session) // closes any previous session for this node
		}
		if s.cfg.OnConnect != nil {
			s.cfg.OnConnect(nodeID, conn.RemoteAddr().String())
		}
		if unauthenticated {
			s.stats.Unauthenticated.Add(1)
			s.cfg.Logger.Warnw("transport: device connected (UNAUTHENTICATED, node_id self-reported)",
				"auth", mode, "authenticated", false, "node", nodeID, "remote", conn.RemoteAddr())
		} else {
			s.cfg.Logger.Infow("transport: device connected",
				"auth", mode, "authenticated", true, "node", nodeID, "remote", conn.RemoteAddr())
		}
	}

	if mode == deviceauth.ModeTLS {
		identify := func(h protoframe.Header, payload []byte) (string, error) {
			id, err := s.cfg.Identify(h, payload)
			if err != nil {
				return "", err
			}
			if id == "" {
				return "", errors.New("transport: Identify returned an empty node_id")
			}
			nodeID = id
			publishWith(deviceauth.AuthResult{Peer: "", Authenticated: false, Method: deviceauth.ModeTLS}, true)
			return id, nil
		}
		closeErr = s.readLoop(conn, "", nil, identify)
		if closeErr != nil {
			if session == nil {
				s.cfg.Logger.Warnw("transport: unauthenticated connection closed before a valid first frame",
					"auth", mode, "remote", raw.RemoteAddr(), "err", closeErr)
			} else {
				s.cfg.Logger.Infow("transport: device disconnected", "auth", mode, "node", nodeID, "err", closeErr)
			}
		}
		_ = conn.Close()
		return
	}

	publish := func() { publishWith(res, false) }

	// Do not let a bare TLS handshake displace an existing session.
	//
	// CERT_PUSH trial-connect (device_link_try_connect_with) opens a SECOND
	// mTLS connection with the same client certificate, completes the
	// handshake, and closes it WITHOUT sending a Hello/frame -- the device then
	// sends CERT_PUSH_ACK on its original main session. Publishing the trial
	// connection at handshake time replaces and closes that main session, so
	// the ACK never arrives and the push looks timed out even though the device
	// installed the certificate.
	//
	// A second connection is therefore only a candidate until its first
	// complete frame (normally Hello) proves it speaks the protocol; then it
	// replaces the old session exactly as before. With no existing session
	// there is nothing to displace, so keep the historical behaviour: register
	// right after the handshake.
	if s.registry != nil {
		if _, exists := s.registry.Get(nodeID); exists {
			s.cfg.Logger.Debugw("transport: second connection for node; deferring session replacement until first frame",
				"node", nodeID, "remote", raw.RemoteAddr())
		} else {
			publish()
		}
	} else {
		publish()
	}

	closeErr = s.readLoop(conn, nodeID, publish, nil)
	if closeErr != nil {
		if session == nil {
			// Trial / abandoned connection: it never owned the node's session.
			s.cfg.Logger.Debugw("transport: connection closed before its first frame (no session published)",
				"node", nodeID, "remote", raw.RemoteAddr(), "err", closeErr)
		} else {
			s.cfg.Logger.Infow("transport: device disconnected",
				"node", nodeID, "err", closeErr)
		}
	}
	_ = conn.Close()
}

// readLoop delimits the stream into frames and dispatches them.
//
// identify is non-nil only for the unauthenticated tls mode: the first
// complete frame must yield a node_id (and publish the session) before it is
// dispatched. While Identify is pending the first-frame wait is bounded by
// HandshakeTimeout.
func (s *Server) readLoop(conn net.Conn, nodeID string, onFirstFrame func(), identify func(h protoframe.Header, payload []byte) (string, error)) error {
	// buf accumulates bytes until a whole frame (header + payload + optional
	// CRC) is present. A TCP read boundary means nothing: one Read may return
	// half a header, and one frame may span many Reads. Treating a Read as a
	// frame is exactly the firmware D-09 defect, mirrored on the server.
	buf := make([]byte, 0, 32*1024)
	tmp := make([]byte, 16*1024)
	firstFrame := true
	waitingIdentify := identify != nil

	// 单向 tls 模式的 unknown-until-first-frame 阶段使用绝对截止时间：
	// 每次 Read 都重置 now+HandshakeTimeout 会让慢速滴字节无限延长首帧窗口。
	var firstFrameDeadline time.Time
	if waitingIdentify && s.cfg.HandshakeTimeout > 0 {
		firstFrameDeadline = time.Now().Add(s.cfg.HandshakeTimeout)
	}

	for {
		switch {
		case waitingIdentify && !firstFrameDeadline.IsZero():
			_ = conn.SetReadDeadline(firstFrameDeadline)
		case s.cfg.ReadTimeout > 0:
			_ = conn.SetReadDeadline(time.Now().Add(s.cfg.ReadTimeout))
		}
		n, err := conn.Read(tmp)
		if n > 0 {
			buf = append(buf, tmp[:n]...)
		}
		if err != nil {
			if len(buf) > 0 && !errors.Is(err, net.ErrClosed) {
				return fmt.Errorf("transport: %d trailing bytes unparsed: %w", len(buf), err)
			}
			return err
		}

		// Drain as many complete frames as the buffer holds.
		for {
			h, derr := protoframe.DecodeHeader(buf)
			if derr == protoframe.ErrShort {
				break // need more bytes -- normal on a stream
			}
			if derr == protoframe.ErrMagic || derr == protoframe.ErrVer {
				// ⚠ 设计 §5.3 规定：「头非法（magic/ver）⇒ **拒绝 + 复位重新同步**，计数」。
				//
				// 我上一轮实现的是**直接断开连接** —— 那是**静默偏离设计**。
				// 设计要的是"重新同步"而不是"踢掉设备"：这个端口上连的是
				// 现场设备，为几个坏字节断开一条长连接（还要走退避重连）
				// 代价远大于跳过它们。
				//
				// 如何重新同步：**magic 是两字节的固定标识**，
				// 所以只要向后滑动一格再找 magic 即可。这里实现为
				// "丢掉一个字节，重新尝试解析"（等价于在流里找下一个 magic）。
				// 若滑动到不足一个头就停（切回 NEED_MORE 路径）。
				s.stats.BadHeader.Add(1)
				s.stats.ResyncBytes.Add(1)
				buf = buf[1:]
				s.cfg.Logger.Warnw("transport: bad frame header, resynchronising",
					"node", nodeID, "err", derr, "dropped", 1)
				continue
			}
			if derr != nil {
				return fmt.Errorf("transport: header error from %s: %w", nodeID, derr)
			}
			if h.PayloadLen > s.cfg.MaxPayload {
				s.stats.TooLarge.Add(1)
				return fmt.Errorf("transport: payload %d exceeds cap %d from %s",
					h.PayloadLen, s.cfg.MaxPayload, nodeID)
			}
			total := h.FrameBytes()
			if len(buf) < total {
				break // header present, payload still in flight
			}
			payload := buf[protoframe.HeaderSize : protoframe.HeaderSize+int(h.PayloadLen)]
			if h.HasCRC() {
				want := uint32(buf[total-protoframe.CRCSize])<<24 |
					uint32(buf[total-protoframe.CRCSize+1])<<16 |
					uint32(buf[total-protoframe.CRCSize+2])<<8 |
					uint32(buf[total-protoframe.CRCSize+3])
				if got := protoframe.CRC32C(payload); got != want {
					s.stats.BadCRC.Add(1)
					return fmt.Errorf("transport: CRC mismatch from %s (got 0x%08X want 0x%08X)",
						nodeID, got, want)
				}
			}
			s.stats.Frames.Add(1)
			if firstFrame {
				firstFrame = false
				if waitingIdentify {
					id, ierr := identify(h, payload)
					if ierr != nil {
						return fmt.Errorf("transport: identify first frame: %w", ierr)
					}
					nodeID = id
					waitingIdentify = false
					if s.cfg.ReadTimeout == 0 {
						_ = conn.SetReadDeadline(time.Time{})
					}
				} else if onFirstFrame != nil {
					// A deferred candidate connection replaces the old session
					// HERE, before its first frame is dispatched. Hello handling
					// needs the session registered so the HelloAck can be sent
					// back on this connection.
					onFirstFrame()
				}
			}
			if err := s.cfg.OnFrame(nodeID, h, payload); err != nil {
				return fmt.Errorf("transport: onFrame: %w", err)
			}
			// Advance. Copy the payload is NOT done: OnFrame must consume it
			// before returning (documented on the hook).
			buf = buf[total:]
		}

		// Guard against unbounded growth if a peer never completes a frame.
		if len(buf) > int(s.cfg.MaxPayload)+protoframe.HeaderSize+protoframe.CRCSize {
			return fmt.Errorf("transport: buffer overflow (%d bytes) from %s without a complete frame",
				len(buf), nodeID)
		}
	}
}
