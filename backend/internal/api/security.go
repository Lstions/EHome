package api

import (
	"crypto/subtle"
	"fmt"
	"net"
	"net/http"
	"net/url"
	"os"
	"strconv"
	"strings"
	"sync"

	"github.com/gin-gonic/gin"
)

var (
	trustedProxyMu   sync.RWMutex
	trustedProxyNets []*net.IPNet
)

// ConfigureTrustedProxies 解析 EHOME_TRUSTED_PROXIES（逗号分隔 IP/CIDR）并配置 Gin 可信代理。
// 空字符串表示不信任任何代理：ClientIP 取 RemoteAddr，X-Forwarded-* 一律忽略。
// 部署在反向代理后时，必须把反代 IP/CIDR 写入该变量，否则 Secure Cookie / XFP / 真实 IP 不生效。
func ConfigureTrustedProxies(engine *gin.Engine, raw string) error {
	proxies := make([]string, 0)
	nets := make([]*net.IPNet, 0)
	for _, item := range strings.Split(raw, ",") {
		item = strings.TrimSpace(item)
		if item == "" {
			continue
		}
		if ip := net.ParseIP(item); ip != nil {
			bits := 32
			if ip.To4() == nil {
				bits = 128
			}
			_, cidr, err := net.ParseCIDR(ip.String() + "/" + strconv.Itoa(bits))
			if err != nil {
				return fmt.Errorf("invalid trusted proxy %q: %w", item, err)
			}
			nets = append(nets, cidr)
			proxies = append(proxies, item)
			continue
		}
		_, cidr, err := net.ParseCIDR(item)
		if err != nil {
			return fmt.Errorf("invalid trusted proxy %q: %w", item, err)
		}
		nets = append(nets, cidr)
		proxies = append(proxies, item)
	}
	trustedProxyMu.Lock()
	trustedProxyNets = nets
	trustedProxyMu.Unlock()
	if len(proxies) == 0 {
		// SetTrustedProxies(nil) 关闭代理信任；空切片与 nil 在 gin 中语义不同。
		return engine.SetTrustedProxies(nil)
	}
	return engine.SetTrustedProxies(proxies)
}

// ConfigureTrustedProxiesFromEnv 从 EHOME_TRUSTED_PROXIES 读取并配置。
func ConfigureTrustedProxiesFromEnv(engine *gin.Engine) error {
	return ConfigureTrustedProxies(engine, os.Getenv("EHOME_TRUSTED_PROXIES"))
}

func isTrustedProxyIP(ip net.IP) bool {
	trustedProxyMu.RLock()
	defer trustedProxyMu.RUnlock()
	for _, cidr := range trustedProxyNets {
		if cidr.Contains(ip) {
			return true
		}
	}
	return false
}

// requestIsHTTPS 判断请求是否经 HTTPS 到达（直连 TLS 或来自可信代理的 X-Forwarded-Proto=https）。
func requestIsHTTPS(c *gin.Context) bool {
	if c.Request.TLS != nil {
		return true
	}
	proto := strings.TrimSpace(c.GetHeader("X-Forwarded-Proto"))
	if proto == "" {
		return false
	}
	remote := net.ParseIP(c.RemoteIP())
	if remote == nil || !isTrustedProxyIP(remote) {
		return false
	}
	return strings.EqualFold(proto, "https")
}

// IsDevelopmentMode 暴露开发模式判断给 cmd/server 做 CORS 通配符校验。
func IsDevelopmentMode() bool {
	return isDevelopmentMode()
}

const defaultCSP = "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self' ws: wss:; object-src 'none'; base-uri 'self'; form-action 'self'; frame-ancestors 'none'"

// SecurityHeadersMiddleware 给所有响应加安全响应头（CSP/HSTS 等在各自条件下附加）。
func SecurityHeadersMiddleware() gin.HandlerFunc {
	return func(c *gin.Context) {
		c.Header("X-Content-Type-Options", "nosniff")
		c.Header("X-Frame-Options", "DENY")
		c.Header("Referrer-Policy", "no-referrer")
		c.Header("Permissions-Policy", "camera=(), microphone=(), geolocation=(), payment=()")
		c.Header("Cross-Origin-Opener-Policy", "same-origin")
		c.Header("Cross-Origin-Resource-Policy", "same-origin")
		if isDevelopmentMode() {
			c.Header("Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-inline' 'unsafe-eval'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self' ws: wss:; object-src 'none'; base-uri 'self'; form-action 'self'; frame-ancestors 'none'")
		} else {
			c.Header("Content-Security-Policy", defaultCSP)
		}
		if requestIsHTTPS(c) {
			c.Header("Strict-Transport-Security", "max-age=31536000")
		}
		c.Next()
	}
}

// originAllowed 判断浏览器 Origin 是否同源或在 EHOME_ALLOWED_ORIGINS 精确允许列表中。
func originAllowed(c *gin.Context, origin string) bool {
	if strings.EqualFold(origin, "null") {
		return false
	}
	parsed, err := url.Parse(origin)
	if err != nil || parsed.Host == "" {
		return false
	}
	if strings.EqualFold(parsed.Host, c.Request.Host) {
		return true
	}
	for _, allowed := range strings.Split(os.Getenv("EHOME_ALLOWED_ORIGINS"), ",") {
		allowed = strings.TrimSpace(allowed)
		if allowed == "" {
			continue
		}
		if allowed == "*" {
			if isDevelopmentMode() {
				return true
			}
			continue
		}
		if strings.EqualFold(allowed, origin) {
			return true
		}
	}
	return false
}

// CSRFMiddleware 防护 Cookie 会话的跨站请求：
//   - 带 Origin 的非安全请求必须同源或属于允许来源；
//   - Sec-Fetch-Site=cross-site 直接拒绝；
//   - Cookie 认证（且未带 Bearer 头）的非安全请求必须带 X-Requested-With: XMLHttpRequest。
func CSRFMiddleware() gin.HandlerFunc {
	return func(c *gin.Context) {
		switch c.Request.Method {
		case http.MethodGet, http.MethodHead, http.MethodOptions:
			c.Next()
			return
		}
		if origin := c.GetHeader("Origin"); origin != "" && !originAllowed(c, origin) {
			AbortErrorWithCode(c, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "cross-origin request rejected")
			return
		}
		if strings.EqualFold(strings.TrimSpace(c.GetHeader("Sec-Fetch-Site")), "cross-site") {
			AbortErrorWithCode(c, http.StatusForbidden, "CSRF_ORIGIN_MISMATCH", "cross-site request rejected")
			return
		}
		if extractBearerToken(c) == "" && extractCookieToken(c) != "" &&
			!strings.EqualFold(strings.TrimSpace(c.GetHeader("X-Requested-With")), "XMLHttpRequest") {
			AbortErrorWithCode(c, http.StatusForbidden, "CSRF_HEADER_MISSING", "missing X-Requested-With header")
			return
		}
		c.Next()
	}
}

// noStoreMiddleware 给认证/账户安全响应加 Cache-Control: no-store（令牌/状态不入缓存）。
func noStoreMiddleware() gin.HandlerFunc {
	return func(c *gin.Context) {
		c.Header("Cache-Control", "no-store")
		c.Next()
	}
}

// AbortErrorWithCode 是 ErrorWithCode + Abort 的组合（中间件拒绝时必须终止后续处理）。
func AbortErrorWithCode(c *gin.Context, statusCode int, errorCode, msg string) {
	c.AbortWithStatusJSON(statusCode, envelope{
		Code:      statusCode,
		Data:      nil,
		Message:   msg,
		ErrorCode: errorCode,
	})
}

// DefaultBodyLimit 是全局请求体上限（1 MiB）；固件上传路由在 skip 列表里由其自身限制 8 MiB。
const DefaultBodyLimit = 1 << 20

// BodyLimitMiddleware 用 http.MaxBytesReader 限制请求体大小。
func BodyLimitMiddleware(limit int64, skip func(path string) bool) gin.HandlerFunc {
	return func(c *gin.Context) {
		if c.Request.Body != nil && (skip == nil || !skip(c.Request.URL.Path)) {
			c.Request.Body = http.MaxBytesReader(c.Writer, c.Request.Body, limit)
		}
		c.Next()
	}
}

func defaultBodyLimitSkip(path string) bool {
	switch path {
	case "/api/v1/firmwares/upload":
		return true
	}
	return false
}

// metricsAuthMiddleware 在 EHOME_METRICS_TOKEN 非空时要求 /metrics 携带 Bearer 令牌。
func metricsAuthMiddleware() gin.HandlerFunc {
	return func(c *gin.Context) {
		token := os.Getenv("EHOME_METRICS_TOKEN")
		if token == "" {
			c.Next()
			return
		}
		provided := extractBearerToken(c)
		if subtle.ConstantTimeCompare([]byte(provided), []byte(token)) != 1 {
			AbortErrorWithCode(c, http.StatusUnauthorized, "METRICS_UNAUTHORIZED", "metrics token required")
			return
		}
		c.Next()
	}
}

var (
	sessionRevokedMu   sync.RWMutex
	sessionRevokedHook func(sessionID string)
)

// SetSessionRevokedHook 注册单会话撤销后的回调（main 接线到 WS 断开该会话连接）。
func SetSessionRevokedHook(fn func(sessionID string)) {
	sessionRevokedMu.Lock()
	sessionRevokedHook = fn
	sessionRevokedMu.Unlock()
}

func notifySessionRevoked(sessionID string) {
	if sessionID == "" {
		return
	}
	sessionRevokedMu.RLock()
	fn := sessionRevokedHook
	sessionRevokedMu.RUnlock()
	if fn != nil {
		fn(sessionID)
	}
}
