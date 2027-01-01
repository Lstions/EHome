package nodemgr

import (
	"testing"
	"time"

	"ehome/backend/internal/models"
	"ehome/backend/internal/provisioning"
	"ehome/backend/internal/websocket"
	"ehome/backend/testutil"
)

// Hello 仍通过内部短时会话消费名称创建节点（真实 ClaimManager + 完整测试库）。
func TestHandleHelloConsumesProvisioningSessionName(t *testing.T) {
	db := testutil.OpenTestDB(t)
	mock := &senderMockDownlink{}
	mgr := &Manager{db: db, downlink: mock, wsHub: websocket.NewHub()}
	mgr.syncGate = NewSyncGate(mgr, nil)
	sessionMgr := provisioning.NewClaimManager(db, nil, nil, provisioning.ClaimManagerOptions{
		TTL: 30 * time.Minute,
		Now: time.Now,
	})
	mgr.SetDeviceClaimConsumer(sessionMgr)
	const deviceID = "prov-hello-node"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)
	if err := db.Create(&models.DeviceClaim{NodeID: deviceID, Name: "客厅设备", Status: provisioning.ClaimStatusPending, ExpiresAt: time.Now().Add(time.Hour)}).Error; err != nil {
		t.Fatalf("seed internal session: %v", err)
	}
	var before int64
	if err := db.Model(&models.DeviceClaim{}).Where("node_id = ?", deviceID).Count(&before).Error; err != nil {
		t.Fatal(err)
	}
	if before != 1 {
		t.Fatalf("internal session rows = %d, want 1", before)
	}

	mgr.handleHello(deviceID, encodedHelloFor(deviceID, 301))
	mgr.wg.Wait()

	var node models.Node
	if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
		t.Fatalf("node missing after Hello: %v", err)
	}
	if node.Name != "客厅设备" {
		t.Fatalf("node name = %q, want session name", node.Name)
	}
	var after int64
	if err := db.Model(&models.DeviceClaim{}).Where("node_id = ?", deviceID).Count(&after).Error; err != nil {
		t.Fatal(err)
	}
	if after != 0 {
		t.Fatalf("internal session not consumed after Hello: rows=%d", after)
	}
	var promoted models.SecurityAuditEvent
	if err := db.Where("event_name = ?", "device_claim.promoted").First(&promoted).Error; err != nil {
		t.Fatalf("promoted audit event missing: %v", err)
	}
	if acks := countHelloAcks(mock); acks != 1 {
		t.Fatalf("HelloAck count = %d, want 1", acks)
	}
}

// 节点已存在时 Hello 正常复用节点，不因内部会话记录异常失败。
func TestHandleHelloReusesNodeAndReconcilesSession(t *testing.T) {
	db := testutil.OpenTestDB(t)
	mock := &senderMockDownlink{}
	mgr := &Manager{db: db, downlink: mock, wsHub: websocket.NewHub()}
	mgr.syncGate = NewSyncGate(mgr, nil)
	sessionMgr := provisioning.NewClaimManager(db, nil, nil, provisioning.ClaimManagerOptions{TTL: 30 * time.Minute, Now: time.Now})
	mgr.SetDeviceClaimConsumer(sessionMgr)
	const deviceID = "prov-hello-existing"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)
	if err := db.Create(&models.Node{NodeID: deviceID, Name: "原名", Status: "offline"}).Error; err != nil {
		t.Fatal(err)
	}
	// 直接种入一条残留内部会话：Hello 不应覆盖已有节点名称，且会消费清理会话。
	if err := db.Create(&models.DeviceClaim{NodeID: deviceID, Name: "会话名", Status: provisioning.ClaimStatusPending, ExpiresAt: time.Now().Add(time.Hour)}).Error; err != nil {
		t.Fatal(err)
	}
	mgr.handleHello(deviceID, encodedHelloFor(deviceID, 302))
	mgr.wg.Wait()
	var node models.Node
	if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
		t.Fatal(err)
	}
	if node.Name != "原名" {
		t.Fatalf("existing node name = %q, want unchanged", node.Name)
	}
	var after int64
	if err := db.Model(&models.DeviceClaim{}).Where("node_id = ?", deviceID).Count(&after).Error; err != nil {
		t.Fatal(err)
	}
	if after != 0 {
		t.Fatalf("stale internal session not consumed: rows=%d", after)
	}
}
