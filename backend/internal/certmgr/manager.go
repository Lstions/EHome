package certmgr

import (
	"context"
	"crypto/cipher"
	"errors"
	"fmt"
	"sync"
	"time"

	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/metrics"

	"go.uber.org/zap"
	"gorm.io/gorm"
	"gorm.io/gorm/clause"
)

// manager.go -- the certificate inventory service: BLE shared secrets,
// certificate bundles, and CERT_PUSH / CERT_PUSH_ACK convergence.
//
// # The invariant this package exists to keep
//
// A device's identity is its certificate. Everything here is therefore about
// making sure that (a) a bundle is only ever stored after it has been proven
// to be a usable client certificate for the SAME node id, and (b) a bundle is
// only ever considered "installed" when the device itself said so in an ACK.
//
// # Why the push is single-flight per node
//
// Two concurrent CERT_PUSH frames for one node have no coherent meaning: the
// device stages one slot, and the second write would either overwrite the
// first (turning a verified rollout into an unverified one) or be rejected with
// a stale epoch that the server then reports as a device failure. Refusing the
// second is the only answer an operator can reason about.
//
// # Downlink is the authentication boundary
//
// Publisher.Publish only delivers to a live session, which is established by
// the configured device transport authentication (psk by default; tls/mtls
// remain compatible). Certificate push targets legacy certificate firmware:
// pure TLS-PSK firmware removed CERT_PUSH handling and does not ACK, so pushes
// to PSK devices fail without activating anything.

// Errors callers distinguish by (each maps to a different operator action).
var (
	// ErrCertificateNotFound: the (node, epoch) pair has no stored bundle.
	ErrCertificateNotFound = errors.New("certificate not found")
	// ErrPushInFlight: another push for this node has not converged yet.
	ErrPushInFlight = errors.New("certificate push already in flight")
	// ErrNoIssuingCA: server-side issuance is not configured; import a bundle
	// issued elsewhere (the production path).
	ErrNoIssuingCA = errors.New("no issuing CA configured; import an externally issued bundle")
	// ErrNodeIDRequired: an empty node id cannot be addressed to any session.
	ErrNodeIDRequired = errors.New("certmgr: node id is required")
	// ErrEpochNotMonotonic: the device rejects an epoch that is not greater
	// than the one it already has, and so does the store (replay guard).
	ErrEpochNotMonotonic = errors.New("certmgr: epoch must be greater than the current epoch")
	// ErrActiveCertificate: retiring the active certificate would leave the
	// device with no identity; activate the replacement first.
	ErrActiveCertificate = errors.New("certmgr: cannot retire the active certificate; activate another bundle first")
	// ErrCertificateUnusable: the bundle is valid PEM but not usable for this
	// node (expired, wrong identity, not a client certificate).
	ErrCertificateUnusable = errors.New("certmgr: certificate bundle is not usable")
	// ErrCertificateExpired: activating an expired bundle would hand the device
	// an identity that fails its own trial connect.
	ErrCertificateExpired = errors.New("certmgr: certificate has expired")
	// ErrNoTrustedCA: no trusted CA pool is configured. Import/issue fail closed
	// in this configuration (API-only startup remains valid); configure
	// device.client_ca_file(s) or cert.trusted_ca_files.
	ErrNoTrustedCA = errors.New("certmgr: no trusted CA pool configured")
	// ErrPayloadTooLarge: the encoded CERT_PUSH does not fit in one device-link
	// frame. The device's single-frame payload ceiling defaults to 4096 bytes
	// (CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD); issue ECDSA P-256 leaves or raise
	// cert.device_link_max_payload to match the device.
	ErrPayloadTooLarge = errors.New("certmgr: cert push payload exceeds device link payload limit")
)

// Publisher is the downlink surface (implemented by downlink.Bridge).
type Publisher interface {
	Publish(nodeID string, payload []byte) error
}

// Defaults for the options below. They are code constants, not tuning knobs:
// changing a certificate lifetime is a policy decision that belongs in a review.
const (
	// DefaultCertificateTTLDays is one year, matching the current test PKI.
	DefaultCertificateTTLDays = 365
	// DefaultPushTimeout bounds the wait for CERT_PUSH_ACK. The device ACKs
	// after a staging write + a trial TLS connect, so this is not a network
	// timeout -- it is a "the device is not going to answer" timeout.
	DefaultPushTimeout = 30 * time.Second
	// caExpiryCheckInterval is how often the "old CA expires soon" warning is
	// re-evaluated. Daily is plenty for a 90-day lead time.
	caExpiryCheckInterval = 24 * time.Hour
)

// Options configures a Manager. Zero values are valid.
type Options struct {
	// TrustedCAFiles are the CA bundles the SERVER trusts for device
	// certificates (the same material as device.client_ca_file). Multiple files
	// and multiple PEM blocks per file are supported: that is how old and new
	// CAs coexist during a rotation.
	TrustedCAFiles []string
	// DeviceTrustFiles are the CA bundles pushed TO devices (the CAs that
	// sign the server certificate). Empty means "same as TrustedCAFiles",
	// which is correct for the current single-CA deployment.
	DeviceTrustFiles []string
	// IssuingCAFile/IssuingCAKeyFile enable POST .../certificates/issue.
	// Optional: production issuance is offline, and the import path handles it.
	IssuingCAFile    string
	IssuingCAKeyFile string
	// CertificateTTLDays overrides DefaultCertificateTTLDays for issued certs.
	CertificateTTLDays int
	// PushTimeout overrides DefaultPushTimeout.
	PushTimeout time.Duration
	// DeviceLinkMaxPayload is the device's single-frame payload limit in bytes
	// (CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD). 0 = 4096 (firmware default);
	// range 256..8176. A CERT_PUSH whose encoded payload exceeds it is refused
	// BEFORE any push attempt is recorded or published.
	DeviceLinkMaxPayload int
	// EncryptionKey (32 bytes, AES-256) encrypts device private keys at rest.
	// Nil means plaintext, which is logged as a warning at startup.
	EncryptionKey []byte
	// Logger is optional; a no-op logger is used when nil.
	Logger *zap.SugaredLogger
	// Now is injectable for tests; time.Now otherwise.
	Now func() time.Time
}

// Manager owns the inventory and the in-flight pushes.
type Manager struct {
	db        *gorm.DB
	publisher Publisher
	opts      Options

	trust       *trustBundle
	deviceTrust *trustBundle
	issuing     *issuingCA
	aead        cipher.AEAD

	now    func() time.Time
	logger *zap.SugaredLogger
	// deviceLinkMaxPayload is the single-frame payload limit enforced on every
	// CERT_PUSH encode (Options.DeviceLinkMaxPayload, default 4096).
	deviceLinkMaxPayload int

	mu      sync.Mutex
	waiters map[string]*pushWaiter // node id -> outstanding push
	// bleKeyMu 串行化 EnsureBLEKey 的“查-生成-写”全过程，避免并发首次签发产生多把密钥。
	// 仅保证单进程内原子；BLEKey/SetBLEKey 内部不取该锁，避免重入死锁。
	bleKeyMu sync.Mutex

	stopCh   chan struct{}
	stopOnce sync.Once
	wg       sync.WaitGroup
}

// pushWaiter is the rendezvous between Push (waiting) and HandleAck (arriving).
type pushWaiter struct {
	epoch uint64
	done  chan PushOutcome
}

// NewManager validates the configuration and loads the trust material.
//
// A configuration error is returned rather than degraded: a manager that
// silently trusts nobody accepts no devices, and one that silently trusts
// everything is not mTLS at all.
func NewManager(db *gorm.DB, publisher Publisher, opts Options) (*Manager, error) {
	if db == nil {
		return nil, fmt.Errorf("certmgr: database is required")
	}
	if opts.Logger == nil {
		opts.Logger = zap.NewNop().Sugar()
	}
	if opts.Now == nil {
		opts.Now = time.Now
	}
	if opts.CertificateTTLDays <= 0 {
		opts.CertificateTTLDays = DefaultCertificateTTLDays
	}
	if opts.PushTimeout <= 0 {
		opts.PushTimeout = DefaultPushTimeout
	}
	if opts.DeviceLinkMaxPayload == 0 {
		opts.DeviceLinkMaxPayload = frame.DeviceLinkPayloadDefault
	}
	if opts.DeviceLinkMaxPayload < frame.DeviceLinkPayloadMin || opts.DeviceLinkMaxPayload > frame.DeviceLinkPayloadMax {
		return nil, fmt.Errorf("certmgr: device_link_max_payload %d is outside the device-supported range %d..%d "+
			"(CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD)", opts.DeviceLinkMaxPayload,
			frame.DeviceLinkPayloadMin, frame.DeviceLinkPayloadMax)
	}
	now := opts.Now()

	trust, err := loadTrustBundle(opts.TrustedCAFiles, now)
	if err != nil {
		return nil, err
	}
	deviceFiles := opts.DeviceTrustFiles
	if len(deviceFiles) == 0 {
		deviceFiles = opts.TrustedCAFiles
	}
	deviceTrust, err := loadTrustBundle(deviceFiles, now)
	if err != nil {
		return nil, err
	}

	m := &Manager{
		db:                   db,
		publisher:            publisher,
		opts:                 opts,
		trust:                trust,
		deviceTrust:          deviceTrust,
		now:                  opts.Now,
		logger:               opts.Logger,
		deviceLinkMaxPayload: opts.DeviceLinkMaxPayload,
		waiters:              map[string]*pushWaiter{},
		stopCh:               make(chan struct{}),
	}
	if len(trust.certs) == 0 {
		// Fail-closed for bundle import/issue, but do not refuse startup: an
		// API-only deployment still serves BLE keys and inventory queries.
		m.logger.Warnw("certmgr: no trusted CA pool configured; certificate import/issue is disabled (fail-closed) " +
			"until device.client_ca_file(s) or cert.trusted_ca_files is set")
	}
	if len(opts.EncryptionKey) > 0 {
		aead, err := newSealer(opts.EncryptionKey)
		if err != nil {
			return nil, err
		}
		m.aead = aead
	} else {
		m.logger.Warnw("certmgr: device private keys are stored UNENCRYPTED; " +
			"set cert.store_encryption_key (32 bytes hex) to seal them at rest")
	}
	if opts.IssuingCAFile != "" || opts.IssuingCAKeyFile != "" {
		if opts.IssuingCAFile == "" || opts.IssuingCAKeyFile == "" {
			return nil, fmt.Errorf("certmgr: issuing CA needs BOTH issue_ca_file and issue_ca_key_file")
		}
		if len(m.trust.certs) == 0 {
			return nil, fmt.Errorf("certmgr: issuing CA %q requires a trusted CA pool; "+
				"devices it signs would be rejected by this server (set cert.trusted_ca_files or device.client_ca_file)", opts.IssuingCAFile)
		}
		if !m.trustedCAFile(opts.IssuingCAFile) {
			return nil, fmt.Errorf("certmgr: issuing CA %q is not in the trusted CA bundle; "+
				"devices it signs would be rejected by this server (dual-trust the CA first)", opts.IssuingCAFile)
		}
		issuing, err := loadIssuingCA(opts.IssuingCAFile, opts.IssuingCAKeyFile)
		if err != nil {
			return nil, err
		}
		m.issuing = issuing
	}
	return m, nil
}

// trustedCAFile reports whether file is one of the configured trusted CA files.
func (m *Manager) trustedCAFile(file string) bool {
	for _, f := range m.opts.TrustedCAFiles {
		if f == file {
			return true
		}
	}
	return false
}

// Start runs the periodic CA-expiry warning and reconciles pushes that were
// left pending by a previous process (a restart mid-push must not leave a
// permanent "pending" row that looks like an in-flight rotation forever).
func (m *Manager) Start(ctx context.Context) {
	m.markStalePending(m.now())
	m.warnExpiringCAs()
	m.wg.Add(1)
	go func() {
		defer m.wg.Done()
		ticker := time.NewTicker(caExpiryCheckInterval)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-m.stopCh:
				return
			case <-ticker.C:
				m.warnExpiringCAs()
			}
		}
	}()
}

// Stop stops the background goroutine. Safe to call more than once.
func (m *Manager) Stop() {
	m.stopOnce.Do(func() { close(m.stopCh) })
	m.wg.Wait()
}

func (m *Manager) warnExpiringCAs() {
	for _, ca := range m.trust.ExpiringCAs(m.now()) {
		if ca.ExpiresInDays < 0 {
			m.logger.Errorw("certmgr: trusted CA has EXPIRED; devices signed by it can no longer connect",
				"file", ca.File, "subject", ca.Subject, "not_after", ca.NotAfter)
			continue
		}
		m.logger.Warnw("certmgr: trusted CA expires within the 90-day warning window",
			"file", ca.File, "subject", ca.Subject, "expires_in_days", ca.ExpiresInDays)
	}
}

// TrustedCAs exposes the loaded CA inventory (fingerprint + expiry) for the
// operations API.
func (m *Manager) TrustedCAs() []CACertificate {
	if m.trust == nil || len(m.trust.certs) == 0 {
		return []CACertificate{}
	}
	return append([]CACertificate{}, m.trust.certs...)
}

// ExpiringCAs returns CAs inside the warning window (see ExpiryWarnWindow).
func (m *Manager) ExpiringCAs() []CACertificate {
	out := m.trust.ExpiringCAs(m.now())
	if out == nil {
		return []CACertificate{}
	}
	return out
}

// HasIssuingCA reports whether POST .../certificates/issue can work.
func (m *Manager) HasIssuingCA() bool { return m.issuing != nil }

// EncryptsPrivateKeys reports whether device private keys are sealed at rest.
func (m *Manager) EncryptsPrivateKeys() bool { return m.aead != nil }

// DeviceTrustPEM is the CA bundle pushed to devices.
func (m *Manager) DeviceTrustPEM() []byte {
	if m.deviceTrust == nil {
		return nil
	}
	return m.deviceTrust.pem
}

// --- BLE shared secrets -------------------------------------------------

// EnsureBLEKey returns the device's BLE auth key, generating and persisting
// one on first use.
//
// Lazy generation is the documented default (方案 v0.2 §6.2): a device that
// has never been provisioned needs SOME key before a local client can perform
// the handshake, and requiring a separate provisioning call would leave the
// endpoint returning "not configured" on every fresh device. The key is never
// derived from the node id -- see GenerateBLEAuthKey.
func (m *Manager) EnsureBLEKey(nodeID string) (string, error) {
	if nodeID == "" {
		return "", ErrNodeIDRequired
	}
	// 单进程内用 bleKeyMu 串行化读-生成-写；多实例并发不在该锁覆盖范围内。
	m.bleKeyMu.Lock()
	defer m.bleKeyMu.Unlock()
	key, ok, err := m.BLEKey(nodeID)
	if err != nil {
		return "", err
	}
	if ok {
		return key, nil
	}
	raw, err := GenerateBLEAuthKey()
	if err != nil {
		return "", err
	}
	if err := m.SetBLEKey(nodeID, raw); err != nil {
		return "", err
	}
	return BLEAuthKeyHex(raw), nil
}

// BLEKey returns the stored key (hex) and whether one exists.
func (m *Manager) BLEKey(nodeID string) (string, bool, error) {
	if nodeID == "" {
		return "", false, ErrNodeIDRequired
	}
	var row DeviceBLEAuthKey
	err := m.db.Where("node_id = ?", nodeID).First(&row).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return "", false, nil
	}
	if err != nil {
		return "", false, fmt.Errorf("certmgr: load ble_auth_key: %w", err)
	}
	return row.KeyHex, true, nil
}

// SetBLEKey stores a 16-byte key, replacing any previous value.
func (m *Manager) SetBLEKey(nodeID string, key []byte) error {
	if nodeID == "" {
		return ErrNodeIDRequired
	}
	if len(key) != BLEAuthKeyBytes {
		return fmt.Errorf("certmgr: ble_auth_key is %d bytes, want %d", len(key), BLEAuthKeyBytes)
	}
	now := m.now()
	row := DeviceBLEAuthKey{NodeID: nodeID, KeyHex: BLEAuthKeyHex(key)}
	return m.db.Clauses(clause.OnConflict{
		Columns: []clause.Column{{Name: "node_id"}},
		DoUpdates: clause.Assignments(map[string]interface{}{
			"ble_auth_key": BLEAuthKeyHex(key),
			"rotated_at":   now,
			"updated_at":   now,
		}),
	}).Create(&row).Error
}

// RotateBLEKey replaces the key with a fresh random one and returns it.
func (m *Manager) RotateBLEKey(nodeID string) (string, error) {
	if _, err := m.ensureNodeID(nodeID); err != nil {
		return "", err
	}
	raw, err := GenerateBLEAuthKey()
	if err != nil {
		return "", err
	}
	if err := m.SetBLEKey(nodeID, raw); err != nil {
		return "", err
	}
	return BLEAuthKeyHex(raw), nil
}

func (m *Manager) ensureNodeID(nodeID string) (string, error) {
	if nodeID == "" {
		return "", ErrNodeIDRequired
	}
	return nodeID, nil
}

// --- certificate inventory ----------------------------------------------

// BundleInput is one certificate bundle to store.
type BundleInput struct {
	// Epoch is the device-side monotonic counter. 0 means "assign the next
	// value" (issue path); import requires an explicit, greater value.
	Epoch   uint64
	CAPEM   []byte
	CertPEM []byte
	KeyPEM  []byte
	// BLEAuthKey optionally sets/rotates the device's BLE secret alongside
	// the certificate (provisioning flow). 16 bytes when non-empty.
	BLEAuthKey []byte
	CreatedBy  *uint
}

// CertificateView is the API-safe projection: no private key, ever.
type CertificateView struct {
	ID                  uint      `json:"id"`
	NodeID              string    `json:"node_id"`
	Epoch               uint64    `json:"epoch"`
	Status              string    `json:"status"`
	Slot                *int      `json:"slot,omitempty"`
	SubjectCN           string    `json:"subject_cn"`
	IssuerCN            string    `json:"issuer_cn"`
	SerialNumber        string    `json:"serial_number"`
	FingerprintSHA256   string    `json:"fingerprint_sha256"`
	CAFingerprintSHA256 string    `json:"ca_fingerprint_sha256"`
	NotBefore           time.Time `json:"not_before"`
	NotAfter            time.Time `json:"not_after"`
	ExpiresInDays       int       `json:"expires_in_days"`
	CertPEM             string    `json:"cert_pem"`
	CreatedAt           time.Time `json:"created_at"`
	UpdatedAt           time.Time `json:"updated_at"`
}

// PushView is the API-safe projection of a CERT_PUSH attempt.
type PushView struct {
	ID             uint       `json:"id"`
	NodeID         string     `json:"node_id"`
	CertificateID  uint       `json:"certificate_id"`
	Epoch          uint64     `json:"epoch"`
	SHA256         string     `json:"sha256"`
	Status         string     `json:"status"`
	StatusCode     int        `json:"status_code"`
	HasStatusCode  bool       `json:"has_status_code"`
	ErrorMsg       string     `json:"error_msg,omitempty"`
	ActiveSlot     *int       `json:"active_slot,omitempty"`
	ActiveEpoch    uint64     `json:"active_epoch"`
	HasActiveEpoch bool       `json:"has_active_epoch"`
	CreatedAt      time.Time  `json:"created_at"`
	AckedAt        *time.Time `json:"acked_at,omitempty"`
}

// Inventory is everything the operations UI shows for one node.
type Inventory struct {
	NodeID              string            `json:"node_id"`
	BLEAuthKeyPresent   bool              `json:"ble_auth_key_present"`
	BLEAuthKeyRotatedAt *time.Time        `json:"ble_auth_key_rotated_at,omitempty"`
	Certificates        []CertificateView `json:"certificates"`
	Active              *CertificateView  `json:"active,omitempty"`
	PushHistory         []PushView        `json:"push_history"`
	CATrust             []CACertificate   `json:"ca_trust"`
	IssuingCAEnabled    bool              `json:"issuing_ca_enabled"`
	// MaxEpoch is the highest epoch in the server inventory (0 = none) and
	// NextEpoch is the value the next auto-increment issue/import will need to
	// beat. After a BLE local certificate swap the DEVICE's epoch can be ahead
	// of the inventory: read the device's active epoch over BLE, then
	// issue/import with an explicit epoch > max(MaxEpoch, device_epoch).
	MaxEpoch  uint64 `json:"max_epoch"`
	NextEpoch uint64 `json:"next_epoch"`
}

func toCertificateView(row DeviceCertificate, now time.Time) CertificateView {
	return CertificateView{
		ID:                  row.ID,
		NodeID:              row.NodeID,
		Epoch:               row.Epoch,
		Status:              row.Status,
		Slot:                row.Slot,
		SubjectCN:           row.SubjectCN,
		IssuerCN:            row.IssuerCN,
		SerialNumber:        row.SerialNumber,
		FingerprintSHA256:   row.FingerprintSHA256,
		CAFingerprintSHA256: row.CAFingerprintSHA256,
		NotBefore:           row.NotBefore,
		NotAfter:            row.NotAfter,
		ExpiresInDays:       int(row.NotAfter.Sub(now).Hours() / 24),
		CertPEM:             row.CertPEM,
		CreatedAt:           row.CreatedAt,
		UpdatedAt:           row.UpdatedAt,
	}
}

// CertificateView returns the API-safe projection of one stored bundle.
func (m *Manager) CertificateView(nodeID string, epoch uint64) (*CertificateView, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	var row DeviceCertificate
	if err := m.db.Where("node_id = ? AND epoch = ?", nodeID, epoch).First(&row).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return nil, ErrCertificateNotFound
		}
		return nil, fmt.Errorf("certmgr: load certificate: %w", err)
	}
	view := toCertificateView(row, m.now())
	return &view, nil
}

func toPushView(row DeviceCertPush) PushView {
	return PushView{
		ID:             row.ID,
		NodeID:         row.NodeID,
		CertificateID:  row.CertificateID,
		Epoch:          row.Epoch,
		SHA256:         row.SHA256,
		Status:         row.Status,
		StatusCode:     row.StatusCode,
		HasStatusCode:  row.HasStatusCode,
		ErrorMsg:       row.ErrorMsg,
		ActiveSlot:     row.ActiveSlot,
		ActiveEpoch:    row.ActiveEpoch,
		HasActiveEpoch: row.HasActiveEpoch,
		CreatedAt:      row.CreatedAt,
		AckedAt:        row.AckedAt,
	}
}

// ListCertificates returns the node's inventory, newest epoch first.
func (m *Manager) ListCertificates(nodeID string) ([]DeviceCertificate, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	var rows []DeviceCertificate
	if err := m.db.Where("node_id = ?", nodeID).Order("epoch DESC").Find(&rows).Error; err != nil {
		return nil, fmt.Errorf("certmgr: list certificates: %w", err)
	}
	return rows, nil
}

// ListPushes returns the push history for a node, newest first.
func (m *Manager) ListPushes(nodeID string, limit int) ([]DeviceCertPush, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	if limit <= 0 || limit > 200 {
		limit = 20
	}
	var rows []DeviceCertPush
	if err := m.db.Where("node_id = ?", nodeID).
		Order("id DESC").Limit(limit).Find(&rows).Error; err != nil {
		return nil, fmt.Errorf("certmgr: list pushes: %w", err)
	}
	return rows, nil
}

// Inventory assembles the operations view for one node.
func (m *Manager) Inventory(nodeID string) (Inventory, error) {
	inv := Inventory{NodeID: nodeID, CATrust: m.TrustedCAs(), IssuingCAEnabled: m.HasIssuingCA()}
	rows, err := m.ListCertificates(nodeID)
	if err != nil {
		return inv, err
	}
	now := m.now()
	inv.Certificates = make([]CertificateView, 0, len(rows))
	for _, row := range rows {
		view := toCertificateView(row, now)
		inv.Certificates = append(inv.Certificates, view)
		if row.Epoch > inv.MaxEpoch {
			inv.MaxEpoch = row.Epoch
		}
		if row.Status == CertificateStatusActive && inv.Active == nil {
			active := view
			inv.Active = &active
		}
	}
	inv.NextEpoch = inv.MaxEpoch + 1
	pushes, err := m.ListPushes(nodeID, 20)
	if err != nil {
		return inv, err
	}
	inv.PushHistory = make([]PushView, 0, len(pushes))
	for _, row := range pushes {
		inv.PushHistory = append(inv.PushHistory, toPushView(row))
	}
	var ble DeviceBLEAuthKey
	err = m.db.Where("node_id = ?", nodeID).First(&ble).Error
	if err == nil {
		inv.BLEAuthKeyPresent = true
		inv.BLEAuthKeyRotatedAt = ble.RotatedAt
	} else if !errors.Is(err, gorm.ErrRecordNotFound) {
		return inv, fmt.Errorf("certmgr: load ble_auth_key: %w", err)
	}
	return inv, nil
}

// --- storing bundles -----------------------------------------------------

// Import validates a bundle issued elsewhere and stores it as provisional.
//
// "Provisional" rather than "active" is the whole point: the store records
// intent, and only the device's ACK can prove the certificate connects.
func (m *Manager) Import(nodeID string, in BundleInput) (*DeviceCertificate, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	if in.Epoch == 0 {
		return nil, fmt.Errorf("%w: import requires an explicit epoch", ErrEpochNotMonotonic)
	}
	now := m.now()
	info, err := validateBundle(in.CAPEM, in.CertPEM, in.KeyPEM, nodeID, now, m.trust)
	if err != nil {
		if errors.Is(err, ErrNoTrustedCA) {
			return nil, err
		}
		return nil, fmt.Errorf("%w: %v", ErrCertificateUnusable, err)
	}
	if len(in.BLEAuthKey) > 0 && len(in.BLEAuthKey) != BLEAuthKeyBytes {
		return nil, fmt.Errorf("certmgr: ble_auth_key is %d bytes, want %d",
			len(in.BLEAuthKey), BLEAuthKeyBytes)
	}
	row := &DeviceCertificate{
		NodeID:              nodeID,
		Epoch:               in.Epoch,
		Status:              CertificateStatusProvisional,
		SubjectCN:           info.SubjectCN,
		IssuerCN:            info.IssuerCN,
		SerialNumber:        info.SerialNumber,
		FingerprintSHA256:   info.FingerprintSHA256,
		CAFingerprintSHA256: info.CAFingerprint,
		NotBefore:           info.NotBefore,
		NotAfter:            info.NotAfter,
		CAPEM:               string(info.CAPEM),
		CertPEM:             string(info.CertPEM),
		CreatedBy:           in.CreatedBy,
	}
	selaed, err := sealPEM(m.aead, info.KeyBytes)
	if err != nil {
		return nil, err
	}
	row.KeyPEM = selaed

	err = m.db.Transaction(func(tx *gorm.DB) error {
		var maxEpoch uint64
		if err := tx.Model(&DeviceCertificate{}).Where("node_id = ?", nodeID).
			Select("COALESCE(MAX(epoch), 0)").Scan(&maxEpoch).Error; err != nil {
			return fmt.Errorf("certmgr: read current epoch: %w", err)
		}
		if row.Epoch <= maxEpoch {
			return fmt.Errorf("%w: got %d, current %d", ErrEpochNotMonotonic, row.Epoch, maxEpoch)
		}
		if err := tx.Create(row).Error; err != nil {
			return fmt.Errorf("certmgr: store certificate: %w", err)
		}
		if len(in.BLEAuthKey) > 0 {
			if err := setBLEKeyTx(tx, nodeID, in.BLEAuthKey, now); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return row, nil
}

// Issue creates a new device keypair + certificate and stores it provisional
// at the next auto-incremented epoch.
func (m *Manager) Issue(nodeID string, ttl time.Duration, createdBy *uint) (*DeviceCertificate, error) {
	return m.IssueWithOptions(nodeID, IssueOptions{TTL: ttl, CreatedBy: createdBy})
}

// IssueOptions controls one online issuance.
type IssueOptions struct {
	// TTL is the certificate lifetime; <= 0 uses CertificateTTLDays.
	TTL time.Duration
	// Epoch is optional. 0 assigns max(inventory epoch)+1. A non-zero value
	// must be strictly greater than the highest epoch in the inventory; it is
	// how an operator re-synchronises the server counter after a BLE local
	// certificate swap installed an epoch the server never saw (the device
	// rejects any CERT_PUSH whose epoch is not greater than its active one).
	Epoch uint64
	// CreatedBy is the audit subject id.
	CreatedBy *uint
}

// IssueWithOptions creates a new device keypair + certificate and stores it
// provisional, optionally at an explicit epoch (see IssueOptions.Epoch).
func (m *Manager) IssueWithOptions(nodeID string, opts IssueOptions) (*DeviceCertificate, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	if m.issuing == nil {
		return nil, ErrNoIssuingCA
	}
	ttl := opts.TTL
	if ttl <= 0 {
		ttl = time.Duration(m.opts.CertificateTTLDays) * 24 * time.Hour
	}
	if opts.Epoch != 0 {
		// Reject early with the same sentinel the transaction would return, so
		// callers see the monotonicity error even on a clean inventory read.
		var maxEpoch uint64
		if err := m.db.Model(&DeviceCertificate{}).Where("node_id = ?", nodeID).
			Select("COALESCE(MAX(epoch), 0)").Scan(&maxEpoch).Error; err != nil {
			return nil, fmt.Errorf("certmgr: read current epoch: %w", err)
		}
		if opts.Epoch <= maxEpoch {
			return nil, fmt.Errorf("%w: got %d, current %d", ErrEpochNotMonotonic, opts.Epoch, maxEpoch)
		}
	}
	now := m.now()
	certPEM, keyPEM, _, err := m.issuing.issue(nodeID, now, ttl)
	if err != nil {
		return nil, err
	}
	pushCA := m.DeviceTrustPEM()
	if len(pushCA) == 0 {
		pushCA = m.issuing.caPEM
	}
	info, err := validateBundle(m.issuing.caPEM, certPEM, keyPEM, nodeID, now, m.trust)
	if err != nil {
		if errors.Is(err, ErrNoTrustedCA) {
			return nil, err
		}
		return nil, fmt.Errorf("%w: %s", ErrCertificateUnusable, err)
	}
	info.CAPEM = pushCA
	row, err := m.insertBundle(nodeID, info, opts.CreatedBy, opts.Epoch)
	if err != nil {
		return nil, err
	}
	return row, nil
}

// insertBundle assigns the next epoch (or validates/uses the explicit one) and
// stores the validated bundle.
func (m *Manager) insertBundle(nodeID string, info *bundleInfo, createdBy *uint, explicitEpoch uint64) (*DeviceCertificate, error) {
	sealed, err := sealPEM(m.aead, info.KeyBytes)
	if err != nil {
		return nil, err
	}
	row := &DeviceCertificate{
		NodeID:              nodeID,
		Status:              CertificateStatusProvisional,
		SubjectCN:           info.SubjectCN,
		IssuerCN:            info.IssuerCN,
		SerialNumber:        info.SerialNumber,
		FingerprintSHA256:   info.FingerprintSHA256,
		CAFingerprintSHA256: info.CAFingerprint,
		NotBefore:           info.NotBefore,
		NotAfter:            info.NotAfter,
		CAPEM:               string(info.CAPEM),
		CertPEM:             string(info.CertPEM),
		KeyPEM:              sealed,
		CreatedBy:           createdBy,
	}
	err = m.db.Transaction(func(tx *gorm.DB) error {
		var maxEpoch uint64
		if err := tx.Model(&DeviceCertificate{}).Where("node_id = ?", nodeID).
			Select("COALESCE(MAX(epoch), 0)").Scan(&maxEpoch).Error; err != nil {
			return fmt.Errorf("certmgr: read current epoch: %w", err)
		}
		if explicitEpoch != 0 {
			if explicitEpoch <= maxEpoch {
				return fmt.Errorf("%w: got %d, current %d", ErrEpochNotMonotonic, explicitEpoch, maxEpoch)
			}
			row.Epoch = explicitEpoch
		} else {
			row.Epoch = maxEpoch + 1
		}
		if err := tx.Create(row).Error; err != nil {
			return fmt.Errorf("certmgr: store certificate: %w", err)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return row, nil
}

func setBLEKeyTx(tx *gorm.DB, nodeID string, key []byte, now time.Time) error {
	row := DeviceBLEAuthKey{NodeID: nodeID, KeyHex: BLEAuthKeyHex(key)}
	return tx.Clauses(clause.OnConflict{
		Columns: []clause.Column{{Name: "node_id"}},
		DoUpdates: clause.Assignments(map[string]interface{}{
			"ble_auth_key": BLEAuthKeyHex(key),
			"rotated_at":   now,
			"updated_at":   now,
		}),
	}).Create(&row).Error
}

// --- CERT_PUSH ----------------------------------------------------------

// PushOptions controls one CERT_PUSH.
type PushOptions struct {
	// IncludeBLEKey sends the stored BLE secret in field 6. Absent = the
	// device keeps whatever key it has, which is what an ordinary certificate
	// rotation wants (rotating the BLE secret is a separate decision).
	IncludeBLEKey bool
	// SlotHint is an advisory staging slot (0=A, 1=B).
	SlotHint    *uint8
	Timeout     time.Duration
	RequestedBy *uint
}

// PushOutcome is the result of one CERT_PUSH.
type PushOutcome struct {
	NodeID         string
	Epoch          uint64
	PushID         uint
	Status         string
	StatusCode     int
	Acked          bool
	ActiveSlot     *int
	ActiveEpoch    uint64
	HasActiveEpoch bool
	ErrorMsg       string
	Err            error
}

// Push stages a certificate on a device and waits for its ACK.
//
// Returns an outcome whose Status says what is KNOWN. A timeout is not a
// failure: the device may have installed the certificate and lost the ACK, so
// callers must not report it as "did not happen" (the same P1 distinction the
// device-op path makes).
func (m *Manager) Push(ctx context.Context, nodeID string, epoch uint64, opts PushOptions) (PushOutcome, error) {
	out := PushOutcome{NodeID: nodeID, Epoch: epoch}
	if nodeID == "" {
		return out, ErrNodeIDRequired
	}
	if m.publisher == nil {
		return out, fmt.Errorf("certmgr: no device transport configured")
	}
	var row DeviceCertificate
	err := m.db.Where("node_id = ? AND epoch = ?", nodeID, epoch).First(&row).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return out, ErrCertificateNotFound
	}
	if err != nil {
		return out, fmt.Errorf("certmgr: load certificate: %w", err)
	}
	if row.Status == CertificateStatusRevoked || row.Status == CertificateStatusRetired {
		return out, fmt.Errorf("certmgr: certificate %d is %s and must not be pushed", epoch, row.Status)
	}
	keyPEM, err := openPEM(m.aead, row.KeyPEM)
	if err != nil {
		return out, err
	}
	req := frame.CertPushRequest{
		Epoch:    epoch,
		CAPEM:    []byte(row.CAPEM),
		CertPEM:  []byte(row.CertPEM),
		KeyPEM:   keyPEM,
		SlotHint: opts.SlotHint,
	}
	if opts.IncludeBLEKey {
		keyHex, err := m.EnsureBLEKey(nodeID)
		if err != nil {
			return out, err
		}
		key, err := ParseBLEAuthKeyHex(keyHex)
		if err != nil {
			return out, err
		}
		req.BLEAuthKey = key
	}
	req.SHA256 = frame.CertPushSHA256(req.CAPEM, req.CertPEM, req.KeyPEM)
	payload, err := frame.EncodeCertPushWithMaxPayload(req, m.deviceLinkMaxPayload)
	if err != nil {
		if errors.Is(err, frame.ErrCertPushPayloadTooLarge) {
			return out, fmt.Errorf("%w: %v", ErrPayloadTooLarge, err)
		}
		return out, err
	}

	timeout := opts.Timeout
	if timeout <= 0 {
		timeout = m.opts.PushTimeout
	}

	waiter := &pushWaiter{epoch: epoch, done: make(chan PushOutcome, 1)}
	m.mu.Lock()
	if existing := m.waiters[nodeID]; existing != nil {
		m.mu.Unlock()
		metrics.CertPushRefusedTotal.Inc()
		return out, fmt.Errorf("%w: node %s already has a push for epoch %d in flight",
			ErrPushInFlight, nodeID, existing.epoch)
	}
	m.waiters[nodeID] = waiter
	m.mu.Unlock()

	attempt := &DeviceCertPush{
		NodeID:        nodeID,
		CertificateID: row.ID,
		Epoch:         epoch,
		SHA256:        req.SHA256,
		Status:        PushStatusPending,
		RequestedBy:   opts.RequestedBy,
	}
	if err := m.db.Create(attempt).Error; err != nil {
		m.mu.Lock()
		delete(m.waiters, nodeID)
		m.mu.Unlock()
		return out, fmt.Errorf("certmgr: record push attempt: %w", err)
	}
	out.PushID = attempt.ID

	if err := m.publisher.Publish(nodeID, payload); err != nil {
		metrics.CertPushSendFailedTotal.Inc()
		m.mu.Lock()
		delete(m.waiters, nodeID)
		m.mu.Unlock()
		now := m.now()
		m.db.Model(&DeviceCertPush{}).Where("id = ?", attempt.ID).Updates(map[string]interface{}{
			"status":     PushStatusSendFailed,
			"error_msg":  truncate(err.Error(), 255),
			"updated_at": now,
		})
		out.Status = PushStatusSendFailed
		out.Err = err
		return out, err
	}
	metrics.CertPushSentTotal.Inc()

	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case res := <-waiter.done:
		return res, nil
	case <-timer.C:
		m.mu.Lock()
		if m.waiters[nodeID] == waiter {
			delete(m.waiters, nodeID)
		}
		m.mu.Unlock()
		now := m.now()
		m.db.Model(&DeviceCertPush{}).Where("id = ? AND status = ?", attempt.ID, PushStatusPending).
			Updates(map[string]interface{}{
				"status":     PushStatusTimeout,
				"error_msg":  "no CERT_PUSH_ACK before timeout",
				"updated_at": now,
			})
		metrics.CertPushUnackedTotal.Inc()
		out.Status = PushStatusTimeout
		return out, nil
	case <-ctx.Done():
		m.mu.Lock()
		if m.waiters[nodeID] == waiter {
			delete(m.waiters, nodeID)
		}
		m.mu.Unlock()
		now := m.now()
		// Converge the durable record too: a cancelled request must not leave a
		// "pending" row that the convergence query reports as an in-flight
		// rotation forever.
		m.db.Model(&DeviceCertPush{}).Where("id = ? AND status = ?", attempt.ID, PushStatusPending).
			Updates(map[string]interface{}{
				"status":     PushStatusTimeout,
				"error_msg":  truncate("push cancelled: "+ctx.Err().Error(), 255),
				"updated_at": now,
			})
		out.Status = PushStatusTimeout
		out.Err = ctx.Err()
		return out, ctx.Err()
	}
}

// HandleAck processes an inbound CERT_PUSH_ACK (0x25).
//
// Never returns a fatal error to the transport: a hostile or buggy device must
// not be able to tear down a healthy session by sending a malformed ACK.
func (m *Manager) HandleAck(nodeID string, payload []byte) error {
	ack, err := frame.DecodeCertPushAck(payload)
	if err != nil {
		metrics.CertPushBadAckTotal.Inc()
		return fmt.Errorf("certmgr: malformed cert push ack from %s: %w", nodeID, err)
	}
	// Epoch 0 is the firmware's answer when it could not parse a CERT_PUSH
	// at all (handler_cert.c malformed path: send_ack(0, REJECT, ...)). No
	// push attempt can match epoch 0, so there is nothing to converge in the
	// inventory -- record it as a bad/unmatched ACK for operators and leave
	// the in-flight push (if any) to time out or be answered normally.
	if ack.Epoch == 0 {
		metrics.CertPushBadAckTotal.Inc()
		m.logger.Warnw("certmgr: CERT_PUSH_ACK with epoch 0 (device could not parse the pushed frame); not correlatable",
			"node", nodeID, "status", ack.Status.Name(), "error_msg", ack.ErrorMsg)
		return fmt.Errorf("certmgr: cert push ack from %s has epoch 0 (device rejected a malformed push, status %s): %s",
			nodeID, ack.Status.Name(), ack.ErrorMsg)
	}
	m.mu.Lock()
	waiter := m.waiters[nodeID]
	if waiter != nil && waiter.epoch == ack.Epoch {
		delete(m.waiters, nodeID)
	} else {
		waiter = nil
	}
	m.mu.Unlock()

	out, err := m.finishPush(nodeID, ack)
	if err != nil {
		return err
	}
	if waiter != nil {
		select {
		case waiter.done <- out:
		default:
		}
	}
	return nil
}

// finishPush converges the durable record with the device's verdict.
func (m *Manager) finishPush(nodeID string, ack frame.CertPushAck) (PushOutcome, error) {
	now := m.now()
	status := pushStatusFor(ack.Status)
	metrics.CertPushAckTotal.WithLabelValues(status).Inc()

	var attempt DeviceCertPush
	err := m.db.Where("node_id = ? AND epoch = ? AND status = ?", nodeID, ack.Epoch, PushStatusPending).
		Order("id DESC").First(&attempt).Error
	stale := false
	if errors.Is(err, gorm.ErrRecordNotFound) {
		stale = true
		// No pending attempt to update: the push row is gone (server restarted
		// or the request expired). Record the ACK as a standalone convergence
		// row carrying the SAME fields a matched ACK would carry -- an operator
		// querying "what did the device report" must not see a blank verdict.
		attempt = DeviceCertPush{
			NodeID:         nodeID,
			Epoch:          ack.Epoch,
			Status:         status,
			StatusCode:     int(ack.Status),
			HasStatusCode:  true,
			ErrorMsg:       truncate(ack.ErrorMsg, 255),
			ActiveEpoch:    ack.ActiveEpoch,
			HasActiveEpoch: ack.HasActiveEpoch,
			AckedAt:        &now,
		}
		if attempt.ErrorMsg == "" {
			attempt.ErrorMsg = "stale ack: no pending push for this epoch (server restarted or request expired)"
		}
		if ack.HasActiveSlot {
			slot := int(ack.ActiveSlot)
			attempt.ActiveSlot = &slot
		}
	} else if err != nil {
		return PushOutcome{}, fmt.Errorf("certmgr: load push attempt: %w", err)
	}
	if stale {
		metrics.CertPushStaleAckTotal.Inc()
		m.logger.Warnw("certmgr: stale CERT_PUSH_ACK (no pending push); recording convergence only",
			"node", nodeID, "epoch", ack.Epoch, "status", status)
	}

	updates := map[string]interface{}{
		"status":           status,
		"status_code":      int(ack.Status),
		"has_status_code":  true,
		"error_msg":        truncate(ack.ErrorMsg, 255),
		"active_epoch":     ack.ActiveEpoch,
		"has_active_epoch": ack.HasActiveEpoch,
		"acked_at":         now,
		"updated_at":       now,
	}
	if ack.HasActiveSlot {
		slot := int(ack.ActiveSlot)
		updates["active_slot"] = slot
	}

	err = m.db.Transaction(func(tx *gorm.DB) error {
		if stale {
			if err := tx.Create(&attempt).Error; err != nil {
				return fmt.Errorf("certmgr: record stale ack: %w", err)
			}
			// An OK verdict still proves the device activated this epoch, so
			// converge the inventory too (the certificate row may have been
			// imported before a restart; the device's report is the authority).
			if ack.Status == frame.CertPushStatusOK {
				return activateTx(tx, nodeID, ack.Epoch, ack, now)
			}
			return nil
		}
		if err := tx.Model(&DeviceCertPush{}).Where("id = ?", attempt.ID).Updates(updates).Error; err != nil {
			return fmt.Errorf("certmgr: update push attempt: %w", err)
		}
		if ack.Status != frame.CertPushStatusOK {
			// Keep the bundle provisional: the device refused it or could not
			// prove it connects, and the operator decides what to do next.
			return nil
		}
		return activateTx(tx, nodeID, ack.Epoch, ack, now)
	})
	if err != nil {
		return PushOutcome{}, err
	}

	out := PushOutcome{
		NodeID:         nodeID,
		Epoch:          ack.Epoch,
		PushID:         attempt.ID,
		Status:         status,
		StatusCode:     int(ack.Status),
		Acked:          true,
		ActiveEpoch:    ack.ActiveEpoch,
		HasActiveEpoch: ack.HasActiveEpoch,
		ErrorMsg:       ack.ErrorMsg,
	}
	if ack.HasActiveSlot {
		slot := int(ack.ActiveSlot)
		out.ActiveSlot = &slot
	}
	return out, nil
}

// activateTx marks (node, epoch) active and demotes the previous active slot to
// standby. The demotion runs FIRST so the partial unique index
// (one active certificate per node) is never transiently violated.
func activateTx(tx *gorm.DB, nodeID string, epoch uint64, ack frame.CertPushAck, now time.Time) error {
	if err := tx.Model(&DeviceCertificate{}).
		Where("node_id = ? AND status = ? AND epoch <> ?", nodeID, CertificateStatusActive, epoch).
		Updates(map[string]interface{}{
			"status":     CertificateStatusStandby,
			"updated_at": now,
		}).Error; err != nil {
		return fmt.Errorf("certmgr: demote previous certificate: %w", err)
	}
	updates := map[string]interface{}{
		"status":     CertificateStatusActive,
		"updated_at": now,
	}
	if ack.HasActiveSlot {
		updates["slot"] = int(ack.ActiveSlot)
	}
	if err := tx.Model(&DeviceCertificate{}).
		Where("node_id = ? AND epoch = ?", nodeID, epoch).
		Updates(updates).Error; err != nil {
		return fmt.Errorf("certmgr: activate certificate: %w", err)
	}
	return nil
}

// Activate promotes a stored bundle without pushing it (the device already
// reported it active out of band, or an operator is converging state).
func (m *Manager) Activate(nodeID string, epoch uint64) (*DeviceCertificate, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	now := m.now()
	var row DeviceCertificate
	if err := m.db.Where("node_id = ? AND epoch = ?", nodeID, epoch).First(&row).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return nil, ErrCertificateNotFound
		}
		return nil, fmt.Errorf("certmgr: load certificate: %w", err)
	}
	if row.Status == CertificateStatusRevoked || row.Status == CertificateStatusRetired {
		return nil, fmt.Errorf("certmgr: certificate %d is %s and cannot be activated", epoch, row.Status)
	}
	if now.After(row.NotAfter) {
		return nil, fmt.Errorf("%w: certificate %d expired at %s", ErrCertificateExpired, epoch,
			row.NotAfter.UTC().Format(time.RFC3339))
	}
	err := m.db.Transaction(func(tx *gorm.DB) error {
		return activateTx(tx, nodeID, epoch, frame.CertPushAck{}, now)
	})
	if err != nil {
		return nil, err
	}
	row.Status = CertificateStatusActive
	return &row, nil
}

// Retire withdraws a bundle. The ACTIVE certificate cannot be retired: that
// would leave the device with no identity and the next rotation would have no
// fallback slot.
func (m *Manager) Retire(nodeID string, epoch uint64) (*DeviceCertificate, error) {
	if nodeID == "" {
		return nil, ErrNodeIDRequired
	}
	var row DeviceCertificate
	if err := m.db.Where("node_id = ? AND epoch = ?", nodeID, epoch).First(&row).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return nil, ErrCertificateNotFound
		}
		return nil, fmt.Errorf("certmgr: load certificate: %w", err)
	}
	if row.Status == CertificateStatusActive {
		return nil, ErrActiveCertificate
	}
	now := m.now()
	if err := m.db.Model(&DeviceCertificate{}).Where("id = ?", row.ID).Updates(map[string]interface{}{
		"status":     CertificateStatusRetired,
		"updated_at": now,
	}).Error; err != nil {
		return nil, fmt.Errorf("certmgr: retire certificate: %w", err)
	}
	row.Status = CertificateStatusRetired
	return &row, nil
}

// markStalePending resolves pushes left "pending" by a previous process.
func (m *Manager) markStalePending(now time.Time) {
	cutoff := now.Add(-m.opts.PushTimeout)
	res := m.db.Model(&DeviceCertPush{}).
		Where("status = ? AND created_at < ?", PushStatusPending, cutoff).
		Updates(map[string]interface{}{
			"status":     PushStatusTimeout,
			"error_msg":  "server restarted before CERT_PUSH_ACK arrived",
			"updated_at": now,
		})
	if res.Error != nil {
		m.logger.Warnw("certmgr: reconcile pending pushes failed", "err", res.Error)
	} else if res.RowsAffected > 0 {
		m.logger.Warnw("certmgr: reconciled stale pending CERT_PUSH rows", "count", res.RowsAffected)
	}
}

// pushStatusFor maps the device verdict onto the durable status string.
func pushStatusFor(status frame.CertPushStatus) string {
	switch status {
	case frame.CertPushStatusOK:
		return PushStatusOK
	case frame.CertPushStatusReject:
		return PushStatusRejected
	case frame.CertPushStatusVerifyFailed:
		return PushStatusVerifyFailed
	case frame.CertPushStatusTrialFailed:
		return PushStatusTrialFailed
	default:
		return fmt.Sprintf("%s(%d)", PushStatusUnknown, uint8(status))
	}
}

func truncate(s string, max int) string {
	if len(s) <= max {
		return s
	}
	return s[:max]
}
