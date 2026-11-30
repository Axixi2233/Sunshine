//go:build windows

package main

/*
#include <stdlib.h>
*/
import "C"

import (
	"encoding/json"
	"sync"
)

var managedBridge struct {
	sync.Mutex
	host *remoteHost
}

// tc_manage_sunshine accepts JSON only through Sunshine's local configuration process.
//
//export tc_manage_sunshine
func tc_manage_sunshine(input *C.char) *C.char {
	managedBridge.Lock()
	defer managedBridge.Unlock()
	var request struct {
		remoteConfig
		Action string `json:"action"`
		Peer   string `json:"peer"`
	}
	output := map[string]any{"status": false, "error": "unavailable"}
	if json.Unmarshal([]byte(C.GoString(input)), &request) != nil {
		return encodeAdmin(output)
	}
	if request.Action == "stop" {
		if h := managedBridge.host; h != nil {
			h.cancel()
			<-h.done
			managedBridge.host = nil
		}
		return encodeAdmin(map[string]bool{"status": true})
	}
	h := managedBridge.host
	if h == nil {
		var err error
		h, err = startRemoteHost(request.remoteConfig)
		if err != nil {
			return encodeAdmin(output)
		}
		managedBridge.host = h
	}
	switch request.Action {
	case "invite":
		if invitation, err := h.invite(); err == nil {
			output = invitation
		}
	case "revoke":
		output = map[string]any{"status": h.revoke(request.Peer) == nil}
	case "start", "list":
		output = map[string]any{"status": true, "devices": h.devices()}
	}
	return encodeAdmin(output)
}

func encodeAdmin(output any) *C.char {
	data, _ := json.Marshal(output)
	return C.CString(string(data))
}
