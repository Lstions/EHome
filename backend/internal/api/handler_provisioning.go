package api

import (
	"net/http"

	"ehome/backend/internal/provisioning"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// handler_provisioning.go -- 已存在节点的蓝牙重新配网材料接口。
//
// POST /api/v1/nodes/:id/provisioning-bundle 只对 nodes 中已存在节点返回材料：
// 先 findNodeByID（支持 DB 主键或 node_id 字符串），不存在返回 404；
// 从不创建 Node，也不创建 device_claims 记录。
// 响应含密钥，带 Cache-Control: no-store；返回 {node_id, ble_auth_key, link_host, link_port, link_psk}。

func registerProvisioningRoutes(v1 *gin.RouterGroup, db *gorm.DB, claimMgr *provisioning.ClaimManager) {
	if claimMgr == nil {
		v1.POST("/nodes/:id/provisioning-bundle", func(c *gin.Context) {
			c.Header("Cache-Control", "no-store")
			ErrorWithCode(c, http.StatusServiceUnavailable, "PROVISIONING_UNAVAILABLE",
				"provisioning service is not configured on this server")
		})
		return
	}
	v1.POST("/nodes/:id/provisioning-bundle", func(c *gin.Context) {
		// 先设置：错误响应也不携带可缓存标记。
		c.Header("Cache-Control", "no-store")
		node, err := findNodeByID(db, c.Param("id"))
		if err != nil {
			ErrorWithCode(c, http.StatusNotFound, "NODE_NOT_FOUND", "node not found")
			return
		}
		actor := provisioningRequestActor(c, db)
		bundle, err := claimMgr.IssueNodeBundle(c.Request.Context(), node.NodeID, actor)
		if err != nil {
			writeProvisioningError(c, db, err, node.NodeID)
			return
		}
		Success(c, bundle)
	})
}
