package main

import (
	"context"
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"

	qrcode "github.com/skip2/go-qrcode"
	"github.com/tailscale/tailcat"
	"tailscale.com/tailcfg"
	"tailscale.com/types/key"
)

const bindingPort = 1 // Reserved only inside the Tailcat tunnel.
const inviteLifetime = 5 * time.Minute

// reportRemotePlay receives only fixed event names and status codes.
var reportRemotePlay = func(string, string) {}

// uncachedDERPMap prevents discovery's cached results from masking a broken URL.
type uncachedDERPMap struct{}

func (uncachedDERPMap) Get(string) ([]byte, string, time.Time, bool) {
	return nil, "", time.Time{}, false
}

func (uncachedDERPMap) Put(string, []byte, string) error {
	return nil
}

// checkDERPMap fetches the proposed map without starting or disturbing a Tailcat session.
func checkDERPMap(ctx context.Context, url string) string {
	ctx, cancel := context.WithTimeout(ctx, 6*time.Second)
	defer cancel()
	dm, err := tailcat.FetchDERPMap(ctx, tailcat.DERPMapURL(url), tailcat.ExpandForServer, uncachedDERPMap{})
	if err != nil {
		if errors.Is(ctx.Err(), context.DeadlineExceeded) {
			return "timeout"
		}
		return "fetch_failed"
	}

	hasRelay := false
	for id, region := range dm.Regions {
		if region == nil {
			continue
		}
		if id <= 0 || region.RegionID != id {
			return "invalid_map"
		}
		for _, node := range region.Nodes {
			if node == nil || node.STUNOnly {
				continue
			}
			host := node.HostName
			if host == "" || (net.ParseIP(host) == nil && strings.ContainsAny(host, " \t\r\n:/\\?#@")) ||
				(node.RegionID != 0 && node.RegionID != id) || node.DERPPort < 0 || node.DERPPort > 65535 || node.InsecureForTests {
				return "invalid_map"
			}
			hasRelay = true
		}
	}
	if !hasRelay {
		return "invalid_map"
	}
	return ""
}

type remoteDevice struct {
	Key     string `json:"key"`
	Name    string `json:"name"`
	Revoked bool   `json:"revoked"`
}

type remoteState struct {
	Key     key.NodePrivate         `json:"key"`
	PSK     tailcat.PresharedKey    `json:"psk"`
	Devices map[string]remoteDevice `json:"devices"`
}

type remoteConfig struct {
	StatePath string `json:"state_path"`
	HostID    string `json:"host_id"`
	Base      int    `json:"base"`
	DERPMap   string `json:"derp_map"`
}

type bindingRequest struct {
	Operation string `json:"op"`
	Host      string `json:"host"`
	Token     string `json:"token"`
	Name      string `json:"name"`
}

type bindingReply struct {
	Status  string `json:"status"`
	Address string `json:"address,omitempty"`
	Base    int    `json:"base,omitempty"`
}

type remoteHost struct {
	config            remoteConfig
	mu                sync.Mutex
	state             remoteState
	address           tailcat.Addr
	token, redeemedBy string
	expires           time.Time
	active            map[string]map[net.Conn]context.CancelFunc
	server            *tailcat.Server
	cancel            context.CancelFunc
	done              chan struct{}
}

func saveRemoteState(path string, state remoteState) error {
	data, err := json.Marshal(state)
	if err != nil {
		return err
	}
	file, err := os.CreateTemp(filepath.Dir(path), ".remote-play-*")
	if err != nil {
		return err
	}
	defer os.Remove(file.Name())
	_, written := file.Write(data)
	synced := file.Sync()
	closed := file.Close()
	if err := errors.Join(written, synced, closed); err != nil {
		return err
	}
	return os.Rename(file.Name(), path)
}

func loadRemoteState(path string) (remoteState, error) {
	var state remoteState
	data, err := os.ReadFile(path)
	if err == nil {
		err = json.Unmarshal(data, &state)
		if err == nil && (state.Key.IsZero() || state.PSK.IsZero() || state.Devices == nil) {
			err = errors.New("invalid remote play identity")
		}
		return state, err
	}
	if !os.IsNotExist(err) {
		return state, err
	}
	state = remoteState{key.NewNode(), tailcat.NewPresharedKey(), make(map[string]remoteDevice)}
	return state, saveRemoteState(path, state)
}

func (h *remoteHost) allow(peer key.NodePublic) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	_, known := h.state.Devices[peer.String()]
	return known || (h.token != "" && h.redeemedBy == "" && time.Now().Before(h.expires))
}

func (h *remoteHost) handle(ctx context.Context, conn net.Conn, ch channel) {
	defer conn.Close()
	key, ok := h.server.PeerKey(conn.RemoteAddr())
	if !ok {
		return
	}
	peer := key.String()
	if ch.port == bindingPort {
		conn.SetDeadline(time.Now().Add(5 * time.Second))
		var request bindingRequest
		if json.NewDecoder(io.LimitReader(conn, 4096)).Decode(&request) == nil {
			json.NewEncoder(conn).Encode(h.bind(peer, request))
		} else {
			reportRemotePlay("binding", "invalid_request")
		}
		return
	}
	h.mu.Lock()
	device, known := h.state.Devices[peer]
	if !known || device.Revoked {
		h.mu.Unlock()
		return
	}
	if h.active[peer] == nil {
		h.active[peer] = make(map[net.Conn]context.CancelFunc)
	}
	// Cancel local forwarding too, including a UDP worker waiting on Sunshine.
	flow, stop := context.WithCancel(ctx)
	h.active[peer][conn] = stop
	defer stop()
	h.mu.Unlock()
	defer func() {
		h.mu.Lock()
		delete(h.active[peer], conn)
		if len(h.active[peer]) == 0 {
			delete(h.active, peer)
		}
		h.mu.Unlock()
	}()
	proxy(flow, conn, ch)
}

func (h *remoteHost) bind(peer string, request bindingRequest) (reply bindingReply) {
	defer func() {
		if request.Operation == "status" {
			reportRemotePlay("authorization", reply.Status)
		} else {
			reportRemotePlay("binding", reply.Status)
		}
	}()
	h.mu.Lock()
	defer h.mu.Unlock()
	if !strings.EqualFold(request.Host, h.config.HostID) {
		return bindingReply{Status: "wrong_host"}
	}
	if request.Operation == "status" {
		if device, ok := h.state.Devices[peer]; ok && !device.Revoked {
			return bindingReply{Status: "bound", Base: h.config.Base}
		}
		return bindingReply{Status: "revoked"}
	}
	if request.Operation != "bind" || h.token == "" ||
		!time.Now().Before(h.expires) || (h.redeemedBy != "" && h.redeemedBy != peer) ||
		subtle.ConstantTimeCompare([]byte(request.Token), []byte(h.token)) != 1 {
		return bindingReply{Status: "invalid_invite"}
	}
	if h.redeemedBy == peer {
		if device := h.state.Devices[peer]; device.Revoked {
			return bindingReply{Status: "revoked"}
		}
	} else {
		name := strings.TrimSpace(request.Name)
		if name == "" || len(name) > 128 {
			return bindingReply{Status: "invalid_device"}
		}
		if err := h.storeDevice(remoteDevice{Key: peer, Name: name}); err != nil {
			return bindingReply{Status: "unavailable"}
		}
		h.redeemedBy = peer
	}
	return bindingReply{Status: "bound", Base: h.config.Base, Address: string(h.address)}
}

// storeDevice changes published permissions only after the disk update succeeds.
// Callers hold h.mu.
func (h *remoteHost) storeDevice(device remoteDevice) error {
	old, existed := h.state.Devices[device.Key]
	h.state.Devices[device.Key] = device
	if err := saveRemoteState(h.config.StatePath, h.state); err != nil {
		if existed {
			h.state.Devices[device.Key] = old
		} else {
			delete(h.state.Devices, device.Key)
		}
		return err
	}
	return nil
}

func (h *remoteHost) invite() (map[string]any, error) {
	var entropy [32]byte
	if _, err := rand.Read(entropy[:]); err != nil {
		return nil, err
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	token := hex.EncodeToString(entropy[:])
	invite := "mpr1:" + token + ":" + string(h.address)
	// A larger custom relay map may exceed QR capacity. Pasting the invite is still possible.
	png, _ := qrcode.Encode(invite, qrcode.Medium, 512)
	h.token, h.redeemedBy, h.expires = token, "", time.Now().Add(inviteLifetime)
	return map[string]any{"status": true, "invite": invite, "qr": base64.StdEncoding.EncodeToString(png),
		"expires_in": int(inviteLifetime.Seconds())}, nil
}

func (h *remoteHost) revoke(peer string) error {
	h.mu.Lock()
	device, ok := h.state.Devices[peer]
	if !ok {
		h.mu.Unlock()
		return errors.New("device not found")
	}
	device.Revoked = true
	if err := h.storeDevice(device); err != nil {
		h.mu.Unlock()
		return err
	}
	for conn, stop := range h.active[peer] {
		stop()
		conn.Close()
	}
	h.mu.Unlock()
	return nil
}

func (h *remoteHost) devices() []remoteDevice {
	h.mu.Lock()
	defer h.mu.Unlock()
	devices := make([]remoteDevice, 0, len(h.state.Devices))
	for _, device := range h.state.Devices {
		if !device.Revoked {
			devices = append(devices, device)
		}
	}
	sort.Slice(devices, func(i, j int) bool { return devices[i].Key < devices[j].Key })
	return devices
}

func startRemoteHost(config remoteConfig) (*remoteHost, error) {
	return startRemoteHostInRegion(config, nil)
}

func startRemoteHostInRegion(config remoteConfig, region *tailcfg.DERPRegion) (*remoteHost, error) {
	ports, err := channels(config.Base)
	if err != nil {
		return nil, err
	}
	if config.HostID == "" || config.StatePath == "" {
		return nil, errors.New("missing Sunshine remote play configuration")
	}
	state, err := loadRemoteState(config.StatePath)
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	host := &remoteHost{config: config, state: state, active: make(map[string]map[net.Conn]context.CancelFunc), cancel: cancel, done: make(chan struct{})}
	host.server = &tailcat.Server{Key: state.Key, PresharedKey: state.PSK, DERPMapURL: config.DERPMap, Region: region,
		AllowClient: host.allow, Logf: func(string, ...any) {}}
	ready := make(chan struct{})
	fail := make(chan error, 1)
	go func() {
		defer close(host.done)
		err := serveChannels(ctx, host.server, append(ports, channel{"tcp", bindingPort}), func(address tailcat.Addr) {
			host.mu.Lock()
			host.address = address
			host.mu.Unlock()
			close(ready)
		}, host.handle)
		fail <- err
	}()
	select {
	case <-ready:
		return host, nil
	case err := <-fail:
		cancel()
		log.Print("Sunshine remote play bridge failed to start")
		return nil, err
	}
}
