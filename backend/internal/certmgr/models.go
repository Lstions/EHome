package certmgr

import "time"

// models.go -- the certificate inventory, the BLE shared secret and the push
// audit trail.
//
// # Why these live in their own package rather than internal/models
//
// internal/models is the schema-wide model package (all tables, one
// AutoMigrate list, one defaults gate). A certificate inventory that stores
// PRIVATE KEYS is a very different kind of row from a telemetry config, and
// keeping the whole lifecycle (store, validation, push, ACK convergence) in
// one package means the rule "a private key never leaves the server except on
// an authenticated mTLS session" has exactly one place to be audited. The
// tables are still registered in the shared AutoMigrate lists -- see
// internal/database/gorm.go and internal/testutil/db.go.
//
// # What is deliberately NOT stored
//
// The CA private key. It belongs in an offline/controlled key environment
// (证书轮换方案 §2.4 step ①); the server only ever holds the CA CERTIFICATE
// (for verification and for inclusion in a push), and -- only when an operator
// explicitly configures an issuing CA for non-production use -- an issuing key
// read from a file at startup. Nothing writes a CA private key to the database.

// Device certificate lifecycle states.
//
// Mapping to the device's cert_store slot states (方案 v0.2 §5.3):
//
//	provisional -> CERT_SLOT_PROVISIONAL  staged, not yet proven to connect
//	active      -> CERT_SLOT_ACTIVE       the device's current identity
//	standby     -> CERT_SLOT_STANDBY      previously active, kept for rollback
//	retired     -> slot erased / no longer usable
//	revoked     -> administratively withdrawn (never push it again)
const (
	CertificateStatusProvisional = "provisional"
	CertificateStatusActive      = "active"
	CertificateStatusStandby     = "standby"
	CertificateStatusRetired     = "retired"
	CertificateStatusRevoked     = "revoked"
)

// Push attempt states. One row per CERT_PUSH sent, so ACK convergence is a
// query, not a log grep: "which nodes still have an unanswered push".
const (
	PushStatusPending      = "pending"
	PushStatusOK           = "ok"
	PushStatusRejected     = "rejected"
	PushStatusVerifyFailed = "verify_failed"
	PushStatusTrialFailed  = "trial_failed"
	PushStatusTimeout      = "timeout"
	PushStatusSendFailed   = "send_failed"
	PushStatusUnknown      = "unknown"
)

// DeviceCertificate is one certificate bundle in a device's inventory.
//
// (node_id, epoch) is unique: the epoch IS the device-side idempotency key
// ("must be greater than the current epoch"), so two rows with the same epoch
// would make "which material did the device actually install" unanswerable.
type DeviceCertificate struct {
	ID     uint   `gorm:"primaryKey" json:"id"`
	NodeID string `gorm:"column:node_id;size:32;not null;uniqueIndex:ux_device_cert_node_epoch" json:"node_id"`
	Epoch  uint64 `gorm:"not null;uniqueIndex:ux_device_cert_node_epoch" json:"epoch"`
	// Status is one of the CertificateStatus* constants. No gorm default tag:
	// the write paths assign it explicitly (models/defaults_gate_test.go).
	Status string `gorm:"size:16;not null;index" json:"status"`
	// Slot is the device slot last reported for this bundle (0=A, 1=B).
	// nil = unknown (never acknowledged).
	Slot              *int   `json:"slot,omitempty"`
	SubjectCN         string `gorm:"size:128;not null" json:"subject_cn"`
	IssuerCN          string `gorm:"size:128" json:"issuer_cn"`
	SerialNumber      string `gorm:"size:128" json:"serial_number"`
	FingerprintSHA256 string `gorm:"size:64;not null;index" json:"fingerprint_sha256"`
	// CAFingerprintSHA256 identifies which CA signed this certificate, so an
	// operator can tell "is this bundle on the old CA or the new one" without
	// re-parsing PEM in a browser.
	CAFingerprintSHA256 string    `gorm:"size:64" json:"ca_fingerprint_sha256"`
	NotBefore           time.Time `json:"not_before"`
	NotAfter            time.Time `gorm:"index" json:"not_after"`
	// CAPEM is the CA bundle the DEVICE is given (may contain old+new CAs).
	CAPEM string `gorm:"type:text;not null" json:"-"`
	// CertPEM is public; returning it is safe and useful for diagnostics.
	CertPEM string `gorm:"type:text;not null" json:"cert_pem"`
	// KeyPEM is the device PRIVATE key. It is excluded from JSON so no
	// accidental serialization of a model can leak it; the only exit is the
	// authenticated CERT_PUSH encoder in manager.go.
	KeyPEM    string    `gorm:"type:text;not null" json:"-"`
	CreatedBy *uint     `gorm:"index" json:"created_by,omitempty"`
	CreatedAt time.Time `json:"created_at"`
	UpdatedAt time.Time `json:"updated_at"`
}

// TableName keeps the table name explicit (GORM pluralisation is not a
// contract and renaming a table silently would strand every row).
func (DeviceCertificate) TableName() string { return "device_certificates" }

// DeviceBLEAuthKey is the 16-byte shared secret for the BLE local-management
// handshake (方案 v0.2 §6.2).
//
// It is stored server-side so a logged-in app/web client can fetch it and
// authenticate to the device locally. Stored as 32 lowercase hex characters --
// that is the API contract, and hex survives a JSON round-trip unambiguously.
type DeviceBLEAuthKey struct {
	ID     uint   `gorm:"primaryKey" json:"id"`
	NodeID string `gorm:"column:node_id;size:32;not null;uniqueIndex" json:"node_id"`
	// KeyHex is 32 hex chars, excluded from JSON: the only API response that may
	// carry it is the dedicated ble-auth-key endpoint (explicit, auditable).
	KeyHex    string     `gorm:"column:ble_auth_key;size:32;not null" json:"-"`
	RotatedAt *time.Time `json:"rotated_at,omitempty"`
	CreatedAt time.Time  `json:"created_at"`
	UpdatedAt time.Time  `json:"updated_at"`
}

func (DeviceBLEAuthKey) TableName() string { return "device_ble_auth_keys" }

// DeviceCertPush is the durable record of one CERT_PUSH attempt.
//
// Without it, ACK convergence lives only in logs and in the caller's memory:
// after a restart nobody can answer "did node X's rotation ever land?" -- and
// a half-finished rotation is exactly when the answer matters.
type DeviceCertPush struct {
	ID            uint   `gorm:"primaryKey" json:"id"`
	NodeID        string `gorm:"column:node_id;size:32;not null;index:idx_cert_push_node_epoch" json:"node_id"`
	CertificateID uint   `gorm:"index" json:"certificate_id"`
	Epoch         uint64 `gorm:"not null;index:idx_cert_push_node_epoch" json:"epoch"`
	SHA256        string `gorm:"size:64;not null" json:"sha256"`
	Status        string `gorm:"size:16;not null;index" json:"status"`
	// StatusCode is the raw device verdict (0..3, or an unrecognised number),
	// kept beside Status so a newer device's code is not lost.
	StatusCode int `json:"status_code"`
	// HasStatusCode distinguishes an ACK that said 0 (OK) from one that has not
	// arrived: both would otherwise read as zero.
	HasStatusCode  bool       `json:"has_status_code"`
	ErrorMsg       string     `gorm:"size:255" json:"error_msg,omitempty"`
	ActiveSlot     *int       `json:"active_slot,omitempty"`
	ActiveEpoch    uint64     `json:"active_epoch"`
	HasActiveEpoch bool       `json:"has_active_epoch"`
	RequestedBy    *uint      `gorm:"index" json:"requested_by,omitempty"`
	CreatedAt      time.Time  `json:"created_at"`
	UpdatedAt      time.Time  `json:"updated_at"`
	AckedAt        *time.Time `json:"acked_at,omitempty"`
}

func (DeviceCertPush) TableName() string { return "device_cert_pushes" }
