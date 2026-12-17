package nodemgr

import (
	"ehome/backend/pkg/logger"
	"ehome/backend/pkg/metrics"
)

// handler_cert_push_ack.go -- routing for CERT_PUSH_ACK (0x25).
//
// # Why this is its own file with almost no code
//
// The interesting logic (decode, pair with the push attempt, demote the old
// active certificate, persist the verdict) belongs to certmgr; nodemgr's job is
// to hand the frame over and to make sure one bad ACK cannot take a healthy
// device session down with it. Keeping the routing decision in a named function
// means it is testable without a socket, and the responsibility split stays
// obvious: nodemgr routes, certmgr decides.
//
// # Why a nil manager is not an error
//
// A deployment may run without certificate management (API-only, tests), while
// devices still send ACKs for rotations performed by an earlier build or by a
// different server. Those ACKs must be visible in the log and counted, not
// silently dropped and not a panic.
func (m *Manager) handleCertPushAck(deviceID string, payload []byte) {
	if m.certMgr == nil {
		metrics.CertPushBadAckTotal.Inc()
		logger.Warnf("[%s] CERT_PUSH_ACK received but no certificate manager is configured -- dropped", deviceID)
		return
	}
	if err := m.certMgr.HandleAck(deviceID, payload); err != nil {
		// HandleAck already counted the failure (bad frame vs DB error). The
		// device stays connected: a rejected ACK is evidence, not a reason to
		// disconnect a field device.
		logger.Warnf("[%s] CERT_PUSH_ACK rejected: %v", deviceID, err)
	}
}
