// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"sync"
	"testing"
)

// Builds a synthetic device tree with placeholder properties so we can verify every
// syscfg-filled identity property end to end for iPhone, iPad, and Mac.
func identityTestTree(model string) *dtNode {
	placeholder := func(name string) dtProp {
		return dtProp{name: name, placeholder: true}
	}
	return &dtNode{
		props: []dtProp{
			{name: "name", value: []byte("device-tree\x00")},
			{name: "model", value: []byte(model + "\x00")},
			placeholder("serial-number"),
			placeholder("mlb-serial-number"),
		},
		children: []*dtNode{
			{
				props: []dtProp{
					{name: "name", value: []byte("chosen\x00")},
					placeholder("unique-chip-id"),
					placeholder("mac-address-wifi0"),
					placeholder("mac-address-bluetooth0"),
					placeholder("mac-address-ethernet0"),
					placeholder("local-mac-address"),
				},
			},
		},
	}
}

func findRegNode(n *regNode, name string) *regNode {
	if n.name == name {
		return n
	}
	for _, c := range n.children {
		if r := findRegNode(c, name); r != nil {
			return r
		}
	}
	return nil
}

func TestDeviceIdentityUniqueAndPersistent(t *testing.T) {
	rootA := t.TempDir()
	rootB := t.TempDir()

	idA1, err := ensureDeviceIdentity(rootA)
	if err != nil {
		t.Fatalf("ensureDeviceIdentity(A): %v", err)
	}
	idA2, err := ensureDeviceIdentity(rootA)
	if err != nil {
		t.Fatalf("ensureDeviceIdentity(A second): %v", err)
	}
	if *idA1 != *idA2 {
		t.Fatalf("identity did not persist across calls: %+v vs %+v", *idA1, *idA2)
	}

	idB, err := ensureDeviceIdentity(rootB)
	if err != nil {
		t.Fatalf("ensureDeviceIdentity(B): %v", err)
	}
	if idA1.Serial == idB.Serial || idA1.MLB == idB.MLB || idA1.UUID == idB.UUID ||
		idA1.ECID == idB.ECID || idA1.MacWifi == idB.MacWifi {
		t.Fatalf("two installations produced colliding identity: A=%+v B=%+v", *idA1, *idB)
	}

	// Format & validity invariants.
	for _, id := range []*deviceIdentity{idA1, idB} {
		if len(id.Serial) != 12 {
			t.Errorf("serial length = %d, want 12 (%q)", len(id.Serial), id.Serial)
		}
		if len(id.MLB) != 17 {
			t.Errorf("mlb length = %d, want 17 (%q)", len(id.MLB), id.MLB)
		}
		if len(id.UUID) != 36 || id.UUID[14] != '4' {
			t.Errorf("uuid is not RFC 4122 v4: %q", id.UUID)
		}
		switch id.UUID[19] {
		case '8', '9', 'A', 'B':
		default:
			t.Errorf("uuid variant nibble invalid: %q", id.UUID)
		}
		if id.ECID == 0 {
			t.Error("ecid is zero")
		}
		for name, mac := range map[string][6]byte{
			"wifi": id.MacWifi, "bt": id.MacBT, "eth": id.MacEth,
		} {
			if (mac[0] & 0x03) != 0x02 {
				t.Errorf("%s MAC %s is not LAA unicast", name, formatMAC(mac))
			}
		}
		if id.MacWifi == id.MacBT || id.MacWifi == id.MacEth || id.MacBT == id.MacEth {
			t.Errorf("MACs are not distinct: wifi=%s bt=%s eth=%s",
				formatMAC(id.MacWifi), formatMAC(id.MacBT), formatMAC(id.MacEth))
		}
	}

	// Round-trip marshal/parse check.
	parsed, err := parseDeviceIdentity(idA1.marshal())
	if err != nil {
		t.Fatalf("parseDeviceIdentity round-trip: %v", err)
	}
	if *parsed != *idA1 {
		t.Fatalf("round-trip mismatch: got %+v want %+v", *parsed, *idA1)
	}
}

func TestDeviceIdentityAppliedToRegistries(t *testing.T) {
	root := t.TempDir()
	devID, err := ensureDeviceIdentity(root)
	if err != nil {
		t.Fatal(err)
	}

	checkReg := func(t *testing.T, reg *regNode) {
		t.Helper()
		var platform *regNode
		for _, c := range reg.children {
			if c.class == "AppleARMPE" {
				platform = c
				break
			}
		}
		if platform == nil {
			t.Fatal("missing AppleARMPE platform node")
		}
		if v, _ := platform.props.get("IOPlatformSerialNumber"); v != vStr(devID.Serial) {
			t.Errorf("IOPlatformSerialNumber = %v, want %q", v, devID.Serial)
		}
		if v, _ := platform.props.get("IOPlatformUUID"); v != vStr(devID.UUID) {
			t.Errorf("IOPlatformUUID = %v, want %q", v, devID.UUID)
		}
		dtRoot := findRegNode(reg, "device-tree")
		if dtRoot == nil {
			t.Fatal("missing device-tree node")
		}
		if v, _ := dtRoot.props.get("serial-number"); !bytes.Equal([]byte(v.(vData)), append([]byte(devID.Serial), 0)) {
			t.Errorf("serial-number = %q, want %q", v, devID.Serial)
		}
		if v, _ := dtRoot.props.get("mlb-serial-number"); !bytes.Equal([]byte(v.(vData)), append([]byte(devID.MLB), 0)) {
			t.Errorf("mlb-serial-number = %q, want %q", v, devID.MLB)
		}
		chosen := findRegNode(dtRoot, "chosen")
		if chosen == nil {
			t.Fatal("missing chosen node")
		}
		if v, _ := chosen.props.get("unique-chip-id"); !bytes.Equal([]byte(v.(vData)), u64(devID.ECID)) {
			t.Errorf("unique-chip-id = %x, want %x", v, u64(devID.ECID))
		}
		if v, _ := chosen.props.get("mac-address-wifi0"); !bytes.Equal([]byte(v.(vData)), devID.MacWifi[:]) {
			t.Errorf("mac-address-wifi0 = %x, want %x", v, devID.MacWifi)
		}
		if v, _ := chosen.props.get("mac-address-bluetooth0"); !bytes.Equal([]byte(v.(vData)), devID.MacBT[:]) {
			t.Errorf("mac-address-bluetooth0 = %x, want %x", v, devID.MacBT)
		}
		if v, _ := chosen.props.get("mac-address-ethernet0"); !bytes.Equal([]byte(v.(vData)), devID.MacEth[:]) {
			t.Errorf("mac-address-ethernet0 = %x, want %x", v, devID.MacEth)
		}
		if v, _ := chosen.props.get("local-mac-address"); !bytes.Equal([]byte(v.(vData)), devID.MacWifi[:]) {
			t.Errorf("local-mac-address = %x, want %x", v, devID.MacWifi)
		}
	}

	t.Run("iPhone", func(t *testing.T) {
		checkReg(t, buildRegistryWithIdentity(identityTestTree("iPhone14,7"), false, devID))
	})
	t.Run("iPad", func(t *testing.T) {
		checkReg(t, buildRegistryWithIdentity(identityTestTree("iPad14,1"), false, devID))
	})
	t.Run("macOS", func(t *testing.T) {
		checkReg(t, buildMacRegistryWithIdentity(identityTestTree("MacBookAir10,1"), devID))
	})
}

func TestIPadDefaultPlatformSerialMatchesDeviceTree(t *testing.T) {
	reg := buildRegistry(identityTestTree("iPad14,1"), false)
	platform := reg.children[0]
	if v, _ := platform.props.get("IOPlatformSerialNumber"); v != vStr("F2LXJ0NN0J31") {
		t.Fatalf("iPad default IOPlatformSerialNumber = %v, want F2LXJ0NN0J31", v)
	}
}

func TestInstallRegistryUsesPersistedIdentity(t *testing.T) {
	root := t.TempDir()
	devID, err := ensureDeviceIdentity(root)
	if err != nil {
		t.Fatal(err)
	}
	treePath := filepath.Join(t.TempDir(), "DeviceTree")
	if err := os.WriteFile(treePath, tinyTree(), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := installRegistry(root, treePath); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(root, registryDir, registryFile))
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Contains(raw, []byte(devID.Serial)) {
		t.Errorf("registry.bin missing persisted serial %q", devID.Serial)
	}
	if !bytes.Contains(raw, []byte(devID.UUID)) {
		t.Errorf("registry.bin missing persisted UUID %q", devID.UUID)
	}
}

func TestDeviceIdentityPreservesUnreadableFile(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root bypasses chmod 0000")
	}
	root := t.TempDir()
	orig, err := ensureDeviceIdentity(root)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(root, deviceIdentityRelPath)
	if err := os.Chmod(path, 0o000); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(path, 0o644)

	if _, err := ensureDeviceIdentity(root); err == nil {
		t.Fatal("ensureDeviceIdentity succeeded on unreadable file")
	}
	if err := os.Chmod(path, 0o644); err != nil {
		t.Fatal(err)
	}
	after, err := ensureDeviceIdentity(root)
	if err != nil {
		t.Fatalf("reload after restoring permissions: %v", err)
	}
	if *after != *orig {
		t.Fatalf("unreadable identity was replaced: got %+v want %+v", *after, *orig)
	}
}

func TestDeviceIdentityRecoversMalformedFile(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, deviceIdentityRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("serial=BROKEN\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	id, err := ensureDeviceIdentity(root)
	if err != nil {
		t.Fatalf("ensureDeviceIdentity on malformed file: %v", err)
	}
	if len(id.Serial) != 12 || len(id.UUID) != 36 {
		t.Fatalf("unexpected regenerated identity: %+v", *id)
	}
}

func TestDeviceIdentityConcurrentInit(t *testing.T) {
	root := t.TempDir()
	const workers = 8
	results := make([]*deviceIdentity, workers)
	errs := make([]error, workers)
	start := make(chan struct{})
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			<-start
			results[idx], errs[idx] = ensureDeviceIdentity(root)
		}(i)
	}
	close(start)
	wg.Wait()
	for i := 0; i < workers; i++ {
		if errs[i] != nil {
			t.Fatalf("worker %d failed: %v", i, errs[i])
		}
		if *results[i] != *results[0] {
			t.Fatalf("worker %d diverged: got %+v want %+v", i, *results[i], *results[0])
		}
	}
}
