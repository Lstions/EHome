package api

import (
	"ehome/backend/internal/deviceprofile"

	"github.com/gin-gonic/gin"
)

// deviceProfilesHandler 是 GET /api/v1/device-profiles：只读档位目录（§4.2）。
// 字段与 deviceprofile.Profile JSON 一致；按 id 升序、无分页；会话内可缓存 300s。
func deviceProfilesHandler(c *gin.Context) {
	c.Header("Cache-Control", "private, max-age=300")
	Success(c, deviceprofile.Default().List())
}

// registerDeviceProfileRoutes 注册只读目录接口（位于 JWT 保护组内）。
func registerDeviceProfileRoutes(v1 *gin.RouterGroup) {
	v1.GET("/device-profiles", deviceProfilesHandler)
}
