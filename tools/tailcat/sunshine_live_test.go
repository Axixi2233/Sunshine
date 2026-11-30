package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/xml"
	"fmt"
	"io"
	"math/big"
	"net"
	"net/http"
	"os"
	"strconv"
	"testing"
	"time"

	"github.com/tailscale/tailcat"
	"tailscale.com/tstest/integration"
	"tailscale.com/types/key"
	"tailscale.com/types/logger"
)

// TestLiveSunshine sends GameStream requests to a separately started test
// instance, over the same bridge used by tailcat-sunshine-host.
func TestLiveSunshine(t *testing.T) {
	baseText := os.Getenv("TAILCAT_SMOKE_SUNSHINE_PORT")
	if baseText == "" {
		t.Skip("isolated Sunshine base port was not supplied")
	}
	base, err := strconv.Atoi(baseText)
	if err != nil {
		t.Fatal(err)
	}
	ports, err := channels(base)
	if err != nil {
		t.Fatal(err)
	}
	cert, err := os.ReadFile(os.Getenv("TAILCAT_SMOKE_SUNSHINE_CERT"))
	if err != nil {
		t.Fatal(err)
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(cert) {
		t.Fatal("invalid Sunshine test certificate")
	}
	private, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	certificate := &x509.Certificate{
		SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "Unpaired Tailcat QA"},
		NotBefore: time.Now().Add(-time.Minute), NotAfter: time.Now().Add(time.Hour),
		KeyUsage: x509.KeyUsageDigitalSignature, ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, certificate, certificate, &private.PublicKey, private)
	if err != nil {
		t.Fatal(err)
	}
	clientCert := tls.Certificate{Certificate: [][]byte{der}, PrivateKey: private}
	ctx, cancel := context.WithTimeout(t.Context(), 25*time.Second)
	defer cancel()
	if err := checkSunshine(ctx, base); err != nil {
		t.Fatal(err)
	}
	dm := integration.RunDERPAndSTUN(t, logger.Discard, "127.0.0.1")
	identity := key.NewNode()
	server := &tailcat.Server{Region: dm.Regions[1], Logf: logger.Discard, AllowClient: func(peer key.NodePublic) bool {
		return peer == identity.Public()
	}}
	ready := make(chan tailcat.Addr, 1)
	done := make(chan error, 1)
	go func() {
		done <- serve(ctx, server, ports, func(a tailcat.Addr) { ready <- a })
	}()
	var address tailcat.Addr
	select {
	case address = <-ready:
	case err := <-done:
		t.Fatal(err)
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	peer := &tailcat.Client{Server: address, Key: identity, Logf: logger.Discard}
	defer peer.Close()
	transport := &http.Transport{
		DialContext: func(ctx context.Context, network, target string) (net.Conn, error) {
			_, portText, err := net.SplitHostPort(target)
			if err != nil {
				return nil, err
			}
			port, err := strconv.ParseUint(portText, 10, 16)
			if err != nil {
				return nil, err
			}
			return peer.DialTCPPort(ctx, uint16(port))
		},
		DisableKeepAlives: true,
		// Verify the ephemeral Sunshine certificate against its test trust root.
		// Sunshine certificates lack an IP SAN, so verify the chain explicitly.
		TLSClientConfig: &tls.Config{
			InsecureSkipVerify: true,
			Certificates:       []tls.Certificate{clientCert},
			VerifyConnection: func(state tls.ConnectionState) error {
				if len(state.PeerCertificates) != 1 {
					return fmt.Errorf("unexpected Sunshine certificate chain")
				}
				_, err := state.PeerCertificates[0].Verify(x509.VerifyOptions{Roots: roots})
				return err
			},
		},
	}
	defer transport.CloseIdleConnections()
	client := &http.Client{Transport: transport, Timeout: 10 * time.Second}
	get := func(protocol string, port int, path string) []byte {
		t.Helper()
		request, err := http.NewRequestWithContext(ctx, http.MethodGet, fmt.Sprintf("%s://127.0.0.1:%d%s", protocol, port, path), nil)
		if err != nil {
			t.Fatal(err)
		}
		response, err := client.Do(request)
		if err != nil {
			t.Fatal(err)
		}
		defer response.Body.Close()
		data, err := io.ReadAll(io.LimitReader(response.Body, 65536))
		if err != nil {
			t.Fatal(err)
		}
		return data
	}
	assertStatus := func(data []byte, want int) {
		t.Helper()
		var result struct {
			Status int `xml:"status_code,attr"`
		}
		if err := xml.Unmarshal(data, &result); err != nil || result.Status != want {
			t.Fatalf("GameStream status %d, decode error %v; expected %d", result.Status, err, want)
		}
	}
	assertStatus(get("http", base, "/serverinfo"), 200)
	assertStatus(get("http", base, "/pair?uniqueid=tailcat-qa"), 403)
	// An admitted Tailcat key is independent of GameStream authorization.
	assertStatus(get("https", base-5, "/applist?uniqueid=tailcat-qa"), 401)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}
