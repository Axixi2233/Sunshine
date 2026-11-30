package main

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"io"
	"net"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/tailscale/tailcat"
	"tailscale.com/tstest/integration"
	"tailscale.com/types/key"
	"tailscale.com/types/logger"
)

func TestRemoteBindingLifecycle(t *testing.T) {
	path := filepath.Join(t.TempDir(), "bindings.json")
	state, err := loadRemoteState(path)
	if err != nil {
		t.Fatal(err)
	}
	host := &remoteHost{config: remoteConfig{StatePath: path, HostID: "host", Base: 47989}, state: state,
		address: tailcat.Addr("tcTestAddress")}
	unbound := key.NewNode().Public()
	if host.allow(unbound) {
		t.Fatal("unbound device admitted without an outstanding invitation")
	}
	invite, err := host.invite()
	if err != nil {
		t.Fatal(err)
	}
	png, err := base64.StdEncoding.DecodeString(invite["qr"].(string))
	if err != nil || !strings.HasPrefix(string(png), "\x89PNG\r\n\x1a\n") {
		t.Fatal("invite QR is not a PNG")
	}
	token := strings.Split(invite["invite"].(string), ":")[1]
	client := key.NewNode().Public()
	request := bindingRequest{Operation: "bind", Host: "other", Token: token, Name: "Tablet"}
	if got := host.bind(client.String(), request).Status; got != "wrong_host" {
		t.Fatalf("wrong host: %s", got)
	}
	request.Host = "HOST"
	if got := host.bind(client.String(), request); got.Status != "bound" || got.Base != 47989 || got.Address != "tcTestAddress" {
		t.Fatalf("binding failed: %+v", got)
	}
	if got := host.bind(unbound.String(), request).Status; got != "invalid_invite" {
		t.Fatalf("second device reused the invitation: %s", got)
	}
	if got := host.bind(client.String(), request).Status; got != "bound" {
		t.Fatalf("same device could not recover a lost response: %s", got)
	}
	persisted, err := loadRemoteState(path)
	if err != nil || persisted.Key.Public() != state.Key.Public() || persisted.PSK != state.PSK || persisted.Devices[client.String()].Name != "Tablet" {
		t.Fatalf("restart lost server identity or device: %v", err)
	}
	if err := host.revoke(client.String()); err != nil {
		t.Fatal(err)
	}
	if got := host.bind(client.String(), request).Status; got != "revoked" {
		t.Fatalf("previous invite restored a revoked device: %s", got)
	}
	request.Operation = "status"
	if got := host.bind(client.String(), request).Status; got != "revoked" || len(host.devices()) != 0 {
		t.Fatalf("revoked device remained authorized: %s", got)
	}
}

func TestRemoteBindingOverTailcat(t *testing.T) {
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { listener.Close() })
	reached := make(chan struct{}, 4)
	go func() {
		for {
			conn, err := listener.Accept()
			if err != nil {
				return
			}
			conn.Write([]byte("GameStream"))
			conn.Close()
			reached <- struct{}{}
		}
	}()
	base := listener.Addr().(*net.TCPAddr).Port
	region := integration.RunDERPAndSTUN(t, logger.Discard, "127.0.0.1").Regions[1]
	config := remoteConfig{StatePath: filepath.Join(t.TempDir(), "bindings.json"), HostID: "host", Base: base}
	h, err := startRemoteHostInRegion(config, region)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { h.cancel(); <-h.done })
	invite, err := h.invite()
	if err != nil {
		t.Fatal(err)
	}
	secret := strings.Split(invite["invite"].(string), ":")[1]
	identity := key.NewNode()
	client := &tailcat.Client{Server: h.address, Key: identity, Logf: logger.Discard}
	t.Cleanup(func() { client.Close() })
	ctx, cancel := context.WithTimeout(t.Context(), 15*time.Second)
	defer cancel()
	dial := func(port int) net.Conn {
		t.Helper()
		conn, err := client.DialTCPPort(ctx, uint16(port))
		if err != nil {
			t.Fatal(err)
		}
		conn.SetDeadline(time.Now().Add(3 * time.Second))
		return conn
	}
	send := func(request bindingRequest) bindingReply {
		t.Helper()
		conn := dial(bindingPort)
		defer conn.Close()
		if err := json.NewEncoder(conn).Encode(request); err != nil {
			t.Fatal(err)
		}
		var reply bindingReply
		if err := json.NewDecoder(conn).Decode(&reply); err != nil {
			t.Fatal(err)
		}
		return reply
	}
	checkGameStream := func(want bool) {
		t.Helper()
		conn := dial(base)
		defer conn.Close()
		var data [10]byte
		count, _ := io.ReadFull(conn, data[:])
		if (string(data[:count]) == "GameStream") != want {
			t.Fatalf("GameStream available before/after authorization: got %q, expected authorized=%v", data[:count], want)
		}
	}
	checkGameStream(false)
	if result := send(bindingRequest{Operation: "bind", Host: "host", Token: secret, Name: "Tablet"}); result.Status != "bound" {
		t.Fatalf("bind: %s", result.Status)
	}
	checkGameStream(true)
	if err := h.revoke(identity.Public().String()); err != nil {
		t.Fatal(err)
	}
	if result := send(bindingRequest{Operation: "status", Host: "host"}); result.Status != "revoked" {
		t.Fatalf("status after revocation: %s", result.Status)
	}
	checkGameStream(false)
}

func TestRemoteBindingRejectsExpiredAndUnpersistedInvites(t *testing.T) {
	host := &remoteHost{config: remoteConfig{StatePath: filepath.Join(t.TempDir(), "missing", "bindings.json"), HostID: "host"},
		state: remoteState{Devices: make(map[string]remoteDevice)}, token: "token", expires: time.Now().Add(-time.Minute)}
	peer := key.NewNode().Public()
	request := bindingRequest{Operation: "bind", Host: "host", Token: "token", Name: "Tablet"}
	if host.allow(peer) || host.bind(peer.String(), request).Status != "invalid_invite" {
		t.Fatal("expired invitation was accepted")
	}
	host.expires = time.Now().Add(time.Minute)
	if host.bind(peer.String(), request).Status != "unavailable" || len(host.devices()) != 0 || host.redeemedBy != "" {
		t.Fatal("failed disk write left a binding or consumed the invitation")
	}
}
