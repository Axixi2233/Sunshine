package main

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/tailscale/tailcat"
	"tailscale.com/envknob"
	"tailscale.com/tstest/integration"
	"tailscale.com/types/key"
	"tailscale.com/types/logger"
)

func TestAndroidDeviceBridge(t *testing.T) {
	device := os.Getenv("TAILCAT_SMOKE_DEVICE")
	files := os.Getenv("TAILCAT_SMOKE_FILES")
	if device == "" || files == "" {
		t.Skip("Android device and smoke files were not supplied")
	}
	envknob.SetenvForTest(t, "TS_DEBUG_ALWAYS_USE_DERP", "true")
	ctx, cancel := context.WithTimeout(t.Context(), 45*time.Second)
	defer cancel()
	adb := func(args ...string) string {
		t.Helper()
		out, err := exec.CommandContext(ctx, "adb", append([]string{"-s", device}, args...)...).CombinedOutput()
		if err != nil {
			t.Fatalf("adb %s failed: %v\n%s", args[0], err, out)
		}
		return strings.TrimSpace(string(out))
	}
	tcp, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer tcp.Close()
	base := tcp.Addr().(*net.TCPAddr).Port
	udp, err := net.ListenPacket("udp4", fmt.Sprintf("127.0.0.1:%d", base+9))
	if err != nil {
		t.Fatal(err)
	}
	defer udp.Close()
	go func() {
		for {
			conn, err := tcp.Accept()
			if err != nil {
				return
			}
			go func() {
				defer conn.Close()
				conn.SetDeadline(time.Now().Add(12 * time.Second))
				data, err := io.ReadAll(io.LimitReader(conn, 2048))
				if err == nil {
					conn.Write(data)
				}
			}()
		}
	}()
	go func() {
		buf := make([]byte, 2048)
		for {
			n, addr, err := udp.ReadFrom(buf)
			if err != nil {
				return
			}
			udp.WriteTo(buf[:n], addr)
		}
	}()
	dm := integration.RunDERPAndSTUN(t, logger.Discard, "127.0.0.1")
	relay := dm.Regions[1]
	forwardedPort, err := strconv.Atoi(adb("reverse", "tcp:0", fmt.Sprintf("tcp:%d", relay.Nodes[0].DERPPort)))
	if err != nil || forwardedPort <= 0 {
		t.Fatal("adb did not allocate a reverse test port")
	}
	t.Cleanup(func() {
		exec.Command("adb", "-s", device, "reverse", "--remove", fmt.Sprintf("tcp:%d", forwardedPort)).Run()
	})
	dir := adb("shell", "mktemp -d /data/local/tmp/codex-tailcat-bridge-XXXXXX")
	if !regexp.MustCompile(`^/data/local/tmp/codex-tailcat-bridge-[A-Za-z0-9]+$`).MatchString(dir) {
		t.Fatal("unexpected Android test directory")
	}
	t.Cleanup(func() {
		exec.Command("adb", "-s", device, "shell", "rm -f "+dir+"/libmoonlight-core.so "+dir+"/libtailcat.so "+dir+"/smoke.jar "+dir+"/client.json && rmdir "+dir).Run()
	})
	identity := key.NewNode()
	server := &tailcat.Server{Region: relay, Logf: logger.Discard, AllowClient: func(peer key.NodePublic) bool {
		return peer == identity.Public()
	}}
	ready := make(chan tailcat.Addr, 1)
	done := make(chan error, 1)
	go func() {
		done <- serve(ctx, server, []channel{{"tcp", base}, {"udp", base + 9}}, func(a tailcat.Addr) { ready <- a })
	}()
	var address tailcat.Addr
	select {
	case address = <-ready:
	case err := <-done:
		t.Fatal(err)
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	info, err := tailcat.ParseAddr(address)
	if err != nil {
		t.Fatal(err)
	}
	info.Region[0].Nodes[0].DERPPort = forwardedPort
	info.Region[0].Nodes[0].STUNPort = -1
	config, err := json.Marshal(map[string]any{"address": info.Addr(), "key": identity})
	if err != nil {
		t.Fatal(err)
	}
	configPath := filepath.Join(t.TempDir(), "client.json")
	if err := os.WriteFile(configPath, config, 0600); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"libmoonlight-core.so", "libtailcat.so", "smoke.jar"} {
		adb("push", filepath.Join(files, name), dir+"/"+name)
	}
	adb("push", configPath, dir+"/client.json")
	show := adb("shell", fmt.Sprintf("chmod 444 %s/smoke.jar && chmod 600 %s/client.json && CLASSPATH=%s/smoke.jar LD_LIBRARY_PATH=%s app_process /system/bin com.limelight.nvstream.RemotePlayBridgeSmoke %d %s/client.json %d", dir, dir, dir, dir, base, dir, forwardedPort))
	t.Log(show)
	cancel()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}
