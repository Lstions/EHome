package nodemgr

import (
	"context"
	"encoding/hex"
	"errors"
	"fmt"
	"math"
	"time"

	"ehome/backend/internal/deviceprofile"
	"ehome/backend/internal/events"
	"ehome/backend/internal/firmwareid"
	"ehome/backend/internal/models"
	"ehome/backend/internal/ota"
	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/logger"

	"gorm.io/gorm"
)

// Server capability bits carried in HelloAck field 2 (features).
//
// The bitmap is the ONLY switch that turns DataBatch on: the protocol version
// string deliberately stays at 2.6 on the wire (contract §0.2), because the
// field-deployed backend image requires an exact "2.6" and would reject a 3.0
// HelloAck, taking the device offline. Capability negotiation is additive, so
// either side can be deployed first.
const (
	// CAP_DATA_BATCH_V1 tells the device the server can parse DataBatch (0x20)
	// and that it may batch non-critical periodic telemetry.
	CAP_DATA_BATCH_V1 uint32 = 1 << 0
)

// serverFeatureBits returns the HelloAck features bitmap this server advertises.
//
// Bit 1 (CAP_MANIFEST_BYTE_BUDGET) is intentionally NOT set: the manifest byte
// budget guarantee is not part of this delivery (contract §1). Bits 2..63 must
// stay 0 — a device is allowed to treat an unknown set bit as "the server
// promised something it did not implement".
func serverFeatureBits() uint32 {
	return CAP_DATA_BATCH_V1
}

type parsedHello struct {
	WireNodeID      string
	FirmwareVersion string
	Model           string
	ChannelCount    uint64
	ConfigEpoch     uint64
	NvsHasConfig    bool
	LastManifest    string
	ProtocolVersion string
	HandshakeNonce  uint32
	// 身份字段组（10–13，整组出现或整组缺省）
	HwProfile        string
	FlashMB          uint64
	Psram            uint64
	ElfSHA256        []byte
	HasIdentityGroup bool
}

// parseHello strictly validates the development protocol. Routing identity
// continues to come from the MQTT topic; the wire node_id is required as a
// consistency check, and handshake_nonce is correlation, not authentication.
func parseHello(payload []byte) (parsedHello, error) {
	var hello parsedHello
	dec, err := frame.NewDecoder(payload)
	if err != nil {
		return hello, fmt.Errorf("invalid Hello frame: %w", err)
	}
	if dec.MsgType() != frame.MsgHello {
		return hello, fmt.Errorf("invalid Hello message type 0x%02X", dec.MsgType())
	}

	var seen [frame.HelloFieldElfSHA256 + 1]bool
	for {
		field, err := dec.NextField()
		if errors.Is(err, frame.ErrEndOfFrame) {
			break
		}
		if err != nil {
			return hello, fmt.Errorf("malformed Hello fields: %w", err)
		}

		if field.FieldNum >= 1 && field.FieldNum <= frame.HelloFieldElfSHA256 {
			if seen[field.FieldNum] {
				return hello, fmt.Errorf("invalid Hello field %d: duplicate", field.FieldNum)
			}
			seen[field.FieldNum] = true
		}

		switch field.FieldNum {
		case 1: // node_id is validated but MQTT topic identity remains authoritative.
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello node_id wire type %d", field.WireType)
			}
			hello.WireNodeID = frame.GetString(field)
		case 2:
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello firmware_version wire type %d", field.WireType)
			}
			hello.FirmwareVersion = frame.GetString(field)
		case 3:
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello model wire type %d", field.WireType)
			}
			hello.Model = frame.GetString(field)
		case 4:
			if field.WireType != frame.WireVarint {
				return hello, fmt.Errorf("invalid Hello channel_count wire type %d", field.WireType)
			}
			hello.ChannelCount = frame.GetUint64(field)
		case 5:
			if field.WireType != frame.WireVarint {
				return hello, fmt.Errorf("invalid Hello config_epoch wire type %d", field.WireType)
			}
			hello.ConfigEpoch = frame.GetUint64(field)
		case 6:
			if field.WireType != frame.WireVarint {
				return hello, fmt.Errorf("invalid Hello nvs_has_config wire type %d", field.WireType)
			}
			hello.NvsHasConfig = frame.GetBool(field)
		case 7:
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello last_manifest wire type %d", field.WireType)
			}
			hello.LastManifest = frame.GetString(field)
		case 8:
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello protocol_version wire type %d", field.WireType)
			}
			hello.ProtocolVersion = frame.GetString(field)
		case frame.HelloFieldHandshakeNonce:
			if field.WireType != frame.WireVarint {
				return hello, fmt.Errorf("invalid Hello handshake_nonce wire type %d", field.WireType)
			}
			value := frame.GetUint64(field)
			if value > math.MaxUint32 {
				return hello, fmt.Errorf("invalid Hello handshake_nonce %d: uint32 overflow", value)
			}
			hello.HandshakeNonce = uint32(value)
		case frame.HelloFieldHwProfile:
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello hw_profile wire type %d", field.WireType)
			}
			value := frame.GetString(field)
			if len(value) > 15 {
				return hello, fmt.Errorf("invalid Hello hw_profile: %d bytes exceeds 15", len(value))
			}
			for i := 0; i < len(value); i++ {
				if value[i] < 0x20 || value[i] > 0x7e {
					return hello, fmt.Errorf("invalid Hello hw_profile: non-printable ASCII at byte %d", i)
				}
			}
			hello.HwProfile = value
		case frame.HelloFieldFlashMB:
			if field.WireType != frame.WireVarint {
				return hello, fmt.Errorf("invalid Hello flash_mb wire type %d", field.WireType)
			}
			hello.FlashMB = frame.GetUint64(field)
		case frame.HelloFieldPsram:
			if field.WireType != frame.WireVarint {
				return hello, fmt.Errorf("invalid Hello psram wire type %d", field.WireType)
			}
			hello.Psram = frame.GetUint64(field)
		case frame.HelloFieldElfSHA256:
			if field.WireType != frame.WireLengthDelimited {
				return hello, fmt.Errorf("invalid Hello elf_sha256 wire type %d", field.WireType)
			}
			value := frame.GetBytes(field)
			if len(value) != 32 {
				return hello, fmt.Errorf("invalid Hello elf_sha256: %d bytes, want 32", len(value))
			}
			hello.ElfSHA256 = append([]byte(nil), value...)
		}
	}
	required := []uint8{1, 2, 3, 4, 5, 6, frame.HelloFieldProtocolVersion, frame.HelloFieldHandshakeNonce}
	for _, number := range required {
		if !seen[number] {
			return hello, fmt.Errorf("invalid Hello: missing required field %d", number)
		}
	}
	if hello.WireNodeID == "" || hello.FirmwareVersion == "" || hello.Model == "" {
		return hello, fmt.Errorf("invalid Hello: node_id, firmware_version, and model are required")
	}
	// V3-2a: accept the closed range [MinSupportedProtocolVersion,
	// ServerMaxProtocolVersion] instead of exact equality. The upper bound is
	// what lets a future 3.0 device register without waiting for a backend
	// release; the lower bound keeps a 1.x device from being accepted merely
	// because the ceiling moved. A 2.6 device takes the identical accept path it
	// always did.
	if err := validateHelloProtocolVersion(hello.ProtocolVersion); err != nil {
		return hello, err
	}
	if hello.HandshakeNonce == 0 {
		return hello, fmt.Errorf("invalid Hello handshake_nonce: zero")
	}
	// 字段组 10–13 必须整组出现或整组不出现（部分字段属于协议坏帧）。
	groupSeen := 0
	for _, number := range []uint8{frame.HelloFieldHwProfile, frame.HelloFieldFlashMB, frame.HelloFieldPsram, frame.HelloFieldElfSHA256} {
		if seen[number] {
			groupSeen++
		}
	}
	if groupSeen != 0 && groupSeen != 4 {
		return hello, fmt.Errorf("invalid Hello: partial identity field group (%d of 4 fields)", groupSeen)
	}
	hello.HasIdentityGroup = groupSeen == 4

	return hello, nil
}

// validateHelloProtocolVersion enforces the accepted protocol-version window.
//
// It is deliberately explicit about both failure directions so an operator
// reading the log can tell "too old" from "too new" without decoding the wire:
// a version outside the window is a real incompatibility, not a typo.
func validateHelloProtocolVersion(reported string) error {
	version, ok := parseProtocolVersion(reported)
	if !ok {
		return fmt.Errorf("invalid Hello protocol_version %q: unparseable", reported)
	}
	minimum, _ := parseProtocolVersion(MinSupportedProtocolVersion) // constant, always parses
	maximum, _ := parseProtocolVersion(ServerMaxProtocolVersion)
	if compareProtocolVersions(version, minimum) < 0 {
		return fmt.Errorf("invalid Hello protocol_version %q: below minimum %s", reported, MinSupportedProtocolVersion)
	}
	if compareProtocolVersions(version, maximum) > 0 {
		return fmt.Errorf("invalid Hello protocol_version %q: above maximum %s", reported, ServerMaxProtocolVersion)
	}
	return nil
}

// negotiatedProtocolVersion returns the protocol version to use for a node,
// taking the minimum of the device-reported version and the server's max
// supported version. This ensures we never exceed the server's capability
// while respecting the device's limitation.
func negotiatedProtocolVersion(deviceReported string) string {
	dev, devOK := parseProtocolVersion(deviceReported)
	srv, srvOK := parseProtocolVersion(ServerMaxProtocolVersion)
	if !devOK || !srvOK {
		return deviceReported
	}
	if compareProtocolVersions(dev, srv) <= 0 {
		return deviceReported
	}
	return ServerMaxProtocolVersion
}

// handleHello processes Hello messages (type=0x01)
// v2.6 requires an exact protocol version and non-zero field 9 nonce.
func (m *Manager) handleHello(deviceID string, payload []byte) {
	hello, err := parseHello(payload)
	if err != nil {
		logger.Warnf("[%s] Rejecting invalid Hello before ACK: %v", deviceID, err)
		return
	}
	if hello.WireNodeID != deviceID {
		logger.Warnf("[%s] Rejecting Hello with mismatched wire node_id %q", deviceID, hello.WireNodeID)
		return
	}

	firmwareVersion := hello.FirmwareVersion
	model := hello.Model
	channelCount := hello.ChannelCount
	configEpoch := hello.ConfigEpoch
	nvsHasConfig := hello.NvsHasConfig
	lastManifest := hello.LastManifest
	protocolVersion := hello.ProtocolVersion
	handshakeNonce := hello.HandshakeNonce

	logger.Infof("[%s] Hello: fw=%s model=%s channels=%d epoch=%d nvs=%v manifest=%s proto=%s nonce=%d",
		deviceID, firmwareVersion, model, channelCount, configEpoch, nvsHasConfig, lastManifest, protocolVersion, handshakeNonce)

	// deviceID is already the string node_id (e.g. "F0F5BD02F35C")

	// Persist the node registration *before* acknowledging it: a device that
	// receives HelloAck believes it is registered, so the Ack must never be sent
	// for a handshake whose row failed to persist (fail-closed).
	reg, err := m.registerNodeFromHello(deviceID, hello)
	if err != nil {
		logger.Errorf("[%s] Rejecting Hello without HelloAck: node registration was not persisted: %v", deviceID, err)
		return
	}

	// Populate node_id → node.ID cache for worker pool lookups. A zero primary
	// key must never enter the cache, otherwise every later DataReport of this
	// device would be processed under node ID 0.
	storeNodeIDCache(deviceID, reg.node.ID)

	// HelloAck (0x12) confirms a registration that is already durable.
	// features carries the server capability bitmap (contract §1); the device
	// only enables DataBatch (0x20) when it sees CAP_DATA_BATCH_V1. A device
	// that ignores the field keeps sending 0x03 byte-for-byte as before.
	serverTime := uint64(time.Now().UnixMilli())
	features := serverFeatureBits()
	if err := m.SendHelloAck(deviceID, serverTime, features, handshakeNonce); err != nil {
		logger.Infof("[%s] Failed to send HelloAck: %v", deviceID, err)
	} else {
		logger.Infof("[%s] HelloAck sent: server_time=%d features=0x%X nonce=%d", deviceID, serverTime, features, handshakeNonce)
	}

	oldStatus := reg.oldStatus

	// WebSocket push
	m.wsHub.BroadcastEvent(events.NodeStatus, map[string]interface{}{
		"node_id":  deviceID,
		"status":   "online",
		"model":    model,
		"firmware": firmwareVersion,
	})

	// OTA state reconciliation per docs §6.4.3: if device Hello reports
	// the target firmware version of an in-flight OTA task, mark it success.
	// HandleHelloOTACompletion takes deviceID (MQTT topic-derived node_id string) as first arg
	if m.otaMgr != nil {
		identity := ota.HelloOTAIdentity{}
		if hello.HasIdentityGroup {
			identity = ota.HelloOTAIdentity{
				GroupPresent: true,
				Profile:      hello.HwProfile,
				ElfSHA256:    hex.EncodeToString(hello.ElfSHA256),
			}
		}
		m.otaMgr.HandleHelloOTACompletionWithIdentity(deviceID, deviceID, firmwareVersion, identity)
	}

	// === v2.1: SyncGate decision (replaces ad-hoc hash check) ===
	helloMsg := &HelloMsg{
		NodeID:          deviceID,
		FirmwareVersion: firmwareVersion,
		Model:           model,
		ChannelCount:    channelCount,
		ConfigEpoch:     configEpoch,
		NvsHasConfig:    nvsHasConfig,
		LastManifest:    lastManifest,
		ProtocolVersion: protocolVersion,
	}

	decision := m.syncGate.OnHello(deviceID, helloMsg)
	if decision.Action == SyncActionFull {
		logger.Infof("[sync_id=%s] Hello push: device=%s reason=%s", decision.SyncID, deviceID, decision.Reason)
		m.SendConfigManifestWithDecision(decision)
	} else {
		logger.Infof("[sync_id=%s] Hello skip: device=%s reason=%s", decision.SyncID, deviceID, decision.Reason)
	}

	// offline→online detection: trigger device initialization
	if oldStatus == "offline" || oldStatus == "" {
		m.triggerDeviceInit(deviceID, deviceID)
	}

	// ⚠ 这里原先在"首次注册或状态变化"时发布 HomeAssistant Discovery（MQTT retained）。
	// 用户 2026-10-08 确认该集成**可以删除** ⇒ 随 MQTT 一并移除。
	// ⚠ 这是**真实的功能净损失**，不是漏掉的一行：retained 在 3.0 **没有等价物**
	//   （没有 broker 替离线订阅者保存最后值）。
	// 若要恢复：走 3.0 原生设计（后端向 HA 推 REST/WS），**不要**复活一个 MQTT 客户端。

	// Async ping (with timeout and WaitGroup tracking)
	m.wg.Add(1)
	go func() {
		defer m.wg.Done()
		// TODO: add context-aware timeout when SendPing supports context
		if err := m.SendPing(deviceID); err != nil {
			logger.Warnf("[%s] Ping failed: %v", deviceID, err)
		}
	}()
}

// nodeRegistration is the outcome of the Hello → nodes upsert.
type nodeRegistration struct {
	node      models.Node // persisted row (primary key populated)
	oldStatus string      // status fed into transition side effects ("" = first registration)
	created   bool        // a new row was inserted
	revived   bool        // a soft-deleted row was restored and reused
}

// registerNodeFromHello upserts the nodes row for a validated Hello.
//
// The dedup lookup is deliberately Unscoped(): deleting a node is a soft delete
// (models.Node.DeletedAt), and the same physical device coming back after a
// power cycle must reuse its former row instead of being inserted again. Reuse
// preserves the node's historical data lineage (unified_data ownership and the
// NodeEvent timeline), which is the correct model for "this device
// re-registered". nodes.node_id carries a table-wide unique index (it also
// covers soft-deleted rows), so an Unscoped First can match at most one row.
//
// Every write error is returned to the caller so handleHello can abort before
// sending HelloAck: silently swallowing a unique-key collision here is exactly
// what produced "device believes it is registered, center has no row".
func (m *Manager) registerNodeFromHello(deviceID string, hello parsedHello) (nodeRegistration, error) {
	var reg nodeRegistration
	var node models.Node

	result := m.db.Unscoped().Where("node_id = ?", deviceID).First(&node)
	if result.Error != nil && !errors.Is(result.Error, gorm.ErrRecordNotFound) {
		return reg, fmt.Errorf("lookup node: %w", result.Error)
	}
	// 待配网认领：在 Create/Save 前取名（只 Peek，不提前消费）；失败不阻断 Hello。
	claimName := ""
	if m.deviceClaimConsumer != nil {
		name, _, err := m.deviceClaimConsumer.PeekClaim(context.Background(), deviceID)
		if err != nil {
			logger.Warnf("[%s] Peek device claim failed (continuing Hello): %v", deviceID, err)
		} else {
			claimName = name
		}
	}

	now := time.Now()
	if errors.Is(result.Error, gorm.ErrRecordNotFound) {
		node = models.Node{
			NodeID:          deviceID,
			Name:            claimName,
			Model:           hello.Model,
			FirmwareVersion: hello.FirmwareVersion,
			ProtocolVersion: negotiatedProtocolVersion(hello.ProtocolVersion),
			HwSource:        firmwareid.HwSourceUnknown,
			Status:          "online",
			LastSeen:        &now,
			LastOnlineTime:  &now,
			UptimeSeconds:   0,
			ConfigEpoch:     hello.ConfigEpoch,
			LastManifestID:  hello.LastManifest,
		}
		applyHelloHardwareProfile(&node, hello, now)
		if err := m.db.Create(&node).Error; err != nil {
			return reg, fmt.Errorf("create node: %w", err)
		}
		if err := m.db.Create(&models.NodeEvent{
			NodeID:    deviceID,
			EventType: "online",
			NewStatus: "online",
		}).Error; err != nil {
			// Auxiliary write: the node row is already durable, so this must not
			// fail the handshake — but it must not vanish silently either.
			logger.Errorf("[%s] Failed to record online NodeEvent: %v", deviceID, err)
		}
		reg.node = node
		reg.created = true
		m.consumeDeviceClaimAfterHello(deviceID)
		return reg, nil
	}

	// Reuse the existing row — including a soft-deleted one being restored.
	reg.oldStatus = node.Status
	reg.revived = node.DeletedAt.Valid
	if reg.revived {
		// A soft-deleted row is not part of the live node set: this handshake is a
		// fresh registration, so suppress the stale pre-deletion status for the
		// transition logic (last_online_time, NodeEvent, device init, HA discovery).
		reg.oldStatus = ""
		node.DeletedAt = gorm.DeletedAt{}
		// 复活的软删节点：存在带名称的配网会话时采用新名称，无会话时保留旧名。
		if claimName != "" {
			node.Name = claimName
		}
	}

	node.FirmwareVersion = hello.FirmwareVersion
	node.Model = hello.Model
	node.ProtocolVersion = negotiatedProtocolVersion(hello.ProtocolVersion)
	node.Status = "online"
	node.LastSeen = &now
	// last_online_time 只在 offline→online 转换时设置，在线期间不覆盖
	if reg.oldStatus != "online" {
		node.LastOnlineTime = &now
	}
	node.ConfigEpoch = hello.ConfigEpoch
	node.LastManifestID = hello.LastManifest
	// Hello starts a new firmware generation; invalidate the previous
	// capability report until ResourceReport arrives for this boot.
	node.BootID = ""
	node.ResourceReportedAt = nil
	node.CommandEngineRevision = 0
	node.CommandEngineCapabilities = "{}"
	applyHelloHardwareProfile(&node, hello, now)

	// A scoped Save would append "AND deleted_at IS NULL" and silently update
	// zero rows while restoring a soft-deleted node, so the restore runs
	// Unscoped and its error is checked.
	saveTx := m.db
	if reg.revived {
		saveTx = m.db.Unscoped()
	}
	if err := saveTx.Save(&node).Error; err != nil {
		return reg, fmt.Errorf("update node: %w", err)
	}

	if reg.oldStatus != "online" {
		if err := m.db.Create(&models.NodeEvent{
			NodeID:    deviceID,
			EventType: "online",
			OldStatus: reg.oldStatus,
			NewStatus: "online",
		}).Error; err != nil {
			logger.Errorf("[%s] Failed to record online NodeEvent: %v", deviceID, err)
		}
	}

	reg.node = node
	m.consumeDeviceClaimAfterHello(deviceID)
	return reg, nil
}

// consumeDeviceClaimAfterHello 在节点持久化成功后消费待配网认领（删除 + 审计）。
// 消费失败只告警、不阻断 Hello：节点已落库，残留 claim 由 LookupNode/Cleanup 对账。
func (m *Manager) consumeDeviceClaimAfterHello(deviceID string) {
	if m.deviceClaimConsumer == nil {
		return
	}
	if _, _, err := m.deviceClaimConsumer.ConsumeForNode(context.Background(), deviceID); err != nil {
		logger.Warnf("[%s] Consume device claim failed (node registration unaffected): %v", deviceID, err)
	}
}

// applyHelloHardwareProfile 按 §3.4 把 Hello 字段组 10–13 应用到节点档案。
//
//   - 字段组存在且语义一致：hw_profile/hw_source=reported/hw_reported_at/fw_elf_sha256
//     与旧投影 hw_flash_mb/hw_psram/platform 全部写为目录事实；
//   - 字段组存在但语义不一致（目录外/空 profile、flash 非 8/16 或不符、psram 非 0/1
//     或不符、model 规范化芯片不符）：接受 Hello 并落 mismatch，清空旧投影、不投影 platform；
//   - 字段组不存在（旧固件）：不改 hw_profile/hw_source，清空 fw_elf_sha256。
func applyHelloHardwareProfile(node *models.Node, hello parsedHello, now time.Time) {
	if node == nil {
		return
	}
	if !hello.HasIdentityGroup {
		node.FwElfSHA256 = ""
		return
	}
	elfHex := hex.EncodeToString(hello.ElfSHA256)
	node.FwElfSHA256 = elfHex
	node.HwReportedAt = &now

	profile, ok := deviceprofile.Lookup(hello.HwProfile)
	consistent := ok &&
		deviceprofile.CanonicalChip(hello.Model) == profile.Chip &&
		hello.FlashMB == uint64(profile.FlashMB) &&
		hello.Psram <= 1 &&
		(hello.Psram == 1) == profile.PSRAM
	if consistent {
		node.HwProfile = profile.ID
		node.HwSource = firmwareid.HwSourceReported
		node.HwFlashMB = profile.FlashMB
		if profile.PSRAM {
			node.HwPsram = firmwareid.PSRAMYes
		} else {
			node.HwPsram = firmwareid.PSRAMNo
		}
		node.Platform = deviceprofile.LegacyPlatform(profile.Chip)
		return
	}
	node.HwProfile = hello.HwProfile
	node.HwSource = firmwareid.HwSourceMismatch
	node.HwFlashMB = 0
	node.HwPsram = ""
}

// storeNodeIDCache records deviceID → node.ID for worker pool lookups.
// A zero primary key is never cached: it would make every subsequent
// DataReport of this device resolve to node ID 0.
func storeNodeIDCache(deviceID string, nodeID uint) {
	if nodeID == 0 {
		logger.Warnf("[%s] Refusing to cache zero node primary key in node ID cache", deviceID)
		return
	}
	nodeIDCache.Store(deviceID, nodeIDCacheEntry{nodeID: nodeID, writtenAt: time.Now()})
}
