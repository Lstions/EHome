package api

import (
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/deviceauth/psktls"
	"ehome/backend/internal/models"
	"ehome/backend/internal/nodemgr"
	"ehome/backend/internal/provisioning"
	"ehome/backend/testutil"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// handler_device_provisioning_test.go -- 节点页“添加节点”配网会话接口测试。
// 覆盖 defaults/lookup/session 创建复用/释放/错误回滚、旧 device-claims 路由移除、
// 手动注册不被内部会话阻塞、Hello 仍消费名称。

type provAPIClock struct{ now time.Time }

func (c *provAPIClock) Now() time.Time { return c.now }

type provAPIPublisher struct{}

func (provAPIPublisher) Publish(nodeID string, payload []byte) error { return nil }

type provAPIEnv struct {
	r       *gin.Engine
	db      *gorm.DB
	mgr     *provisioning.ClaimManager
	certMgr *certmgr.Manager
	keyMgr  *psktls.KeyManager
	nodeMgr *nodemgr.Manager
	clock   *provAPIClock
	token   string
	user    models.User
	node    models.Node
}

func newProvAPIEnv(t *testing.T) *provAPIEnv {
	t.Helper()
	db := testutil.OpenTestDB(t)
	now := time.Now().UTC()
	if err := db.Create(&models.AuthState{
		Key: models.SystemAuthStateKey, State: models.AuthStateInitialized,
		SecurityVersion: 1, InitializedAt: &now,
	}).Error; err != nil {
		t.Fatalf("seed auth state: %v", err)
	}
	subjectKey := models.SystemAdminSubjectKey
	user := models.User{
		Username: "prov-admin", Email: "prov-admin@example.test", PasswordHash: "hash",
		Role: "admin", Enabled: true, SubjectKey: &subjectKey,
		SessionVersion: 1, InitializedAt: &now,
	}
	if err := db.Create(&user).Error; err != nil {
		t.Fatalf("seed user: %v", err)
	}
	token := issueSessionForTest(t, db, user)
	node := models.Node{NodeID: "node-existing", Name: "已存在节点", Status: "offline"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatalf("seed node: %v", err)
	}
	certMgr, err := certmgr.NewManager(db, provAPIPublisher{}, certmgr.Options{})
	if err != nil {
		t.Fatalf("certmgr.NewManager: %v", err)
	}
	keyPath := filepath.Join(t.TempDir(), "link-psk.keys")
	if err := os.WriteFile(keyPath, []byte("# test\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	keyMgr, err := psktls.OpenKeyManager(keyPath)
	if err != nil {
		t.Skipf("psktls unavailable in this build: %v", err)
	}
	t.Cleanup(keyMgr.Close)
	nodeMgr := nodemgr.NewManager(db, nil, nil, nil, nil)
	nodeMgr.SetCertManager(certMgr)
	clock := &provAPIClock{now: time.Now()}
	mgr := provisioning.NewClaimManager(db, certMgr, keyMgr, provisioning.ClaimManagerOptions{
		TTL:        30 * time.Minute,
		PublicHost: "ehome.example.test",
		PublicPort: 8443,
		Now:        clock.Now,
	})
	return &provAPIEnv{
		r:       newProvAPIRouter(db, nodeMgr, certMgr, mgr),
		db:      db,
		mgr:     mgr,
		certMgr: certMgr,
		keyMgr:  keyMgr,
		nodeMgr: nodeMgr,
		clock:   clock,
		token:   token,
		user:    user,
		node:    node,
	}
}

func newProvAPIRouter(db *gorm.DB, nodeMgr *nodemgr.Manager, certMgr *certmgr.Manager, mgr *provisioning.ClaimManager) *gin.Engine {
	r := gin.New()
	v1 := r.Group("/api/v1")
	v1.Use(JWTAuthWithDB(db))
	registerDeviceProvisioningRoutes(v1, db, mgr)
	registerProvisioningRoutes(v1, db, mgr)
	registerCertRoutes(v1, db, nodeMgr, certMgr)
	registerNodeRoutes(v1, db, nodeMgr)
	return r
}

func (e *provAPIEnv) do(t *testing.T, method, path, body string, withToken bool) *httptest.ResponseRecorder {
	t.Helper()
	var req *http.Request
	if body == "" {
		req = httptest.NewRequest(method, path, nil)
	} else {
		req = httptest.NewRequest(method, path, strings.NewReader(body))
		req.Header.Set("Content-Type", "application/json")
	}
	if withToken {
		req.Header.Set("Authorization", "Bearer "+e.token)
	}
	w := httptest.NewRecorder()
	e.r.ServeHTTP(w, req)
	return w
}

type provEnvelope struct {
	Code      int             `json:"code"`
	Data      json.RawMessage `json:"data"`
	Message   string          `json:"message"`
	ErrorCode string          `json:"error_code"`
}

func decodeProvEnvelope(t *testing.T, w *httptest.ResponseRecorder) provEnvelope {
	t.Helper()
	var env provEnvelope
	if err := json.Unmarshal(w.Body.Bytes(), &env); err != nil {
		t.Fatalf("decode envelope failed: %v (status=%d body=%s)", err, w.Code, w.Body.String())
	}
	return env
}

func decodeProvData(t *testing.T, env provEnvelope) map[string]interface{} {
	t.Helper()
	var data map[string]interface{}
	if err := json.Unmarshal(env.Data, &data); err != nil {
		t.Fatalf("decode data failed: %v (data=%s)", err, string(env.Data))
	}
	return data
}

func provClaimCount(t *testing.T, db *gorm.DB) int64 {
	t.Helper()
	var n int64
	if err := db.Model(&models.DeviceClaim{}).Count(&n).Error; err != nil {
		t.Fatalf("count device_claims: %v", err)
	}
	return n
}

func assertProvNoClaimWording(t *testing.T, w *httptest.ResponseRecorder) {
	t.Helper()
	body := strings.ToLower(w.Body.String())
	if strings.Contains(body, "claim") || strings.Contains(body, "认领") {
		t.Fatalf("user-visible response mentions claim concept: %s", w.Body.String())
	}
}

func TestDeviceProvisioningRequiresJWT(t *testing.T) {
	e := newProvAPIEnv(t)
	cases := []struct{ method, path, body string }{
		{http.MethodGet, "/api/v1/device-provisioning/defaults", ""},
		{http.MethodGet, "/api/v1/device-provisioning/lookup?node_id=node-existing", ""},
		{http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-new"}`},
		{http.MethodDelete, "/api/v1/device-provisioning/sessions/1", ""},
	}
	for _, tc := range cases {
		w := e.do(t, tc.method, tc.path, tc.body, false)
		if w.Code != http.StatusUnauthorized {
			t.Errorf("%s %s without JWT = %d, want 401", tc.method, tc.path, w.Code)
		}
	}
}

func TestDeviceProvisioningDefaults(t *testing.T) {
	e := newProvAPIEnv(t)
	w := e.do(t, http.MethodGet, "/api/v1/device-provisioning/defaults", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("defaults status = %d: %s", w.Code, w.Body.String())
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("defaults Cache-Control = %q, want no-store", got)
	}
	data := decodeProvData(t, decodeProvEnvelope(t, w))
	if len(data) != 2 || data["link_host"] != "ehome.example.test" || data["link_port"] != float64(8443) {
		t.Fatalf("defaults data = %v", data)
	}

	// claimMgr 未注入：503 PROVISIONING_UNAVAILABLE + no-store。
	nilRouter := newProvAPIRouter(e.db, e.nodeMgr, e.certMgr, nil)
	req := httptest.NewRequest(http.MethodGet, "/api/v1/device-provisioning/defaults", nil)
	req.Header.Set("Authorization", "Bearer "+e.token)
	w2 := httptest.NewRecorder()
	nilRouter.ServeHTTP(w2, req)
	if w2.Code != http.StatusServiceUnavailable || decodeProvEnvelope(t, w2).ErrorCode != "PROVISIONING_UNAVAILABLE" {
		t.Fatalf("defaults nil manager status=%d body=%s", w2.Code, w2.Body.String())
	}
	if got := w2.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("defaults nil manager Cache-Control = %q, want no-store", got)
	}

	// 地址缺失：503 PROVISIONING_UNAVAILABLE。
	noAddr := provisioning.NewClaimManager(e.db, e.certMgr, e.keyMgr, provisioning.ClaimManagerOptions{TTL: 30 * time.Minute, Now: e.clock.Now})
	noAddrRouter := newProvAPIRouter(e.db, e.nodeMgr, e.certMgr, noAddr)
	req = httptest.NewRequest(http.MethodGet, "/api/v1/device-provisioning/defaults", nil)
	req.Header.Set("Authorization", "Bearer "+e.token)
	w3 := httptest.NewRecorder()
	noAddrRouter.ServeHTTP(w3, req)
	if w3.Code != http.StatusServiceUnavailable || decodeProvEnvelope(t, w3).ErrorCode != "PROVISIONING_UNAVAILABLE" {
		t.Fatalf("defaults missing address status=%d body=%s", w3.Code, w3.Body.String())
	}
}

func TestDeviceProvisioningLookupStatesAndNoPending(t *testing.T) {
	e := newProvAPIEnv(t)
	w := e.do(t, http.MethodGet, "/api/v1/device-provisioning/lookup?node_id=node-new", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("lookup new status=%d body=%s", w.Code, w.Body.String())
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("lookup Cache-Control = %q, want no-store", got)
	}
	data := decodeProvData(t, decodeProvEnvelope(t, w))
	if len(data) != 1 || data["state"] != "new" {
		t.Fatalf("lookup new data = %v", data)
	}
	assertProvNoClaimWording(t, w)
	if strings.Contains(w.Body.String(), "pending") {
		t.Fatalf("lookup new leaked pending state: %s", w.Body.String())
	}

	// 即使内部存在活跃会话，lookup 仍只返回 new，且不出现 claim/pending 字段。
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-new","name":"客厅设备"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("create session status=%d body=%s", w.Code, w.Body.String())
	}
	w = e.do(t, http.MethodGet, "/api/v1/device-provisioning/lookup?node_id=node-new", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("lookup pending-internal status=%d body=%s", w.Code, w.Body.String())
	}
	data = decodeProvData(t, decodeProvEnvelope(t, w))
	if len(data) != 1 || data["state"] != "new" {
		t.Fatalf("lookup with internal session data = %v, want only state=new", data)
	}
	if strings.Contains(w.Body.String(), "claim") || strings.Contains(w.Body.String(), "pending") {
		t.Fatalf("lookup leaked internal session fields: %s", w.Body.String())
	}
	if provClaimCount(t, e.db) != 1 {
		t.Fatal("lookup unexpectedly removed active internal session for non-node")
	}

	// 已存在节点：state=node + node 摘要（不含 claim）。
	w = e.do(t, http.MethodGet, "/api/v1/device-provisioning/lookup?node_id=node-existing", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("lookup node status=%d body=%s", w.Code, w.Body.String())
	}
	data = decodeProvData(t, decodeProvEnvelope(t, w))
	if data["state"] != "node" {
		t.Fatalf("lookup node state = %v", data["state"])
	}
	node, ok := data["node"].(map[string]interface{})
	if !ok || node["node_id"] != "node-existing" || node["name"] != "已存在节点" || node["status"] != "offline" {
		t.Fatalf("lookup node data.node = %v", data["node"])
	}
	if _, ok := node["id"]; !ok {
		t.Fatalf("lookup node summary missing id: %v", node)
	}
	if _, hasClaim := data["claim"]; hasClaim {
		t.Fatalf("lookup node leaked claim field: %v", data)
	}
	assertProvNoClaimWording(t, w)

	// 非法 node_id -> 400 INVALID_NODE_ID。
	for _, path := range []string{"/api/v1/device-provisioning/lookup", "/api/v1/device-provisioning/lookup?node_id=a%20b"} {
		w = e.do(t, http.MethodGet, path, "", true)
		if w.Code != http.StatusBadRequest || decodeProvEnvelope(t, w).ErrorCode != "INVALID_NODE_ID" {
			t.Fatalf("GET %s status=%d body=%s", path, w.Code, w.Body.String())
		}
	}
}

func TestDeviceProvisioningSessionCreateReuseAndRelease(t *testing.T) {
	e := newProvAPIEnv(t)
	w := e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-new","name":"客厅设备"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("create session status=%d body=%s", w.Code, w.Body.String())
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("session Cache-Control = %q, want no-store", got)
	}
	assertProvNoClaimWording(t, w)
	data := decodeProvData(t, decodeProvEnvelope(t, w))
	if len(data) != 6 {
		t.Fatalf("session fields = %v, want session_id,node_id,ble_auth_key,link_host,link_port,link_psk", data)
	}
	sessionID := uint(data["session_id"].(float64))
	bleKey, _ := data["ble_auth_key"].(string)
	psk, _ := data["link_psk"].(string)
	if sessionID == 0 || data["node_id"] != "node-new" {
		t.Fatalf("session ids = %v/%v", data["session_id"], data["node_id"])
	}
	if len(bleKey) != 32 || len(psk) != 64 {
		t.Fatalf("session secret lens = %d/%d, want 32/64", len(bleKey), len(psk))
	}
	if _, err := hex.DecodeString(bleKey); err != nil {
		t.Fatalf("ble_auth_key not hex: %v", err)
	}
	if _, err := hex.DecodeString(psk); err != nil {
		t.Fatalf("link_psk not hex: %v", err)
	}
	if data["link_host"] != "ehome.example.test" || data["link_port"] != float64(8443) {
		t.Fatalf("session address = %v:%v", data["link_host"], data["link_port"])
	}
	if _, hasClaim := data["claim_id"]; hasClaim {
		t.Fatalf("session response leaked claim_id: %v", data)
	}
	var nodes int64
	if err := e.db.Model(&models.Node{}).Count(&nodes).Error; err != nil {
		t.Fatal(err)
	}
	if nodes != 1 {
		t.Fatalf("session creation changed node count to %d", nodes)
	}
	if provClaimCount(t, e.db) != 1 {
		t.Fatal("session creation did not store internal session")
	}
	var row models.DeviceClaim
	if err := e.db.First(&row, sessionID).Error; err != nil {
		t.Fatal(err)
	}
	if row.Name != "客厅设备" || row.Status != "pending" {
		t.Fatalf("stored internal session = %+v", row)
	}
	firstExpires := row.ExpiresAt

	// 复用活跃内部会话：200，同一 session_id，更新 name 与 expires，密钥不变。
	e.clock.now = e.clock.now.Add(5 * time.Minute)
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-new","name":"新名称"}`, true)
	if w.Code != http.StatusOK {
		t.Fatalf("reuse session status=%d body=%s", w.Code, w.Body.String())
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("reuse session Cache-Control = %q, want no-store", got)
	}
	reused := decodeProvData(t, decodeProvEnvelope(t, w))
	if uint(reused["session_id"].(float64)) != sessionID || reused["ble_auth_key"] != bleKey || reused["link_psk"] != psk {
		t.Fatalf("reused session changed identity/keys: %v", reused)
	}
	if err := e.db.First(&row, sessionID).Error; err != nil {
		t.Fatal(err)
	}
	if row.Name != "新名称" {
		t.Fatalf("reused session name = %q, want updated", row.Name)
	}
	if !row.ExpiresAt.After(firstExpires) || !row.ExpiresAt.Equal(e.clock.now.Add(30*time.Minute)) {
		t.Fatalf("reused session expires_at = %v, want extended to %v", row.ExpiresAt, e.clock.now.Add(30*time.Minute))
	}
	if provClaimCount(t, e.db) != 1 {
		t.Fatal("reuse created a duplicate internal session")
	}

	// 释放会话：200 {released:true}，内部记录删除，不删除节点/密钥。
	w = e.do(t, http.MethodDelete, fmt.Sprintf("/api/v1/device-provisioning/sessions/%d", sessionID), "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("release session status=%d body=%s", w.Code, w.Body.String())
	}
	if decodeProvData(t, decodeProvEnvelope(t, w))["released"] != true {
		t.Fatalf("release data = %s", w.Body.String())
	}
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("release did not delete internal session")
	}
	bleStored, ok, err := e.certMgr.BLEKey("node-new")
	if err != nil || !ok || bleStored != bleKey {
		t.Fatalf("release removed BLE key: %q ok=%v err=%v", bleStored, ok, err)
	}
	// 重复释放 -> 404（文案不含 claim/认领）。
	w = e.do(t, http.MethodDelete, fmt.Sprintf("/api/v1/device-provisioning/sessions/%d", sessionID), "", true)
	if w.Code != http.StatusNotFound {
		t.Fatalf("second release status=%d body=%s", w.Code, w.Body.String())
	}
	assertProvNoClaimWording(t, w)
	if decodeProvEnvelope(t, w).ErrorCode != "SESSION_NOT_FOUND" {
		t.Fatalf("second release error_code = %q", decodeProvEnvelope(t, w).ErrorCode)
	}
	// 非法 session id -> 400。
	w = e.do(t, http.MethodDelete, "/api/v1/device-provisioning/sessions/abc", "", true)
	if w.Code != http.StatusBadRequest || decodeProvEnvelope(t, w).ErrorCode != "INVALID_SESSION_ID" {
		t.Fatalf("invalid session id status=%d body=%s", w.Code, w.Body.String())
	}
	// 不提供列表接口。
	w = e.do(t, http.MethodGet, "/api/v1/device-provisioning/sessions", "", true)
	if w.Code != http.StatusNotFound {
		t.Fatalf("GET sessions status=%d, want 404 (no list endpoint)", w.Code)
	}
}

func TestDeviceProvisioningSessionErrorsAndRollback(t *testing.T) {
	e := newProvAPIEnv(t)
	badCases := []struct {
		body     string
		wantCode string
	}{
		{`{"node_id":""}`, "INVALID_NODE_ID"},
		{`{"node_id":"a b"}`, "INVALID_NODE_ID"},
		{`{"node_id":"a=b"}`, "INVALID_NODE_ID"},
		{`{"node_id":"node-ok","name":"` + strings.Repeat("x", 65) + `"}`, "INVALID_NAME"},
	}
	for _, tc := range badCases {
		w := e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", tc.body, true)
		if w.Code != http.StatusBadRequest {
			t.Errorf("POST %s status=%d want 400 body=%s", tc.body, w.Code, w.Body.String())
			continue
		}
		if got := decodeProvEnvelope(t, w).ErrorCode; got != tc.wantCode {
			t.Errorf("POST %s error_code=%q want %q", tc.body, got, tc.wantCode)
		}
		assertProvNoClaimWording(t, w)
	}
	if w := e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{bad`, true); w.Code != http.StatusBadRequest {
		t.Fatalf("malformed JSON status=%d want 400", w.Code)
	}

	// 节点已存在 -> 409 NODE_ALREADY_EXISTS + data.node。
	w := e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-existing"}`, true)
	if w.Code != http.StatusConflict {
		t.Fatalf("node-exists status=%d body=%s", w.Code, w.Body.String())
	}
	env := decodeProvEnvelope(t, w)
	if env.ErrorCode != "NODE_ALREADY_EXISTS" {
		t.Fatalf("node-exists error_code=%q", env.ErrorCode)
	}
	if node, ok := decodeProvData(t, env)["node"].(map[string]interface{}); !ok || node["node_id"] != "node-existing" {
		t.Fatalf("node-exists data.node=%v", node)
	}
	assertProvNoClaimWording(t, w)
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("node-exists session create left internal session")
	}

	// 先有内部会话后节点出现：409 且清理残留内部记录。
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-race"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("create session node-race status=%d body=%s", w.Code, w.Body.String())
	}
	if err := e.db.Create(&models.Node{NodeID: "node-race", Name: "race", Status: "online"}).Error; err != nil {
		t.Fatal(err)
	}
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-race"}`, true)
	if w.Code != http.StatusConflict || decodeProvEnvelope(t, w).ErrorCode != "NODE_ALREADY_EXISTS" {
		t.Fatalf("node-race status=%d body=%s", w.Code, w.Body.String())
	}
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("node-exists conflict left stale internal session")
	}

	// 未配置（claimMgr 未注入）-> 503 PROVISIONING_UNAVAILABLE，无会话残留。
	nilRouter := newProvAPIRouter(e.db, e.nodeMgr, e.certMgr, nil)
	req := httptest.NewRequest(http.MethodPost, "/api/v1/device-provisioning/sessions", strings.NewReader(`{"node_id":"node-nil"}`))
	req.Header.Set("Authorization", "Bearer "+e.token)
	req.Header.Set("Content-Type", "application/json")
	w2 := httptest.NewRecorder()
	nilRouter.ServeHTTP(w2, req)
	if w2.Code != http.StatusServiceUnavailable || decodeProvEnvelope(t, w2).ErrorCode != "PROVISIONING_UNAVAILABLE" {
		t.Fatalf("nil manager session status=%d body=%s", w2.Code, w2.Body.String())
	}
	if got := w2.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("nil manager session Cache-Control=%q, want no-store", got)
	}
	assertProvNoClaimWording(t, w2)
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("unconfigured session create left internal session")
	}

	// 地址缺失 -> 503，无会话残留。
	noAddr := provisioning.NewClaimManager(e.db, e.certMgr, e.keyMgr, provisioning.ClaimManagerOptions{TTL: 30 * time.Minute, Now: e.clock.Now})
	noAddrRouter := newProvAPIRouter(e.db, e.nodeMgr, e.certMgr, noAddr)
	req = httptest.NewRequest(http.MethodPost, "/api/v1/device-provisioning/sessions", strings.NewReader(`{"node_id":"node-noaddr"}`))
	req.Header.Set("Authorization", "Bearer "+e.token)
	req.Header.Set("Content-Type", "application/json")
	w2 = httptest.NewRecorder()
	noAddrRouter.ServeHTTP(w2, req)
	if w2.Code != http.StatusServiceUnavailable || decodeProvEnvelope(t, w2).ErrorCode != "PROVISIONING_UNAVAILABLE" {
		t.Fatalf("no-address session status=%d body=%s", w2.Code, w2.Body.String())
	}
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("no-address session create left internal session")
	}

	// 签发失败回滚：先成功建会话，再关闭 KeyManager 让复用时 EnsureKey 失败，记录必须删除。
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-rollback"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("create session node-rollback status=%d body=%s", w.Code, w.Body.String())
	}
	if provClaimCount(t, e.db) != 1 {
		t.Fatal("session not stored before rollback test")
	}
	e.keyMgr.Close()
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-rollback"}`, true)
	if w.Code != http.StatusServiceUnavailable || decodeProvEnvelope(t, w).ErrorCode != "PROVISIONING_UNAVAILABLE" {
		t.Fatalf("rollback reuse status=%d body=%s", w.Code, w.Body.String())
	}
	assertProvNoClaimWording(t, w)
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("issue failure on reused session left internal record")
	}
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-rollback-new"}`, true)
	if w.Code != http.StatusServiceUnavailable || decodeProvEnvelope(t, w).ErrorCode != "PROVISIONING_UNAVAILABLE" {
		t.Fatalf("rollback new status=%d body=%s", w.Code, w.Body.String())
	}
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("issue failure on new session left internal record")
	}
}

func TestDeviceProvisioningLegacyRoutesRemovedAndManualNodeNotBlocked(t *testing.T) {
	e := newProvAPIEnv(t)
	legacy := []struct{ method, path, body string }{
		{http.MethodGet, "/api/v1/device-claims/lookup?node_id=node-new", ""},
		{http.MethodPost, "/api/v1/device-claims", `{"node_id":"node-new"}`},
		{http.MethodGet, "/api/v1/device-claims", ""},
		{http.MethodPost, "/api/v1/device-claims/1/provisioning-bundle", ""},
		{http.MethodPost, "/api/v1/device-claims/1/dispatched", ""},
		{http.MethodDelete, "/api/v1/device-claims/1", ""},
	}
	for _, tc := range legacy {
		w := e.do(t, tc.method, tc.path, tc.body, true)
		if w.Code != http.StatusNotFound {
			t.Errorf("%s %s status=%d, want 404 (legacy route removed)", tc.method, tc.path, w.Code)
		}
	}

	// 存在内部活跃会话时，手动 POST /nodes 仍正常创建节点（不再返回认领冲突）。
	w := e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-manual","name":"内部会话"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("create session node-manual status=%d body=%s", w.Code, w.Body.String())
	}
	w = e.do(t, http.MethodPost, "/api/v1/nodes", `{"node_id":"node-manual","name":"Manual Node"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("manual POST /nodes with internal session status=%d body=%s", w.Code, w.Body.String())
	}
	var node models.Node
	if err := e.db.Where("node_id = ?", "node-manual").First(&node).Error; err != nil {
		t.Fatalf("manual node not created: %v", err)
	}
	// 仅节点已存在时冲突。
	w = e.do(t, http.MethodPost, "/api/v1/nodes", `{"node_id":"node-manual","name":"dup"}`, true)
	if w.Code != http.StatusConflict {
		t.Fatalf("duplicate manual POST /nodes status=%d body=%s", w.Code, w.Body.String())
	}
	// 节点已存在后再请求配网会话 -> 409 且清理残留内部记录。
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-manual"}`, true)
	if w.Code != http.StatusConflict || decodeProvEnvelope(t, w).ErrorCode != "NODE_ALREADY_EXISTS" {
		t.Fatalf("session for existing node status=%d body=%s", w.Code, w.Body.String())
	}
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("existing-node session conflict left internal record")
	}
}

func TestDeviceProvisioningNodeBundleStillWorks(t *testing.T) {
	e := newProvAPIEnv(t)
	w := e.do(t, http.MethodPost, "/api/v1/nodes/node-existing/provisioning-bundle", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("node bundle status=%d body=%s", w.Code, w.Body.String())
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("node bundle Cache-Control=%q, want no-store", got)
	}
	assertProvNoClaimWording(t, w)
	bundle := decodeProvData(t, decodeProvEnvelope(t, w))
	if len(bundle) != 5 {
		t.Fatalf("node bundle fields=%v, want node_id,ble_auth_key,link_host,link_port,link_psk", bundle)
	}
	if _, hasClaimID := bundle["claim_id"]; hasClaimID {
		t.Fatalf("node bundle must not include claim_id: %v", bundle)
	}
	if bundle["node_id"] != "node-existing" || len(bundle["ble_auth_key"].(string)) != 32 || len(bundle["link_psk"].(string)) != 64 {
		t.Fatalf("node bundle = %v", bundle)
	}
	if bundle["link_host"] != "ehome.example.test" || bundle["link_port"] != float64(8443) {
		t.Fatalf("node bundle address = %v", bundle)
	}
	if provClaimCount(t, e.db) != 0 {
		t.Fatal("node bundle created internal session")
	}
	// 不存在节点 -> 404 NODE_NOT_FOUND，文案中性。
	w = e.do(t, http.MethodPost, "/api/v1/nodes/node-missing/provisioning-bundle", "", true)
	if w.Code != http.StatusNotFound || decodeProvEnvelope(t, w).ErrorCode != "NODE_NOT_FOUND" {
		t.Fatalf("missing node bundle status=%d body=%s", w.Code, w.Body.String())
	}
	assertProvNoClaimWording(t, w)
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("missing node bundle Cache-Control=%q, want no-store", got)
	}
	// 既有 BLE key 端点仍返回 no-store。
	w = e.do(t, http.MethodGet, "/api/v1/nodes/node-existing/ble-auth-key", "", true)
	if w.Code != http.StatusOK || w.Header().Get("Cache-Control") != "no-store" {
		t.Fatalf("ble-auth-key status=%d cache=%q", w.Code, w.Header().Get("Cache-Control"))
	}
	w = e.do(t, http.MethodPost, "/api/v1/nodes/node-existing/ble-auth-key/rotate", "", true)
	if w.Code != http.StatusOK || w.Header().Get("Cache-Control") != "no-store" {
		t.Fatalf("ble-auth-key rotate status=%d cache=%q", w.Code, w.Header().Get("Cache-Control"))
	}
}

// 软删除节点视为不存在：lookup 返回 state=new，POST sessions 返回 201（不 409）。
func TestDeviceProvisioningSoftDeletedNodeTreatedAsNew(t *testing.T) {
	e := newProvAPIEnv(t)
	soft := models.Node{NodeID: "node-soft-deleted", Name: "已删除节点", Status: "offline"}
	if err := e.db.Create(&soft).Error; err != nil {
		t.Fatal(err)
	}
	if err := e.db.Delete(&soft).Error; err != nil {
		t.Fatal(err)
	}
	w := e.do(t, http.MethodGet, "/api/v1/device-provisioning/lookup?node_id=node-soft-deleted", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("lookup soft-deleted node status=%d body=%s", w.Code, w.Body.String())
	}
	if got := w.Header().Get("Cache-Control"); got != "no-store" {
		t.Fatalf("lookup soft-deleted Cache-Control = %q, want no-store", got)
	}
	data := decodeProvData(t, decodeProvEnvelope(t, w))
	if len(data) != 1 || data["state"] != "new" {
		t.Fatalf("lookup soft-deleted node data = %v, want only state=new", data)
	}
	w = e.do(t, http.MethodPost, "/api/v1/device-provisioning/sessions", `{"node_id":"node-soft-deleted","name":"重新配网"}`, true)
	if w.Code != http.StatusCreated {
		t.Fatalf("create session for soft-deleted node status=%d body=%s", w.Code, w.Body.String())
	}
	if provClaimCount(t, e.db) != 1 {
		t.Fatal("session for soft-deleted node was not stored")
	}
}
