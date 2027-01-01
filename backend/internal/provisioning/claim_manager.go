// Package provisioning 实现“待配网认领”（device_claims）与配网材料下发。
//
// 设计约束：
//   - 认领只记录元数据（不含任何密钥），不创建 nodes；
//   - Node 只由设备真实 Hello 或用户手动注册创建；
//   - 配网材料按需确保 BLE 鉴权 key（certmgr）与 link PSK（psktls.KeyManager，热加载）；
//   - 所有审计事件不含密钥。
package provisioning

import (
	"context"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	"ehome/backend/internal/audit"
	"ehome/backend/internal/certmgr"
	"ehome/backend/internal/deviceauth/psktls"
	"ehome/backend/internal/models"
	"ehome/backend/pkg/logger"

	"gorm.io/gorm"
)

const (
	// ClaimStatusPending 表示待配网会话已创建、尚未转入节点。
	ClaimStatusPending = "pending"

	// 查询状态（lookup 的返回值）。
	ClaimStateNew  = "new"
	ClaimStateNode = "node"

	// DefaultClaimTTL 是会话默认有效期（30 分钟）。
	DefaultClaimTTL = 30 * time.Minute
	// maxClaimNameRunes 与 models.DeviceClaim.Name 的 size:64 对齐。
	maxClaimNameRunes = 64
)

var (
	// ErrInvalidNodeID 表示 node_id 不满足 1..32 可打印 ASCII（且不含空白/=/）。
	ErrInvalidNodeID = errors.New("invalid node_id")
	// ErrInvalidName 表示配网会话名称超过长度或含控制字符。
	ErrInvalidName = errors.New("invalid device name")
	// ErrNodeExists 表示 nodes 表已存在该 node_id 的活跃节点（软删除节点视为不存在）。
	ErrNodeExists = errors.New("node already exists")
	// ErrClaimNotFound 表示会话不存在（已取消/已消费/已清理）。
	ErrClaimNotFound = errors.New("device claim not found")
	// ErrProvisioningUnavailable 表示配网材料依赖未就绪（key 服务或公开地址未配置）。
	ErrProvisioningUnavailable = errors.New("provisioning bundle is unavailable")
	// ErrNodeNotFound 表示节点不存在（节点重新配网接口从不创建 Node）。
	ErrNodeNotFound = errors.New("node not found")
)

// Actor 是审计事件的操作者；缺失时 claim 相关操作回落到认领创建人。
type Actor struct {
	UserID uint
	Name   string
}

// ClaimManagerOptions 是 ClaimManager 的构造选项。
type ClaimManagerOptions struct {
	// TTL 是认领有效期；<=0 时使用 DefaultClaimTTL。
	TTL time.Duration
	// PublicHost / PublicPort 是写给设备的服务器地址（device.public_host/public_port）。
	PublicHost string
	PublicPort int
	// Now 便于测试注入时钟；nil 使用 time.Now。
	Now func() time.Time
}

// ClaimManager 管理待配网认领的生命周期与配网材料下发。
type ClaimManager struct {
	db         *gorm.DB
	certMgr    *certmgr.Manager
	keyMgr     *psktls.KeyManager
	ttl        time.Duration
	publicHost string
	publicPort int
	now        func() time.Time
}

// NewClaimManager 构造 ClaimManager。certMgr/keyMgr 可为 nil（配网材料接口 fail-closed 503），
// 以便 API-only 部署与单测不强制依赖完整设备链路配置。
func NewClaimManager(db *gorm.DB, certMgr *certmgr.Manager, keyMgr *psktls.KeyManager, opts ClaimManagerOptions) *ClaimManager {
	m := &ClaimManager{
		db:         db,
		certMgr:    certMgr,
		keyMgr:     keyMgr,
		ttl:        opts.TTL,
		publicHost: strings.TrimSpace(opts.PublicHost),
		publicPort: opts.PublicPort,
		now:        opts.Now,
	}
	if m.ttl <= 0 {
		m.ttl = DefaultClaimTTL
	}
	if m.now == nil {
		m.now = time.Now
	}
	return m
}

// ProvisioningBundle 是下发给设备的配网材料（含密钥，接口响应必须 no-store，审计不得记录）。
type ProvisioningBundle struct {
	NodeID     string `json:"node_id"`
	BLEAuthKey string `json:"ble_auth_key"`
	LinkHost   string `json:"link_host"`
	LinkPort   int    `json:"link_port"`
	LinkPSK    string `json:"link_psk"`
}

// ProvisioningSession 是新配网会话接口的签发结果（含密钥，响应必须 no-store）。
// session_id 即内部短时记录（device_claims）的主键，用于失败时释放会话。
type ProvisioningSession struct {
	SessionID  uint   `json:"session_id"`
	NodeID     string `json:"node_id"`
	BLEAuthKey string `json:"ble_auth_key"`
	LinkHost   string `json:"link_host"`
	LinkPort   int    `json:"link_port"`
	LinkPSK    string `json:"link_psk"`
}

// NodeSummary 是 lookup/409 响应里的节点摘要。
type NodeSummary struct {
	ID     uint   `json:"id"`
	NodeID string `json:"node_id"`
	Name   string `json:"name"`
	Status string `json:"status"`
}

// SummarizeNode 把节点投影为响应摘要（不含任何密钥）。
func SummarizeNode(n *models.Node) NodeSummary {
	if n == nil {
		return NodeSummary{}
	}
	return NodeSummary{ID: n.ID, NodeID: n.NodeID, Name: n.Name, Status: n.Status}
}

// ClaimLookup 是配网查看接口的内部结果（对外只暴露 state new/node 与节点摘要）。
type ClaimLookup struct {
	State string       `json:"state"`
	Node  *NodeSummary `json:"node,omitempty"`
}

func validateNodeID(nodeID string) error {
	if err := psktls.ValidateKeyIdentity(nodeID); err != nil {
		return fmt.Errorf("%w: %v", ErrInvalidNodeID, err)
	}
	return nil
}

func validateClaimName(name string) error {
	if name == "" {
		return nil
	}
	if utf8.RuneCountInString(name) > maxClaimNameRunes {
		return fmt.Errorf("%w: name exceeds %d characters", ErrInvalidName, maxClaimNameRunes)
	}
	for _, r := range name {
		if r < 0x20 || r == 0x7f {
			return fmt.Errorf("%w: name contains control characters", ErrInvalidName)
		}
	}
	return nil
}

func isUniqueConstraintError(err error) bool {
	if err == nil {
		return false
	}
	if errors.Is(err, gorm.ErrDuplicatedKey) {
		return true
	}
	message := strings.ToLower(err.Error())
	return strings.Contains(message, "unique") || strings.Contains(message, "duplicate")
}

// activeNodeExists 判定 nodes 表是否存在活跃节点（默认 scope 排除软删除节点）。
func activeNodeExists(tx *gorm.DB, nodeID string) (bool, error) {
	var count int64
	if err := tx.Model(&models.Node{}).Where("node_id = ?", nodeID).Count(&count).Error; err != nil {
		return false, err
	}
	return count > 0, nil
}

// PublicAddress 返回写给设备的服务器地址（device.public_host/public_port）；
// 未配置或 manager 为 nil 时 ok=false（接口 fail-closed 503）。
func (m *ClaimManager) PublicAddress() (host string, port int, ok bool) {
	if m == nil || m.publicHost == "" || m.publicPort <= 0 {
		return "", 0, false
	}
	return m.publicHost, m.publicPort, true
}

// StartSession 创建或复用内部短时会话并签发配网材料。
//
//   - 新会话：status=pending，expires=now+ttl，返回 created=true（201）；
//   - 已有活跃内部会话：本次 name 非空时才覆盖名称，并续期 expires（不改 session_id），返回 created=false（200）；
//   - 活跃节点已存在：清理该 node 的残留内部会话并返回 ErrNodeExists（409）；软删除节点视为不存在；
//   - 未配置或签发失败：返回 ErrProvisioningUnavailable（503），并删除本次新建/复用的内部记录。
//
// 并发创建同一 node_id 触发唯一索引冲突时最多重试 2 次事务；仍失败则记录告警并返回
// 可重试的领域错误，避免把裸数据库错误抛给 handler 变成 500。
func (m *ClaimManager) StartSession(ctx context.Context, nodeID, name string, actor Actor) (*ProvisioningSession, bool, error) {
	if err := validateNodeID(nodeID); err != nil {
		return nil, false, err
	}
	name = strings.TrimSpace(name)
	if err := validateClaimName(name); err != nil {
		return nil, false, err
	}
	if err := m.checkBundleReady(); err != nil {
		// 未配置/不可签发：不得留下内部会话（包括此前遗留的活跃记录）。
		m.discardClaimsForNode(ctx, nodeID, "provisioning_unavailable", actor)
		return nil, false, err
	}
	now := m.now()
	var (
		claim        models.DeviceClaim
		created      bool
		expired      []models.DeviceClaim
		staleOnNode  []models.DeviceClaim
		nodeConflict bool
	)
	const maxStartSessionAttempts = 2
	var err error
	for attempt := 0; attempt < maxStartSessionAttempts; attempt++ {
		claim = models.DeviceClaim{}
		created = false
		expired = nil
		staleOnNode = nil
		nodeConflict = false
		err = m.db.WithContext(ctx).Transaction(func(tx *gorm.DB) error {
			exists, err := activeNodeExists(tx, nodeID)
			if err != nil {
				return err
			}
			if exists {
				// 节点已存在：清理该 node_id 的残留内部会话，再返回冲突。
				if err := tx.Where("node_id = ?", nodeID).Find(&staleOnNode).Error; err != nil {
					return err
				}
				if len(staleOnNode) > 0 {
					if err := tx.Where("node_id = ?", nodeID).Delete(&models.DeviceClaim{}).Error; err != nil {
						return err
					}
				}
				nodeConflict = true
				return nil
			}
			var existing models.DeviceClaim
			err = tx.Where("node_id = ?", nodeID).First(&existing).Error
			switch {
			case err == nil:
				if existing.ExpiresAt.After(now) {
					expires := now.Add(m.ttl)
					updates := map[string]interface{}{
						"status":     ClaimStatusPending,
						"expires_at": expires,
					}
					if name != "" {
						updates["name"] = name
						existing.Name = name
					}
					result := tx.Model(&models.DeviceClaim{}).Where("id = ?", existing.ID).Updates(updates)
					if result.Error != nil {
						return result.Error
					}
					existing.Status = ClaimStatusPending
					existing.ExpiresAt = expires
					claim = existing
					return nil
				}
				if err := tx.Where("id = ?", existing.ID).Delete(&models.DeviceClaim{}).Error; err != nil {
					return err
				}
				expired = append(expired, existing)
			case errors.Is(err, gorm.ErrRecordNotFound):
			default:
				return err
			}
			claim = models.DeviceClaim{
				NodeID:        nodeID,
				Name:          name,
				Status:        ClaimStatusPending,
				CreatedBy:     actor.UserID,
				CreatedByName: actor.Name,
				ExpiresAt:     now.Add(m.ttl),
			}
			if err := tx.Create(&claim).Error; err != nil {
				return err
			}
			created = true
			return nil
		})
		if err == nil {
			break
		}
		if !isUniqueConstraintError(err) {
			return nil, false, err
		}
	}
	if err != nil {
		// 有界重试后仍冲突：记录底层原因并返回可重试的领域错误，不让 handler 落 default 500。
		logger.Warnf("start provisioning session for node %s conflicted after %d attempts: %v", nodeID, maxStartSessionAttempts, err)
		return nil, false, fmt.Errorf("%w: provisioning session conflicted with a concurrent request, please retry", ErrClaimNotFound)
	}
	if nodeConflict {
		for i := range staleOnNode {
			c := staleOnNode[i]
			m.auditClaim("device_claim.cancelled", "cancelled", claimCreatorActor(&c), &c, "node_exists")
		}
		return nil, false, ErrNodeExists
	}
	for i := range expired {
		c := expired[i]
		m.auditClaim("device_claim.expired", "expired", claimCreatorActor(&c), &c, "expired")
	}
	actorForAudit := actor
	if actorForAudit.UserID == 0 && actorForAudit.Name == "" {
		actorForAudit = claimCreatorActor(&claim)
	}
	if created {
		m.auditClaim("device_claim.created", "success", actorForAudit, &claim, "")
	}
	// 签发配网材料；失败时删除本次新建或复用的内部记录（rollback），不留会话。
	bundle, err := m.ensureBundle(claim.NodeID)
	if err != nil {
		removed, _ := m.deleteClaimByID(ctx, claim.ID)
		if removed {
			m.auditClaim("device_claim.cancelled", "cancelled", actorForAudit, &claim, "bundle_failed")
		}
		return nil, false, err
	}
	result := m.db.WithContext(ctx).Model(&models.DeviceClaim{}).Where("id = ?", claim.ID).Updates(map[string]interface{}{
		"bundle_issued_at": now,
	})
	if result.Error != nil {
		removed, _ := m.deleteClaimByID(ctx, claim.ID)
		if removed {
			m.auditClaim("device_claim.cancelled", "cancelled", actorForAudit, &claim, "bundle_failed")
		}
		return nil, false, fmt.Errorf("%w: record provisioning bundle: %v", ErrProvisioningUnavailable, result.Error)
	}
	if result.RowsAffected == 0 {
		return nil, false, ErrClaimNotFound
	}
	m.auditClaim("device_claim.bundle_issued", "success", actorForAudit, &claim, "")
	return &ProvisioningSession{
		SessionID:  claim.ID,
		NodeID:     claim.NodeID,
		BLEAuthKey: bundle.BLEAuthKey,
		LinkHost:   bundle.LinkHost,
		LinkPort:   bundle.LinkPort,
		LinkPSK:    bundle.LinkPSK,
	}, created, nil
}

func claimCreatorActor(c *models.DeviceClaim) Actor {
	if c == nil {
		return Actor{}
	}
	return Actor{UserID: c.CreatedBy, Name: c.CreatedByName}
}

func resolvedActor(actor []Actor, claim *models.DeviceClaim) Actor {
	if len(actor) > 0 && (actor[0].UserID != 0 || actor[0].Name != "") {
		return actor[0]
	}
	return claimCreatorActor(claim)
}

// LookupNode 只区分活跃节点是否存在（new/node），不暴露内部活跃会话；
// 软删除节点视为不存在；节点存在时对账清理残留内部记录。供对外 device-provisioning/lookup 使用。
func (m *ClaimManager) LookupNode(ctx context.Context, nodeID string) (ClaimLookup, error) {
	if err := validateNodeID(nodeID); err != nil {
		return ClaimLookup{}, err
	}
	now := m.now()
	var node models.Node
	err := m.db.WithContext(ctx).Where("node_id = ?", nodeID).First(&node).Error
	if err == nil {
		if rerr := m.reconcileClaimsForExistingNode(ctx, nodeID, now); rerr != nil {
			logger.Warnf("device claim reconcile for node %s failed: %v", nodeID, rerr)
		}
		summary := SummarizeNode(&node)
		return ClaimLookup{State: ClaimStateNode, Node: &summary}, nil
	}
	if !errors.Is(err, gorm.ErrRecordNotFound) {
		return ClaimLookup{}, err
	}
	return ClaimLookup{State: ClaimStateNew}, nil
}

// reconcileClaimsForExistingNode 对账清理“node 已存在”的残留 claim（含过期行）。
func (m *ClaimManager) reconcileClaimsForExistingNode(ctx context.Context, nodeID string, now time.Time) error {
	var claims []models.DeviceClaim
	if err := m.db.WithContext(ctx).Where("node_id = ?", nodeID).Find(&claims).Error; err != nil {
		return err
	}
	for i := range claims {
		c := claims[i]
		ok, err := m.deleteClaimByID(ctx, c.ID)
		if err != nil {
			return err
		}
		if !ok {
			continue
		}
		if c.ExpiresAt.After(now) {
			m.auditClaim("device_claim.cancelled", "cancelled", claimCreatorActor(&c), &c, "node_exists")
		} else {
			m.auditClaim("device_claim.expired", "expired", claimCreatorActor(&c), &c, "node_exists")
		}
	}
	return nil
}

// cleanupStaleNodeClaims 清理活跃 node 已存在的残留 claim（软删除节点视为不存在）。
func (m *ClaimManager) cleanupStaleNodeClaims(ctx context.Context, now time.Time) (int, error) {
	var stale []models.DeviceClaim
	if err := m.db.WithContext(ctx).Where("EXISTS (SELECT 1 FROM nodes WHERE nodes.node_id = device_claims.node_id AND nodes.deleted_at IS NULL)").Find(&stale).Error; err != nil {
		return 0, err
	}
	removed := 0
	for i := range stale {
		c := stale[i]
		ok, err := m.deleteClaimByID(ctx, c.ID)
		if err != nil {
			return removed, err
		}
		if !ok {
			continue
		}
		removed++
		if c.ExpiresAt.After(now) {
			m.auditClaim("device_claim.cancelled", "cancelled", claimCreatorActor(&c), &c, "node_exists")
		} else {
			m.auditClaim("device_claim.expired", "expired", claimCreatorActor(&c), &c, "node_exists")
		}
	}
	return removed, nil
}

func (m *ClaimManager) checkBundleReady() error {
	if m.certMgr == nil || m.keyMgr == nil {
		return fmt.Errorf("%w: certificate/BLE key or link PSK service is not configured", ErrProvisioningUnavailable)
	}
	if m.publicHost == "" || m.publicPort <= 0 {
		return fmt.Errorf("%w: device.public_host/device.public_port is not configured", ErrProvisioningUnavailable)
	}
	return nil
}

func (m *ClaimManager) ensureBundle(nodeID string) (*ProvisioningBundle, error) {
	if err := m.checkBundleReady(); err != nil {
		return nil, err
	}
	bleKey, err := m.certMgr.EnsureBLEKey(nodeID)
	if err != nil {
		logger.Warnf("ensure provisioning bundle for node %s failed: ensure ble auth key: %v", nodeID, err)
		return nil, fmt.Errorf("%w: ensure ble auth key: %v", ErrProvisioningUnavailable, err)
	}
	psk, err := m.keyMgr.EnsureKey(nodeID)
	if err != nil {
		logger.Warnf("ensure provisioning bundle for node %s failed: ensure link PSK: %v", nodeID, err)
		return nil, fmt.Errorf("%w: ensure link PSK: %v", ErrProvisioningUnavailable, err)
	}
	return &ProvisioningBundle{
		NodeID:     nodeID,
		BLEAuthKey: bleKey,
		LinkHost:   m.publicHost,
		LinkPort:   m.publicPort,
		LinkPSK:    psk,
	}, nil
}

// IssueNodeBundle 为已存在的活跃节点重新配网确保并返回配网材料；从不创建 Node，也不创建 claim。
// 查询使用默认 scope：软删除节点视为不存在，返回 ErrNodeNotFound。
func (m *ClaimManager) IssueNodeBundle(ctx context.Context, nodeID string, actor ...Actor) (*ProvisioningBundle, error) {
	if err := validateNodeID(nodeID); err != nil {
		return nil, err
	}
	var node models.Node
	if err := m.db.WithContext(ctx).Where("node_id = ?", nodeID).First(&node).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return nil, ErrNodeNotFound
		}
		return nil, err
	}
	bundle, err := m.ensureBundle(nodeID)
	if err != nil {
		return nil, err
	}
	a := Actor{}
	if len(actor) > 0 {
		a = actor[0]
	}
	m.writeAudit("node.provisioning_bundle_issued", "success", a, "node", strconv.FormatUint(uint64(node.ID), 10), map[string]interface{}{
		"node_id": nodeID,
	})
	return bundle, nil
}

// Cancel 取消认领并删除记录；已生成的 BLE key/PSK 默认保留（设备可能已收到配置）。
func (m *ClaimManager) Cancel(ctx context.Context, claimID uint, actor ...Actor) error {
	var claim models.DeviceClaim
	if err := m.db.WithContext(ctx).First(&claim, claimID).Error; err != nil {
		if errors.Is(err, gorm.ErrRecordNotFound) {
			return ErrClaimNotFound
		}
		return err
	}
	ok, err := m.deleteClaimByID(ctx, claim.ID)
	if err != nil {
		return err
	}
	if !ok {
		return ErrClaimNotFound
	}
	m.auditClaim("device_claim.cancelled", "cancelled", resolvedActor(actor, &claim), &claim, "")
	return nil
}

// CleanupExpired 删除过期认领并清理 nodes 已存在的残留认领，返回删除总数。
func (m *ClaimManager) CleanupExpired(ctx context.Context, now time.Time) (int, error) {
	removed := 0
	var expired []models.DeviceClaim
	if err := m.db.WithContext(ctx).Where("expires_at <= ?", now).Find(&expired).Error; err != nil {
		return 0, err
	}
	for i := range expired {
		c := expired[i]
		ok, err := m.deleteClaimByID(ctx, c.ID)
		if err != nil {
			return removed, err
		}
		if !ok {
			continue
		}
		removed++
		m.auditClaim("device_claim.expired", "expired", claimCreatorActor(&c), &c, "expired")
	}
	stale, err := m.cleanupStaleNodeClaims(ctx, now)
	if err != nil {
		return removed, err
	}
	return removed + stale, nil
}

// RunCleanup 定时清理直到 ctx 取消；interval<=0 时使用每分钟。
func (m *ClaimManager) RunCleanup(ctx context.Context, interval time.Duration) {
	if interval <= 0 {
		interval = time.Minute
	}
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			n, err := m.CleanupExpired(ctx, m.now())
			if err != nil {
				if ctx.Err() == nil {
					logger.Warnf("device claim cleanup failed: %v", err)
				}
				continue
			}
			if n > 0 {
				logger.Infof("device claim cleanup removed %d expired/stale claim(s)", n)
			}
		}
	}
}

// PeekClaim 返回活跃 claim 的名称（不删除）；用于 Hello 创建/复活节点前取名。
func (m *ClaimManager) PeekClaim(ctx context.Context, nodeID string) (string, bool, error) {
	if err := validateNodeID(nodeID); err != nil {
		return "", false, nil
	}
	now := m.now()
	var claim models.DeviceClaim
	err := m.db.WithContext(ctx).Where("node_id = ? AND expires_at > ?", nodeID, now).Order("id DESC").First(&claim).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return "", false, nil
	}
	if err != nil {
		return "", false, err
	}
	return claim.Name, true, nil
}

// ConsumeForNode 在 Hello 成功创建/复用节点后消费活跃 claim 并审计 promoted。
func (m *ClaimManager) ConsumeForNode(ctx context.Context, nodeID string) (string, bool, error) {
	if err := validateNodeID(nodeID); err != nil {
		return "", false, nil
	}
	now := m.now()
	var claim models.DeviceClaim
	err := m.db.WithContext(ctx).Where("node_id = ? AND expires_at > ?", nodeID, now).First(&claim).Error
	if errors.Is(err, gorm.ErrRecordNotFound) {
		return "", false, nil
	}
	if err != nil {
		return "", false, err
	}
	ok, err := m.deleteClaimByID(ctx, claim.ID)
	if err != nil {
		return "", false, err
	}
	if !ok {
		return "", false, nil
	}
	m.auditClaim("device_claim.promoted", "success", Actor{}, &claim, "")
	return claim.Name, true, nil
}

func (m *ClaimManager) deleteClaimByID(ctx context.Context, id uint) (bool, error) {
	result := m.db.WithContext(ctx).Where("id = ?", id).Delete(&models.DeviceClaim{})
	if result.Error != nil {
		return false, result.Error
	}
	return result.RowsAffected > 0, nil
}

// discardClaimsForNode 删除某 node_id 的内部会话记录并审计（用于失败清理）。
func (m *ClaimManager) discardClaimsForNode(ctx context.Context, nodeID, reason string, actor Actor) {
	var claims []models.DeviceClaim
	if err := m.db.WithContext(ctx).Where("node_id = ?", nodeID).Find(&claims).Error; err != nil {
		return
	}
	for i := range claims {
		c := claims[i]
		ok, err := m.deleteClaimByID(ctx, c.ID)
		if err != nil || !ok {
			continue
		}
		a := actor
		if a.UserID == 0 && a.Name == "" {
			a = claimCreatorActor(&c)
		}
		m.auditClaim("device_claim.cancelled", "cancelled", a, &c, reason)
	}
}

func (m *ClaimManager) auditClaim(eventName, result string, actor Actor, claim *models.DeviceClaim, reason string) {
	if claim == nil {
		return
	}
	metadata := map[string]interface{}{
		"claim_id": claim.ID,
		"node_id":  claim.NodeID,
	}
	if reason != "" {
		metadata["reason"] = reason
	}
	m.writeAudit(eventName, result, actor, "device_claim", strconv.FormatUint(uint64(claim.ID), 10), metadata)
}

func (m *ClaimManager) writeAudit(eventName, result string, actor Actor, targetType, targetID string, metadata map[string]interface{}) {
	if m.db == nil {
		return
	}
	event := audit.Event{
		ActorType:  "system",
		EventName:  eventName,
		Result:     result,
		TargetType: targetType,
		TargetID:   targetID,
		Metadata:   metadata,
	}
	if actor.UserID != 0 {
		uid := actor.UserID
		event.ActorType = "user"
		event.ActorUserID = &uid
	}
	if actor.Name != "" {
		event.ActorSnapshot = actor.Name
	}
	if err := audit.NewWriter(m.db).Write(event); err != nil {
		logger.Warnf("device claim audit write failed event=%s: %v", eventName, err)
	}
}
