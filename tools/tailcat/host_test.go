package main

import (
	"bytes"
	"context"
	"fmt"
	"io"
	"net"
	"net/http"
	"testing"
	"time"

	"github.com/tailscale/tailcat"
	"tailscale.com/tstest/integration"
	"tailscale.com/types/key"
	"tailscale.com/types/logger"
)

func TestCheckSunshine(t *testing.T) {
	for _, body := range []struct {
		name, xml string
		ok        bool
	}{
		{"enabled", `<root status_code="200"><axiTailcatRemotePlay>1</axiTailcatRemotePlay></root>`, true},
		{"disabled", `<root status_code="200"></root>`, false},
		{"invalid", `<broken`, false},
		{"rejected", `<root status_code="403"><axiTailcatRemotePlay>1</axiTailcatRemotePlay></root>`, false},
	} {
		t.Run(body.name, func(t *testing.T) {
			listener, err := net.Listen("tcp4", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			server := &http.Server{Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				ip, _, err := net.SplitHostPort(r.RemoteAddr)
				if err != nil || ip != bridgeSource.String() || r.URL.Path != "/serverinfo" {
					t.Errorf("unexpected bridge request %s from %s", r.URL.Path, r.RemoteAddr)
				}
				fmt.Fprint(w, body.xml)
			})}
			defer server.Close()
			go server.Serve(listener)
			if err := checkSunshine(t.Context(), listener.Addr().(*net.TCPAddr).Port); (err == nil) != body.ok {
				t.Fatalf("checkSunshine reported %v; want success %v", err, body.ok)
			}
		})
	}
}

func TestChannels(t *testing.T) {
	ports, err := channels(47989)
	if err != nil {
		t.Fatal(err)
	}
	want := []channel{{"tcp", 47984}, {"tcp", 47989}, {"tcp", 48010},
		{"udp", 47998}, {"udp", 47999}, {"udp", 48000}, {"udp", 48001}}
	for i := range want {
		if ports[i] != want[i] {
			t.Fatalf("channel %d = %v, want %v", i, ports[i], want[i])
		}
	}
	for _, base := range []int{1028, 65515} {
		if _, err := channels(base); err == nil {
			t.Fatalf("accepted invalid base port %d", base)
		}
	}
}

func TestCopyUDPDoesNotTruncateOrMerge(t *testing.T) {
	leftWriter, leftReader := net.Pipe()
	rightWriter, rightReader := net.Pipe()
	defer leftWriter.Close()
	defer leftReader.Close()
	defer rightWriter.Close()
	defer rightReader.Close()
	for _, conn := range []net.Conn{leftWriter, leftReader, rightWriter, rightReader} {
		conn.SetDeadline(time.Now().Add(3 * time.Second))
	}
	done := make(chan struct{}, 1)
	go copyUDP(rightWriter, leftReader, done)
	go func() {
		defer leftWriter.Close()
		leftWriter.Write(make([]byte, 1233))
		leftWriter.Write([]byte("first"))
		leftWriter.Write([]byte("second"))
	}()
	for _, want := range [][]byte{[]byte("first"), []byte("second")} {
		buf := make([]byte, 2048)
		n, err := rightReader.Read(buf)
		if err != nil || !bytes.Equal(buf[:n], want) {
			t.Fatalf("received %q, %v; want %q", buf[:n], err, want)
		}
	}
	<-done
}

func TestBridgeTCPAndUDP(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { ln.Close() })
	udp, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { udp.Close() })
	go func() {
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		conn.SetDeadline(time.Now().Add(5 * time.Second))
		data, err := io.ReadAll(conn)
		if err == nil {
			conn.Write(data)
		}
	}()
	go func() {
		buf := make([]byte, 2048)
		if n, source, err := udp.ReadFrom(buf); err == nil {
			udp.WriteTo(buf[:n], source)
		}
	}()
	ctx, cancel := context.WithTimeout(t.Context(), 20*time.Second)
	defer cancel()
	dm := integration.RunDERPAndSTUN(t, logger.Discard, "127.0.0.1")
	identity := key.NewNode()
	server := &tailcat.Server{
		Region: dm.Regions[1], Logf: logger.Discard,
		AllowClient: func(peer key.NodePublic) bool { return peer == identity.Public() },
	}
	tcpPort := ln.Addr().(*net.TCPAddr).Port
	udpPort := udp.LocalAddr().(*net.UDPAddr).Port
	ready := make(chan tailcat.Addr, 1)
	done := make(chan error, 1)
	go func() {
		done <- serve(ctx, server, []channel{{"tcp", tcpPort}, {"udp", udpPort}}, func(a tailcat.Addr) { ready <- a })
	}()
	var address tailcat.Addr
	select {
	case address = <-ready:
	case err := <-done:
		t.Fatal(err)
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	client := &tailcat.Client{Server: address, Key: identity, Logf: logger.Discard}
	defer client.Close()
	for _, ch := range []channel{{"tcp", tcpPort}, {"udp", udpPort}} {
		t.Run(ch.network, func(t *testing.T) {
			var conn net.Conn
			var err error
			if ch.network == "tcp" {
				conn, err = client.DialTCPPort(ctx, uint16(ch.port))
			} else {
				conn, err = client.DialUDPPort(ctx, uint16(ch.port))
			}
			if err != nil {
				t.Fatal(err)
			}
			defer conn.Close()
			conn.SetDeadline(time.Now().Add(5 * time.Second))
			want := []byte("game stream channel")
			if _, err := conn.Write(want); err != nil {
				t.Fatal(err)
			}
			var got []byte
			if ch.network == "tcp" {
				if err := conn.(interface{ CloseWrite() error }).CloseWrite(); err != nil {
					t.Fatal(err)
				}
				got, err = io.ReadAll(conn)
			} else {
				buf := make([]byte, 2048)
				var n int
				n, err = conn.Read(buf)
				got = buf[:n]
			}
			if err != nil || !bytes.Equal(got, want) {
				t.Fatalf("received %q, %v; want %q", got, err, want)
			}
		})
	}
	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("bridge did not stop after cancellation")
	}
}
