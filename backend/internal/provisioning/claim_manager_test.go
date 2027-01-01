package provisioning

import (
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/deviceauth/psktls"
	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"gorm.io/gorm"
)

type claimNoopPublisher struct{}

func (claimNoopPublisher) Publish(nodeID string, payload []byte) error { return nil }

type claimTestClock struct {
	now time.Time
}

func (c *claimTestClock) Now() time.Time { return c.now }

func (c *claimTestClock) Advance(d time.Duration) { c.now = c.now.Add(d) }

var claimTestBaseTime = time.Date(2026, 12, 31, 12, 0, 0, 0, time.UTC)

func newClaimTestEnv(t *testing.T, needKeys bool) (*ClaimManager, *gorm.DB, *certmgr.Manager, *psktls.KeyManager, *claimTestClock, string) {
	t.Helper()
	db := testutil.OpenTestDB(t)
	certMgr, err := certmgr.NewManager(db, claimNoopPublisher{}, certmgr.Options{})
	if err != nil {
		t.Fatalf("certmgr.NewManager: %v", err)
	}
	var keyMgr *psktls.KeyManager
	keyPath := ""
	if needKeys {
		keyPath = filepath.Join(t.TempDir(), "link-psk.keys")
		if err := os.WriteFile(keyPath, []byte("# test\n"), 0o600); err != nil {
			t.Fatal(err)
		}
		keyMgr, err = psktls.OpenKeyManager(keyPath)
		if err != nil {
			t.Skipf("psktls unavailable in this build: %v", err)
		}
		t.Cleanup(keyMgr.Close)
	}
	clock := &claimTestClock{now: claimTestBaseTime}
	mgr := NewClaimManager(db, certMgr, keyMgr, ClaimManagerOptions{
		TTL:        30 * time.Minute,
		PublicHost: "ehome.example.test",
		PublicPort: 8443,
		Now:        clock.Now,
	})
	return mgr, db, certMgr, keyMgr, clock, keyPath
}

func countClaims(t *testing.T, db *gorm.DB) int64 {
	t.Helper()
	var n int64
	if err := db.Model(&models.DeviceClaim{}).Count(&n).Error; err != nil {
		t.Fatalf("count claims: %v", err)
	}
	return n
}

func countNodes(t *testing.T, db *gorm.DB) int64 {
	t.Helper()
	var n int64
	if err := db.Model(&models.Node{}).Count(&n).Error; err != nil {
		t.Fatalf("count nodes: %v", err)
	}
	return n
}

func auditEventsFor(t *testing.T, db *gorm.DB, eventName string) []models.SecurityAuditEvent {
	t.Helper()
	var events []models.SecurityAuditEvent
	if err := db.Where("event_name = ?", eventName).Order("id").Find(&events).Error; err != nil {
		t.Fatalf("load audit events %s: %v", eventName, err)
	}
	return events
}

func TestClaimLookupNodeStatesAndReconcile(t *testing.T) {
	mgr, db, _, _, _, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	lookup, err := mgr.LookupNode(ctx, "node-1")
	if err != nil {
		t.Fatal(err)
	}
	if lookup.State != ClaimStateNew || lookup.Node != nil {
		t.Fatalf("lookup new = %+v", lookup)
	}
	if _, _, err := mgr.StartSession(ctx, "node-1", "设备A", Actor{UserID: 1, Name: "alice"}); err != nil {
		t.Fatal(err)
	}
	// 内部活跃会话不暴露：lookup 仍返回 new，且不删除会话。
	lookup, err = mgr.LookupNode(ctx, "node-1")
	if err != nil {
		t.Fatal(err)
	}
	if lookup.State != ClaimStateNew || lookup.Node != nil {
		t.Fatalf("lookup with internal session = %+v, want new", lookup)
	}
	if countClaims(t, db) != 1 {
		t.Fatal("LookupNode removed active session for non-node")
	}
	// 节点出现后：返回 node，并删除残留会话。
	node := models.Node{NodeID: "node-1", Name: "已上线", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	lookup, err = mgr.LookupNode(ctx, "node-1")
	if err != nil {
		t.Fatal(err)
	}
	if lookup.State != ClaimStateNode || lookup.Node == nil || lookup.Node.NodeID != "node-1" || lookup.Node.Name != "已上线" {
		t.Fatalf("lookup node = %+v", lookup)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("lookup did not reconcile stale claim for existing node")
	}
	events := auditEventsFor(t, db, "device_claim.cancelled")
	if len(events) != 1 || !strings.Contains(events[0].Metadata, "node_exists") {
		t.Fatalf("cancelled audit = %+v", events)
	}
	if _, err := mgr.LookupNode(ctx, "a b"); !errors.Is(err, ErrInvalidNodeID) {
		t.Fatalf("LookupNode(invalid) err = %v, want ErrInvalidNodeID", err)
	}
}

// 软删除节点视为不存在：lookup 返回 new，并保留其残留会话。
func TestClaimLookupNodeTreatsSoftDeletedNodeAsNew(t *testing.T) {
	mgr, db, _, _, _, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	if _, _, err := mgr.StartSession(ctx, "node-soft", "会话", Actor{UserID: 1, Name: "a"}); err != nil {
		t.Fatal(err)
	}
	node := models.Node{NodeID: "node-soft", Name: "旧节点", Status: "offline"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Delete(&node).Error; err != nil {
		t.Fatal(err)
	}
	lookup, err := mgr.LookupNode(ctx, "node-soft")
	if err != nil {
		t.Fatalf("LookupNode(soft-deleted): %v", err)
	}
	if lookup.State != ClaimStateNew || lookup.Node != nil {
		t.Fatalf("LookupNode(soft-deleted) = %+v, want new", lookup)
	}
	if countClaims(t, db) != 1 {
		t.Fatal("LookupNode deleted session for soft-deleted node")
	}
}

func TestClaimIssueNodeBundleOnlyForExistingNode(t *testing.T) {
	mgr, db, _, _, _, keyPath := newClaimTestEnv(t, true)
	ctx := context.Background()
	if _, err := mgr.IssueNodeBundle(ctx, "node-missing"); !errors.Is(err, ErrNodeNotFound) {
		t.Fatalf("IssueNodeBundle(missing) err = %v, want ErrNodeNotFound", err)
	}
	if countNodes(t, db) != 0 || countClaims(t, db) != 0 {
		t.Fatal("IssueNodeBundle created a node or claim")
	}
	node := models.Node{NodeID: "node-1", Name: "已存在", Status: "offline"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	bundle, err := mgr.IssueNodeBundle(ctx, "node-1")
	if err != nil {
		t.Fatalf("IssueNodeBundle: %v", err)
	}
	if bundle.NodeID != "node-1" || len(bundle.BLEAuthKey) != 32 || len(bundle.LinkPSK) != 64 {
		t.Fatalf("unexpected node bundle: %+v", bundle)
	}
	if bundle.LinkHost != "ehome.example.test" || bundle.LinkPort != 8443 {
		t.Fatalf("node bundle address = %s:%d", bundle.LinkHost, bundle.LinkPort)
	}
	if countNodes(t, db) != 1 || countClaims(t, db) != 0 {
		t.Fatalf("node bundle changed rows: nodes=%d claims=%d", countNodes(t, db), countClaims(t, db))
	}
	stored, err := psktls.LoadKeyFile(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	if hex.EncodeToString(stored["node-1"]) != bundle.LinkPSK {
		t.Fatal("node bundle link_psk not persisted")
	}
	events := auditEventsFor(t, db, "node.provisioning_bundle_issued")
	if len(events) != 1 || strings.Contains(events[0].Metadata, bundle.LinkPSK) || strings.Contains(events[0].Metadata, bundle.BLEAuthKey) {
		t.Fatalf("node bundle audit = %+v", events)
	}
	// 软删除节点视为不存在。
	if err := db.Delete(&node).Error; err != nil {
		t.Fatal(err)
	}
	if _, err := mgr.IssueNodeBundle(ctx, "node-1"); !errors.Is(err, ErrNodeNotFound) {
		t.Fatalf("IssueNodeBundle(soft-deleted node) err = %v, want ErrNodeNotFound", err)
	}
}

func TestClaimCancelRetainsKeys(t *testing.T) {
	mgr, db, certMgr, _, _, keyPath := newClaimTestEnv(t, true)
	ctx := context.Background()
	session, created, err := mgr.StartSession(ctx, "node-1", "", Actor{UserID: 1, Name: "a"})
	if err != nil || !created {
		t.Fatalf("StartSession: created=%v err=%v", created, err)
	}
	if err := mgr.Cancel(ctx, session.SessionID); err != nil {
		t.Fatalf("Cancel: %v", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("Cancel did not delete session")
	}
	if got := len(auditEventsFor(t, db, "device_claim.cancelled")); got != 1 {
		t.Fatalf("cancelled audit events = %d, want 1", got)
	}
	// 已生成的 BLE key 与 PSK 保留：设备可能已收到配置。
	bleKey, ok, err := certMgr.BLEKey("node-1")
	if err != nil || !ok || bleKey != session.BLEAuthKey {
		t.Fatalf("BLE key removed by Cancel: key=%q ok=%v err=%v", bleKey, ok, err)
	}
	stored, err := psktls.LoadKeyFile(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	if hex.EncodeToString(stored["node-1"]) != session.LinkPSK {
		t.Fatal("PSK removed by Cancel")
	}
	if err := mgr.Cancel(ctx, session.SessionID); !errors.Is(err, ErrClaimNotFound) {
		t.Fatalf("second Cancel err = %v, want ErrClaimNotFound", err)
	}
}

func TestClaimCleanupExpiredAndStale(t *testing.T) {
	mgr, db, _, _, clock, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	if _, _, err := mgr.StartSession(ctx, "node-expiring", "", Actor{UserID: 1, Name: "a"}); err != nil {
		t.Fatal(err)
	}
	// 直接种入：已过期 claim 与“活跃 node 已存在”的未过期 stale claim。
	now := clock.now
	if err := db.Create(&models.DeviceClaim{NodeID: "node-past", Name: "", Status: ClaimStatusPending, ExpiresAt: now.Add(-time.Minute)}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Create(&models.DeviceClaim{NodeID: "node-stale", Name: "", Status: ClaimStatusPending, ExpiresAt: now.Add(time.Hour)}).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Create(&models.Node{NodeID: "node-stale", Name: "stale", Status: "online"}).Error; err != nil {
		t.Fatal(err)
	}
	// 软删除节点视为不存在：其残留 claim 不得被当成 stale 清理。
	if err := db.Create(&models.DeviceClaim{NodeID: "node-soft-deleted", Name: "", Status: ClaimStatusPending, ExpiresAt: now.Add(time.Hour)}).Error; err != nil {
		t.Fatal(err)
	}
	softNode := models.Node{NodeID: "node-soft-deleted", Name: "deleted", Status: "offline"}
	if err := db.Create(&softNode).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Delete(&softNode).Error; err != nil {
		t.Fatal(err)
	}
	clock.Advance(31 * time.Minute)
	removed, err := mgr.CleanupExpired(ctx, clock.now)
	if err != nil {
		t.Fatalf("CleanupExpired: %v", err)
	}
	if removed != 3 || countClaims(t, db) != 1 {
		t.Fatalf("CleanupExpired removed=%d rows=%d, want 3/1", removed, countClaims(t, db))
	}
	if got := len(auditEventsFor(t, db, "device_claim.expired")); got != 2 {
		t.Fatalf("expired audit events = %d, want 2", got)
	}
	cancelled := auditEventsFor(t, db, "device_claim.cancelled")
	if len(cancelled) != 1 || !strings.Contains(cancelled[0].Metadata, "node_exists") {
		t.Fatalf("stale cleanup audit = %+v", cancelled)
	}
	again, err := mgr.CleanupExpired(ctx, clock.now)
	if err != nil || again != 0 {
		t.Fatalf("second CleanupExpired = %d, %v; want 0, nil", again, err)
	}
	var leftover models.DeviceClaim
	if err := db.Where("node_id = ?", "node-soft-deleted").First(&leftover).Error; err != nil {
		t.Fatalf("soft-deleted node claim was removed: %v", err)
	}
}

func TestClaimRunCleanupStopsOnContextCancel(t *testing.T) {
	mgr, _, _, _, _, _ := newClaimTestEnv(t, false)
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		mgr.RunCleanup(ctx, 5*time.Millisecond)
		close(done)
	}()
	cancel()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatal("RunCleanup did not stop after context cancellation")
	}
}

func TestClaimConsumeAndPeekForHello(t *testing.T) {
	mgr, db, _, _, clock, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	if name, found, err := mgr.PeekClaim(ctx, "node-none"); err != nil || found || name != "" {
		t.Fatalf("PeekClaim(none) = %q,%v,%v", name, found, err)
	}
	if name, consumed, err := mgr.ConsumeForNode(ctx, "node-none"); err != nil || consumed || name != "" {
		t.Fatalf("ConsumeForNode(none) = %q,%v,%v", name, consumed, err)
	}
	if _, _, err := mgr.StartSession(ctx, "node-1", "我的设备", Actor{UserID: 1, Name: "a"}); err != nil {
		t.Fatal(err)
	}
	name, found, err := mgr.PeekClaim(ctx, "node-1")
	if err != nil || !found || name != "我的设备" {
		t.Fatalf("PeekClaim = %q,%v,%v", name, found, err)
	}
	if countClaims(t, db) != 1 {
		t.Fatal("PeekClaim must not consume the claim")
	}
	name, consumed, err := mgr.ConsumeForNode(ctx, "node-1")
	if err != nil || !consumed || name != "我的设备" {
		t.Fatalf("ConsumeForNode = %q,%v,%v", name, consumed, err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("ConsumeForNode did not delete claim")
	}
	if got := len(auditEventsFor(t, db, "device_claim.promoted")); got != 1 {
		t.Fatalf("promoted audit events = %d, want 1", got)
	}
	if name, consumed, err := mgr.ConsumeForNode(ctx, "node-1"); err != nil || consumed || name != "" {
		t.Fatalf("second ConsumeForNode = %q,%v,%v", name, consumed, err)
	}

	// 过期会话不参与 Hello 取名/消费。
	if _, _, err := mgr.StartSession(ctx, "node-expired", "过期设备", Actor{UserID: 1, Name: "a"}); err != nil {
		t.Fatal(err)
	}
	clock.Advance(31 * time.Minute)
	if name, found, err := mgr.PeekClaim(ctx, "node-expired"); err != nil || found || name != "" {
		t.Fatalf("PeekClaim(expired) = %q,%v,%v", name, found, err)
	}
	if name, consumed, err := mgr.ConsumeForNode(ctx, "node-expired"); err != nil || consumed || name != "" {
		t.Fatalf("ConsumeForNode(expired) = %q,%v,%v", name, consumed, err)
	}
}

func TestClaimPublicAddress(t *testing.T) {
	var nilMgr *ClaimManager
	if _, _, ok := nilMgr.PublicAddress(); ok {
		t.Fatal("nil manager reported a configured public address")
	}
	noAddr := NewClaimManager(nil, nil, nil, ClaimManagerOptions{})
	if _, _, ok := noAddr.PublicAddress(); ok {
		t.Fatal("empty public address reported configured")
	}
	mgr := NewClaimManager(nil, nil, nil, ClaimManagerOptions{PublicHost: " ehome.example.test ", PublicPort: 8443})
	host, port, ok := mgr.PublicAddress()
	if !ok || host != "ehome.example.test" || port != 8443 {
		t.Fatalf("PublicAddress() = %q,%d,%v", host, port, ok)
	}
}

func TestClaimStartSessionCreateAndReuseUpdatesNameAndExpiry(t *testing.T) {
	mgr, db, _, _, clock, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	session, created, err := mgr.StartSession(ctx, "node-1", "客厅设备", Actor{UserID: 7, Name: "alice"})
	if err != nil {
		t.Fatalf("StartSession: %v", err)
	}
	if !created || session.SessionID == 0 {
		t.Fatalf("first StartSession created=%v session=%+v", created, session)
	}
	if session.NodeID != "node-1" || len(session.BLEAuthKey) != 32 || len(session.LinkPSK) != 64 {
		t.Fatalf("unexpected session material: %+v", session)
	}
	if session.LinkHost != "ehome.example.test" || session.LinkPort != 8443 {
		t.Fatalf("session address = %s:%d", session.LinkHost, session.LinkPort)
	}
	var row models.DeviceClaim
	if err := db.First(&row, session.SessionID).Error; err != nil {
		t.Fatal(err)
	}
	if row.Name != "客厅设备" || row.Status != ClaimStatusPending || !row.ExpiresAt.Equal(clock.now.Add(30*time.Minute)) {
		t.Fatalf("stored session after create = %+v", row)
	}
	if row.BundleIssuedAt == nil || !row.BundleIssuedAt.Equal(clock.now) {
		t.Fatalf("bundle_issued_at = %v, want %v", row.BundleIssuedAt, clock.now)
	}
	if countNodes(t, db) != 0 {
		t.Fatal("StartSession created a Node")
	}
	// 响应 JSON 不得包含 claim 字段或 claim 概念。
	raw, err := json.Marshal(session)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(raw), "claim") {
		t.Fatalf("session JSON contains claim field: %s", raw)
	}

	// 复用活跃内部会话：同一 session_id，更新 name 与 expires，不新增记录。
	clock.Advance(5 * time.Minute)
	reused, created, err := mgr.StartSession(ctx, "node-1", "新名称", Actor{UserID: 8, Name: "bob"})
	if err != nil {
		t.Fatalf("reuse StartSession: %v", err)
	}
	if created || reused.SessionID != session.SessionID {
		t.Fatalf("reuse created=%v sessionID=%d, want false/%d", created, reused.SessionID, session.SessionID)
	}
	if reused.BLEAuthKey != session.BLEAuthKey || reused.LinkPSK != session.LinkPSK {
		t.Fatal("reuse regenerated keys for an active internal session")
	}
	if err := db.First(&row, session.SessionID).Error; err != nil {
		t.Fatal(err)
	}
	if row.Name != "新名称" {
		t.Fatalf("reused session name = %q, want updated name", row.Name)
	}
	if !row.ExpiresAt.Equal(clock.now.Add(30 * time.Minute)) {
		t.Fatalf("reused session expires_at = %v, want %v", row.ExpiresAt, clock.now.Add(30*time.Minute))
	}
	if countClaims(t, db) != 1 {
		t.Fatalf("claim rows after reuse = %d, want 1", countClaims(t, db))
	}
	if got := len(auditEventsFor(t, db, "device_claim.created")); got != 1 {
		t.Fatalf("created audit events = %d, want 1", got)
	}
	if got := len(auditEventsFor(t, db, "device_claim.bundle_issued")); got != 2 {
		t.Fatalf("bundle_issued audit events = %d, want 2", got)
	}
}

// 复用活跃会话时本次 name 为空：保留原名称，仅续期。
func TestClaimStartSessionReuseWithEmptyNameKeepsExistingName(t *testing.T) {
	mgr, db, _, _, clock, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	session, created, err := mgr.StartSession(ctx, "node-1", "原名称", Actor{UserID: 7, Name: "alice"})
	if err != nil || !created {
		t.Fatalf("StartSession: created=%v err=%v", created, err)
	}
	clock.Advance(5 * time.Minute)
	reused, created, err := mgr.StartSession(ctx, "node-1", "   ", Actor{UserID: 8, Name: "bob"})
	if err != nil {
		t.Fatalf("reuse StartSession: %v", err)
	}
	if created || reused.SessionID != session.SessionID {
		t.Fatalf("reuse created=%v sessionID=%d, want false/%d", created, reused.SessionID, session.SessionID)
	}
	var row models.DeviceClaim
	if err := db.First(&row, session.SessionID).Error; err != nil {
		t.Fatal(err)
	}
	if row.Name != "原名称" {
		t.Fatalf("reused session name = %q, want original name kept", row.Name)
	}
	if !row.ExpiresAt.Equal(clock.now.Add(30 * time.Minute)) {
		t.Fatalf("reused session expires_at = %v, want %v", row.ExpiresAt, clock.now.Add(30*time.Minute))
	}
	if countClaims(t, db) != 1 {
		t.Fatalf("claim rows after reuse = %d, want 1", countClaims(t, db))
	}
	if got := len(auditEventsFor(t, db, "device_claim.created")); got != 1 {
		t.Fatalf("created audit events = %d, want 1", got)
	}
}

// 软删除节点视为不存在：StartSession 可为其新建会话（created=true，不返回 ErrNodeExists）。
func TestClaimStartSessionTreatsSoftDeletedNodeAsNew(t *testing.T) {
	mgr, db, _, _, _, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	deleted := models.Node{NodeID: "node-deleted", Name: "旧节点", Status: "offline"}
	if err := db.Create(&deleted).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Delete(&deleted).Error; err != nil {
		t.Fatal(err)
	}
	session, created, err := mgr.StartSession(ctx, "node-deleted", "新设备", Actor{UserID: 1, Name: "a"})
	if err != nil || !created {
		t.Fatalf("StartSession(soft-deleted node): created=%v err=%v", created, err)
	}
	if session.NodeID != "node-deleted" || session.SessionID == 0 {
		t.Fatalf("session for soft-deleted node = %+v", session)
	}
	if countClaims(t, db) != 1 {
		t.Fatalf("claim rows = %d, want 1", countClaims(t, db))
	}
	var row models.DeviceClaim
	if err := db.First(&row, session.SessionID).Error; err != nil {
		t.Fatal(err)
	}
	if row.Name != "新设备" || row.Status != ClaimStatusPending {
		t.Fatalf("stored session = %+v", row)
	}
}

func TestClaimStartSessionExpiredReplacedAndNodeConflict(t *testing.T) {
	mgr, db, _, _, clock, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	first, created, err := mgr.StartSession(ctx, "node-1", "old", Actor{UserID: 1, Name: "a"})
	if err != nil || !created {
		t.Fatalf("StartSession: created=%v err=%v", created, err)
	}
	clock.Advance(31 * time.Minute)
	second, created, err := mgr.StartSession(ctx, "node-1", "new", Actor{UserID: 1, Name: "a"})
	if err != nil || !created {
		t.Fatalf("StartSession(expired): created=%v err=%v", created, err)
	}
	if second.SessionID == first.SessionID {
		t.Fatal("expired internal session was reused instead of replaced")
	}
	if countClaims(t, db) != 1 {
		t.Fatalf("claim rows = %d, want 1", countClaims(t, db))
	}
	if got := len(auditEventsFor(t, db, "device_claim.expired")); got != 1 {
		t.Fatalf("expired audit events = %d, want 1", got)
	}

	// 节点已存在：返回 ErrNodeExists，并清理该节点残留内部会话。
	if err := db.Create(&models.Node{NodeID: "node-1", Name: "节点", Status: "online"}).Error; err != nil {
		t.Fatal(err)
	}
	if _, _, err := mgr.StartSession(ctx, "node-1", "x", Actor{}); !errors.Is(err, ErrNodeExists) {
		t.Fatalf("StartSession(existing node) err = %v, want ErrNodeExists", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("existing-node StartSession left an internal session behind")
	}
}

func TestClaimStartSessionValidation(t *testing.T) {
	mgr, db, _, _, _, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	for _, nodeID := range []string{"", "a b", "a=b", "#a", strings.Repeat("a", 33)} {
		if _, _, err := mgr.StartSession(ctx, nodeID, "", Actor{}); !errors.Is(err, ErrInvalidNodeID) {
			t.Errorf("StartSession(%q) err = %v, want ErrInvalidNodeID", nodeID, err)
		}
	}
	if _, _, err := mgr.StartSession(ctx, "node-1", strings.Repeat("名", 65), Actor{}); !errors.Is(err, ErrInvalidName) {
		t.Errorf("StartSession(overlong name) err = %v, want ErrInvalidName", err)
	}
	if _, _, err := mgr.StartSession(ctx, "node-1", "bad\nname", Actor{}); !errors.Is(err, ErrInvalidName) {
		t.Errorf("StartSession(control-char name) err = %v, want ErrInvalidName", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("invalid StartSession left an internal session")
	}
}

func TestClaimStartSessionUnavailableLeavesNoSession(t *testing.T) {
	ctx := context.Background()
	// 无 KeyManager（未配置）：新建直接 503，无残留。
	mgr, db, _, _, clock, _ := newClaimTestEnv(t, false)
	if _, _, err := mgr.StartSession(ctx, "node-1", "", Actor{}); !errors.Is(err, ErrProvisioningUnavailable) {
		t.Fatalf("StartSession(unconfigured) err = %v, want ErrProvisioningUnavailable", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("unconfigured StartSession left an internal session")
	}
	// 预先遗留的活跃记录在未配置调用时也会被清理。
	if err := db.Create(&models.DeviceClaim{NodeID: "node-old", Name: "old", Status: ClaimStatusPending, ExpiresAt: clock.now.Add(time.Hour)}).Error; err != nil {
		t.Fatal(err)
	}
	if _, _, err := mgr.StartSession(ctx, "node-old", "", Actor{}); !errors.Is(err, ErrProvisioningUnavailable) {
		t.Fatalf("StartSession(unconfigured, stale row) err = %v, want ErrProvisioningUnavailable", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("unconfigured StartSession left a stale internal session")
	}
}

func TestClaimStartSessionIssueFailureRollsBack(t *testing.T) {
	mgr, db, _, keyMgr, _, _ := newClaimTestEnv(t, true)
	ctx := context.Background()
	session, created, err := mgr.StartSession(ctx, "node-1", "first", Actor{UserID: 1, Name: "a"})
	if err != nil || !created {
		t.Fatalf("StartSession: created=%v err=%v", created, err)
	}
	// 关闭 KeyManager 使后续 EnsureKey 失败（模拟签发失败），复用的内部记录必须被删除。
	keyMgr.Close()
	if _, _, err := mgr.StartSession(ctx, "node-1", "second", Actor{UserID: 1, Name: "a"}); !errors.Is(err, ErrProvisioningUnavailable) {
		t.Fatalf("StartSession(issue failure, reuse) err = %v, want ErrProvisioningUnavailable", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("issue failure on reused session left internal record behind")
	}
	if _, _, err := mgr.StartSession(ctx, "node-2", "new", Actor{UserID: 1, Name: "a"}); !errors.Is(err, ErrProvisioningUnavailable) {
		t.Fatalf("StartSession(issue failure, new) err = %v, want ErrProvisioningUnavailable", err)
	}
	if countClaims(t, db) != 0 {
		t.Fatal("issue failure on new session left internal record behind")
	}
	if session.SessionID == 0 {
		t.Fatal("first session ID missing")
	}
}
