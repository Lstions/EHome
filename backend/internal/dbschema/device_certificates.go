package dbschema

import (
	"fmt"

	"gorm.io/gorm"
)

// device_certificates.go -- schema guarantees the certificate inventory needs
// that GORM tags cannot express.
//
// # The invariant
//
// A node has AT MOST ONE active certificate. Two active rows would make "which
// identity is this device presenting" a function of row order, and the rotation
// flow (activate the new bundle, demote the old to standby) would silently leave
// the old one usable if the demotion were ever skipped.
//
// AutoMigrate cannot express a PARTIAL unique index (`... WHERE status='active'`),
// so it is created here with raw DDL -- and the call site list is the same as the
// rest of this package (internal/database/gorm.go for production,
// internal/testutil/db.go for tests). Missing the test call site is how the
// source_group partial index once passed only in production (§ EnsureSourceGroupSchema).
//
// # Fail-closed on existing duplicates
//
// If a legacy database already contains two active rows, creating the index would
// fail with a message that does not name the node. The pre-check reports the
// node ids so the operator can converge them deliberately instead of guessing.
func EnsureDeviceCertificateSchema(db *gorm.DB) error {
	if db == nil {
		return fmt.Errorf("device certificate schema: database is nil")
	}
	if !db.Migrator().HasTable("device_certificates") {
		return nil // nothing to guarantee yet (test/partial schemas)
	}

	type duplicate struct {
		NodeID string
		Cnt    int64
	}
	var dups []duplicate
	if err := db.Raw("SELECT node_id, COUNT(*) AS cnt FROM device_certificates " +
		"WHERE status = 'active' GROUP BY node_id HAVING COUNT(*) > 1 LIMIT 5").
		Scan(&dups).Error; err != nil {
		return fmt.Errorf("device certificate schema: check duplicate active rows: %w", err)
	}
	if len(dups) > 0 {
		return fmt.Errorf("device certificate schema: %d node(s) have more than one ACTIVE certificate %+v; "+
			"activate at most one bundle per node (retire or demote the others) and restart",
			len(dups), dups)
	}

	if err := db.Exec("CREATE UNIQUE INDEX IF NOT EXISTS ux_device_cert_one_active " +
		"ON device_certificates (node_id) WHERE status = 'active'").Error; err != nil {
		return fmt.Errorf("device certificate schema: create one-active index: %w", err)
	}

	// (node_id, epoch) uniqueness is what makes the device-side idempotency key
	// usable as a correlation key. The GORM tag already declares it; creating it
	// here as well keeps pre-tag databases (rolled forward, not recreated) honest.
	if err := db.Exec("CREATE UNIQUE INDEX IF NOT EXISTS ux_device_cert_node_epoch " +
		"ON device_certificates (node_id, epoch)").Error; err != nil {
		return fmt.Errorf("device certificate schema: create node/epoch index: %w", err)
	}

	if db.Migrator().HasTable("device_cert_pushes") {
		if err := db.Exec("CREATE INDEX IF NOT EXISTS idx_device_cert_pushes_node_epoch " +
			"ON device_cert_pushes (node_id, epoch)").Error; err != nil {
			return fmt.Errorf("device certificate schema: create push index: %w", err)
		}
		if err := db.Exec("CREATE INDEX IF NOT EXISTS idx_device_cert_pushes_pending " +
			"ON device_cert_pushes (status, created_at)").Error; err != nil {
			return fmt.Errorf("device certificate schema: create pending-push index: %w", err)
		}
	}
	return nil
}
