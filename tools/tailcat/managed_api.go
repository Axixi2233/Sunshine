//go:build windows

package main

/*
#include <stdlib.h>
typedef void (*sunshine_diagnostic_fn)(const char *, const char *);
static inline void sunshine_report_diagnostic(sunshine_diagnostic_fn callback, const char *stage, const char *result) {
	callback(stage, result);
}
*/
import "C"

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"sync"
	"unsafe"

	qrcode "github.com/skip2/go-qrcode"
)

var sunshineDiagnostics struct {
	sync.RWMutex
	callback C.sunshine_diagnostic_fn
}

func init() {
	reportRemotePlay = func(stage, result string) {
		sunshineDiagnostics.RLock()
		callback := sunshineDiagnostics.callback
		sunshineDiagnostics.RUnlock()
		if callback == nil {
			return
		}
		name, outcome := C.CString(stage), C.CString(result)
		defer C.free(unsafe.Pointer(name))
		defer C.free(unsafe.Pointer(outcome))
		C.sunshine_report_diagnostic(callback, name, outcome)
	}
}

// tc_set_sunshine_diagnostics connects the bridge to StarCore's existing log sink.
//
//export tc_set_sunshine_diagnostics
func tc_set_sunshine_diagnostics(callback C.sunshine_diagnostic_fn) {
	sunshineDiagnostics.Lock()
	sunshineDiagnostics.callback = callback
	sunshineDiagnostics.Unlock()
}

var managedBridge struct {
	sync.Mutex
	host *remoteHost
}

// tc_manage_sunshine accepts JSON only through Sunshine's local configuration process.
//
//export tc_manage_sunshine
func tc_manage_sunshine(input *C.char) *C.char {
	var request struct {
		remoteConfig
		Action string `json:"action"`
		Peer   string `json:"peer"`
		Text   string `json:"text"`
	}
	output := map[string]any{"status": false, "error": "unavailable"}
	if json.Unmarshal([]byte(C.GoString(input)), &request) != nil {
		return encodeAdmin(output)
	}
	if request.Action == "check_derp_map" {
		if problem := checkDERPMap(context.Background(), request.DERPMap); problem != "" {
			return encodeAdmin(map[string]any{"status": false, "error": problem})
		}
		return encodeAdmin(map[string]bool{"status": true})
	}
	if request.Action == "encode_qr" {
		if len(request.Text) == 0 || len(request.Text) > 512 {
			return encodeAdmin(output)
		}
		png, err := qrcode.Encode(request.Text, qrcode.Medium, 512)
		if err != nil {
			return encodeAdmin(output)
		}
		return encodeAdmin(map[string]any{"status": true, "qr": base64.StdEncoding.EncodeToString(png)})
	}

	managedBridge.Lock()
	defer managedBridge.Unlock()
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
