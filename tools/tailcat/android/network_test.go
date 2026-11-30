package main

import "testing"

func TestParseAndroidNetwork(t *testing.T) {
	got, err := parseAndroidNetwork(`{"name":"wlan0","addresses":["192.0.2.3/24","2001:db8::9/64"]}`)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 1 || got[0].Name != "wlan0" || !got[0].IsUp() || got[0].IsLoopback() {
		t.Fatalf("unexpected Android interface: %+v", got)
	}
	addrs, err := got[0].Addrs()
	if err != nil || len(addrs) != 2 || addrs[0].String() != "192.0.2.3/24" || addrs[1].String() != "2001:db8::9/64" {
		t.Fatalf("Android host addresses should preserve prefix lengths: %v, %v", addrs, err)
	}
}

func TestParseAndroidNetworkWithoutDefaultNetwork(t *testing.T) {
	got, err := parseAndroidNetwork("{}")
	if err != nil || len(got) != 0 {
		t.Fatalf("expected an empty interface snapshot: %v, %v", got, err)
	}
}

func TestParseAndroidNetworkRejectsInvalidSnapshots(t *testing.T) {
	for _, input := range []string{
		`{`,
		`{"addresses":["192.0.2.3/24"]}`,
		`{"name":"wlan0","addresses":["192.0.2.3"]}`,
		`{"name":"interface_name_too_long"}`,
	} {
		if _, err := parseAndroidNetwork(input); err == nil {
			t.Errorf("accepted invalid Android network snapshot %q", input)
		}
	}
}
