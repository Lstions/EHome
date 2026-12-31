package api

import (
	"testing"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"

	"gorm.io/gorm"
)

// issueSessionForTest 为测试签发绑定服务端会话行的令牌（JWTAuthWithDB 会校验会话行）。
func issueSessionForTest(t *testing.T, db *gorm.DB, user models.User) string {
	t.Helper()
	svc := authservice.NewSessionService(db, jwtSecret)
	token, _, err := svc.Issue(user, authservice.SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatalf("issue test session: %v", err)
	}
	return token
}