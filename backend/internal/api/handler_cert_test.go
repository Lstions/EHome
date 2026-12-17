package api

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"fmt"
	"math/big"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/models"
	"ehome/backend/internal/nodemgr"
	"ehome/backend/pkg/frame"
	"ehome/backend/testutil"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// handler_cert_test.go -- HTTP surface for the certificate inventory, the BLE
// auth-key endpoint and CERT_PUSH control.
//
// The manager is the real certmgr.Manager backed by the shared test DB, and
// the "device" is a fake publisher that decodes the pushed frame and answers
// through the real HandleAck path -- the same contract the firmware implements.

type certAPIPublisher struct {
	mu        sync.Mutex
	payloads  [][]byte
	onPublish func(nodeID string, payload []byte)
}

func (p *certAPIPublisher) Publish(nodeID string, payload []byte) error {
	p.mu.Lock()
	p.payloads = append(p.payloads, append([]byte(nil), payload...))
	cb := p.onPublish
	p.mu.Unlock()
	if cb != nil {
		cb(nodeID, payload)
	}
	return nil
}

type certAPIEnv struct {
	r     *gin.Engine
	db    *gorm.DB
	mgr   *certmgr.Manager
	node  models.Node
	token string
	pub   *certAPIPublisher
}

func newCertAPIEnv(t *testing.T, withManager bool) *certAPIEnv {
	t.Helper()
	return newCertAPIEnvWithOptions(t, withManager, certmgr.Options{})
}

// newCertAPIEnvWithOptions is newCertAPIEnv with explicit certmgr options
// (trusted CA files, issuer, device payload limit). An empty trusted CA pool
// is a valid API-only deployment, but import/issue then fail closed (P2 #15).
func newCertAPIEnvWithOptions(t *testing.T, withManager bool, opts certmgr.Options) *certAPIEnv {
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
		Username: "cert-admin", Email: "cert-admin@example.test", PasswordHash: "hash",
		Role: "admin", Enabled: true, SubjectKey: &subjectKey,
		SessionVersion: 1, InitializedAt: &now,
	}
	if err := db.Create(&user).Error; err != nil {
		t.Fatalf("seed user: %v", err)
	}
	token, err := authservice.SignSessionToken(user, jwtSecret, time.Hour)
	if err != nil {
		t.Fatalf("sign token: %v", err)
	}
	node := models.Node{NodeID: "cert-api-node", Name: "cert api node", Status: "online"}
	if err := db.Create(&node).Error; err != nil {
		t.Fatalf("seed node: %v", err)
	}
	pub := &certAPIPublisher{}
	var mgr *certmgr.Manager
	if withManager {
		mgr, err = certmgr.NewManager(db, pub, opts)
		if err != nil {
			t.Fatalf("certmgr.NewManager: %v", err)
		}
	}
	r := gin.New()
	v1 := r.Group("/api/v1")
	v1.Use(JWTAuthWithDB(db))
	nodeMgr := nodemgr.NewManager(db, nil, nil, nil, nil)
	if mgr != nil {
		nodeMgr.SetCertManager(mgr)
	}
	registerCertRoutes(v1, db, nodeMgr, mgr)
	return &certAPIEnv{r: r, db: db, mgr: mgr, node: node, token: token, pub: pub}
}

func (e *certAPIEnv) do(t *testing.T, method, path, body string, withToken bool) *httptest.ResponseRecorder {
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

// certAPITestDevice mints a self-signed CA and a client certificate for nodeID.
func certAPITestDevice(t *testing.T, nodeID string) (caPEM, certPEM, keyPEM []byte) {
	t.Helper()
	now := time.Now()
	caKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate CA key: %v", err)
	}
	caTmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "API-Test-CA"},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(365 * 24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTmpl, caTmpl, &caKey.PublicKey, caKey)
	if err != nil {
		t.Fatalf("create CA: %v", err)
	}
	caCert, err := x509.ParseCertificate(caDER)
	if err != nil {
		t.Fatalf("parse CA: %v", err)
	}
	devKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate device key: %v", err)
	}
	devTmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(2),
		Subject:               pkix.Name{CommonName: nodeID},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	devDER, err := x509.CreateCertificate(rand.Reader, devTmpl, caCert, &devKey.PublicKey, caKey)
	if err != nil {
		t.Fatalf("sign device cert: %v", err)
	}
	caPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: caDER})
	certPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: devDER})
	keyDER, err := x509.MarshalECPrivateKey(devKey)
	if err != nil {
		t.Fatalf("marshal device key: %v", err)
	}
	keyPEM = pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	return caPEM, certPEM, keyPEM
}

// writeCertAPITrustFile writes concatenated CA PEM blocks to a temp file that
// certmgr.Options.TrustedCAFiles can load.
func writeCertAPITrustFile(t *testing.T, pems ...[]byte) string {
	t.Helper()
	var buf []byte
	for _, p := range pems {
		buf = append(buf, p...)
	}
	file := filepath.Join(t.TempDir(), "trusted-cas.pem")
	if err := os.WriteFile(file, buf, 0o600); err != nil {
		t.Fatalf("write trusted CA file: %v", err)
	}
	return file
}

// certAPITestIssuingCA mints an RSA-2048 CA (the existing PKI's key type) and
// writes its certificate/key to dir for the online-issuance API tests.
func certAPITestIssuingCA(t *testing.T, dir string) (certFile, keyFile string) {
	t.Helper()
	now := time.Now()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate issuing CA key: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "API-Issuing-RSA-CA"},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(365 * 24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create issuing CA: %v", err)
	}
	certFile = filepath.Join(dir, "issuing-ca.pem")
	keyFile = filepath.Join(dir, "issuing-ca.key")
	if err := os.WriteFile(certFile, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0o600); err != nil {
		t.Fatalf("write issuing CA cert: %v", err)
	}
	if err := os.WriteFile(keyFile, pem.EncodeToMemory(&pem.Block{Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(key)}), 0o600); err != nil {
		t.Fatalf("write issuing CA key: %v", err)
	}
	return certFile, keyFile
}

func TestBleAuthKeyRequiresJWTAndReturnsContract(t *testing.T) {
	env := newCertAPIEnv(t, true)
	path := "/api/v1/nodes/cert-api-node/ble-auth-key"

	w := env.do(t, http.MethodGet, path, "", false)
	if w.Code != http.StatusUnauthorized {
		t.Fatalf("GET without JWT = %d, want 401: %s", w.Code, w.Body.String())
	}
	invPath := "/api/v1/nodes/cert-api-node/certificates"
	if w := env.do(t, http.MethodGet, invPath, "", false); w.Code != http.StatusUnauthorized {
		t.Fatalf("GET inventory without JWT = %d, want 401", w.Code)
	}

	w = env.do(t, http.MethodGet, path, "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("GET ble-auth-key = %d, want 200: %s", w.Code, w.Body.String())
	}
	var resp struct {
		Data struct {
			NodeID     string `json:"node_id"`
			BLEAuthKey string `json:"ble_auth_key"`
		} `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &resp); err != nil {
		t.Fatalf("decode response: %v", err)
	}
	if resp.Data.NodeID != "cert-api-node" {
		t.Fatalf("node_id = %q, want cert-api-node", resp.Data.NodeID)
	}
	if len(resp.Data.BLEAuthKey) != 32 {
		t.Fatalf("ble_auth_key = %q (len %d), want 32 hex chars", resp.Data.BLEAuthKey, len(resp.Data.BLEAuthKey))
	}
	if _, err := hex.DecodeString(resp.Data.BLEAuthKey); err != nil {
		t.Fatalf("ble_auth_key is not hex: %v", err)
	}

	// Lazy generation must be stable: a second read returns the same key.
	w2 := env.do(t, http.MethodGet, path, "", true)
	var resp2 struct {
		Data struct {
			BLEAuthKey string `json:"ble_auth_key"`
		} `json:"data"`
	}
	if err := json.Unmarshal(w2.Body.Bytes(), &resp2); err != nil {
		t.Fatalf("decode second response: %v", err)
	}
	if resp2.Data.BLEAuthKey != resp.Data.BLEAuthKey {
		t.Fatalf("ble_auth_key changed between reads: %q -> %q", resp.Data.BLEAuthKey, resp2.Data.BLEAuthKey)
	}
}

func TestCertRoutesReturn503WhenManagerMissing(t *testing.T) {
	env := newCertAPIEnv(t, false)
	cases := []struct{ method, path, body string }{
		{http.MethodGet, "/api/v1/nodes/cert-api-node/ble-auth-key", ""},
		{http.MethodPost, "/api/v1/nodes/cert-api-node/ble-auth-key/rotate", ""},
		{http.MethodGet, "/api/v1/nodes/cert-api-node/certificates", ""},
		{http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", "{}"},
		{http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/issue", ""},
		{http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/1/push", ""},
		{http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/1/activate", ""},
		{http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/1/retire", ""},
		{http.MethodGet, "/api/v1/certificates/ca", ""},
	}
	for _, tc := range cases {
		w := env.do(t, tc.method, tc.path, tc.body, true)
		if w.Code != http.StatusServiceUnavailable {
			t.Fatalf("%s %s = %d, want 503: %s", tc.method, tc.path, w.Code, w.Body.String())
		}
	}
}

func TestBleAuthKeyUnknownNode404(t *testing.T) {
	env := newCertAPIEnv(t, true)
	w := env.do(t, http.MethodGet, "/api/v1/nodes/no-such-node/ble-auth-key", "", true)
	if w.Code != http.StatusNotFound {
		t.Fatalf("unknown node = %d, want 404: %s", w.Code, w.Body.String())
	}
}

func TestBleAuthKeyRotateEndpoint(t *testing.T) {
	env := newCertAPIEnv(t, true)
	path := "/api/v1/nodes/cert-api-node/ble-auth-key"
	w := env.do(t, http.MethodGet, path, "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("GET = %d: %s", w.Code, w.Body.String())
	}
	var first struct {
		Data struct {
			BLEAuthKey string `json:"ble_auth_key"`
		} `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &first)

	w = env.do(t, http.MethodPost, path+"/rotate", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("POST rotate = %d: %s", w.Code, w.Body.String())
	}
	var rotated struct {
		Data struct {
			NodeID     string `json:"node_id"`
			BLEAuthKey string `json:"ble_auth_key"`
		} `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &rotated)
	if rotated.Data.NodeID != "cert-api-node" || len(rotated.Data.BLEAuthKey) != 32 {
		t.Fatalf("rotate response = %+v", rotated.Data)
	}
	if rotated.Data.BLEAuthKey == first.Data.BLEAuthKey {
		t.Fatal("rotate returned the old key")
	}
	w = env.do(t, http.MethodGet, path, "", true)
	var after struct {
		Data struct {
			BLEAuthKey string `json:"ble_auth_key"`
		} `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &after)
	if after.Data.BLEAuthKey != rotated.Data.BLEAuthKey {
		t.Fatalf("GET after rotate = %q, want %q", after.Data.BLEAuthKey, rotated.Data.BLEAuthKey)
	}
}

func TestCertificateAPIInventoryPushAndLifecycle(t *testing.T) {
	caPEM, certPEM, keyPEM := certAPITestDevice(t, "cert-api-node")
	trustFile := writeCertAPITrustFile(t, caPEM)
	env := newCertAPIEnvWithOptions(t, true, certmgr.Options{
		TrustedCAFiles:   []string{trustFile},
		DeviceTrustFiles: []string{trustFile},
	})
	bleHex := strings.Repeat("ab", 16)

	importBody, err := json.Marshal(map[string]interface{}{
		"epoch": 1, "ca_pem": string(caPEM), "cert_pem": string(certPEM),
		"key_pem": string(keyPEM), "ble_auth_key": bleHex,
	})
	if err != nil {
		t.Fatalf("marshal import: %v", err)
	}
	w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(importBody), true)
	if w.Code != http.StatusCreated {
		t.Fatalf("import = %d, want 201: %s", w.Code, w.Body.String())
	}
	if strings.Contains(w.Body.String(), "PRIVATE KEY") {
		t.Fatal("import response leaked private key material")
	}
	var importResp struct {
		Data struct {
			Epoch  uint64 `json:"epoch"`
			Status string `json:"status"`
		} `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &importResp)
	if importResp.Data.Epoch != 1 || importResp.Data.Status != certmgr.CertificateStatusProvisional {
		t.Fatalf("import response = %+v", importResp.Data)
	}

	// Duplicate epoch -> 409; wrong node identity -> 400.
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(importBody), true); w.Code != http.StatusConflict {
		t.Fatalf("duplicate epoch import = %d, want 409: %s", w.Code, w.Body.String())
	}
	ca2, certOther, keyOther := certAPITestDevice(t, "another-node")
	wrongBody, _ := json.Marshal(map[string]interface{}{
		"epoch": 5, "ca_pem": string(ca2), "cert_pem": string(certOther), "key_pem": string(keyOther),
	})
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(wrongBody), true); w.Code != http.StatusBadRequest {
		t.Fatalf("wrong-identity import = %d, want 400: %s", w.Code, w.Body.String())
	}

	w = env.do(t, http.MethodGet, "/api/v1/nodes/cert-api-node/certificates", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("inventory = %d: %s", w.Code, w.Body.String())
	}
	var invResp struct {
		Data certmgr.Inventory `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &invResp)
	if len(invResp.Data.Certificates) != 1 || invResp.Data.Active != nil || !invResp.Data.BLEAuthKeyPresent {
		t.Fatalf("inventory = %+v", invResp.Data)
	}
	if strings.Contains(w.Body.String(), bleHex) {
		t.Fatal("inventory response leaked the BLE auth key")
	}

	// Push epoch 1 with include_ble_key; the fake device ACKs through HandleAck.
	var ackErr error
	env.pub.onPublish = func(nodeID string, payload []byte) {
		req, err := frame.DecodeCertPush(payload)
		if err != nil {
			ackErr = err
			return
		}
		if len(req.BLEAuthKey) != certmgr.BLEAuthKeyBytes {
			ackErr = fmt.Errorf("pushed ble_auth_key len = %d", len(req.BLEAuthKey))
			return
		}
		ack, err := frame.EncodeCertPushAck(frame.CertPushAck{
			Epoch:          req.Epoch,
			Status:         frame.CertPushStatusOK,
			ActiveSlot:     0,
			HasActiveSlot:  true,
			ActiveEpoch:    req.Epoch,
			HasActiveEpoch: true,
		})
		if err != nil {
			ackErr = err
			return
		}
		ackErr = env.mgr.HandleAck(nodeID, ack)
	}
	pushBody, _ := json.Marshal(map[string]interface{}{"include_ble_key": true, "slot_hint": 0})
	w = env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/1/push", string(pushBody), true)
	if w.Code != http.StatusOK {
		t.Fatalf("push = %d, want 200: %s", w.Code, w.Body.String())
	}
	if ackErr != nil {
		t.Fatalf("mock device ACK: %v", ackErr)
	}
	var pushResp struct {
		Data struct {
			NodeID     string `json:"node_id"`
			Epoch      uint64 `json:"epoch"`
			PushID     uint   `json:"push_id"`
			Status     string `json:"status"`
			Acked      bool   `json:"acked"`
			ActiveSlot *int   `json:"active_slot"`
		} `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &pushResp)
	if pushResp.Data.Status != certmgr.PushStatusOK || !pushResp.Data.Acked ||
		pushResp.Data.ActiveSlot == nil || *pushResp.Data.ActiveSlot != 0 || pushResp.Data.PushID == 0 {
		t.Fatalf("push response = %+v", pushResp.Data)
	}

	w = env.do(t, http.MethodGet, "/api/v1/nodes/cert-api-node/certificates", "", true)
	json.Unmarshal(w.Body.Bytes(), &invResp)
	if invResp.Data.Active == nil || invResp.Data.Active.Epoch != 1 {
		t.Fatalf("inventory active after push = %+v", invResp.Data.Active)
	}

	// A delivered-but-unacked push is 202 (unknown), not an error.
	importBody2, _ := json.Marshal(map[string]interface{}{
		"epoch": 2, "ca_pem": string(caPEM), "cert_pem": string(certPEM), "key_pem": string(keyPEM),
	})
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(importBody2), true); w.Code != http.StatusCreated {
		t.Fatalf("import epoch 2 = %d: %s", w.Code, w.Body.String())
	}
	env.pub.onPublish = nil
	timeoutBody, _ := json.Marshal(map[string]interface{}{"timeout_sec": 1})
	w = env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/2/push", string(timeoutBody), true)
	if w.Code != http.StatusAccepted {
		t.Fatalf("unacked push = %d, want 202: %s", w.Code, w.Body.String())
	}
	var timeoutResp struct {
		Data struct {
			Status string `json:"status"`
			Acked  bool   `json:"acked"`
		} `json:"data"`
	}
	json.Unmarshal(w.Body.Bytes(), &timeoutResp)
	if timeoutResp.Data.Status != certmgr.PushStatusTimeout || timeoutResp.Data.Acked {
		t.Fatalf("timeout response = %+v", timeoutResp.Data)
	}

	// Unknown epoch -> 404.
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/99/push", "", true); w.Code != http.StatusNotFound {
		t.Fatalf("push unknown epoch = %d, want 404: %s", w.Code, w.Body.String())
	}

	// Manual lifecycle: activate epoch 3, retire the standby epoch 1, refuse to
	// retire the active one.
	importBody3, _ := json.Marshal(map[string]interface{}{
		"epoch": 3, "ca_pem": string(caPEM), "cert_pem": string(certPEM), "key_pem": string(keyPEM),
	})
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(importBody3), true); w.Code != http.StatusCreated {
		t.Fatalf("import epoch 3 = %d: %s", w.Code, w.Body.String())
	}
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/3/activate", "", true); w.Code != http.StatusOK {
		t.Fatalf("activate epoch 3 = %d: %s", w.Code, w.Body.String())
	}
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/1/retire", "", true); w.Code != http.StatusOK {
		t.Fatalf("retire epoch 1 = %d: %s", w.Code, w.Body.String())
	}
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/3/retire", "", true); w.Code != http.StatusConflict {
		t.Fatalf("retire active epoch 3 = %d, want 409: %s", w.Code, w.Body.String())
	}
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/99/activate", "", true); w.Code != http.StatusNotFound {
		t.Fatalf("activate unknown epoch = %d, want 404: %s", w.Code, w.Body.String())
	}

	// CA inventory endpoint.
	w = env.do(t, http.MethodGet, "/api/v1/certificates/ca", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("GET certificates/ca = %d: %s", w.Code, w.Body.String())
	}
	if !strings.Contains(w.Body.String(), "device_trust_pem") {
		t.Fatalf("CA endpoint missing device_trust_pem: %s", w.Body.String())
	}
}

func TestCertificateIssueWithoutIssuingCAIs501(t *testing.T) {
	env := newCertAPIEnv(t, true)
	w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/issue", "", true)
	if w.Code != http.StatusNotImplemented {
		t.Fatalf("issue without issuing CA = %d, want 501: %s", w.Code, w.Body.String())
	}
}

// certPEMFingerprint hashes the DER of the first CERTIFICATE block, matching
// certmgr's fingerprintSHA256.
func certPEMFingerprint(t *testing.T, pemBytes []byte) string {
	t.Helper()
	block, _ := pem.Decode(pemBytes)
	if block == nil {
		t.Fatal("decode certificate PEM: no block")
	}
	cert, err := x509.ParseCertificate(block.Bytes)
	if err != nil {
		t.Fatalf("parse certificate: %v", err)
	}
	sum := sha256.Sum256(cert.Raw)
	return hex.EncodeToString(sum[:])
}

// TestCertificateAPIImportBundleRecordsActualIssuerFingerprint -- validation
// found that importing a CA2-signed device cert with ca_pem = old CA + CA2
// recorded the old CA's fingerprint (the first block) in the inventory. The
// inventory must name the CA that actually signed the certificate.
func TestCertificateAPIImportBundleRecordsActualIssuerFingerprint(t *testing.T) {
	oldCAPEM, _, _ := certAPITestDevice(t, "old-ca-node")
	newCAPEM, certPEM, keyPEM := certAPITestDevice(t, "cert-api-node")
	trustFile := writeCertAPITrustFile(t, oldCAPEM, newCAPEM)
	env := newCertAPIEnvWithOptions(t, true, certmgr.Options{
		TrustedCAFiles:   []string{trustFile},
		DeviceTrustFiles: []string{trustFile},
	})
	bundle := append(append([]byte{}, oldCAPEM...), newCAPEM...)
	body, err := json.Marshal(map[string]interface{}{
		"epoch": 1, "ca_pem": string(bundle), "cert_pem": string(certPEM), "key_pem": string(keyPEM),
	})
	if err != nil {
		t.Fatalf("marshal import: %v", err)
	}
	w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(body), true)
	if w.Code != http.StatusCreated {
		t.Fatalf("import bundle = %d, want 201: %s", w.Code, w.Body.String())
	}
	w = env.do(t, http.MethodGet, "/api/v1/nodes/cert-api-node/certificates", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("inventory = %d, want 200: %s", w.Code, w.Body.String())
	}
	var resp struct {
		Data certmgr.Inventory `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &resp); err != nil {
		t.Fatalf("decode inventory: %v", err)
	}
	if len(resp.Data.Certificates) != 1 {
		t.Fatalf("inventory certificates = %d, want 1", len(resp.Data.Certificates))
	}
	got := resp.Data.Certificates[0].CAFingerprintSHA256
	want := certPEMFingerprint(t, newCAPEM)
	oldFP := certPEMFingerprint(t, oldCAPEM)
	if got != want {
		t.Fatalf("inventory ca_fingerprint_sha256 = %s, want signer %s (first block old CA is %s)",
			got, want, oldFP)
	}
	if got == oldFP {
		t.Fatal("inventory ca_fingerprint_sha256 still names the first bundle CA instead of the signer")
	}
}

// TestCertificateAPIExplicitEpochAfterBLELocalRotation -- review P1-5. After a
// BLE local certificate swap the device's epoch is ahead of the server
// inventory; the auto-incremented issue epoch would be rejected by the device.
// The issue API accepts an explicit epoch that must exceed the inventory max,
// and the inventory exposes max_epoch/next_epoch. Online issuance also yields
// an ECDSA P-256 leaf signed by the (RSA) issuing CA.
func TestCertificateAPIExplicitEpochAfterBLELocalRotation(t *testing.T) {
	dir := t.TempDir()
	certFile, keyFile := certAPITestIssuingCA(t, dir)
	env := newCertAPIEnvWithOptions(t, true, certmgr.Options{
		TrustedCAFiles:   []string{certFile},
		DeviceTrustFiles: []string{certFile},
		IssuingCAFile:    certFile,
		IssuingCAKeyFile: keyFile,
	})
	issue := func(body string) (*httptest.ResponseRecorder, certmgr.CertificateView) {
		t.Helper()
		w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/issue", body, true)
		var resp struct {
			Data certmgr.CertificateView `json:"data"`
		}
		if w.Code == http.StatusCreated {
			if err := json.Unmarshal(w.Body.Bytes(), &resp); err != nil {
				t.Fatalf("decode issue response: %v", err)
			}
		}
		return w, resp.Data
	}

	w, v1 := issue("")
	if w.Code != http.StatusCreated || v1.Epoch != 1 {
		t.Fatalf("auto issue = %d epoch %d, want 201 epoch 1: %s", w.Code, v1.Epoch, w.Body.String())
	}
	// Online issuance is an ECDSA P-256 leaf compatible with the RSA issuing CA.
	leaf, err := parseFirstCert([]byte(v1.CertPEM))
	if err != nil {
		t.Fatalf("parse issued cert: %v", err)
	}
	if ecPub, ok := leaf.PublicKey.(*ecdsa.PublicKey); !ok || ecPub.Curve != elliptic.P256() {
		t.Fatalf("issued leaf public key = %T, want ECDSA P-256", leaf.PublicKey)
	}
	if leaf.Issuer.CommonName != "API-Issuing-RSA-CA" {
		t.Fatalf("issued leaf issuer = %q, want API-Issuing-RSA-CA", leaf.Issuer.CommonName)
	}

	// Device locally swaps to epoch 4 over BLE; server still has max 1.
	w, v2 := issue("")
	if w.Code != http.StatusCreated || v2.Epoch != 2 {
		t.Fatalf("second auto issue = %d epoch %d, want 201 epoch 2", w.Code, v2.Epoch)
	}
	// Explicit epoch must be strictly greater than inventory max.
	if w, _ := issue(`{"epoch":2}`); w.Code != http.StatusConflict {
		t.Fatalf("stale explicit epoch issue = %d, want 409: %s", w.Code, w.Body.String())
	}
	// Operator reconciles above the device's local epoch (4).
	w, v5 := issue(`{"epoch":5}`)
	if w.Code != http.StatusCreated || v5.Epoch != 5 {
		t.Fatalf("explicit epoch 5 issue = %d epoch %d, want 201 epoch 5: %s", w.Code, v5.Epoch, w.Body.String())
	}
	if !strings.Contains(w.Body.String(), "explicit epoch") {
		t.Fatalf("explicit-epoch issue message lacks sync guidance: %s", w.Body.String())
	}
	// Auto-increment resumes above the reconciled epoch.
	w, v6 := issue("")
	if w.Code != http.StatusCreated || v6.Epoch != 6 {
		t.Fatalf("auto issue after reconcile = %d epoch %d, want 201 epoch 6", w.Code, v6.Epoch)
	}

	// Inventory exposes the counters an operator needs to pick the next epoch.
	w = env.do(t, http.MethodGet, "/api/v1/nodes/cert-api-node/certificates", "", true)
	if w.Code != http.StatusOK {
		t.Fatalf("inventory = %d: %s", w.Code, w.Body.String())
	}
	var invResp struct {
		Data certmgr.Inventory `json:"data"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &invResp); err != nil {
		t.Fatalf("decode inventory: %v", err)
	}
	if invResp.Data.MaxEpoch != 6 || invResp.Data.NextEpoch != 7 {
		t.Fatalf("inventory max_epoch=%d next_epoch=%d, want 6/7", invResp.Data.MaxEpoch, invResp.Data.NextEpoch)
	}
}

// parseFirstCert parses the first CERTIFICATE PEM block.
func parseFirstCert(pemBytes []byte) (*x509.Certificate, error) {
	block, _ := pem.Decode(pemBytes)
	if block == nil || block.Type != "CERTIFICATE" {
		return nil, fmt.Errorf("no CERTIFICATE block")
	}
	return x509.ParseCertificate(block.Bytes)
}

// TestCertificateAPIImportFailsClosedWithoutTrustedCA -- review P2 #15: an
// API-only deployment (no device mTLS material, trusted CA pool empty) still
// serves BLE keys and inventory, but import refuses bundles with a clear 503
// instead of accepting an unverifiable self-signed chain.
func TestCertificateAPIImportFailsClosedWithoutTrustedCA(t *testing.T) {
	env := newCertAPIEnv(t, true)
	// API-only endpoints keep working.
	if w := env.do(t, http.MethodGet, "/api/v1/nodes/cert-api-node/ble-auth-key", "", true); w.Code != http.StatusOK {
		t.Fatalf("GET ble-auth-key in API-only mode = %d, want 200: %s", w.Code, w.Body.String())
	}
	if w := env.do(t, http.MethodGet, "/api/v1/nodes/cert-api-node/certificates", "", true); w.Code != http.StatusOK {
		t.Fatalf("GET certificates in API-only mode = %d, want 200: %s", w.Code, w.Body.String())
	}
	caPEM, certPEM, keyPEM := certAPITestDevice(t, "cert-api-node")
	body, err := json.Marshal(map[string]interface{}{
		"epoch": 1, "ca_pem": string(caPEM), "cert_pem": string(certPEM), "key_pem": string(keyPEM),
	})
	if err != nil {
		t.Fatalf("marshal import: %v", err)
	}
	w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(body), true)
	if w.Code != http.StatusServiceUnavailable {
		t.Fatalf("import without trusted CA = %d, want 503: %s", w.Code, w.Body.String())
	}
	if !strings.Contains(w.Body.String(), "cert_trust_unconfigured") ||
		!strings.Contains(w.Body.String(), "no trusted CA pool") {
		t.Fatalf("import fail-closed error is not actionable: %s", w.Body.String())
	}
}

// TestCertificateAPIPushPayloadTooLargeReturns422 -- review P1-1: the push
// endpoint surfaces the device single-frame payload limit as a clear 422
// before any publish, instead of sending a frame the device will drop.
func TestCertificateAPIPushPayloadTooLargeReturns422(t *testing.T) {
	caPEM, certPEM, keyPEM := certAPITestDevice(t, "cert-api-node")
	trustFile := writeCertAPITrustFile(t, caPEM)
	env := newCertAPIEnvWithOptions(t, true, certmgr.Options{
		TrustedCAFiles:       []string{trustFile},
		DeviceTrustFiles:     []string{trustFile},
		DeviceLinkMaxPayload: 256, // minimum valid device limit; EC bundle is ~1.2 KB
	})
	importBody, _ := json.Marshal(map[string]interface{}{
		"epoch": 1, "ca_pem": string(caPEM), "cert_pem": string(certPEM), "key_pem": string(keyPEM),
	})
	if w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/import", string(importBody), true); w.Code != http.StatusCreated {
		t.Fatalf("import = %d: %s", w.Code, w.Body.String())
	}
	w := env.do(t, http.MethodPost, "/api/v1/nodes/cert-api-node/certificates/1/push", "", true)
	if w.Code != http.StatusUnprocessableEntity {
		t.Fatalf("oversized push = %d, want 422: %s", w.Code, w.Body.String())
	}
	if !strings.Contains(w.Body.String(), "cert_push_payload_too_large") ||
		!strings.Contains(w.Body.String(), "256") {
		t.Fatalf("oversized push error is not actionable: %s", w.Body.String())
	}
	if len(env.pub.payloads) != 0 {
		t.Fatalf("oversized push published %d frames, want 0", len(env.pub.payloads))
	}
}
