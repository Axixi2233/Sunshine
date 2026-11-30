// Command tailcat-sunshine-host is the experimental Tailcat bridge for GameStream.
package main

import (
	"context"
	"encoding/xml"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"strconv"
	"sync"
	"time"

	"github.com/tailscale/tailcat"
)

type channel struct {
	network string
	port    int
}

// Sunshine recognizes the bridge source for GameStream pairing and WAN policy.
var bridgeSource = net.IPv4(127, 0, 0, 2)

func checkSunshine(ctx context.Context, port int) error {
	dialer := net.Dialer{LocalAddr: &net.TCPAddr{IP: bridgeSource}}
	transport := &http.Transport{DialContext: dialer.DialContext, DisableKeepAlives: true}
	defer transport.CloseIdleConnections()
	client := &http.Client{
		Transport: transport,
		Timeout:   5 * time.Second,
		CheckRedirect: func(*http.Request, []*http.Request) error {
			return http.ErrUseLastResponse
		},
	}
	request, err := http.NewRequestWithContext(ctx, http.MethodGet,
		"http://"+net.JoinHostPort("127.0.0.1", strconv.Itoa(port))+"/serverinfo", nil)
	if err != nil {
		return err
	}
	response, err := client.Do(request)
	if err != nil {
		return fmt.Errorf("contact Sunshine on base port %d: %w", port, err)
	}
	defer response.Body.Close()
	var info struct {
		XMLName xml.Name `xml:"root"`
		Status  int      `xml:"status_code,attr"`
		Enabled int      `xml:"axiTailcatRemotePlay"`
	}
	if response.StatusCode != http.StatusOK || xml.NewDecoder(io.LimitReader(response.Body, 65536)).Decode(&info) != nil ||
		info.Status != 200 || info.Enabled != 1 {
		return errors.New("Sunshine must be running with tailcat_remote_play enabled")
	}
	return nil
}

func channels(base int) ([]channel, error) {
	if base < 1029 || base > 65514 {
		return nil, errors.New("invalid GameStream base port")
	}
	return []channel{{"tcp", base - 5}, {"tcp", base}, {"tcp", base + 21},
		{"udp", base + 9}, {"udp", base + 10}, {"udp", base + 11}, {"udp", base + 12}}, nil
}

func copyTCP(dst, src net.Conn, done *sync.WaitGroup) {
	defer done.Done()
	if _, err := io.Copy(dst, src); err != nil {
		dst.Close()
		src.Close()
		return
	}
	if half, ok := dst.(interface{ CloseWrite() error }); ok {
		half.CloseWrite()
	}
}

// One Read is one datagram. Read past the tunnel limit so oversized packets
// can be dropped instead of having their truncated prefix forwarded.
func copyUDP(dst, src net.Conn, done chan<- struct{}) {
	defer func() { done <- struct{}{} }()
	buf := make([]byte, 65535)
	for {
		n, err := src.Read(buf)
		if err != nil {
			return
		}
		if n <= tailcat.MaxUDPPayload {
			if _, err := dst.Write(buf[:n]); err != nil {
				return
			}
		}
	}
}

func proxy(ctx context.Context, remote net.Conn, ch channel) {
	defer remote.Close()
	dialer := net.Dialer{Timeout: 3 * time.Second}
	// Use the same source address for RTSP and every UDP flow. Sunshine
	// associates media and control with the RTSP peer and negotiated IDs.
	if ch.network == "tcp" {
		dialer.LocalAddr = &net.TCPAddr{IP: bridgeSource}
	} else {
		dialer.LocalAddr = &net.UDPAddr{IP: bridgeSource}
	}
	local, err := dialer.DialContext(ctx, ch.network, net.JoinHostPort("127.0.0.1", strconv.Itoa(ch.port)))
	if err != nil {
		log.Printf("GameStream %s port %d is unavailable", ch.network, ch.port)
		return
	}
	defer local.Close()
	stop := context.AfterFunc(ctx, func() { local.Close(); remote.Close() })
	defer stop()
	if ch.network == "tcp" {
		var done sync.WaitGroup
		done.Add(2)
		go copyTCP(local, remote, &done)
		copyTCP(remote, local, &done)
		done.Wait()
		return
	}
	done := make(chan struct{}, 2)
	go copyUDP(local, remote, done)
	go copyUDP(remote, local, done)
	<-done
	local.Close()
	remote.Close()
	<-done
}

func serve(ctx context.Context, server *tailcat.Server, ports []channel, ready func(tailcat.Addr)) error {
	return serveChannels(ctx, server, ports, ready, proxy)
}

func serveChannels(ctx context.Context, server *tailcat.Server, ports []channel, ready func(tailcat.Addr),
	handle func(context.Context, net.Conn, channel)) error {
	var listeners []net.Listener
	var workers sync.WaitGroup
	defer func() {
		for _, listener := range listeners {
			listener.Close()
		}
		server.Close()
		workers.Wait()
	}()
	startup, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	for _, ch := range ports {
		listener, err := server.Listen(startup, ch.network, ":"+strconv.Itoa(ch.port))
		if err != nil {
			return fmt.Errorf("listen %s/%d: %w", ch.network, ch.port, err)
		}
		listeners = append(listeners, listener)
	}
	for i, listener := range listeners {
		ch := ports[i]
		workers.Go(func() {
			limit := make(chan struct{}, 16)
			var flows sync.WaitGroup
			defer flows.Wait()
			for {
				conn, err := listener.Accept()
				if err != nil {
					return
				}
				select {
				case limit <- struct{}{}:
					flows.Go(func() {
						defer func() { <-limit }()
						handle(ctx, conn, ch)
					})
				default:
					conn.Close()
				}
			}
		})
	}
	ready(server.TailcatAddr())
	<-ctx.Done()
	return nil
}
