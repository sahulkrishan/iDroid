// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestSyncWifiServiceMissingFile(t *testing.T) {
	if err := syncWifiService(t.TempDir(), true); err != nil {
		t.Fatalf("missing preferences.plist should be a no-op: %v", err)
	}
}

func TestJobKeepsDNSWithInvalidWifiPreferences(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
	prefs := filepath.Join(root, scPrefsRelPath)
	daemon := filepath.Join(root, "usr/libexec/idroid-dns")
	for _, path := range []string{cache, prefs, daemon} {
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	mdns := map[string]any{"MachServices": map[string]any{"com.apple.dnssd.service": true}}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{mdnsJobKey: mdns}}); err != nil {
		t.Fatal(err)
	}
	// First boot has no preferences. Install the DNS bridge on the next boot,
	// when the launchd cache is already current and only ensureOwnJobs updates it.
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(daemon, nil, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(prefs, []byte("bplist00"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err == nil {
		t.Fatal("expected an error for a truncated plist")
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	if doc["LaunchDaemons"].(map[string]any)[dnsJobKey] == nil {
		t.Fatal("invalid Wi-Fi preferences prevented DNS registration")
	}
	if got, err := os.ReadFile(prefs); err != nil || string(got) != "bplist00" {
		t.Fatal("invalid Wi-Fi preferences were overwritten")
	}
}

func TestSyncWifiServiceAddIdempotentAndRemove(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, scPrefsRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	const existingID = "18F9EAB2-7470-4BC1-9C82-A6EB47982190"
	const setID = "F9010AE2-1709-456F-BAF5-E721C802085C"
	initial := map[string]any{
		"CurrentSet": "/Sets/" + setID,
		"NetworkServices": map[string]any{
			existingID: map[string]any{
				"IPv4": map[string]any{"ConfigMethod": "DHCP"},
				"Interface": map[string]any{
					"DeviceName":      "en0",
					"Hardware":        "AirPort",
					"Type":            "Ethernet",
					"UserDefinedName": "Wi-Fi",
				},
				"UserDefinedName": "Wi-Fi",
			},
		},
		"Sets": map[string]any{
			setID: map[string]any{
				"Network": map[string]any{
					"Global": map[string]any{
						"IPv4": map[string]any{
							"ServiceOrder": []any{existingID},
						},
					},
					"Service": map[string]any{
						existingID: map[string]any{"__LINK__": "/NetworkServices/" + existingID},
					},
				},
			},
		},
	}
	if err := writePlist(path, initial); err != nil {
		t.Fatal(err)
	}

	if err := syncWifiService(root, true); err != nil {
		t.Fatalf("enable failed: %v", err)
	}
	readDoc := func() map[string]any {
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		doc := map[string]any{}
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return doc
	}
	doc := readDoc()
	services := doc["NetworkServices"].(map[string]any)
	svc, ok := services[wifiServiceID].(map[string]any)
	if !ok {
		t.Fatalf("missing NetworkServices/%s", wifiServiceID)
	}
	iface := svc["Interface"].(map[string]any)
	if iface["DeviceName"] != "en0" || iface["Hardware"] != "AirPort" || iface["Type"] != "Ethernet" {
		t.Fatalf("unexpected Interface: %#v", iface)
	}
	netMap := doc["Sets"].(map[string]any)[setID].(map[string]any)["Network"].(map[string]any)
	link := netMap["Service"].(map[string]any)[wifiServiceID].(map[string]any)
	if link["__LINK__"] != "/NetworkServices/"+wifiServiceID {
		t.Fatalf("unexpected link: %#v", link)
	}
	order := netMap["Global"].(map[string]any)["IPv4"].(map[string]any)["ServiceOrder"].([]any)
	wantOrder := []any{wifiServiceID, existingID}
	if !reflect.DeepEqual(order, wantOrder) {
		t.Fatalf("ServiceOrder = %#v, want %#v", order, wantOrder)
	}

	// Second call is a no-op.
	st1, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatalf("second enable failed: %v", err)
	}
	st2, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if !st1.ModTime().Equal(st2.ModTime()) {
		t.Fatalf("expected idempotent no-op without rewrite")
	}

	// Between boots iOS can store more than the initial interface dictionary.
	svc["DNS"] = map[string]any{"SearchDomains": []any{"example.invalid"}}
	svc["Proxies"] = map[string]any{"ExceptionsList": []any{"example.invalid"}}
	svc["UserDefinedName"] = "My link"
	iface["UserDefinedName"] = "My interface"
	iface["Hardware"] = "Ethernet"
	if err := writePlist(path, doc); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(path, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatal(err)
	}
	if st, err := os.Stat(path); err != nil || st.Mode().Perm() != 0o600 {
		t.Fatal("refresh changed the permissions of preferences.plist")
	}
	iface["Hardware"] = "AirPort"
	got := readDoc()["NetworkServices"].(map[string]any)[wifiServiceID]
	if !reflect.DeepEqual(got, svc) {
		t.Fatalf("service after refresh = %#v, want %#v", got, svc)
	}

	// Removal restores the original service set and order.
	if err := syncWifiService(root, false); err != nil {
		t.Fatalf("remove failed: %v", err)
	}
	doc = readDoc()
	if _, exists := doc["NetworkServices"].(map[string]any)[wifiServiceID]; exists {
		t.Fatalf("NetworkServices/%s not removed", wifiServiceID)
	}
	netMap = doc["Sets"].(map[string]any)[setID].(map[string]any)["Network"].(map[string]any)
	if _, exists := netMap["Service"].(map[string]any)[wifiServiceID]; exists {
		t.Fatalf("Service/%s not removed", wifiServiceID)
	}
	order = netMap["Global"].(map[string]any)["IPv4"].(map[string]any)["ServiceOrder"].([]any)
	if !reflect.DeepEqual(order, []any{existingID}) {
		t.Fatalf("ServiceOrder after remove = %#v, want [%s]", order, existingID)
	}
}

func TestSyncWifiServiceMirrorsPrimaryProxy(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, scPrefsRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	const existingID = "E40D1108-3E5F-47E8-B96A-BCFCB75DAF61"
	const setID = "E1FC4270-9AAB-4A24-91C3-8A29BE0824D2"
	proxy := map[string]any{
		"HTTPEnable":  uint64(1),
		"HTTPProxy":   "192.0.2.10",
		"HTTPPort":    uint64(8089),
		"HTTPSEnable": uint64(1),
		"HTTPSProxy":  "192.0.2.10",
		"HTTPSPort":   uint64(8089),
	}
	initial := map[string]any{
		"CurrentSet": "/Sets/" + setID,
		"NetworkServices": map[string]any{
			existingID: map[string]any{
				"Interface": map[string]any{"DeviceName": "en0", "Hardware": "AirPort", "Type": "Ethernet"},
				"Proxies":   proxy,
			},
		},
		"Sets": map[string]any{
			setID: map[string]any{
				"Network": map[string]any{
					"Global":  map[string]any{"IPv4": map[string]any{"ServiceOrder": []any{existingID}}},
					"Service": map[string]any{existingID: map[string]any{"__LINK__": "/NetworkServices/" + existingID}},
				},
			},
		},
	}
	if err := writePlist(path, initial); err != nil {
		t.Fatal(err)
	}
	readDoc := func() map[string]any {
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		doc := map[string]any{}
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return doc
	}

	if err := syncWifiService(root, true); err != nil {
		t.Fatalf("enable failed: %v", err)
	}
	doc := readDoc()
	services := doc["NetworkServices"].(map[string]any)
	dev := services[wifiServiceID].(map[string]any)
	existing := services[existingID].(map[string]any)
	if !reflect.DeepEqual(dev["Proxies"], existing["Proxies"]) {
		t.Fatalf("dev proxies = %#v, want %#v", dev["Proxies"], existing["Proxies"])
	}
	order := doc["Sets"].(map[string]any)[setID].(map[string]any)["Network"].(map[string]any)["Global"].(map[string]any)["IPv4"].(map[string]any)["ServiceOrder"].([]any)
	if !reflect.DeepEqual(order, []any{wifiServiceID, existingID}) {
		t.Fatalf("ServiceOrder = %#v", order)
	}

	// Settings writes to the real Wi-Fi service, so its new value must replace
	// a stale value on dev.idroid.en0.
	dev["Proxies"].(map[string]any)["HTTPProxy"] = "127.0.0.1"
	existing["Proxies"].(map[string]any)["HTTPProxy"] = "192.0.2.20"
	if err := writePlist(path, doc); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatal(err)
	}
	doc = readDoc()
	dev = doc["NetworkServices"].(map[string]any)[wifiServiceID].(map[string]any)
	if got := dev["Proxies"].(map[string]any)["HTTPProxy"]; got != "192.0.2.20" {
		t.Fatalf("proxy did not mirror real service: %v", got)
	}

	// Clearing the proxy leaves a disabled Proxies dictionary on the real
	// service; iDroid's service must mirror that instead of keeping the proxy.
	existing = doc["NetworkServices"].(map[string]any)[existingID].(map[string]any)
	existing["Proxies"] = map[string]any{"ExceptionsList": []any{"*.local"}, "FTPPassive": uint64(1)}
	if err := writePlist(path, doc); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatal(err)
	}
	doc = readDoc()
	dev = doc["NetworkServices"].(map[string]any)[wifiServiceID].(map[string]any)
	gotProxies := dev["Proxies"].(map[string]any)
	if _, enabled := gotProxies["HTTPEnable"]; enabled {
		t.Fatalf("disabled proxy stayed enabled: %#v", gotProxies)
	}
	if gotProxies["FTPPassive"] != uint64(1) {
		t.Fatalf("disabled proxy dict did not mirror: %#v", gotProxies)
	}
}

func TestSyncWifiServiceSkipsMissingAndNonEn0Services(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, scPrefsRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	const (
		otherID = "B9E1B4B0-1A2B-4C3D-8E4F-111111111111"
		en0ID   = "C0E2B5C1-2B3C-4D4E-9F50-222222222222"
		setID   = "D1F3C6D2-3C4D-4E5F-A061-333333333333"
		missing = "00000000-0000-0000-0000-000000000000"
	)
	initial := map[string]any{
		"CurrentSet": "/Sets/" + setID,
		"NetworkServices": map[string]any{
			otherID: map[string]any{
				"Interface": map[string]any{"DeviceName": "en1", "Hardware": "AirPort", "Type": "Ethernet"},
				"Proxies":   map[string]any{"HTTPEnable": uint64(1), "HTTPProxy": "192.0.2.30", "HTTPPort": uint64(8089)},
			},
			en0ID: map[string]any{
				"Interface": map[string]any{"DeviceName": "en0", "Hardware": "AirPort", "Type": "Ethernet"},
				"Proxies":   map[string]any{"HTTPEnable": uint64(1), "HTTPProxy": "192.0.2.40", "HTTPPort": uint64(8089)},
			},
		},
		"Sets": map[string]any{
			setID: map[string]any{
				"Network": map[string]any{
					"Global": map[string]any{
						"IPv4": map[string]any{"ServiceOrder": []any{missing, otherID, en0ID}},
					},
					"Service": map[string]any{
						otherID: map[string]any{"__LINK__": "/NetworkServices/" + otherID},
						en0ID:   map[string]any{"__LINK__": "/NetworkServices/" + en0ID},
					},
				},
			},
		},
	}
	if err := writePlist(path, initial); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{}
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	dev := doc["NetworkServices"].(map[string]any)[wifiServiceID].(map[string]any)
	got := dev["Proxies"].(map[string]any)["HTTPProxy"]
	if got != "192.0.2.40" {
		t.Fatalf("mirrored proxy = %v, want en0 service proxy 192.0.2.40", got)
	}
	order := doc["Sets"].(map[string]any)[setID].(map[string]any)["Network"].(map[string]any)["Global"].(map[string]any)["IPv4"].(map[string]any)["ServiceOrder"].([]any)
	want := []any{wifiServiceID, missing, otherID, en0ID}
	if !reflect.DeepEqual(order, want) {
		t.Fatalf("ServiceOrder = %#v, want %#v", order, want)
	}
}
