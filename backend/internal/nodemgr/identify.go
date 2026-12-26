package nodemgr

import (
	"fmt"

	"ehome/backend/pkg/frame"
	"ehome/backend/pkg/protoframe"
)

// IdentifyFirstFrame derives the self-reported node_id from the first complete
// frame of an unauthenticated (auth_mode=tls) connection.
//
// It accepts ONLY a fully valid Hello and returns its wire node_id. Any other
// frame type or malformed/partial Hello returns an error, causing the
// transport to close the connection without publishing a session. The returned
// identity is self-reported and MUST be treated as unauthenticated by callers.
func IdentifyFirstFrame(h protoframe.Header, payload []byte) (string, error) {
	if h.Type != frame.MsgHello {
		return "", fmt.Errorf("nodemgr: first frame type 0x%02X is not Hello (0x%02X)", h.Type, frame.MsgHello)
	}
	hello, err := parseHello(payload)
	if err != nil {
		return "", err
	}
	if hello.WireNodeID == "" {
		return "", fmt.Errorf("nodemgr: Hello has empty node_id")
	}
	return hello.WireNodeID, nil
}
