package audit

import (
	"errors"
	"testing"

	"ehome/backend/internal/models"
	"ehome/backend/pkg/metrics"
	"ehome/backend/testutil"

	dto "github.com/prometheus/client_model/go"
)

func TestWriterPersistsControlledAuditEvent(t *testing.T) {
	db := testutil.OpenTestDB(t)
	writer := NewWriter(db)
	actorID := uint(7)
	err := writer.Write(Event{
		ActorType:     "admin",
		ActorUserID:   &actorID,
		ActorSnapshot: "admin",
		EventName:     "auth.password.changed",
		Result:        "success",
		RequestID:     "req-1",
		SourceIP:      "127.0.0.1",
		TargetType:    "account",
		TargetID:      "7",
		Metadata:      map[string]interface{}{"method": "password"},
	})
	if err != nil {
		t.Fatal(err)
	}
	var stored models.SecurityAuditEvent
	if err := db.First(&stored).Error; err != nil {
		t.Fatal(err)
	}
	if stored.EventName != "auth.password.changed" || stored.ActorSnapshot != "admin" || stored.Metadata == "" {
		t.Fatalf("unexpected stored event: %+v", stored)
	}
}

func TestWriterRejectsSensitiveMetadataKeys(t *testing.T) {
	db := testutil.OpenTestDB(t)
	writer := NewWriter(db)
	before := auditFailureMetricValue(t)
	for _, key := range []string{"password", "token", "authorization", "secret"} {
		err := writer.Write(Event{ActorType: "system", EventName: "test", Result: "failure", Metadata: map[string]interface{}{key: "leak"}})
		if err == nil {
			t.Fatalf("sensitive key %q should be rejected", key)
		}
	}
	if delta := auditFailureMetricValue(t) - before; delta != 4 {
		t.Fatalf("audit failure metric delta=%v", delta)
	}
}

func auditFailureMetricValue(t *testing.T) float64 {
	t.Helper()
	var metric dto.Metric
	if err := metrics.SecurityAuditWriteFailuresTotal.Write(&metric); err != nil {
		t.Fatal(err)
	}
	return metric.GetCounter().GetValue()
}

func TestWriterRejectsProvisioningKeyMetadata(t *testing.T) {
	db := testutil.OpenTestDB(t)
	writer := NewWriter(db)
	for _, key := range []string{"ble_auth_key", "link_psk", "key"} {
		err := writer.Write(Event{ActorType: "user", EventName: "test.provisioning.sensitive", Result: "success", Metadata: map[string]interface{}{key: "leak"}})
		if !errors.Is(err, ErrSensitiveMetadata) {
			t.Fatalf("sensitive key %q: err=%v want ErrSensitiveMetadata", key, err)
		}
	}
	// model_key 是固件生命周期审计既有字段（非密钥），不能被 "key" 误杀。
	if err := writer.Write(Event{ActorType: "user", EventName: "test.provisioning.allowed", Result: "success", Metadata: map[string]interface{}{"model_key": "C6-N8", "node_id": "node-1"}}); err != nil {
		t.Fatalf("non-secret model_key metadata rejected: %v", err)
	}
}
