package api

import (
	"errors"
	"net/http"
	"strconv"

	"ehome/backend/internal/models"
	"ehome/backend/internal/provisioning"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// handler_device_provisioning.go -- 节点页“添加节点”所需的配网会话接口。
//
// 对外只暴露 defaults / lookup / sessions / sessions/:id 四个 JWT 路由；
// 内部仍用 device_claims 表保存短时会话（用于 Hello 消费名称与 TTL 清理），
// 但响应绝不返回内部记录对象或 claim/pending 字段。
//
// 用户可见文案不使用“认领/claim”概念；内部审计事件名保持不变。

func registerDeviceProvisioningRoutes(v1 *gin.RouterGroup, db *gorm.DB, claimMgr *provisioning.ClaimManager) {
	if claimMgr == nil {
		unavailable := func(c *gin.Context) {
			c.Header("Cache-Control", "no-store")
			ErrorWithCode(c, http.StatusServiceUnavailable, "PROVISIONING_UNAVAILABLE",
				"provisioning service is not configured on this server")
		}
		v1.GET("/device-provisioning/defaults", unavailable)
		v1.GET("/device-provisioning/lookup", unavailable)
		v1.POST("/device-provisioning/sessions", unavailable)
		v1.DELETE("/device-provisioning/sessions/:id", unavailable)
		return
	}

	// GET /api/v1/device-provisioning/defaults
	// -> 200 {link_host, link_port}（取自 device.public_host/device.public_port）
	v1.GET("/device-provisioning/defaults", func(c *gin.Context) {
		c.Header("Cache-Control", "no-store")
		host, port, ok := claimMgr.PublicAddress()
		if !ok {
			ErrorWithCode(c, http.StatusServiceUnavailable, "PROVISIONING_UNAVAILABLE",
				"provisioning server address is not configured")
			return
		}
		Success(c, gin.H{"link_host": host, "link_port": port})
	})

	// GET /api/v1/device-provisioning/lookup?node_id=<id>
	// -> {state:"new"|"node", node?:{id,node_id,name,status}}；内部活跃会话也返回 new。
	v1.GET("/device-provisioning/lookup", func(c *gin.Context) {
		c.Header("Cache-Control", "no-store")
		nodeID := c.Query("node_id")
		if nodeID == "" {
			ErrorWithCode(c, http.StatusBadRequest, "INVALID_NODE_ID", "node_id query parameter is required")
			return
		}
		lookup, err := claimMgr.LookupNode(c.Request.Context(), nodeID)
		if err != nil {
			writeProvisioningError(c, db, err, nodeID)
			return
		}
		if lookup.State == provisioning.ClaimStateNode {
			Success(c, gin.H{"state": "node", "node": lookup.Node})
			return
		}
		Success(c, gin.H{"state": "new"})
	})

	// POST /api/v1/device-provisioning/sessions {node_id, name?}
	// -> 201 新建 / 200 复用活跃内部会话（更新 name/expires）
	// 响应 {session_id, node_id, ble_auth_key, link_host, link_port, link_psk}，含密钥必须 no-store。
	v1.POST("/device-provisioning/sessions", func(c *gin.Context) {
		c.Header("Cache-Control", "no-store")
		var req struct {
			NodeID string `json:"node_id"`
			Name   string `json:"name"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			Error(c, http.StatusBadRequest, "invalid request body: "+err.Error())
			return
		}
		if req.NodeID == "" {
			ErrorWithCode(c, http.StatusBadRequest, "INVALID_NODE_ID", "node_id is required")
			return
		}
		actor := provisioningRequestActor(c, db)
		session, created, err := claimMgr.StartSession(c.Request.Context(), req.NodeID, req.Name, actor)
		if err != nil {
			writeProvisioningError(c, db, err, req.NodeID)
			return
		}
		if created {
			SuccessWithCode(c, http.StatusCreated, session)
			return
		}
		Success(c, session)
	})

	// DELETE /api/v1/device-provisioning/sessions/:id -> {released:true}
	// 前端添加失败时自动释放；不存在 404。
	v1.DELETE("/device-provisioning/sessions/:id", func(c *gin.Context) {
		sessionID, ok := parseSessionID(c)
		if !ok {
			return
		}
		actor := provisioningRequestActor(c, db)
		if err := claimMgr.Cancel(c.Request.Context(), sessionID, actor); err != nil {
			if errors.Is(err, provisioning.ErrClaimNotFound) {
				ErrorWithCode(c, http.StatusNotFound, "SESSION_NOT_FOUND", "provisioning session not found")
				return
			}
			Error(c, http.StatusInternalServerError, "failed to release provisioning session")
			return
		}
		Success(c, gin.H{"released": true})
	})
}

// provisioningRequestActor 从 JWT 会话上下文取操作者并尽量补全用户名（users 表）。
func provisioningRequestActor(c *gin.Context, db *gorm.DB) provisioning.Actor {
	id := certActorID(c)
	if id == nil {
		return provisioning.Actor{}
	}
	actor := provisioning.Actor{UserID: *id}
	if db != nil {
		var user models.User
		if err := db.WithContext(c.Request.Context()).Where("id = ?", *id).First(&user).Error; err == nil {
			actor.Name = user.Username
		}
	}
	return actor
}

func parseSessionID(c *gin.Context) (uint, bool) {
	id, err := strconv.ParseUint(c.Param("id"), 10, 64)
	if err != nil || id == 0 {
		ErrorWithCode(c, http.StatusBadRequest, "INVALID_SESSION_ID", "session id must be a positive integer")
		return 0, false
	}
	return uint(id), true
}

// provisioningNodeSummary 返回 409 data.node 摘要（仅活跃节点，与冲突判定一致）。
func provisioningNodeSummary(c *gin.Context, db *gorm.DB, nodeID string) *provisioning.NodeSummary {
	if db == nil || nodeID == "" {
		return nil
	}
	var node models.Node
	if err := db.WithContext(c.Request.Context()).Where("node_id = ?", nodeID).First(&node).Error; err != nil {
		return nil
	}
	summary := provisioning.SummarizeNode(&node)
	return &summary
}

// writeProvisioningError 把 provisioning 领域错误映射为统一 envelope 错误响应。
// 对外文案不含 claim/认领 概念；错误码保持稳定供前端处理。
func writeProvisioningError(c *gin.Context, db *gorm.DB, err error, nodeID string) {
	switch {
	case errors.Is(err, provisioning.ErrInvalidNodeID):
		ErrorWithCode(c, http.StatusBadRequest, "INVALID_NODE_ID", "invalid node_id")
	case errors.Is(err, provisioning.ErrInvalidName):
		ErrorWithCode(c, http.StatusBadRequest, "INVALID_NAME", "invalid device name")
	case errors.Is(err, provisioning.ErrNodeExists):
		summary := provisioningNodeSummary(c, db, nodeID)
		ErrorWithCodeData(c, http.StatusConflict, "NODE_ALREADY_EXISTS",
			"this device is already a node; manage it from the node page", gin.H{"node": summary})
	case errors.Is(err, provisioning.ErrProvisioningUnavailable):
		ErrorWithCode(c, http.StatusServiceUnavailable, "PROVISIONING_UNAVAILABLE",
			"provisioning service is unavailable")
	case errors.Is(err, provisioning.ErrNodeNotFound):
		ErrorWithCode(c, http.StatusNotFound, "NODE_NOT_FOUND", "node not found")
	case errors.Is(err, provisioning.ErrClaimNotFound):
		ErrorWithCode(c, http.StatusNotFound, "SESSION_NOT_FOUND", "provisioning session not found")
	default:
		Error(c, http.StatusInternalServerError, "provisioning request failed")
	}
}
