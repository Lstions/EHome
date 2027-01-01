package api

import (
	"errors"
	"io"
	"net/http"
	"strconv"
	"time"

	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/models"
	"ehome/backend/internal/nodemgr"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// handler_cert.go -- certificate inventory, CERT_PUSH control and the BLE
// auth-key endpoint.
//
// # Why these routes live under /nodes/:id
//
// A certificate IS a device identity. Addressing it by node id means the
// inventory query and the push target are the same resource the rest of the
// API already uses, and the certificate's CN/SAN must equal that node id
// (certmgr rejects any bundle that does not).
//
// # Authentication
//
// Every route is registered on the v1 group, which carries JWTAuthWithDB in
// routes.go. The BLE auth key is a shared secret that lets a nearby client
// perform the device's local handshake, so it is returned ONLY by the dedicated
// GET .../ble-auth-key endpoint (never inside the inventory listing, which
// exposes only ble_auth_key_present / rotated_at).
//
// # HTTP codes for push
//
//	200 OK            the device acknowledged and activated the certificate
//	202 Accepted      delivered, no ACK: the device MAY have installed it
//	409 Conflict      the device refused / verification or trial connect failed,
//	                  or another push for this node is already in flight
//	502 Bad Gateway   the frame could not be handed to any transport
//	503               this deployment has no certificate service configured
//
// A 202 is not a failure: the device may be running the new certificate and
// only the ACK was lost. Reporting it as an error would trigger a pointless
// re-push, which the epoch monotonicity rule would then reject.

// certActorID returns the authenticated subject id for audit columns.
func certActorID(c *gin.Context) *uint {
	value, ok := c.Get("subject_id")
	if !ok {
		return nil
	}
	id, ok := value.(uint)
	if !ok || id == 0 {
		return nil
	}
	return &id
}

// registerCertRoutes wires the certificate management + BLE key API.
//
// certMgr may be nil: the routes still register and answer 503 so a frontend
// gets a stable, actionable error instead of a 404 (same convention as
// /source-groups and /notification-channels).
func registerCertRoutes(v1 *gin.RouterGroup, db *gorm.DB, nodeMgr *nodemgr.Manager, certMgr *certmgr.Manager) {
	resolve := func(c *gin.Context) (*certmgr.Manager, *models.Node, bool) {
		mgr := certMgr
		if mgr == nil && nodeMgr != nil {
			mgr = nodeMgr.CertManager()
		}
		if mgr == nil {
			Error(c, http.StatusServiceUnavailable,
				"certificate service is not configured on this server")
			return nil, nil, false
		}
		node, err := findNodeByID(db, c.Param("id"))
		if err != nil {
			Error(c, http.StatusNotFound, "node not found")
			return nil, nil, false
		}
		return mgr, node, true
	}

	// --- BLE shared secret --------------------------------------------------

	// GET /api/v1/nodes/:id/ble-auth-key
	//
	// Returns data:{node_id, ble_auth_key:"<32 hex>"}. The key is generated
	// lazily on first read (crypto/rand, 16 bytes) and then persisted, so a
	// device that has never been through a certificate push still has a stable
	// key. To deliver that key to the device, push a certificate with
	// include_ble_key=true (or import with ble_auth_key).
	v1.GET("/nodes/:id/ble-auth-key", func(c *gin.Context) {
		// 返回共享密钥，禁止浏览器/代理缓存。
		c.Header("Cache-Control", "no-store")
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		key, err := mgr.EnsureBLEKey(node.NodeID)
		if err != nil {
			Error(c, http.StatusInternalServerError, "failed to load ble auth key: "+err.Error())
			return
		}
		Success(c, gin.H{
			"node_id":      node.NodeID,
			"ble_auth_key": key,
		})
	})

	// POST /api/v1/nodes/:id/ble-auth-key/rotate
	//
	// Rotates the stored key. The device still has the OLD key until a
	// certificate push with include_ble_key=true succeeds, so callers should
	// push immediately after rotating.
	v1.POST("/nodes/:id/ble-auth-key/rotate", func(c *gin.Context) {
		// 返回轮换后的共享密钥，禁止缓存。
		c.Header("Cache-Control", "no-store")
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		key, err := mgr.RotateBLEKey(node.NodeID)
		if err != nil {
			Error(c, http.StatusInternalServerError, "failed to rotate ble auth key: "+err.Error())
			return
		}
		SuccessMsg(c, gin.H{
			"node_id":      node.NodeID,
			"ble_auth_key": key,
		}, "ble auth key rotated; push a certificate with include_ble_key=true to deliver it to the device")
	})

	// --- certificate inventory ---------------------------------------------

	// GET /api/v1/nodes/:id/certificates
	v1.GET("/nodes/:id/certificates", func(c *gin.Context) {
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		inv, err := mgr.Inventory(node.NodeID)
		if err != nil {
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}
		Success(c, inv)
	})

	// POST /api/v1/nodes/:id/certificates/import
	//
	// Stores an externally issued bundle as provisional. The private key is
	// accepted only in this request body and is never returned by any route.
	v1.POST("/nodes/:id/certificates/import", func(c *gin.Context) {
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		var req struct {
			Epoch      uint64 `json:"epoch"`
			CAPEM      string `json:"ca_pem"`
			CertPEM    string `json:"cert_pem"`
			KeyPEM     string `json:"key_pem"`
			BLEAuthKey string `json:"ble_auth_key"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			Error(c, http.StatusBadRequest, "invalid request body: "+err.Error())
			return
		}
		if req.Epoch == 0 {
			Error(c, http.StatusBadRequest, "epoch is required and must be >= 1")
			return
		}
		in := certmgr.BundleInput{
			Epoch:     req.Epoch,
			CAPEM:     []byte(req.CAPEM),
			CertPEM:   []byte(req.CertPEM),
			KeyPEM:    []byte(req.KeyPEM),
			CreatedBy: certActorID(c),
		}
		if req.BLEAuthKey != "" {
			key, err := certmgr.ParseBLEAuthKeyHex(req.BLEAuthKey)
			if err != nil {
				Error(c, http.StatusBadRequest, err.Error())
				return
			}
			in.BLEAuthKey = key
		}
		row, err := mgr.Import(node.NodeID, in)
		if err != nil {
			writeCertError(c, err)
			return
		}
		view, err := mgr.CertificateView(node.NodeID, row.Epoch)
		if err != nil {
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}
		SuccessWithCodeMsg(c, http.StatusCreated, view,
			"certificate stored as provisional; push it to activate on the device")
	})

	// POST /api/v1/nodes/:id/certificates/issue
	//
	// Online issuance is a development/testing convenience: production should
	// issue offline and use /import (证书轮换方案 §2.4).
	//
	// Request body (optional): {"ttl_days": 365, "epoch": 7}.
	// `epoch` is the BLE-local-rotation reconciliation lever: the device rejects
	// any CERT_PUSH whose epoch is not greater than its active epoch, and a
	// certificate installed locally over BLE never reached this server. Read the
	// device's active epoch (BLE CERT_STATUS / GET_INFO), then issue (or import)
	// with an explicit epoch greater than max(inventory max_epoch, device epoch).
	// Without `epoch` the server uses max_epoch+1, which is only safe while the
	// device has not advanced its epoch out of band.
	v1.POST("/nodes/:id/certificates/issue", func(c *gin.Context) {
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		var req struct {
			TTLDays int    `json:"ttl_days"`
			Epoch   uint64 `json:"epoch"`
		}
		if err := bindOptionalJSON(c, &req); err != nil {
			Error(c, http.StatusBadRequest, "invalid request body: "+err.Error())
			return
		}
		if req.TTLDays < 0 {
			Error(c, http.StatusBadRequest, "ttl_days must be >= 0 (0 = server default)")
			return
		}
		ttl := time.Duration(req.TTLDays) * 24 * time.Hour
		row, err := mgr.IssueWithOptions(node.NodeID, certmgr.IssueOptions{
			TTL:       ttl,
			Epoch:     req.Epoch,
			CreatedBy: certActorID(c),
		})
		if err != nil {
			if errors.Is(err, certmgr.ErrNoIssuingCA) {
				Error(c, http.StatusNotImplemented, err.Error())
				return
			}
			writeCertError(c, err)
			return
		}
		view, err := mgr.CertificateView(node.NodeID, row.Epoch)
		if err != nil {
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}
		msg := "certificate issued at epoch " + strconv.FormatUint(row.Epoch, 10) +
			" and stored as provisional; push it to activate on the device"
		if req.Epoch > 0 {
			msg += " (explicit epoch: it must exceed the device's active epoch; after BLE local rotation, read the device epoch and issue with a higher value)"
		}
		SuccessWithCodeMsg(c, http.StatusCreated, view, msg)
	})

	// POST /api/v1/nodes/:id/certificates/:epoch/push
	v1.POST("/nodes/:id/certificates/:epoch/push", func(c *gin.Context) {
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		epoch, ok := parseEpochParam(c)
		if !ok {
			return
		}
		var req struct {
			IncludeBLEKey bool `json:"include_ble_key"`
			SlotHint      *int `json:"slot_hint"`
			TimeoutSec    int  `json:"timeout_sec"`
		}
		if err := bindOptionalJSON(c, &req); err != nil {
			Error(c, http.StatusBadRequest, "invalid request body: "+err.Error())
			return
		}
		if req.TimeoutSec < 0 || req.TimeoutSec > 120 {
			Error(c, http.StatusBadRequest, "timeout_sec must be between 0 and 120")
			return
		}
		opts := certmgr.PushOptions{
			IncludeBLEKey: req.IncludeBLEKey,
			RequestedBy:   certActorID(c),
		}
		if req.SlotHint != nil {
			if *req.SlotHint != 0 && *req.SlotHint != 1 {
				Error(c, http.StatusBadRequest, "slot_hint must be 0 (A) or 1 (B)")
				return
			}
			hint := uint8(*req.SlotHint)
			opts.SlotHint = &hint
		}
		if req.TimeoutSec > 0 {
			opts.Timeout = time.Duration(req.TimeoutSec) * time.Second
		}

		outcome, err := mgr.Push(c.Request.Context(), node.NodeID, epoch, opts)
		body := pushOutcomeBody(outcome)
		if err != nil {
			switch {
			case errors.Is(err, certmgr.ErrCertificateNotFound):
				Error(c, http.StatusNotFound, err.Error())
			case errors.Is(err, certmgr.ErrPushInFlight):
				ErrorWithCode(c, http.StatusConflict, "cert_push_in_flight", err.Error())
			case errors.Is(err, certmgr.ErrPayloadTooLarge):
				ErrorWithCodeData(c, http.StatusUnprocessableEntity, "cert_push_payload_too_large", err.Error(), body)
			default:
				ErrorWithCodeData(c, http.StatusBadGateway, "cert_push_failed", err.Error(), body)
			}
			return
		}
		switch outcome.Status {
		case certmgr.PushStatusOK:
			SuccessMsg(c, body, "the device installed and activated the certificate")
		case certmgr.PushStatusTimeout:
			SuccessWithCodeMsg(c, http.StatusAccepted, body,
				"the certificate push was delivered but the device did not acknowledge it; "+
					"the device may still have installed it")
		case certmgr.PushStatusRejected, certmgr.PushStatusVerifyFailed, certmgr.PushStatusTrialFailed:
			ErrorWithCodeData(c, http.StatusConflict, "cert_push_"+outcome.Status,
				"the device refused the certificate: "+outcome.Status, body)
		default:
			ErrorWithCodeData(c, http.StatusBadGateway, "cert_push_"+outcome.Status,
				"the certificate push did not succeed: "+outcome.Status, body)
		}
	})

	// POST /api/v1/nodes/:id/certificates/:epoch/activate
	//
	// Manual inventory convergence: the device already reported this epoch
	// active out of band (or an operator is repairing state after a restart).
	v1.POST("/nodes/:id/certificates/:epoch/activate", func(c *gin.Context) {
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		epoch, ok := parseEpochParam(c)
		if !ok {
			return
		}
		if _, err := mgr.Activate(node.NodeID, epoch); err != nil {
			writeCertError(c, err)
			return
		}
		view, err := mgr.CertificateView(node.NodeID, epoch)
		if err != nil {
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}
		SuccessMsg(c, view, "certificate marked active in the inventory")
	})

	// POST /api/v1/nodes/:id/certificates/:epoch/retire
	v1.POST("/nodes/:id/certificates/:epoch/retire", func(c *gin.Context) {
		mgr, node, ok := resolve(c)
		if !ok {
			return
		}
		epoch, ok := parseEpochParam(c)
		if !ok {
			return
		}
		if _, err := mgr.Retire(node.NodeID, epoch); err != nil {
			writeCertError(c, err)
			return
		}
		view, err := mgr.CertificateView(node.NodeID, epoch)
		if err != nil {
			Error(c, http.StatusInternalServerError, err.Error())
			return
		}
		SuccessMsg(c, view, "certificate retired; it will not be pushed again")
	})

	// GET /api/v1/certificates/ca
	//
	// The server's CA inventory: which CAs it trusts for device certificates,
	// which are inside the 90-day expiry window, and the CA bundle it pushes
	// to devices. No private key is ever part of this response.
	v1.GET("/certificates/ca", func(c *gin.Context) {
		mgr := certMgr
		if mgr == nil && nodeMgr != nil {
			mgr = nodeMgr.CertManager()
		}
		if mgr == nil {
			Error(c, http.StatusServiceUnavailable,
				"certificate service is not configured on this server")
			return
		}
		Success(c, gin.H{
			"trusted":            mgr.TrustedCAs(),
			"expiring":           mgr.ExpiringCAs(),
			"device_trust_pem":   string(mgr.DeviceTrustPEM()),
			"issuing_ca_enabled": mgr.HasIssuingCA(),
		})
	})
}

// parseEpochParam reads a positive decimal epoch from the URL.
func parseEpochParam(c *gin.Context) (uint64, bool) {
	epoch, err := strconv.ParseUint(c.Param("epoch"), 10, 64)
	if err != nil || epoch == 0 {
		Error(c, http.StatusBadRequest, "epoch must be a positive integer")
		return 0, false
	}
	return epoch, true
}

// bindOptionalJSON decodes a JSON body if one is present; an empty body is
// valid (all fields keep their zero values).
func bindOptionalJSON(c *gin.Context, dst interface{}) error {
	if c.Request.Body == nil {
		return nil
	}
	if err := c.ShouldBindJSON(dst); err != nil && !errors.Is(err, io.EOF) {
		return err
	}
	return nil
}

// writeCertError maps certmgr domain errors to HTTP statuses.
func writeCertError(c *gin.Context, err error) {
	switch {
	case errors.Is(err, certmgr.ErrCertificateNotFound):
		Error(c, http.StatusNotFound, err.Error())
	case errors.Is(err, certmgr.ErrActiveCertificate):
		ErrorWithCode(c, http.StatusConflict, "certificate_active", err.Error())
	case errors.Is(err, certmgr.ErrCertificateExpired):
		ErrorWithCode(c, http.StatusConflict, "certificate_expired", err.Error())
	case errors.Is(err, certmgr.ErrEpochNotMonotonic):
		Error(c, http.StatusConflict, err.Error())
	case errors.Is(err, certmgr.ErrNoTrustedCA):
		ErrorWithCode(c, http.StatusServiceUnavailable, "cert_trust_unconfigured", err.Error())
	case errors.Is(err, certmgr.ErrCertificateUnusable):
		Error(c, http.StatusBadRequest, err.Error())
	default:
		Error(c, http.StatusInternalServerError, err.Error())
	}
}

// pushOutcomeBody is the data payload for push responses.
func pushOutcomeBody(o certmgr.PushOutcome) gin.H {
	body := gin.H{
		"node_id":          o.NodeID,
		"epoch":            o.Epoch,
		"push_id":          o.PushID,
		"status":           o.Status,
		"status_code":      o.StatusCode,
		"acked":            o.Acked,
		"active_epoch":     o.ActiveEpoch,
		"has_active_epoch": o.HasActiveEpoch,
	}
	if o.ActiveSlot != nil {
		body["active_slot"] = *o.ActiveSlot
	}
	if o.ErrorMsg != "" {
		body["error_msg"] = o.ErrorMsg
	}
	return body
}
