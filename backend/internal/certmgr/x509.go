package certmgr

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/pem"
	"fmt"
	"math/big"
	"os"
	"time"

	"ehome/backend/internal/deviceauth"
)

// x509.go -- trust-bundle loading, bundle validation and (optional) server-side
// issuance.
//
// # Two CAs, and why the distinction is load-bearing
//
//   - The DEVICE CA (client CA) signs device certificates. The server verifies
//     device connections against it (device.client_ca_file).
//   - The SERVER CA signs the server certificate. The device verifies the
//     server against the ca_pem it was provisioned with.
//
// In the current deployment both roles are served by one CA (the test PKI in
// docs/设计/证书轮换方案-2026-10-18.md §5). Keeping them as separate option
// lists costs nothing and means a real split PKI does not require a code change.
//
// # Why a bundle, not a file
//
// Certificates are rotated by dual-trust: the server trusts OLD+NEW CAs while
// devices move one by one, then the old CA is removed after the observation
// window (证书轮换方案 §2.4). That is expressed as "one or more PEM files, each
// of which may contain any number of certificates" -- which is exactly what
// x509.CertPool and tls.Config.ClientCAs already support, so the coexistence
// needs no protocol change, only a file with two blocks in it.

// CACertificate is one CA certificate the server knows about, with the fields
// an operator needs to answer "which CA signed this device, and when does it
// expire" without running openssl.
type CACertificate struct {
	File              string    `json:"file"`
	Subject           string    `json:"subject"`
	FingerprintSHA256 string    `json:"fingerprint_sha256"`
	NotBefore         time.Time `json:"not_before"`
	NotAfter          time.Time `json:"not_after"`
	// ExpiresInDays is negative once expired. The 90-day alert
	// (证书轮换方案 §3 阶段2 第7项) is derived from it, not from a separate
	// timer: a number computed on read cannot go stale.
	ExpiresInDays int `json:"expires_in_days"`
}

// trustBundle is an immutable snapshot of the configured CAs.
type trustBundle struct {
	pool  *x509.CertPool
	certs []CACertificate
	pem   []byte
}

// ExpiryWarnWindow is the lead time for the "old CA expires soon" alert
// (证书轮换方案 §3 阶段2 第7项: warn 90 days BEFORE expiry, not after).
const ExpiryWarnWindow = 90 * 24 * time.Hour

func (b *trustBundle) fingerprints() map[string]bool {
	out := make(map[string]bool, len(b.certs))
	for _, c := range b.certs {
		out[c.FingerprintSHA256] = true
	}
	return out
}

// ExpiringCAs returns the CAs inside the warning window (including expired
// ones, so the caller can distinguish "expires soon" from "already expired").
func (b *trustBundle) ExpiringCAs(now time.Time) []CACertificate {
	if b == nil {
		return nil
	}
	var out []CACertificate
	for _, c := range b.certs {
		if !c.NotAfter.After(now.Add(ExpiryWarnWindow)) {
			out = append(out, c)
		}
	}
	return out
}

// loadTrustBundle reads every PEM certificate from every file.
//
// Failure modes are all loud, deliberately: an empty pool makes every device
// certificate fail verification (looks like a device-side problem), and a
// silently skipped file makes "I added the new CA" false.
func loadTrustBundle(files []string, now time.Time) (*trustBundle, error) {
	b := &trustBundle{pool: x509.NewCertPool()}
	seen := map[string]bool{}
	for _, file := range files {
		if file == "" {
			continue
		}
		raw, err := os.ReadFile(file)
		if err != nil {
			return nil, fmt.Errorf("certmgr: read CA file %q: %w", file, err)
		}
		before := len(b.certs)
		rest := raw
		for {
			var block *pem.Block
			block, rest = pem.Decode(rest)
			if block == nil {
				break
			}
			if block.Type != "CERTIFICATE" {
				continue
			}
			cert, err := x509.ParseCertificate(block.Bytes)
			if err != nil {
				return nil, fmt.Errorf("certmgr: parse certificate in %q: %w", file, err)
			}
			fp := fingerprintSHA256(cert.Raw)
			if seen[fp] {
				continue
			}
			seen[fp] = true
			b.pool.AddCert(cert)
			b.pem = append(b.pem, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: cert.Raw})...)
			b.certs = append(b.certs, CACertificate{
				File:              file,
				Subject:           cert.Subject.String(),
				FingerprintSHA256: fp,
				NotBefore:         cert.NotBefore,
				NotAfter:          cert.NotAfter,
				ExpiresInDays:     int(cert.NotAfter.Sub(now).Hours() / 24),
			})
		}
		if len(b.certs) == before {
			return nil, fmt.Errorf("certmgr: CA file %q contains no usable CERTIFICATE blocks", file)
		}
	}
	return b, nil
}

func fingerprintSHA256(der []byte) string {
	sum := sha256.Sum256(der)
	return hex.EncodeToString(sum[:])
}

// bundleInfo is the validated, summary form of a certificate bundle.
type bundleInfo struct {
	SubjectCN         string
	IssuerCN          string
	SerialNumber      string
	FingerprintSHA256 string
	CAFingerprint     string
	NotBefore         time.Time
	NotAfter          time.Time
	KeyBytes          []byte
	CertPEM           []byte
	CAPEM             []byte
}

// validateBundle parses and cross-checks one certificate bundle.
//
// The checks are the ones whose absence produces a device that reboots into a
// certificate it cannot use:
//
//	key matches cert        (tls.X509KeyPair -- a mismatched pair fails the handshake)
//	cert chains to a CA     (x509.Verify against the bundle itself)
//	cert CN/SAN == node_id  (the server derives identity from the certificate;
//	                         any other value authenticates as the WRONG node)
//	clientAuth EKU          (a serverAuth-only cert is rejected by mbedTLS)
//	not expired / not future
//	CA is a CA the server trusts (when a trust list is configured)
func validateBundle(caPEM, certPEM, keyPEM []byte, nodeID string, now time.Time, trust *trustBundle) (*bundleInfo, error) {
	// Fail closed on an EMPTY trusted CA pool. A deployment that runs without
	// device mTLS material (API-only: BLE key + inventory endpoints) is valid,
	// but it must not accept an imported/issued bundle it cannot verify: an
	// empty trust list previously skipped the trust check entirely and made
	// every self-signed bundle "usable". NewManager still starts in that
	// configuration (with a warning) so the API surface stays available.
	if trust == nil || len(trust.certs) == 0 {
		return nil, fmt.Errorf("%w: refusing to validate certificate bundles without a trusted CA pool "+
			"(set device.client_ca_file/client_ca_files or cert.trusted_ca_files)", ErrNoTrustedCA)
	}
	if len(caPEM) == 0 || len(certPEM) == 0 || len(keyPEM) == 0 {
		return nil, fmt.Errorf("certmgr: ca_pem, cert_pem and key_pem are all required")
	}
	if _, err := tls.X509KeyPair(certPEM, keyPEM); err != nil {
		return nil, fmt.Errorf("certmgr: certificate and private key do not form a usable pair: %w", err)
	}
	leaf, err := parseFirstCertificate(certPEM)
	if err != nil {
		return nil, fmt.Errorf("certmgr: parse device certificate: %w", err)
	}
	caPool, caCerts, err := parseCAPool(caPEM)
	if err != nil {
		return nil, err
	}
	identity, err := deviceauth.NodeIDFromCert(leaf)
	if err != nil {
		return nil, fmt.Errorf("certmgr: device certificate has no CN/SAN identity: %w", err)
	}
	if identity != nodeID {
		return nil, fmt.Errorf("certmgr: certificate identity %q does not match node %q "+
			"(the mTLS session identity IS the certificate CN/SAN)", identity, nodeID)
	}
	if len(leaf.ExtKeyUsage) > 0 {
		clientAuth := false
		for _, usage := range leaf.ExtKeyUsage {
			if usage == x509.ExtKeyUsageClientAuth {
				clientAuth = true
			}
		}
		if !clientAuth {
			return nil, fmt.Errorf("certmgr: certificate is not valid for client authentication "+
				"(extended key usage %v); mbedTLS rejects it", leaf.ExtKeyUsage)
		}
	}
	if now.After(leaf.NotAfter) {
		return nil, fmt.Errorf("certmgr: certificate expired at %s", leaf.NotAfter.UTC().Format(time.RFC3339))
	}
	if now.Before(leaf.NotBefore) {
		return nil, fmt.Errorf("certmgr: certificate is not valid until %s "+
			"(device clocks are not trustworthy enough to tolerate this)", leaf.NotBefore.UTC().Format(time.RFC3339))
	}
	chains, err := leaf.Verify(x509.VerifyOptions{
		Roots:       caPool,
		CurrentTime: now,
		KeyUsages:   []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	})
	if err != nil {
		return nil, fmt.Errorf("certmgr: certificate does not chain to the supplied ca_pem: %w", err)
	}

	// Identify the CA that ACTUALLY issued the device certificate.
	//
	// ca_pem is a bundle: during dual-CA rotation it carries old+new CAs and
	// the first block is not necessarily the signer. Recording caCerts[0]
	// would label a new-CA certificate with the old CA's fingerprint, which is
	// exactly the metadata an operator uses to answer "which CA is this device
	// on" before retiring the old one. The verified chain's second element IS
	// the issuer (intermediates included); fall back to a direct signature
	// check if a verifier ever returns a chain without a parent.
	issuerFP := ""
	var chainCAs []*x509.Certificate
	if len(chains) > 0 && len(chains[0]) > 1 {
		issuerFP = fingerprintSHA256(chains[0][1].Raw)
		chainCAs = chains[0][1:]
	}
	if issuerFP == "" {
		for _, ca := range caCerts {
			if err := leaf.CheckSignatureFrom(ca); err == nil {
				issuerFP = fingerprintSHA256(ca.Raw)
				chainCAs = []*x509.Certificate{ca}
				break
			}
		}
	}
	if issuerFP == "" {
		return nil, fmt.Errorf("certmgr: could not determine which CA in ca_pem issued the device certificate")
	}

	trusted := trust.fingerprints()
	ok := false
	// Trust must cover a CA in the verified chain (the issuer, or a root
	// above it), not merely some unrelated certificate bundled in ca_pem:
	// otherwise an untrusted signer could ride along with an old trusted CA
	// in the same bundle.
	for _, ca := range chainCAs {
		if trusted[fingerprintSHA256(ca.Raw)] {
			ok = true
			break
		}
	}
	if !ok {
		return nil, fmt.Errorf("certmgr: the CA that issued the device certificate (fingerprint %s) "+
			"is not trusted by this server; add it to the trusted bundle (dual-trust) before pushing. "+
			"ca_pem fingerprints: %v", issuerFP, caFingerprints(caCerts))
	}

	return &bundleInfo{
		SubjectCN:         leaf.Subject.CommonName,
		IssuerCN:          leaf.Issuer.CommonName,
		SerialNumber:      leaf.SerialNumber.Text(16),
		FingerprintSHA256: fingerprintSHA256(leaf.Raw),
		CAFingerprint:     issuerFP,
		NotBefore:         leaf.NotBefore,
		NotAfter:          leaf.NotAfter,
		KeyBytes:          keyPEM,
		CertPEM:           certPEM,
		CAPEM:             caPEM,
	}, nil
}

func parseFirstCertificate(pemBytes []byte) (*x509.Certificate, error) {
	rest := pemBytes
	for {
		var block *pem.Block
		block, rest = pem.Decode(rest)
		if block == nil {
			return nil, fmt.Errorf("no CERTIFICATE block")
		}
		if block.Type != "CERTIFICATE" {
			continue
		}
		return x509.ParseCertificate(block.Bytes)
	}
}

func parseCAPool(pemBytes []byte) (*x509.CertPool, []*x509.Certificate, error) {
	pool := x509.NewCertPool()
	var certs []*x509.Certificate
	rest := pemBytes
	for {
		var block *pem.Block
		block, rest = pem.Decode(rest)
		if block == nil {
			break
		}
		if block.Type != "CERTIFICATE" {
			continue
		}
		cert, err := x509.ParseCertificate(block.Bytes)
		if err != nil {
			return nil, nil, fmt.Errorf("certmgr: parse ca_pem: %w", err)
		}
		pool.AddCert(cert)
		certs = append(certs, cert)
	}
	if len(certs) == 0 {
		return nil, nil, fmt.Errorf("certmgr: ca_pem contains no CERTIFICATE blocks")
	}
	return pool, certs, nil
}

func caFingerprints(certs []*x509.Certificate) []string {
	out := make([]string, 0, len(certs))
	for _, c := range certs {
		out = append(out, fingerprintSHA256(c.Raw))
	}
	return out
}

// issuingCA is the optional server-side signer (non-production convenience).
type issuingCA struct {
	cert  *x509.Certificate
	key   crypto.Signer
	caPEM []byte
}

func loadIssuingCA(certFile, keyFile string) (*issuingCA, error) {
	pair, err := tls.LoadX509KeyPair(certFile, keyFile)
	if err != nil {
		return nil, fmt.Errorf("certmgr: load issuing CA keypair: %w", err)
	}
	if len(pair.Certificate) == 0 {
		return nil, fmt.Errorf("certmgr: issuing CA file %q has no certificate", certFile)
	}
	leaf, err := x509.ParseCertificate(pair.Certificate[0])
	if err != nil {
		return nil, fmt.Errorf("certmgr: parse issuing CA certificate: %w", err)
	}
	if !leaf.IsCA {
		return nil, fmt.Errorf("certmgr: %q is not a CA certificate (basic constraints)", certFile)
	}
	signer, ok := pair.PrivateKey.(crypto.Signer)
	if !ok {
		return nil, fmt.Errorf("certmgr: issuing CA private key does not implement crypto.Signer")
	}
	return &issuingCA{
		cert:  leaf,
		key:   signer,
		caPEM: pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: leaf.Raw}),
	}, nil
}

// issue creates a fresh device keypair and certificate with CN=nodeID.
//
// ECDSA P-256 leaf, not RSA-2048: CERT_PUSH is a single device-link frame and
// the device's default payload ceiling is 4096 bytes
// (CONFIG_EHOME_DEVICE_LINK_MAX_PAYLOAD). An RSA-2048 leaf + PKCS#1 private
// key + a dual-CA (old+new) RSA bundle is ~5 KB and is rejected on the device
// before it can even parse the frame. An EC P-256 leaf, SEC1 key and the same
// dual RSA CA bundle fit comfortably (~3 KB). The issuing CA itself may stay
// RSA (x509.CreateCertificate signs an ECDSA public key with an RSA signer)
// so no existing CA or trust configuration has to change; the device's mbedTLS
// key parser accepts "EC PRIVATE KEY" blocks (cert_store_codec.c only requires
// a PRIVATE KEY block; the algorithm is left to mbedTLS).
func (ca *issuingCA) issue(nodeID string, now time.Time, ttl time.Duration) (certPEM, keyPEM []byte, leaf *x509.Certificate, err error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("certmgr: generate device key: %w", err)
	}
	serialLimit := new(big.Int).Lsh(big.NewInt(1), 128)
	serial, err := rand.Int(rand.Reader, serialLimit)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("certmgr: generate serial: %w", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber: serial,
		Subject: pkix.Name{
			CommonName:   nodeID,
			Organization: []string{"EHome"},
		},
		// 5 minutes of backdating absorbs RTC drift on the device without
		// making "not yet valid" a realistic failure mode.
		NotBefore: now.Add(-5 * time.Minute),
		NotAfter:  now.Add(ttl),
		// ECDSA keys sign; keyEncipherment is RSA-only key transport and some
		// TLS stacks reject a leaf that claims it with an EC public key.
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
		IsCA:                  false,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, ca.cert, key.Public(), ca.key)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("certmgr: sign device certificate: %w", err)
	}
	leaf, err = x509.ParseCertificate(der)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("certmgr: parse issued certificate: %w", err)
	}
	certPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("certmgr: marshal issued device key: %w", err)
	}
	keyPEM = pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
	return certPEM, keyPEM, leaf, nil
}
