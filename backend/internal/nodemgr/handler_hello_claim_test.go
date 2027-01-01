package nodemgr

import (
	"context"
	"errors"
	"sync"
	"testing"

	"ehome/backend/internal/models"
)

// recordingClaimConsumer 是 DeviceClaimConsumer 的测试桩。
type recordingClaimConsumer struct {
	mu           sync.Mutex
	peekName     string
	peekFound    bool
	peekErr      error
	consumeName  string
	consumeErr   error
	peekCalls    int
	consumeCalls int
	consumed     bool
}

func (c *recordingClaimConsumer) PeekClaim(ctx context.Context, nodeID string) (string, bool, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.peekCalls++
	if c.peekErr != nil {
		return "", false, c.peekErr
	}
	return c.peekName, c.peekFound, nil
}

func (c *recordingClaimConsumer) ConsumeForNode(ctx context.Context, nodeID string) (string, bool, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.consumeCalls++
	if c.consumeErr != nil {
		return "", false, c.consumeErr
	}
	if c.consumed {
		return "", false, nil
	}
	c.consumed = true
	name := c.consumeName
	if name == "" {
		name = c.peekName
	}
	return name, true, nil
}

func (c *recordingClaimConsumer) counts() (int, int) {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.peekCalls, c.consumeCalls
}

func TestHandleHelloAdoptsClaimNameForNewAndRevivedNode(t *testing.T) {
	t.Run("new node uses claim name and consumes claim", func(t *testing.T) {
		mgr, db, mock := newHelloTestManager(t)
		const deviceID = "claim-new-node"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		consumer := &recordingClaimConsumer{peekName: "客厅设备", peekFound: true, consumeName: "客厅设备"}
		mgr.SetDeviceClaimConsumer(consumer)
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 211))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatalf("node missing after Hello: %v", err)
		}
		if node.Name != "客厅设备" {
			t.Fatalf("new node name = %q, want claim name", node.Name)
		}
		if acks := countHelloAcks(mock); acks != 1 {
			t.Fatalf("HelloAck count = %d, want 1", acks)
		}
		peeks, consumes := consumer.counts()
		if peeks != 1 || consumes != 1 {
			t.Fatalf("peek/consume calls = %d/%d, want 1/1", peeks, consumes)
		}
	})

	t.Run("revived soft-deleted node with empty name uses claim name", func(t *testing.T) {
		mgr, db, mock := newHelloTestManager(t)
		const deviceID = "claim-revive-node"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		deleted := models.Node{NodeID: deviceID, Name: "", Status: "offline"}
		if err := db.Create(&deleted).Error; err != nil {
			t.Fatal(err)
		}
		if err := db.Delete(&deleted).Error; err != nil {
			t.Fatal(err)
		}
		mgr.SetDeviceClaimConsumer(&recordingClaimConsumer{peekName: "复活设备", peekFound: true, consumeName: "复活设备"})
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 212))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Unscoped().Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatalf("node missing: %v", err)
		}
		if node.DeletedAt.Valid {
			t.Fatal("soft-deleted node was not revived")
		}
		if node.Name != "复活设备" {
			t.Fatalf("revived node name = %q, want claim name", node.Name)
		}
		if acks := countHelloAcks(mock); acks != 1 {
			t.Fatalf("HelloAck count = %d, want 1", acks)
		}
	})

	t.Run("existing live node keeps its name even with stale claim", func(t *testing.T) {
		mgr, db, _ := newHelloTestManager(t)
		const deviceID = "claim-existing-node"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		if err := db.Create(&models.Node{NodeID: deviceID, Name: "原有名称", Status: "offline"}).Error; err != nil {
			t.Fatal(err)
		}
		consumer := &recordingClaimConsumer{peekName: "认领名称", peekFound: true, consumeName: "认领名称"}
		mgr.SetDeviceClaimConsumer(consumer)
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 213))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatal(err)
		}
		if node.Name != "原有名称" {
			t.Fatalf("existing node name = %q, want unchanged", node.Name)
		}
		// 既有节点的残留认领仍会被消费清理。
		_, consumes := consumer.counts()
		if consumes != 1 {
			t.Fatalf("consume calls = %d, want 1", consumes)
		}
	})

	t.Run("revived soft-deleted node with existing name adopts new claim name", func(t *testing.T) {
		mgr, db, mock := newHelloTestManager(t)
		const deviceID = "claim-revive-rename-node"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		deleted := models.Node{NodeID: deviceID, Name: "旧名称", Status: "offline"}
		if err := db.Create(&deleted).Error; err != nil {
			t.Fatal(err)
		}
		if err := db.Delete(&deleted).Error; err != nil {
			t.Fatal(err)
		}
		mgr.SetDeviceClaimConsumer(&recordingClaimConsumer{peekName: "新会话名称", peekFound: true, consumeName: "新会话名称"})
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 217))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Unscoped().Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatalf("node missing: %v", err)
		}
		if node.DeletedAt.Valid {
			t.Fatal("soft-deleted node was not revived")
		}
		if node.Name != "新会话名称" {
			t.Fatalf("revived node name = %q, want new claim name", node.Name)
		}
		if acks := countHelloAcks(mock); acks != 1 {
			t.Fatalf("HelloAck count = %d, want 1", acks)
		}
	})

	t.Run("revived soft-deleted node without claim keeps old name", func(t *testing.T) {
		mgr, db, mock := newHelloTestManager(t)
		const deviceID = "claim-revive-keep-node"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		deleted := models.Node{NodeID: deviceID, Name: "旧名称", Status: "offline"}
		if err := db.Create(&deleted).Error; err != nil {
			t.Fatal(err)
		}
		if err := db.Delete(&deleted).Error; err != nil {
			t.Fatal(err)
		}
		mgr.SetDeviceClaimConsumer(&recordingClaimConsumer{peekFound: false})
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 218))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Unscoped().Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatalf("node missing: %v", err)
		}
		if node.DeletedAt.Valid {
			t.Fatal("soft-deleted node was not revived")
		}
		if node.Name != "旧名称" {
			t.Fatalf("revived node name = %q, want old name preserved", node.Name)
		}
		if acks := countHelloAcks(mock); acks != 1 {
			t.Fatalf("HelloAck count = %d, want 1", acks)
		}
	})
}

func TestHandleHelloWithoutClaimKeepsExistingBehavior(t *testing.T) {
	mgr, db, mock := newHelloTestManager(t)
	const deviceID = "no-claim-node"
	nodeIDCache.Delete(deviceID)
	defer nodeIDCache.Delete(deviceID)
	consumer := &recordingClaimConsumer{peekFound: false}
	mgr.SetDeviceClaimConsumer(consumer)
	mgr.handleHello(deviceID, encodedHelloFor(deviceID, 214))
	mgr.wg.Wait()
	var node models.Node
	if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
		t.Fatalf("node missing after claimless Hello: %v", err)
	}
	if node.Name != "" {
		t.Fatalf("claimless Hello invented name %q", node.Name)
	}
	if acks := countHelloAcks(mock); acks != 1 {
		t.Fatalf("HelloAck count = %d, want 1", acks)
	}
	_, consumes := consumer.counts()
	if consumes != 1 {
		t.Fatalf("consume calls = %d, want 1 (best-effort cleanup)", consumes)
	}
}

func TestHandleHelloClaimFailuresDoNotBlockRegistration(t *testing.T) {
	t.Run("consume failure", func(t *testing.T) {
		mgr, db, mock := newHelloTestManager(t)
		const deviceID = "claim-consume-fail"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		consumer := &recordingClaimConsumer{peekName: "设备名", peekFound: true, consumeErr: errors.New("consume boom")}
		mgr.SetDeviceClaimConsumer(consumer)
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 215))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatalf("Hello blocked by consume failure: %v", err)
		}
		if node.Name != "设备名" {
			t.Fatalf("name = %q, want claim name before consume", node.Name)
		}
		if acks := countHelloAcks(mock); acks != 1 {
			t.Fatalf("HelloAck count = %d, want 1", acks)
		}
	})

	t.Run("peek failure", func(t *testing.T) {
		mgr, db, mock := newHelloTestManager(t)
		const deviceID = "claim-peek-fail"
		nodeIDCache.Delete(deviceID)
		defer nodeIDCache.Delete(deviceID)
		consumer := &recordingClaimConsumer{peekErr: errors.New("peek boom")}
		mgr.SetDeviceClaimConsumer(consumer)
		mgr.handleHello(deviceID, encodedHelloFor(deviceID, 216))
		mgr.wg.Wait()
		var node models.Node
		if err := db.Where("node_id = ?", deviceID).First(&node).Error; err != nil {
			t.Fatalf("Hello blocked by peek failure: %v", err)
		}
		if acks := countHelloAcks(mock); acks != 1 {
			t.Fatalf("HelloAck count = %d, want 1", acks)
		}
	})
}
