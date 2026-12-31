package api

import (
	"net/http"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"

	"github.com/gin-gonic/gin"
)

// SessionCookieName 是浏览器会话 Cookie 名（HttpOnly，JS 读不到）。
const SessionCookieName = "ehome_session"

// setSessionCookie 按会话类型设置 Cookie：
//   - standard  ：不带 Max-Age（浏览器会话 Cookie，关浏览器失效）
//   - keep_login：Max-Age=30 天（持久）
//   - trusted   ：Max-Age=400 天（浏览器持久 Cookie 上限附近，由服务端续签）
func setSessionCookie(c *gin.Context, token, kind string) {
	maxAge := 0
	switch kind {
	case models.SessionKindKeepLogin:
		maxAge = int(authservice.KeepLoginTTL / time.Second)
	case models.SessionKindTrusted:
		maxAge = int(authservice.TrustedTokenTTL / time.Second)
	}
	cookie := &http.Cookie{
		Name:     SessionCookieName,
		Value:    token,
		Path:     "/",
		HttpOnly: true,
		Secure:   requestIsHTTPS(c),
		SameSite: http.SameSiteLaxMode,
		MaxAge:   maxAge,
	}
	if maxAge > 0 {
		cookie.Expires = time.Now().Add(time.Duration(maxAge) * time.Second)
	}
	http.SetCookie(c.Writer, cookie)
}

// clearSessionCookie 立即删除浏览器会话 Cookie。
func clearSessionCookie(c *gin.Context) {
	http.SetCookie(c.Writer, &http.Cookie{
		Name:     SessionCookieName,
		Value:    "",
		Path:     "/",
		HttpOnly: true,
		Secure:   requestIsHTTPS(c),
		SameSite: http.SameSiteLaxMode,
		MaxAge:   -1,
		Expires:  time.Unix(0, 0),
	})
}
