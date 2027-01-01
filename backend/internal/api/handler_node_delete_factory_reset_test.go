package api

import (
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/models"
	"ehome/backend/internal/nodemgr"
	"ehome/backend/pkg/frame"
	"ehome/backend/testutil"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// handler_node_delete_factory_reset_test.go -- DELETE /nodes/:id?factory_reset=true
// 覆盖：离线/无 session -> skipped_offline 删除；in-flight -> 409 不删；设备拒绝 -> 409 不删；
// 未确认 -> 504 不删；ACK OK -> performed 删除；无参数兼容旧响应。

type deleteFRPublisher struct {
	mu        sync.Mutex
	err       error
	onPublish func(nodeID string, payload []byte)
	payloads  [][]byte
}

func (p *deleteFRPublisher) Publish(nodeID string, payload []byte) error {
	p.mu.Lock()
	cp := append([]byte(nil), payload...)
	p.payloads = append(p.payloads, cp)
	err := p.err
	cb := p.onPublish
	p.mu.Unlock()
	if err != nil {
		return err
	}
	if cb != nil {
		cb(nodeID, cp)
	}
	return nil
}

func (p *deleteFRPublisher) lastPayload() []byte {
	p.mu.Lock()
	defer p.mu.Unlock()
	if len(p.payloads) == 0 {
		return nil
	}
	return p.payloads[len(p.payloads)-1]
}

type deleteFREnvelope struct {
	Code    int                    `json:"code"`
	Data    map[string]interface{} `json:"data"`
	Message string                 `json:"message"`
	ErrCode string                 `json:"error_code"`
}

func decodeDeleteFR(t *testing.T, w *httptest.ResponseRecorder) deleteFREnvelope {
	t.Helper()
	var env deleteFREnvelope
	if err := jsonUnmarshal(w.Body.Bytes(), &env); err != nil {
		t.Fatalf("decode response: %v (body=%s)", err, w.Body.String())
	}
	return env
}

// jsonUnmarshal 是 json.Unmarshal 的薄封装，避免与其它测试文件重复导入别名。
func jsonUnmarshal(data []byte, v interface{}) error {
	return json.Unmarshal(data, v)
}

func newDeleteFRRouter(t *testing.T, db *gorm.DB, nodeMgr *nodemgr.Manager) *gin.Engine {
	t.Helper()
	r := setupRouter()
	v1 := r.Group("/api/v1")
	v1.Use(JWTAuth())
	registerNodeRoutes(v1, db, nodeMgr)
	return r
}

func seedDeleteFRNode(t *testing.T, db *gorm.DB, nodeID string) models.Node {
	t.Helper()
	node := models.Node{NodeID: nodeID, Name: "delete-fr-node", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatalf("seed node: %v", err)
	}
	return node
}

func doDeleteFR(t *testing.T, r *gin.Engine, path string) *httptest.ResponseRecorder {
	t.Helper()
	req := httptest.NewRequest(http.MethodDelete, path, nil)
	req.Header.Set("Authorization", authHeader(t))
	w := httptest.NewRecorder()
	r.ServeHTTP(w, req)
	return w
}

func countLiveNodes(t *testing.T, db *gorm.DB, nodeID string) int64 {
	t.Helper()
	var n int64
	if err := db.Model(&models.Node{}).Where("node_id = ?", nodeID).Count(&n).Error; err != nil {
		t.Fatalf("count live nodes: %v", err)
	}
	return n
}

func countAllNodesIncludingSoftDeleted(t *testing.T, db *gorm.DB, nodeID string) int64 {
	t.Helper()
	var n int64
	if err := db.Unscoped().Model(&models.Node{}).Where("node_id = ?", nodeID).Count(&n).Error; err != nil {
		t.Fatalf("count all nodes: %v", err)
	}
	return n
}

// 无参数（以及 factory_reset=false）保持原行为：直接软删除，data=null，message=deleted。
func TestDeleteNodeWithoutFactoryResetKeepsOldBehavior(t *testing.T) {
	for _, query := range []string{"", "?factory_reset=false"} {
		t.Run("query="+query, func(t *testing.T) {
			db := testutil.OpenTestDB(t)
			node := seedDeleteFRNode(t, db, "del-node-old")
			mgr := nodemgr.NewManager(db, nil, nil, nil, nil)
			r := newDeleteFRRouter(t, db, mgr)
			w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+query)
			if w.Code != http.StatusOK {
				t.Fatalf("delete status=%d body=%s", w.Code, w.Body.String())
			}
			env := decodeDeleteFR(t, w)
			if env.Message != "deleted" || env.Data != nil {
				t.Fatalf("legacy delete response = %+v, want data=null message=deleted", env)
			}
			if countLiveNodes(t, db, node.NodeID) != 0 {
				t.Fatal("node still live after delete")
			}
			if countAllNodesIncludingSoftDeleted(t, db, node.NodeID) != 1 {
				t.Fatal("node was hard-deleted instead of soft-deleted")
			}
		})
	}
}

// 离线/无 live session（发布失败）→ 仍删除并标记 skipped_offline。
func TestDeleteNodeFactoryResetOfflineSkipsResetAndDeletes(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-offline")
	pub := &deleteFRPublisher{err: errors.New("downlink: no live session")}
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	r := newDeleteFRRouter(t, db, mgr)

	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if w.Code != http.StatusOK {
		t.Fatalf("offline delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	if env.Message != "deleted" || env.Data["deleted"] != true || env.Data["factory_reset"] != "skipped_offline" {
		t.Fatalf("offline delete response = %+v", env)
	}
	payload := pub.lastPayload()
	if payload == nil {
		t.Fatal("factory_reset=true did not attempt to send DeviceOp")
	}
	req, err := frame.DecodeDeviceOp(payload)
	if err != nil {
		t.Fatalf("published payload does not decode: %v", err)
	}
	if req.Op != frame.DeviceOpFactoryResetFull {
		t.Fatalf("wire op = %d, want DeviceOpFactoryResetFull (%d)", req.Op, frame.DeviceOpFactoryResetFull)
	}
	if countLiveNodes(t, db, node.NodeID) != 0 {
		t.Fatal("offline node was not deleted")
	}
	if countAllNodesIncludingSoftDeleted(t, db, node.NodeID) != 1 {
		t.Fatal("node was hard-deleted instead of soft-deleted")
	}
}

// nodeMgr 不支持 deviceOps（未配置运输）→ 按离线降级 skipped_offline 删除。
func TestDeleteNodeFactoryResetUnsupportedManagerSkipsAndDeletes(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-unsupported")
	bare := &nodemgr.Manager{} // 没有 deviceOps tracker
	r := newDeleteFRRouter(t, db, bare)
	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if w.Code != http.StatusOK {
		t.Fatalf("unsupported manager delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	if env.Message != "deleted" || env.Data["deleted"] != true || env.Data["factory_reset"] != "skipped_offline" {
		t.Fatalf("unsupported manager delete response = %+v", env)
	}
	if countLiveNodes(t, db, node.NodeID) != 0 {
		t.Fatal("node not deleted when deviceOps unsupported")
	}
}

// 已有设备操作在途 → 409 DEVICE_OP_IN_FLIGHT，不删除节点。
func TestDeleteNodeFactoryResetInFlightReturns409AndKeepsNode(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-inflight")
	pub := &deleteFRPublisher{} // 接受发布但永不 ACK，制造 in-flight
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	r := newDeleteFRRouter(t, db, mgr)

	firstDone := make(chan error, 1)
	go func() {
		_, err := mgr.SendDeviceOp(node.NodeID, frame.DeviceOpReboot, 150*time.Millisecond)
		firstDone <- err
	}()
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) && !mgr.PendingDeviceOp(node.NodeID) {
		time.Sleep(2 * time.Millisecond)
	}
	if !mgr.PendingDeviceOp(node.NodeID) {
		t.Fatal("first operation never became pending")
	}

	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if w.Code != http.StatusConflict {
		t.Fatalf("in-flight delete status=%d body=%s", w.Code, w.Body.String())
	}
	if env := decodeDeleteFR(t, w); env.ErrCode != "DEVICE_OP_IN_FLIGHT" {
		t.Fatalf("in-flight error_code=%q, want DEVICE_OP_IN_FLIGHT", env.ErrCode)
	}
	if countLiveNodes(t, db, node.NodeID) != 1 {
		t.Fatal("node was deleted while a device operation was in flight")
	}
	<-firstDone
}

// 设备明确拒绝 → 409 device_rejected:<result>，不删除节点。
func TestDeleteNodeFactoryResetDeviceRejectedReturns409AndKeepsNode(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-rejected")
	pub := &deleteFRPublisher{}
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	var seenOp frame.DeviceOp
	var seenErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeDeviceOp(payload)
		if err != nil {
			seenErr = err
			return
		}
		seenOp = req.Op
		ack, err := frame.EncodeDeviceOpAck(req.RequestID, frame.DeviceOpErrEraseFailed, "erase failed")
		if err != nil {
			seenErr = err
			return
		}
		mgr.HandleFrame(nodeID, frame.MsgDeviceOpAck, ack)
	}
	r := newDeleteFRRouter(t, db, mgr)
	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if seenErr != nil {
		t.Fatalf("fake device ack failed: %v", seenErr)
	}
	if seenOp != frame.DeviceOpFactoryResetFull {
		t.Fatalf("wire op=%d, want DeviceOpFactoryResetFull", seenOp)
	}
	if w.Code != http.StatusConflict {
		t.Fatalf("device-rejected delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	wantCode := "device_rejected:" + frame.DeviceOpResultName(frame.DeviceOpErrEraseFailed)
	if env.ErrCode != wantCode {
		t.Fatalf("device-rejected error_code=%q, want %q", env.ErrCode, wantCode)
	}
	if countLiveNodes(t, db, node.NodeID) != 1 {
		t.Fatal("node was deleted although the device rejected factory reset")
	}
}

// 已送达但未确认 → 504 DEVICE_OP_UNACKED，不删除节点。
func TestDeleteNodeFactoryResetUnackedReturns504AndKeepsNode(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-unacked")
	pub := &deleteFRPublisher{} // 接受发布但永不 ACK
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	mgr.SetDeviceOpTimeout(30 * time.Millisecond)
	r := newDeleteFRRouter(t, db, mgr)
	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if w.Code != http.StatusGatewayTimeout {
		t.Fatalf("unacked delete status=%d body=%s", w.Code, w.Body.String())
	}
	if env := decodeDeleteFR(t, w); env.ErrCode != "DEVICE_OP_UNACKED" {
		t.Fatalf("unacked error_code=%q, want DEVICE_OP_UNACKED", env.ErrCode)
	}
	if countLiveNodes(t, db, node.NodeID) != 1 {
		t.Fatal("node was deleted although factory reset was not acknowledged")
	}
}

// ACK OK → 删除节点并标记 performed；BLE 密钥记录保留（不随节点删除清理）。
func TestDeleteNodeFactoryResetAckOKDeletesAndKeepsKeys(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-ok")
	bleKey := certmgr.DeviceBLEAuthKey{NodeID: node.NodeID, KeyHex: "0123456789abcdef0123456789abcdef"}
	if err := db.Create(&bleKey).Error; err != nil {
		t.Fatalf("seed BLE key: %v", err)
	}
	pub := &deleteFRPublisher{}
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	var seenOp frame.DeviceOp
	var seenErr error
	pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeDeviceOp(payload)
		if err != nil {
			seenErr = err
			return
		}
		seenOp = req.Op
		ack, err := frame.EncodeDeviceOpAck(req.RequestID, frame.DeviceOpOK, "ok")
		if err != nil {
			seenErr = err
			return
		}
		mgr.HandleFrame(nodeID, frame.MsgDeviceOpAck, ack)
	}
	r := newDeleteFRRouter(t, db, mgr)
	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if seenErr != nil {
		t.Fatalf("fake device ack failed: %v", seenErr)
	}
	if seenOp != frame.DeviceOpFactoryResetFull {
		t.Fatalf("wire op=%d, want DeviceOpFactoryResetFull", seenOp)
	}
	if w.Code != http.StatusOK {
		t.Fatalf("acked delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	if env.Message != "deleted" || env.Data["deleted"] != true || env.Data["factory_reset"] != "performed" {
		t.Fatalf("acked delete response = %+v", env)
	}
	if countLiveNodes(t, db, node.NodeID) != 0 {
		t.Fatal("node still live after acked factory reset delete")
	}
	var stored models.Node
	if err := db.Unscoped().Where("node_id = ?", node.NodeID).First(&stored).Error; err != nil {
		t.Fatalf("soft-deleted node missing: %v", err)
	}
	if !stored.DeletedAt.Valid {
		t.Fatal("node was not soft-deleted")
	}
	var keyCount int64
	if err := db.Model(&certmgr.DeviceBLEAuthKey{}).Where("node_id = ?", node.NodeID).Count(&keyCount).Error; err != nil {
		t.Fatalf("count BLE keys: %v", err)
	}
	if keyCount != 1 {
		t.Fatal("BLE auth key record was deleted with the node; it must be retained")
	}
}

// 节点已离线（OfflineDetector 已判定 status=offline）→ 不尝试下发 op3（避免残留半开
// session 让 Publish 表面成功、等满超时），直接删除并标记 skipped_offline。
func TestDeleteNodeFactoryResetOfflineStatusSkipsSendAndDeletes(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-status-offline")
	if err := db.Model(&node).Update("status", "offline").Error; err != nil {
		t.Fatalf("mark node offline: %v", err)
	}
	pub := &deleteFRPublisher{}
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	r := newDeleteFRRouter(t, db, mgr)

	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if w.Code != http.StatusOK {
		t.Fatalf("offline-status delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	if env.Message != "deleted" || env.Data["deleted"] != true || env.Data["factory_reset"] != "skipped_offline" {
		t.Fatalf("offline-status delete response = %+v", env)
	}
	if payload := pub.lastPayload(); payload != nil {
		t.Fatal("offline node must not receive a DeviceOp downlink")
	}
	if countLiveNodes(t, db, node.NodeID) != 0 {
		t.Fatal("offline-status node was not deleted")
	}
	if countAllNodesIncludingSoftDeleted(t, db, node.NodeID) != 1 {
		t.Fatal("node was hard-deleted instead of soft-deleted")
	}
}

// 下发时仍标记在线但等 ACK 期间被判定离线（旧 session 半开残留）→ 按离线降级删除。
func TestDeleteNodeFactoryResetUnackedThenOfflineDeletes(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-unacked-then-offline")
	pub := &deleteFRPublisher{}
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	mgr.SetDeviceOpTimeout(40 * time.Millisecond)
	pub.onPublish = func(nodeID string, payload []byte) {
		// 模拟设备已掉线：发布后 OfflineDetector 把节点标成 offline，且 ACK 永不回来。
		_ = db.Model(&models.Node{}).Where("node_id = ?", nodeID).Update("status", "offline").Error
	}
	r := newDeleteFRRouter(t, db, mgr)

	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=true")
	if w.Code != http.StatusOK {
		t.Fatalf("unacked-then-offline delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	if env.Message != "deleted" || env.Data["deleted"] != true || env.Data["factory_reset"] != "skipped_offline" {
		t.Fatalf("unacked-then-offline delete response = %+v", env)
	}
	if countLiveNodes(t, db, node.NodeID) != 0 {
		t.Fatal("node was not deleted after being detected offline")
	}
}

// factory_reset=1 等价 true：离线/无 session 时仍尝试下发、删除并标记 skipped_offline。
func TestDeleteNodeFactoryResetAcceptsOneAsTrue(t *testing.T) {
	db := testutil.OpenTestDB(t)
	node := seedDeleteFRNode(t, db, "del-node-one")
	pub := &deleteFRPublisher{err: errors.New("downlink: no live session")}
	mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
	r := newDeleteFRRouter(t, db, mgr)
	w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+"?factory_reset=1")
	if w.Code != http.StatusOK {
		t.Fatalf("factory_reset=1 delete status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeDeleteFR(t, w)
	if env.Message != "deleted" || env.Data["deleted"] != true || env.Data["factory_reset"] != "skipped_offline" {
		t.Fatalf("factory_reset=1 delete response = %+v", env)
	}
	if pub.lastPayload() == nil {
		t.Fatal("factory_reset=1 did not attempt to send DeviceOp")
	}
	if countLiveNodes(t, db, node.NodeID) != 0 {
		t.Fatal("node was not deleted for factory_reset=1")
	}
}

// factory_reset 非法值 -> 400 INVALID_QUERY，不删除节点、不下发操作。
func TestDeleteNodeFactoryResetInvalidQueryReturns400AndKeepsNode(t *testing.T) {
	for _, query := range []string{"?factory_reset=yes", "?factory_reset=abc", "?factory_reset="} {
		t.Run("query="+query, func(t *testing.T) {
			db := testutil.OpenTestDB(t)
			node := seedDeleteFRNode(t, db, "del-node-bad-query")
			pub := &deleteFRPublisher{}
			mgr := nodemgr.NewManager(db, pub, nil, nil, nil)
			r := newDeleteFRRouter(t, db, mgr)
			w := doDeleteFR(t, r, "/api/v1/nodes/"+node.NodeID+query)
			if w.Code != http.StatusBadRequest {
				t.Fatalf("invalid factory_reset query status=%d body=%s", w.Code, w.Body.String())
			}
			env := decodeDeleteFR(t, w)
			if env.ErrCode != "INVALID_QUERY" {
				t.Fatalf("invalid factory_reset query error_code=%q, want INVALID_QUERY", env.ErrCode)
			}
			if countLiveNodes(t, db, node.NodeID) != 1 {
				t.Fatal("node was deleted on invalid factory_reset query")
			}
			if payload := pub.lastPayload(); payload != nil {
				t.Fatal("invalid factory_reset query sent a DeviceOp downlink")
			}
		})
	}
}
