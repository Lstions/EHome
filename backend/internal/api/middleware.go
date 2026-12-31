package api

import (
	"net/http"
	"os"
	"strings"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"

	"github.com/gin-gonic/gin"
	"github.com/golang-jwt/jwt/v5"
	"gorm.io/gorm"
)

const defaultJWTSecret = "ehome-dev-secret-change-me"

// jwtSecret is the HMAC secret for signing JWT tokens.
// v2.2: configurable via EHOME_JWT_SECRET env var.
var jwtSecret = []byte(func() string {
	if s := os.Getenv("EHOME_JWT_SECRET"); s != "" {
		return s
	}
	return defaultJWTSecret
}())

// isDevelopmentMode returns true if the server is explicitly running in
// development mode. It is an AND, not an OR: BOTH variables must be set -
// EHOME_ENV=development (case-insensitive) AND GIN_MODE=debug (exact; an unset or
// empty GIN_MODE does NOT enable development mode).
//
// Callers rely on this:
//   - ValidateJWTSecret below: in development mode the built-in default JWT secret
//     is only warned about; otherwise startup aborts.
//   - handler_ota.go firmware upload: with EHOME_EXTERNAL_HOST unset, this enables
//     the request-Host fallback used to build the download URL.
func isDevelopmentMode() bool {
	return strings.EqualFold(os.Getenv("EHOME_ENV"), "development") && os.Getenv("GIN_MODE") == "debug"
}

// ValidateJWTSecret checks that the JWT secret is not the default value in production.
// Must be called from main.go at startup.
func ValidateJWTSecret() {
	if string(jwtSecret) == defaultJWTSecret && !isDevelopmentMode() {
		logger.Fatalf("JWT secret is set to default value. Set EHOME_JWT_SECRET env var or run in development mode (GIN_MODE=debug or EHOME_ENV=development)")
	}
	if string(jwtSecret) == defaultJWTSecret {
		logger.Warnf("WARNING: using default JWT secret in development mode. Set EHOME_JWT_SECRET for production.")
	}
}

// Claims is retained only for compatibility tests around legacy token parsing.
type Claims struct {
	UserID uint   `json:"user_id"`
	Role   string `json:"role,omitempty"`
	jwt.RegisteredClaims
}

// JWTAuth validates legacy tokens for compatibility tests only. Production
// routes use JWTAuthWithDB and the authoritative session-version contract.
// It checks:
//   - Authorization: Bearer <token> header
//   - ?token=<jwt> query parameter (for WebSocket connections)
//
// On success, sets "user_id" and "role" in gin context.
// On failure, returns 401.
func JWTAuth() gin.HandlerFunc {
	return func(c *gin.Context) {

		tokenStr := ""

		// 1. Try Authorization header
		authHeader := c.GetHeader("Authorization")
		if authHeader != "" {
			parts := strings.SplitN(authHeader, " ", 2)
			if len(parts) == 2 && strings.EqualFold(parts[0], "Bearer") {
				tokenStr = strings.TrimSpace(parts[1])
			}
		}

		// 2. Fallback to query parameter (for WebSocket)
		if tokenStr == "" {
			tokenStr = c.Query("token")
		}

		if tokenStr == "" {
			AbortError(c, http.StatusUnauthorized, "missing authentication token")
			return
		}

		// Parse and validate token
		token, err := jwt.ParseWithClaims(tokenStr, &Claims{}, func(token *jwt.Token) (interface{}, error) {
			// Validate signing method
			if _, ok := token.Method.(*jwt.SigningMethodHMAC); !ok {
				return nil, jwt.ErrSignatureInvalid
			}
			return jwtSecret, nil
		})

		if err != nil || !token.Valid {
			AbortError(c, http.StatusUnauthorized, "invalid or expired token")
			return
		}

		if claims, ok := token.Claims.(*Claims); ok {
			c.Set("user_id", claims.UserID)
			c.Set("role", claims.Role)
		}

		c.Next()
	}
}

// NewSessionService 构造使用 API 签名密钥的会话服务（供 main 做会话清理/WS 校验）。
func NewSessionService(db *gorm.DB) *authservice.SessionService {
	return authservice.NewSessionService(db, jwtSecret)
}

// NewMFAService 构造使用 API 签名密钥的 2FA 服务。
func NewMFAService(db *gorm.DB) *authservice.MFAService {
	return authservice.NewMFAService(db, jwtSecret)
}

// NewSessionValidator 返回供 WebSocket Hub 复核会话的回调。
func NewSessionValidator(db *gorm.DB) func(sessionID string, subjectID uint, sessionVersion int64) bool {
	return NewSessionService(db).ValidateSessionID
}

// JWTAuthWithDB validates the single authenticated subject and its server-side
// session row against the authoritative database on every request.
func JWTAuthWithDB(db *gorm.DB) gin.HandlerFunc {
	sessionSvc := NewSessionService(db)
	return func(c *gin.Context) {
		tokenStr := extractToken(c)
		if tokenStr == "" {
			AbortError(c, http.StatusUnauthorized, "missing authentication token")
			return
		}
		sessCtx, err := sessionSvc.Authenticate(tokenStr)
		if err != nil {
			AbortError(c, http.StatusUnauthorized, "invalid or expired token")
			return
		}
		// trusted 会话临近过期时续签 Cookie（同一 sid，不改会话）；续签失败不阻断本次请求。
		if newToken, refresh, rerr := sessionSvc.RefreshIfNeeded(sessCtx); rerr == nil && refresh && newToken != "" {
			setSessionCookie(c, newToken, models.SessionKindTrusted)
		}
		c.Set("subject_id", sessCtx.UserID)
		c.Set("user_id", sessCtx.UserID)
		c.Set("session_id", sessCtx.SessionID)
		c.Set("session_version", sessCtx.SessionVersion)
		c.Set("token_expires_at", sessCtx.TokenExpiresAt)
		c.Set("token_jti", sessCtx.JTI)
		c.Next()
	}
}

// extractToken 依次从 Authorization: Bearer 与 HttpOnly Cookie 提取会话令牌。
// 已移除 ?token= 查询参数（长期令牌不进 URL/代理日志）。
func extractToken(c *gin.Context) string {
	if token := extractBearerToken(c); token != "" {
		return token
	}
	return extractCookieToken(c)
}

func extractBearerToken(c *gin.Context) string {
	authHeader := c.GetHeader("Authorization")
	if authHeader == "" {
		return ""
	}
	parts := strings.SplitN(authHeader, " ", 2)
	if len(parts) == 2 && strings.EqualFold(parts[0], "Bearer") {
		return strings.TrimSpace(parts[1])
	}
	return ""
}

func extractCookieToken(c *gin.Context) string {
	token, err := c.Cookie(SessionCookieName)
	if err != nil {
		return ""
	}
	return strings.TrimSpace(token)
}

// GenerateToken creates a JWT token for a given user ID and role.
// Token expires in 24 hours.
func GenerateToken(userID uint, role string) (string, error) {
	claims := Claims{
		UserID: userID,
		Role:   role,
		RegisteredClaims: jwt.RegisteredClaims{
			Issuer:    "ehome",
			IssuedAt:  jwt.NewNumericDate(time.Now()),
			ExpiresAt: jwt.NewNumericDate(time.Now().Add(24 * time.Hour)),
		},
	}
	token := jwt.NewWithClaims(jwt.SigningMethodHS256, claims)
	return token.SignedString(jwtSecret)
}
