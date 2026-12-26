package deviceauth

import (
	"crypto/x509"
	"errors"
	"strings"
)

// NodeIDFromCert derives the node identity from the verified client certificate.
//
// Design §4.1: "session identity = client cert CN/SAN = node_id". We therefore
// trust ONLY the verified certificate -- never a value sent in a frame, which
// would let any certificate holder impersonate any node.
//
// SAN DNS / email are fallbacks because CN is deprecated for this purpose and
// many PKI setups only populate SAN. The first non-empty of (CN, SAN DNS,
// SAN email) wins; values are never concatenated.
//
// Certmgr uses the same rule to validate a bundle before pushing it: a
// certificate whose CN/SAN is not the node id would authenticate as a
// different device. One definition, two callers.
func NodeIDFromCert(cert *x509.Certificate) (string, error) {
	if cert == nil {
		return "", errors.New("deviceauth: no client certificate")
	}
	if cn := strings.TrimSpace(cert.Subject.CommonName); cn != "" {
		return cn, nil
	}
	if len(cert.DNSNames) > 0 {
		if d := strings.TrimSpace(cert.DNSNames[0]); d != "" {
			return d, nil
		}
	}
	if len(cert.EmailAddresses) > 0 {
		if e := strings.TrimSpace(cert.EmailAddresses[0]); e != "" {
			return e, nil
		}
	}
	return "", errors.New("deviceauth: client certificate has no CN/SAN to use as node_id")
}
