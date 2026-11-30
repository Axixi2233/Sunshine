package main

import "C"

import (
	"encoding/json"
	"errors"
	"net"
	"net/netip"
	"slices"
	"sync"
	"sync/atomic"

	"tailscale.com/net/netmon"
)

// The snapshot holds the app's Android default network as reported by LinkProperties.
var androidInterfaces atomic.Value
var registerAndroidInterfaces sync.Once

func parseAndroidNetwork(snapshot string) ([]netmon.Interface, error) {
	var link struct {
		Name      string   `json:"name"`
		Addresses []string `json:"addresses"`
	}
	if err := json.Unmarshal([]byte(snapshot), &link); err != nil {
		return nil, err
	}
	if link.Name == "" && len(link.Addresses) == 0 {
		return nil, nil // Android has no default network.
	}
	if link.Name == "" || len(link.Name) > 15 || len(link.Addresses) > 32 {
		return nil, errors.New("invalid Android network snapshot")
	}
	addrs := make([]net.Addr, 0, len(link.Addresses))
	for _, address := range link.Addresses {
		prefix, err := netip.ParsePrefix(address)
		if err != nil {
			return nil, err
		}
		ip := prefix.Addr()
		addrs = append(addrs, &net.IPNet{IP: ip.AsSlice(), Mask: net.CIDRMask(prefix.Bits(), ip.BitLen())})
	}
	return []netmon.Interface{{
		Interface: &net.Interface{Name: link.Name, Flags: net.FlagUp | net.FlagRunning},
		AltAddrs:  addrs,
	}}, nil
}

// tc_set_android_network updates the Android interface getter before or during a client session.
//
//export tc_set_android_network
func tc_set_android_network(snapshot *C.char) C.int {
	if snapshot == nil {
		return 1
	}
	interfaces, err := parseAndroidNetwork(C.GoString(snapshot))
	if err != nil {
		return 1
	}
	androidInterfaces.Store(interfaces)
	registerAndroidInterfaces.Do(func() {
		netmon.RegisterInterfaceGetter(func() ([]netmon.Interface, error) {
			return slices.Clone(androidInterfaces.Load().([]netmon.Interface)), nil
		})
	})
	return 0
}
