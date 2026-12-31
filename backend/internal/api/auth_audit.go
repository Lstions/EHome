package api

import (
	"fmt"

	"ehome/backend/internal/audit"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"

	"github.com/gin-gonic/gin"
	"gorm.io/gorm"
)

// authAudit 写一条认证/安全审计事件（best-effort：失败只告警，不影响请求响应）。
// metadata 键名不得包含 password/token/secret/authorization（audit.Writer 会拒绝）。
func authAudit(db *gorm.DB, c *gin.Context, eventName, result, actorType string, user *models.User, metadata map[string]interface{}) {
	ev := audit.Event{
		ActorType:  actorType,
		EventName:  eventName,
		Result:     result,
		TargetType: "account",
		SourceIP:   c.ClientIP(),
		Metadata:   metadata,
	}
	if user != nil {
		uid := user.ID
		ev.ActorUserID = &uid
		ev.ActorSnapshot = user.Username
		ev.TargetID = fmt.Sprint(user.ID)
	} else if metadata != nil {
		if username, ok := metadata["username"].(string); ok && len(username) <= 64 {
			ev.ActorSnapshot = username
		}
	}
	if err := audit.NewWriter(db).Write(ev); err != nil {
		logger.Warnf("auth audit write failed event=%s: %v", eventName, err)
	}
}
