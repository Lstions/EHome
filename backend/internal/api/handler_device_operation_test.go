package api

import (
	"bytes"
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strconv"
	"testing"
	"time"

	"ehome/backend/internal/commandexec"
	"ehome/backend/internal/deviceaction"
	"ehome/backend/internal/models"
	"ehome/backend/testutil"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

func TestDeviceOperationReadOnlyLifecycle(t *testing.T) {
	gin.SetMode(gin.TestMode)
	db := testutil.OpenTestDB(t)
	reported := time.Now().UTC()
	node := models.Node{NodeID: "node-action", Name: "node", Status: "online", BootID: "boot-test", ConfigVersion: "manifest-test", ConfigStatus: "applied", ConfigSyncState: "in_sync", ResourceReportedAt: &reported, CommandEngineRevision: 1, CommandEngineCapabilities: `{"supports_channel_cmd_v2":true,"supports_finally":true,"max_tx_bytes":128,"max_rx_bytes":256,"max_step_timeout_ms":30000}`}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	channel := models.Channel{NodeID: node.NodeID, HardwareType: "uart", BusType: "UART", Enabled: true}
	if err := db.Create(&channel).Error; err != nil {
		t.Fatal(err)
	}
	if err := db.Model(&node).Update("hardware_info", `{"channels":[{"id":1,"enabled":true}]}`).Error; err != nil {
		t.Fatal(err)
	}
	edge := models.EdgeDevice{Name: "rain", NodeID: node.NodeID, ChannelID: channel.ID, DeviceConfigID: 1, Type: "prs3001", Enabled: true, Status: "active"}
	if err := db.Create(&edge).Error; err != nil {
		t.Fatal(err)
	}

	r := gin.New()
	v1 := r.Group("/api/v1")
	v1.Use(func(c *gin.Context) { c.Set("subject_id", uint(11)); c.Next() })
	actions := deviceaction.NewBuiltInRegistry(nil)
	if err := actions.SetEnabled("prs3001", "read_rainfall", true); err != nil {
		t.Fatal(err)
	}
	service := commandexec.NewService(db, actions)
	service.SetDispatchEnabled(true)
	registerDeviceOperationRoutes(v1, service, nil)

	w := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/1/actions", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("catalog status=%d body=%s", w.Code, w.Body.String())
	}

	body := []byte(`{"action_id":"read_rainfall","params":{}}`)
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/edge-devices/1/operations", bytes.NewReader(body))
	req.Header.Set("Idempotency-Key", "api-read-0001")
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusAccepted {
		t.Fatalf("create status=%d body=%s", w.Code, w.Body.String())
	}
	var response struct {
		Data struct {
			Execution        models.CommandExecution `json:"execution"`
			IdempotentReplay bool                    `json:"idempotent_replay"`
		} `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &response); err != nil {
		t.Fatal(err)
	}
	if response.Data.Execution.Status != commandexec.StatusQueued || response.Data.IdempotentReplay {
		t.Fatalf("execution=%+v", response.Data)
	}

	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/edge-devices/1/operations", bytes.NewReader(body))
	req.Header.Set("Idempotency-Key", "api-read-0001")
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusAccepted {
		t.Fatalf("replay status=%d body=%s", w.Code, w.Body.String())
	}
	if err := json.Unmarshal(w.Body.Bytes(), &response); err != nil {
		t.Fatal(err)
	}
	if !response.Data.IdempotentReplay {
		t.Fatal("identical request did not report replay")
	}

	// A confirmation token does not bypass the current physical action gate:
	// medium-risk actions remain unavailable until a separately reviewed
	// execution engine is deployed.
	if err := actions.Register(deviceaction.Definition{ID: "medium_read", Version: 1, Name: "medium", DeviceType: edge.Type, Semantics: "read", Risk: "medium", Enabled: true, Transport: deviceaction.ChannelCmdV2Adapter, SingleStep: deviceaction.SingleStep{TXData: []byte{1}, RXTimeoutMS: 1}}); err != nil {
		t.Fatal(err)
	}
	staleLogin := time.Now().UTC().Add(-time.Hour)
	subjectKey := models.SystemAdminSubjectKey
	if err := db.Create(&models.User{ID: 11, Username: "api-medium", PasswordHash: "hash", Enabled: true, SubjectKey: &subjectKey, SessionVersion: 1, LastLoginAt: &staleLogin}).Error; err != nil {
		t.Fatal(err)
	}
	// 2026-11-15 用户裁定：危险动作只需二次点击确认，**不再要求重新输入密码**。
	// 因此即使登录时间已经很旧（staleLogin，1 小时前），confirm 端点也必须直接
	// 发令牌；若有人把"近认证门"加回来，这里会退化成 403 recent_auth_required 而红。
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/edge-devices/1/actions/medium_read/confirm", bytes.NewReader([]byte(`{"params":{},"reason":"recoverable test"}`)))
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("confirm must not require a password re-entry, status=%d body=%s", w.Code, w.Body.String())
	}
	grant, err := service.IssueConfirmation(context.Background(), commandexec.ConfirmationInput{EdgeDeviceID: edge.ID, ActorUserID: 11, ActionID: "medium_read", Params: json.RawMessage(`{}`), Reason: "recoverable test", SourceIP: "127.0.0.1"})
	if err != nil {
		t.Fatal(err)
	}
	body = []byte(`{"action_id":"medium_read","params":{},"confirmation_token":"` + grant.Token + `","reason":"recoverable test"}`)
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/edge-devices/1/operations", bytes.NewReader(body))
	req.Header.Set("Idempotency-Key", "api-medium-0001")
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusConflict || !bytes.Contains(w.Body.Bytes(), []byte(`"message":"action unavailable"`)) {
		t.Fatalf("confirmed medium create status=%d body=%s", w.Code, w.Body.String())
	}

	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/"+response.Data.Execution.CommandID+"/cancel", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("cancel status=%d body=%s", w.Code, w.Body.String())
	}

	completedAt := time.Now().UTC()
	unknown := models.CommandExecution{
		CommandID: "11111111-2222-4333-8444-555555555555", EdgeDeviceID: edge.ID,
		NodeID: edge.NodeID, DeviceType: edge.Type, DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID,
		ManifestID: node.ConfigVersion, ActionID: "read_rainfall", ActionVersion: 1, ActorUserID: 11,
		IdempotencyScope: "api-unknown-scope", IdempotencyKey: "api-unknown-key", RequestHash: "api-unknown-hash",
		ParamsJSON: "{}", Status: commandexec.StatusUnknown, DeadlineAt: completedAt, FinalReason: "final timeout",
		CreatedAt: completedAt.Add(-time.Minute), CompletedAt: &completedAt,
	}
	if err := db.Create(&unknown).Error; err != nil {
		t.Fatal(err)
	}
	resolutionBody := []byte(`{"outcome":"ACKNOWLEDGED_UNKNOWN","reason":"现场无法取得独立证据"}`)
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/"+unknown.CommandID+"/resolve", bytes.NewReader(resolutionBody))
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("resolve status=%d body=%s", w.Code, w.Body.String())
	}
	var resolvedResponse struct {
		Data models.CommandExecution `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &resolvedResponse); err != nil {
		t.Fatal(err)
	}
	if resolvedResponse.Data.Status != commandexec.StatusUnknown || resolvedResponse.Data.ManualResolution == nil || resolvedResponse.Data.ManualResolution.Outcome != commandexec.ResolutionAcknowledgedUnknown {
		t.Fatalf("resolved response=%+v", resolvedResponse.Data)
	}

	// An identical retry after a lost HTTP response is safe and does not create
	// a second audit conclusion.
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/"+unknown.CommandID+"/resolve", bytes.NewReader(resolutionBody))
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("resolution replay status=%d body=%s", w.Code, w.Body.String())
	}

	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/"+unknown.CommandID+"/resolve", bytes.NewReader([]byte(`{"outcome":"CONFIRMED_SUCCEEDED","reason":"conflicting evidence"}`)))
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusConflict {
		t.Fatalf("conflicting resolution status=%d body=%s", w.Code, w.Body.String())
	}

	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/1/operations", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusOK || !bytes.Contains(w.Body.Bytes(), []byte(`"manual_resolution":{"outcome":"ACKNOWLEDGED_UNKNOWN"`)) {
		t.Fatalf("history did not include resolution status=%d body=%s", w.Code, w.Body.String())
	}
}

// TestDeviceOperationEdgeNotFound verifies that routes querying an edge device
// return 404 when the device does not exist, covering the error-handling branch
// added in the uncommitted handler_device_operation.go patch.
func TestDeviceOperationEdgeNotFound(t *testing.T) {
	gin.SetMode(gin.TestMode)
	db := testutil.OpenTestDB(t)

	r := gin.New()
	v1 := r.Group("/api/v1")
	v1.Use(func(c *gin.Context) { c.Set("subject_id", uint(11)); c.Next() })
	actions := deviceaction.NewBuiltInRegistry(nil)
	service := commandexec.NewService(db, actions)
	service.SetDispatchEnabled(true)
	registerDeviceOperationRoutes(v1, service, nil)

	// GET /edge-devices/9999/actions → 404
	w := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/9999/actions", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusNotFound {
		t.Fatalf("catalog for missing edge: status=%d body=%s", w.Code, w.Body.String())
	}

	// GET /edge-devices/9999/operations → 404
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/9999/operations", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusNotFound {
		t.Fatalf("history for missing edge: status=%d body=%s", w.Code, w.Body.String())
	}

	// POST /edge-devices/9999/operations → 404
	body := []byte(`{"action_id":"read_rainfall","params":{}}`)
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/edge-devices/9999/operations", bytes.NewReader(body))
	req.Header.Set("Idempotency-Key", "missing-edge-0001")
	req.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, req)
	if w.Code != http.StatusNotFound {
		t.Fatalf("create for missing edge: status=%d body=%s", w.Code, w.Body.String())
	}
}

// TestDeviceOperationNotFound verifies that single-operation routes return 404
// for a nonexistent execution ID.
func TestDeviceOperationNotFound(t *testing.T) {
	gin.SetMode(gin.TestMode)
	db := testutil.OpenTestDB(t)

	r := gin.New()
	v1 := r.Group("/api/v1")
	v1.Use(func(c *gin.Context) { c.Set("subject_id", uint(11)); c.Next() })
	actions := deviceaction.NewBuiltInRegistry(nil)
	service := commandexec.NewService(db, actions)
	service.SetDispatchEnabled(true)
	registerDeviceOperationRoutes(v1, service, nil)

	// GET /device-operations/<bogus-uuid> → 404
	w := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodGet, "/api/v1/device-operations/00000000-0000-0000-0000-000000000000", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusNotFound {
		t.Fatalf("get missing operation: status=%d body=%s", w.Code, w.Body.String())
	}

	// POST /device-operations/<bogus-uuid>/cancel → 404
	w = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/00000000-0000-0000-0000-000000000000/cancel", nil)
	r.ServeHTTP(w, req)
	if w.Code != http.StatusNotFound {
		t.Fatalf("cancel missing operation: status=%d body=%s", w.Code, w.Body.String())
	}
}

func seedOperationExecution(t *testing.T, db *gorm.DB, edge models.EdgeDevice, node models.Node, commandID, status string, parentID *string, resultDetail string, at time.Time) {
	t.Helper()
	row := models.CommandExecution{
		CommandID: commandID, EdgeDeviceID: edge.ID, NodeID: edge.NodeID, DeviceType: edge.Type,
		DeviceConfigID: edge.DeviceConfigID, ChannelID: edge.ChannelID, ManifestID: node.ConfigVersion,
		ActionID: "set_battery_voltage_profile", ActionVersion: 2, ActorUserID: 11,
		IdempotencyScope: "api-operation-test", IdempotencyKey: "api-op-" + commandID,
		RequestHash: "hash", ParamsJSON: "{}", Status: status,
		DeadlineAt: at.Add(time.Minute), CreatedAt: at, UpdatedAt: at,
		ResultDetailJSON: resultDetail, ParentCommandID: parentID,
	}
	if parentID != nil {
		row.ParentStepKey = "api-step-" + commandID
	}
	if commandexec.IsTerminal(status) {
		done := at
		row.CompletedAt = &done
	}
	if err := db.Create(&row).Error; err != nil {
		t.Fatal(err)
	}
}

// TestDeviceOperationResultDetailAndHiddenChildren 覆盖父命令 result_detail/
// failure_detail 兼容，以及隐藏子命令在 API 上不可见、不可取消、不可人工结案。
func TestDeviceOperationResultDetailAndHiddenChildren(t *testing.T) {
	gin.SetMode(gin.TestMode)
	db := testutil.OpenTestDB(t)
	node := models.Node{NodeID: "node-api-result", Name: "node", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatal(err)
	}
	channel := models.Channel{NodeID: node.NodeID, HardwareType: "uart", BusType: "UART", Enabled: true}
	if err := db.Create(&channel).Error; err != nil {
		t.Fatal(err)
	}
	edge := models.EdgeDevice{Name: "inverter", NodeID: node.NodeID, ChannelID: channel.ID, DeviceConfigID: 1, Type: "inverter_techfine", Enabled: true, Status: "active"}
	if err := db.Create(&edge).Error; err != nil {
		t.Fatal(err)
	}
	r := gin.New()
	v1 := r.Group("/api/v1")
	v1.Use(func(c *gin.Context) { c.Set("subject_id", uint(11)); c.Next() })
	service := commandexec.NewService(db, deviceaction.NewBuiltInRegistry(nil))
	service.SetDispatchEnabled(true)
	registerDeviceOperationRoutes(v1, service, nil)

	now := time.Now().UTC()
	parentID := "22222222-3333-4444-8555-666666666666"
	parentDetail := `{"outcome":"rolled_back","message":"子命令失败（设备拒绝/回读不一致）；已恢复原值","fields":[{"param":"charge_voltage","outcome":"rolled_back"}],"rollback":"complete"}`
	seedOperationExecution(t, db, edge, node, parentID, commandexec.StatusFailed, nil, parentDetail, now)
	if err := db.Model(&models.CommandExecution{}).Where("command_id = ?", parentID).Update("final_reason", "final_failed").Error; err != nil {
		t.Fatal(err)
	}
	childID := "33333333-4444-4555-8666-777777777777"
	seedOperationExecution(t, db, edge, node, childID, commandexec.StatusUnknown, &parentID, "", now)
	queuedChildID := "44444444-5555-4666-8777-888888888888"
	seedOperationExecution(t, db, edge, node, queuedChildID, commandexec.StatusQueued, &parentID, "", now)
	legacyID := "55555555-6666-4777-8888-999999999999"
	seedOperationExecution(t, db, edge, node, legacyID, commandexec.StatusSucceeded, nil, "", now)

	// 父命令详情：result_detail 原样返回，failure_detail 由 result_detail.message 兜底。
	w := httptest.NewRecorder()
	q := httptest.NewRequest(http.MethodGet, "/api/v1/device-operations/"+parentID, nil)
	r.ServeHTTP(w, q)
	if w.Code != http.StatusOK {
		t.Fatalf("parent detail status=%d body=%s", w.Code, w.Body.String())
	}
	var detailEnvelope struct {
		Data map[string]interface{} `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &detailEnvelope); err != nil {
		t.Fatal(err)
	}
	data := detailEnvelope.Data
	if data["command_id"] != parentID || data["status"] != commandexec.StatusFailed || data["final_reason"] != "final_failed" {
		t.Fatalf("parent detail lost old fields: %v", data)
	}
	if data["failure_detail"] != "子命令失败（设备拒绝/回读不一致）；已恢复原值" {
		t.Fatalf("failure_detail=%v, want result_detail.message fallback", data["failure_detail"])
	}
	detail, ok := data["result_detail"].(map[string]interface{})
	if !ok || detail["outcome"] != "rolled_back" || detail["rollback"] != "complete" {
		t.Fatalf("result_detail=%v", data["result_detail"])
	}
	fields, _ := detail["fields"].([]interface{})
	if len(fields) != 1 {
		t.Fatalf("result_detail.fields=%v", detail["fields"])
	}
	if _, ok := data["verified_result"]; !ok {
		t.Fatalf("detail missing verified_result: %v", data)
	}
	if _, ok := data["parent_command_id"]; ok {
		t.Fatalf("internal parent marker leaked: %v", data)
	}

	// 旧行/空投影兼容：result_detail 返回空对象，旧字段保持。
	w = httptest.NewRecorder()
	q = httptest.NewRequest(http.MethodGet, "/api/v1/device-operations/"+legacyID, nil)
	r.ServeHTTP(w, q)
	if w.Code != http.StatusOK {
		t.Fatalf("legacy detail status=%d body=%s", w.Code, w.Body.String())
	}
	var legacyEnvelope struct {
		Data map[string]interface{} `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &legacyEnvelope); err != nil {
		t.Fatal(err)
	}
	legacyDetail, ok := legacyEnvelope.Data["result_detail"].(map[string]interface{})
	if !ok || len(legacyDetail) != 0 {
		t.Fatalf("legacy result_detail=%v, want {}", legacyEnvelope.Data["result_detail"])
	}
	if legacyEnvelope.Data["status"] != commandexec.StatusSucceeded {
		t.Fatalf("legacy status=%v", legacyEnvelope.Data["status"])
	}
	if _, ok := legacyEnvelope.Data["failure_detail"]; ok {
		t.Fatalf("legacy succeeded execution should not carry failure_detail: %v", legacyEnvelope.Data)
	}

	// 子命令详情不可见。
	w = httptest.NewRecorder()
	q = httptest.NewRequest(http.MethodGet, "/api/v1/device-operations/"+childID, nil)
	r.ServeHTTP(w, q)
	if w.Code != http.StatusNotFound {
		t.Fatalf("hidden child detail status=%d body=%s", w.Code, w.Body.String())
	}

	// 历史列表只返回父/普通命令。
	w = httptest.NewRecorder()
	q = httptest.NewRequest(http.MethodGet, "/api/v1/edge-devices/"+strconv.FormatUint(uint64(edge.ID), 10)+"/operations", nil)
	r.ServeHTTP(w, q)
	if w.Code != http.StatusOK {
		t.Fatalf("history status=%d body=%s", w.Code, w.Body.String())
	}
	var listEnvelope struct {
		Data []map[string]interface{} `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &listEnvelope); err != nil {
		t.Fatal(err)
	}
	seen := map[string]bool{}
	for _, item := range listEnvelope.Data {
		seen[item["command_id"].(string)] = true
	}
	if !seen[parentID] || !seen[legacyID] || len(listEnvelope.Data) != 2 {
		t.Fatalf("history ids=%v, want only parent+legacy", seen)
	}
	if seen[childID] || seen[queuedChildID] {
		t.Fatalf("history leaked hidden child ids: %v", seen)
	}

	// 子命令取消返回 404，且状态不被改动。
	w = httptest.NewRecorder()
	q = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/"+queuedChildID+"/cancel", nil)
	r.ServeHTTP(w, q)
	if w.Code != http.StatusNotFound {
		t.Fatalf("hidden child cancel status=%d body=%s", w.Code, w.Body.String())
	}
	var childAfter models.CommandExecution
	if err := db.First(&childAfter, "command_id = ?", queuedChildID).Error; err != nil {
		t.Fatal(err)
	}
	if childAfter.Status != commandexec.StatusQueued {
		t.Fatalf("hidden child status changed to %s", childAfter.Status)
	}

	// 子命令人工结案返回 404，且不写 manual resolution。
	w = httptest.NewRecorder()
	q = httptest.NewRequest(http.MethodPost, "/api/v1/device-operations/"+childID+"/resolve", bytes.NewReader([]byte(`{"outcome":"ACKNOWLEDGED_UNKNOWN","reason":"隐藏步骤不可结案"}`)))
	q.Header.Set("Content-Type", "application/json")
	r.ServeHTTP(w, q)
	if w.Code != http.StatusNotFound {
		t.Fatalf("hidden child resolve status=%d body=%s", w.Code, w.Body.String())
	}
	var resolutions int64
	if err := db.Model(&models.CommandManualResolution{}).Where("command_id = ?", childID).Count(&resolutions).Error; err != nil {
		t.Fatal(err)
	}
	if resolutions != 0 {
		t.Fatalf("hidden child manual resolution created count=%d", resolutions)
	}
}
