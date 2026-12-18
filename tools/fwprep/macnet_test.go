// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"net"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func macNetFixture(t *testing.T, ipv4 map[string]any, v4 []byte) (root, path string) {
	t.Helper()
	home := t.TempDir()
	root = filepath.Join(home, "root")
	path = filepath.Join(root, macSCPrefsRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{"NetworkServices": map[string]any{
		"S1": map[string]any{
			"Interface": map[string]any{"DeviceName": "en0", "Type": "Ethernet"},
			"IPv4":      ipv4,
		},
		"S2": map[string]any{
			"Interface": map[string]any{"DeviceName": "en1"},
			"IPv4":      map[string]any{"ConfigMethod": "DHCP"},
		},
	}}
	b, err := plist.Marshal(doc, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o644); err != nil {
		t.Fatal(err)
	}
	if v4 != nil {
		if err := os.WriteFile(filepath.Join(home, "network-v4"), v4, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(home, "network-dns"), []byte("192.168.1.1\nfe80::1\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	return root, path
}

func readServices(t *testing.T, path string) map[string]any {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{}
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	return doc["NetworkServices"].(map[string]any)
}

// 192.168.1.105/24 via 192.168.1.1 with a default route, after an address without one.
var testV4 = []byte{
	10, 0, 0, 9, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	192, 168, 1, 105, 255, 255, 255, 0, 192, 168, 1, 1, 0, 0, 0, 1,
}

func TestSyncMacEthernet(t *testing.T) {
	root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, testV4)
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	s := readServices(t, path)
	en0 := s["S1"].(map[string]any)
	want := map[string]any{
		"ConfigMethod": "Manual", "Addresses": []any{"192.168.1.105"},
		"SubnetMasks": []any{"255.255.255.0"}, "Router": "192.168.1.1", macAutoIPv4Key: true,
	}
	if !reflect.DeepEqual(en0["IPv4"], want) {
		t.Fatalf("en0 IPv4 = %v", en0["IPv4"])
	}
	if got := en0["DNS"].(map[string]any)["ServerAddresses"]; !reflect.DeepEqual(got, []any{"192.168.1.1"}) {
		t.Fatalf("DNS = %v", got)
	}
	if got := s["S2"].(map[string]any)["IPv4"].(map[string]any)["ConfigMethod"]; got != "DHCP" {
		t.Fatalf("en1 changed: %v", got)
	}

	// The next boot's network replaces an address this function wrote.
	next := append([]byte{}, testV4...)
	next[19] = 42
	if err := os.WriteFile(filepath.Join(filepath.Dir(root), "network-v4"), next, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	if got := readServices(t, path)["S1"].(map[string]any)["IPv4"].(map[string]any)["Addresses"]; !reflect.DeepEqual(got, []any{"192.168.1.42"}) {
		t.Fatalf("not followed: %v", got)
	}
}

func TestSyncMacEthernetKeepsUserManual(t *testing.T) {
	mine := map[string]any{"ConfigMethod": "Manual", "Addresses": []any{"10.1.2.3"}}
	root, path := macNetFixture(t, mine, testV4)
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	if got := readServices(t, path)["S1"].(map[string]any)["IPv4"]; !reflect.DeepEqual(got, mine) {
		t.Fatalf("user's config changed: %v", got)
	}
}

func TestSyncMacEthernetOffline(t *testing.T) {
	root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, nil)
	before, _ := os.ReadFile(path)
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.ReadFile(path); string(after) != string(before) {
		t.Fatal("changed with no network")
	}
}

func TestSyncMacEthernetPrivateDNSClearsAutoDNS(t *testing.T) {
	root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, testV4)
	// Seed an unrelated DNS key to verify it is preserved across add and clear.
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{}
	format, err := plist.Unmarshal(raw, &doc)
	if err != nil {
		t.Fatal(err)
	}
	doc["NetworkServices"].(map[string]any)["S1"].(map[string]any)["DNS"] = map[string]any{
		"SearchDomains": []any{"corp.example"},
	}
	b, err := plist.Marshal(doc, format)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o644); err != nil {
		t.Fatal(err)
	}

	// Boot 1: ordinary DNS servers are installed and tracked.
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	dns := readServices(t, path)["S1"].(map[string]any)["DNS"].(map[string]any)
	if !reflect.DeepEqual(dns["ServerAddresses"], []any{"192.168.1.1"}) {
		t.Fatalf("boot 1 DNS = %v", dns)
	}
	if !reflect.DeepEqual(dns[macAutoDNSKey], []any{"192.168.1.1"}) {
		t.Fatalf("boot 1 auto-dns marker = %v", dns[macAutoDNSKey])
	}

	// Boot 2: Private DNS becomes active (empty network-dns with a valid IPv4 default route).
	if err := os.WriteFile(filepath.Join(filepath.Dir(root), "network-dns"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	dns = readServices(t, path)["S1"].(map[string]any)["DNS"].(map[string]any)
	if _, ok := dns["ServerAddresses"]; ok {
		t.Fatalf("stale auto DNS remained after Private DNS: %v", dns)
	}
	if _, ok := dns[macAutoDNSKey]; ok {
		t.Fatalf("auto-dns marker remained after clear: %v", dns)
	}
	if !reflect.DeepEqual(dns["SearchDomains"], []any{"corp.example"}) {
		t.Fatalf("SearchDomains lost: %v", dns)
	}
}

func TestSyncMacEthernetPreservesCustomDNSOnDHCP(t *testing.T) {
	root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, testV4)
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{}
	format, err := plist.Unmarshal(raw, &doc)
	if err != nil {
		t.Fatal(err)
	}
	custom := []any{"8.8.8.8", "1.1.1.1"}
	doc["NetworkServices"].(map[string]any)["S1"].(map[string]any)["DNS"] = map[string]any{
		"ServerAddresses": custom,
	}
	b, err := plist.Marshal(doc, format)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o644); err != nil {
		t.Fatal(err)
	}

	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	en0 := readServices(t, path)["S1"].(map[string]any)
	if got := en0["IPv4"].(map[string]any)["Addresses"]; !reflect.DeepEqual(got, []any{"192.168.1.105"}) {
		t.Fatalf("IPv4 not updated: %v", got)
	}
	dns := en0["DNS"].(map[string]any)
	if !reflect.DeepEqual(dns["ServerAddresses"], custom) {
		t.Fatalf("custom DHCP DNS overwritten: %v", dns)
	}
	if _, ok := dns[macAutoDNSKey]; ok {
		t.Fatalf("auto-dns marker set on user DNS: %v", dns)
	}

	// Private DNS on a later boot must still leave the user's custom DNS alone.
	if err := os.WriteFile(filepath.Join(filepath.Dir(root), "network-dns"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	if got := readServices(t, path)["S1"].(map[string]any)["DNS"].(map[string]any)["ServerAddresses"]; !reflect.DeepEqual(got, custom) {
		t.Fatalf("custom DNS cleared by Private DNS: %v", got)
	}
}

func TestSyncMacEthernetPreservesUserEditedDNS(t *testing.T) {
	root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, testV4)
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}

	// User edits DNS in macOS after the first automatic boot, leaving macAutoDNSKey behind.
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{}
	format, err := plist.Unmarshal(raw, &doc)
	if err != nil {
		t.Fatal(err)
	}
	edited := []any{"9.9.9.9"}
	doc["NetworkServices"].(map[string]any)["S1"].(map[string]any)["DNS"].(map[string]any)["ServerAddresses"] = edited
	b, err := plist.Marshal(doc, format)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o644); err != nil {
		t.Fatal(err)
	}

	// Next boot has a new Android resolver: must keep the user's edited list and drop our marker.
	if err := os.WriteFile(filepath.Join(filepath.Dir(root), "network-dns"), []byte("10.0.0.1\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	dns := readServices(t, path)["S1"].(map[string]any)["DNS"].(map[string]any)
	if !reflect.DeepEqual(dns["ServerAddresses"], edited) {
		t.Fatalf("user-edited DNS overwritten: %v", dns)
	}
	if _, ok := dns[macAutoDNSKey]; ok {
		t.Fatalf("stale auto-dns marker not removed: %v", dns)
	}

	// Later boot with Private DNS (empty network-dns) must also keep the user's list.
	if err := os.WriteFile(filepath.Join(filepath.Dir(root), "network-dns"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	if got := readServices(t, path)["S1"].(map[string]any)["DNS"].(map[string]any)["ServerAddresses"]; !reflect.DeepEqual(got, edited) {
		t.Fatalf("user-edited DNS cleared by Private DNS: %v", got)
	}
}

func TestSyncMacEthernetSkipsUnconfiguredIPv4(t *testing.T) {
	home := t.TempDir()
	root := filepath.Join(home, "root")
	path := filepath.Join(root, macSCPrefsRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	doc := map[string]any{"NetworkServices": map[string]any{
		"S1": map[string]any{
			"Interface": map[string]any{"DeviceName": "en0", "Type": "Ethernet"},
		},
		"S2": map[string]any{
			"Interface": map[string]any{"DeviceName": "en0", "Type": "Ethernet"},
			"IPv4":      map[string]any{},
		},
		"S3": map[string]any{
			"Interface": map[string]any{"DeviceName": "en0", "Type": "Ethernet"},
			"IPv4":      map[string]any{"ConfigMethod": "Off"},
		},
	}}
	b, err := plist.Marshal(doc, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(home, "network-v4"), testV4, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(home, "network-dns"), []byte("192.168.1.1\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	before, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := syncMacEthernet(root); err != nil {
		t.Fatal(err)
	}
	after, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if string(after) != string(before) {
		t.Fatalf("unconfigured en0 services modified:\n%s", after)
	}
}

func TestSyncMacEthernetSelectsActiveSource(t *testing.T) {
	// Two default-marked IPv4 records on the same link; the second is the active outbound source.
	multiV4 := []byte{
		10, 10, 0, 2, 255, 255, 0, 0, 10, 10, 0, 1, 0, 0, 0, 1,
		192, 168, 1, 105, 255, 255, 255, 0, 192, 168, 1, 1, 0, 0, 0, 1,
	}
	root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, multiV4)
	if err := syncMacEthernetWithSource(root, func() net.IP { return net.IPv4(192, 168, 1, 105) }); err != nil {
		t.Fatal(err)
	}
	want := map[string]any{
		"ConfigMethod": "Manual",
		"Addresses":    []any{"192.168.1.105"},
		"SubnetMasks":  []any{"255.255.255.0"},
		"Router":       "192.168.1.1",
		macAutoIPv4Key: true,
	}
	if got := readServices(t, path)["S1"].(map[string]any)["IPv4"]; !reflect.DeepEqual(got, want) {
		t.Fatalf("active source not selected: got %v, want %v", got, want)
	}

	// If the outbound probe does not match any record, fall back to the first default-marked record.
	if err := syncMacEthernetWithSource(root, func() net.IP { return nil }); err != nil {
		t.Fatal(err)
	}
	wantFallback := map[string]any{
		"ConfigMethod": "Manual",
		"Addresses":    []any{"10.10.0.2"},
		"SubnetMasks":  []any{"255.255.0.0"},
		"Router":       "10.10.0.1",
		macAutoIPv4Key: true,
	}
	if got := readServices(t, path)["S1"].(map[string]any)["IPv4"]; !reflect.DeepEqual(got, wantFallback) {
		t.Fatalf("fallback not selected: got %v, want %v", got, wantFallback)
	}
}

func TestReadMacIPv4PublishedFlags(t *testing.T) {
	for _, tc := range []struct {
		name        string
		flags       uint32
		wantDefault bool
	}{
		{"legacy-default", 1, true},
		{"legacy-no-default", 0, false},
		{"wifi-metadata-default", 0x0727, true},
		{"vpn-metadata-without-default", 0x0864, false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			record := append([]byte(nil), testV4[16:]...)
			binary.BigEndian.PutUint32(record[12:16], tc.flags)
			root, path := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, record)
			before, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			got, err := readMacIPv4(filepath.Dir(root), nil)
			if err != nil {
				t.Fatal(err)
			}
			if (got != nil) != tc.wantDefault {
				t.Fatalf("route flags %#x: accepted=%t, want=%t", tc.flags, got != nil, tc.wantDefault)
			}
			if err := syncMacEthernetWithSource(root, nil); err != nil {
				t.Fatal(err)
			}
			if !tc.wantDefault {
				if after, err := os.ReadFile(path); err != nil || string(after) != string(before) {
					t.Fatal("metadata-only route changed macOS preferences")
				}
			} else if got := readServices(t, path)["S1"].(map[string]any)["IPv4"].(map[string]any)["Addresses"]; !reflect.DeepEqual(got, []any{"192.168.1.105"}) {
				t.Fatalf("default metadata address not installed: %v", got)
			}
		})
	}
}

func TestReadMacIPv4SkipsMetadataOnlyBeforeDefault(t *testing.T) {
	records := append([]byte(nil), testV4...)
	binary.BigEndian.PutUint32(records[12:16], 0x0864)
	binary.BigEndian.PutUint32(records[28:32], 0x0727)
	root, _ := macNetFixture(t, map[string]any{"ConfigMethod": "DHCP"}, records)
	got, err := readMacIPv4(filepath.Dir(root), func() net.IP { return net.IPv4(10, 0, 0, 9) })
	if err != nil {
		t.Fatal(err)
	}
	if got == nil || !got.addr.Equal(net.IPv4(192, 168, 1, 105)) {
		t.Fatalf("metadata-only candidate displaced the published default: %#v", got)
	}
}
