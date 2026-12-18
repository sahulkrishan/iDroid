// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"slices"
	"testing"
)

// A device tree of one node: its name.
func tinyTree() []byte {
	b := u32(1)
	b = append(b, u32(0)...)
	name := make([]byte, 32)
	copy(name, "name")
	b = append(b, name...)
	b = append(b, u32(12)...)
	return append(b, []byte("device-tree\x00")...)
}

func TestRefreshRegistry(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, registryDir)
	tree := filepath.Join(t.TempDir(), "DeviceTree.d27ap.im4p")
	if err := os.WriteFile(tree, tinyTree(), 0o644); err != nil {
		t.Fatal(err)
	}

	// A root without a device tree or an existing registry cannot be refreshed.
	if _, err := refreshRegistry(root, ""); err == nil {
		t.Fatal("refresh without a device tree succeeded")
	}

	// A root made before the stamp: made again from the tree given, which it keeps.
	if made, err := refreshRegistry(root, tree); err != nil || !made {
		t.Fatalf("first refresh: made %v, err %v", made, err)
	}
	for _, f := range []string{registryFile, registryStamp, registryTree} {
		if _, err := os.Stat(filepath.Join(dir, f)); err != nil {
			t.Fatalf("%s: %v", f, err)
		}
	}

	// Up to date: nothing to do.
	if made, err := refreshRegistry(root, ""); err != nil || made {
		t.Fatalf("second refresh: made %v, err %v", made, err)
	}

	// An older version's: made again from the kept tree.
	if err := os.WriteFile(filepath.Join(dir, registryStamp), []byte("0\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if made, err := refreshRegistry(root, ""); err != nil || !made {
		t.Fatalf("stale refresh: made %v, err %v", made, err)
	}
	if b, _ := os.ReadFile(filepath.Join(dir, registryStamp)); string(b) != registryVersion {
		t.Fatalf("stamp %q", b)
	}
}

// Versions 9 and 10 already had a mouse. With or without the original device tree, the
// upgraded registry should match a fresh one, except for retained service IDs.
func TestRefreshMouseRegistry(t *testing.T) {
	for _, source := range []string{"retained tree", "registry only"} {
		t.Run(source, func(t *testing.T) {
			root := t.TempDir()
			dir := filepath.Join(root, registryDir)
			if err := os.MkdirAll(dir, 0o755); err != nil {
				t.Fatal(err)
			}
			dt, err := parseDT(tinyTree())
			if err != nil {
				t.Fatal(err)
			}
			reg := buildRegistry(dt, false)
			services := reg.children[0].children
			i := slices.IndexFunc(services, func(n *regNode) bool { return n.name == "mouse" })
			if i < 0 {
				t.Fatal("missing mouse template")
			}
			mouse := services[i]
			if source == "retained tree" {
				if err := os.WriteFile(filepath.Join(dir, registryTree), tinyTree(), 0o644); err != nil {
					t.Fatal(err)
				}
			} else {
				mouse.id = maxRegistryID(nodeValue(reg)) + 1
			}
			want := serializeRegistry(nodeValue(reg))
			for _, stamp := range []string{"9\n", "10\n"} {
				if stamp == "9\n" {
					services[i] = hidService(&ids{mouse.id}, "mouse", "Mouse", 1, 2, vDict{
						{"Built-In", vBool(false)}, {"Transport", vStr("USB")},
						{"PointerAccelerationType", vStr("HIDMouseAcceleration")}})
				} else {
					services[i] = mouse
					mouse.props.set("HIDPointerButtonCount", vU32(5))
					pointer, _ := mouse.props.get("RelativePointer")
					collection := pointer.(vDict)
					elements, _ := collection.get("Elements")
					collection.set("Elements", elements.(vArray)[:7]) // X, Y and five buttons
				}
				if err := writeRegistryAndStamp(dir, nodeValue(reg), stamp); err != nil {
					t.Fatal(err)
				}
				if made, err := refreshRegistry(root, ""); err != nil || !made {
					t.Fatalf("refresh from %q: made %v, err %v", stamp, made, err)
				}
				if got, err := os.ReadFile(filepath.Join(dir, registryFile)); err != nil || !bytes.Equal(got, want) {
					t.Fatalf("upgrade from %q differs from fresh registry: %v", stamp, err)
				}
			}
			if made, err := refreshRegistry(root, ""); err != nil || made {
				t.Fatalf("current refresh: made %v, err %v", made, err)
			}
		})
	}
}

func TestMouseService(t *testing.T) {
	props := mouseService(&ids{}).props
	for _, pair := range (vDict{
		{"PrimaryUsagePage", vNum(1)}, {"PrimaryUsage", vNum(2)},
		{"HIDPointerAccelerationType", vStr("HIDMouseAcceleration")},
		{"HIDScrollAccelerationType", vStr("HIDMouseScrollAcceleration")},
		{"HIDPointerButtonCount", vU32(8)},
	}) {
		if got, _ := props.get(pair.k); got != pair.v {
			t.Errorf("%s = %v, want %v", pair.k, got, pair.v)
		}
	}
	if _, i := props.get("PointerAccelerationType"); i >= 0 {
		t.Error("obsolete acceleration key")
	}
	check := func(key string, want [][2]vNum) {
		t.Helper()
		v, _ := props.get(key)
		prefix := "Device"
		if key != "DeviceUsagePairs" {
			prefix = ""
			d, _ := v.(vDict)
			v, _ = d.get("Elements")
		}
		var got [][2]vNum
		items, _ := v.(vArray)
		for _, item := range items {
			page, _ := item.(vDict).get(prefix + "UsagePage")
			usage, _ := item.(vDict).get(prefix + "Usage")
			got = append(got, [2]vNum{page.(vNum), usage.(vNum)})
		}
		if !slices.Equal(got, want) {
			t.Errorf("%s = %v, want %v", key, got, want)
		}
	}
	check("DeviceUsagePairs", [][2]vNum{{1, 2}, {1, 1}})
	check("RelativePointer", [][2]vNum{{1, 0x30}, {1, 0x31}, {9, 1}, {9, 2}, {9, 3}, {9, 4}, {9, 5}, {9, 6}, {9, 7}, {9, 8}})
	check("Scroll", [][2]vNum{{1, 0x38}, {0x0C, 0x238}})
}

func TestRefreshWithTruncatedRetainedTree(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, registryDir)
	tree := filepath.Join(t.TempDir(), "DeviceTree.d27ap.im4p")
	original := tinyTree()
	if err := os.WriteFile(tree, original, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := installRegistry(root, tree); err != nil {
		t.Fatal(err)
	}
	stamp := filepath.Join(dir, registryStamp)
	if err := os.WriteFile(stamp, []byte("2\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	kept := filepath.Join(dir, registryTree)
	if err := os.WriteFile(kept, original[:10], 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := refreshRegistry(root, ""); err == nil {
		t.Fatal("refresh accepted a truncated retained tree")
	}
	if b, err := os.ReadFile(stamp); err != nil || string(b) != "2\n" {
		t.Fatalf("failed refresh changed the stamp: %q, %v", b, err)
	}
	if made, err := refreshRegistry(root, tree); !made || err != nil {
		t.Fatalf("fallback refresh: made %v, err %v", made, err)
	}
	if b, err := os.ReadFile(kept); err != nil || !bytes.Equal(b, original) {
		t.Fatalf("retained tree was not repaired: %v", err)
	}
	if b, err := os.ReadFile(stamp); err != nil || string(b) != registryVersion {
		t.Fatalf("stamp after fallback: %q, %v", b, err)
	}
}

func TestMigrateLegacyBatteryRegistry(t *testing.T) {
	for _, tc := range []struct {
		name, stamp string
		hasBattery  bool
		motion      []string // the motion services it has
	}{
		{name: "local IPSW without a version"},
		{name: "version 2 without a retained tree", stamp: "2\n", hasBattery: true},
		{name: "version 3 without a retained tree", stamp: "3\n", hasBattery: true},
		{name: "version 4 without a retained tree", stamp: "4\n", hasBattery: true, motion: []string{"accel", "gyro", "compass"}},
		{name: "version 7 without a retained tree", stamp: "7\n", hasBattery: true,
			motion: []string{"accel", "gyro", "compass", "devicemotion", "orientation"}},
		{name: "version 6 without a retained tree", stamp: "6\n", hasBattery: true,
			motion: []string{"accel", "gyro", "compass", "devicemotion", "orientation"}},
		{name: "version 7 without gamepad keys", stamp: "7\n", hasBattery: true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			dir := filepath.Join(root, registryDir)
			if err := os.MkdirAll(dir, 0o755); err != nil {
				t.Fatal(err)
			}
			dt, err := parseDT(tinyTree())
			if err != nil {
				t.Fatal(err)
			}
			legacy := buildRegistry(dt, false)
			platform := legacy.children[0]
			// Registries before version 4 have no motion sensors, version 4 no device motion
			// or orientation.
			kept := platform.children[:0]
			for _, service := range platform.children {
				if service.name == "mouse" || (service.name == "gamepad" && tc.stamp != "7\n") {
					continue
				}
				if service.name == "gamepad" {
					service.props.set("Keyboard", vDict{})
				}
				motion := slices.ContainsFunc(motionServices(&ids{}), func(m *regNode) bool { return m.name == service.name })
				if !motion || slices.Contains(tc.motion, service.name) {
					kept = append(kept, service)
				}
			}
			platform.children = kept
			var batteryID uint64
			for i, service := range platform.children {
				if service.class != "AppleSmartBattery" {
					continue
				}
				if tc.hasBattery {
					batteryID = service.id
					service.props.set("Serial", vStr("legacy-serial"))
				} else {
					platform.children = append(platform.children[:i], platform.children[i+1:]...)
				}
				break
			}
			path := filepath.Join(dir, registryFile)
			if err := os.WriteFile(path, serializeRegistry(nodeValue(legacy)), 0o644); err != nil {
				t.Fatal(err)
			}
			if tc.stamp != "" {
				if err := os.WriteFile(filepath.Join(dir, registryStamp), []byte(tc.stamp), 0o644); err != nil {
					t.Fatal(err)
				}
			}
			if made, err := refreshRegistry(root, ""); err != nil || !made {
				t.Fatalf("migration: made %v, err %v", made, err)
			}

			b, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			r := registryReader{data: b[4:]}
			migrated, err := r.value(0)
			if err != nil {
				t.Fatal(err)
			}
			_, children, _ := registryNodes(migrated)
			if !bytes.Equal(serializeRegistry(children[1]), serializeRegistry(nodeValue(legacy.children[1]))) {
				t.Fatal("migration changed the device tree")
			}
			_, services, _ := registryNodes(children[0])
			found := 0
			motion := map[value]int{}
			for _, service := range services {
				node, _, _ := registryNodes(service)
				class, _ := node.get("class")
				name, _ := node.get("name")
				motion[name]++
				if name == vStr("gamepad") {
					props, _ := node.get("props")
					keys, _ := props.(vDict).get("Keyboard")
					elements, _ := keys.(vDict).get("Elements")
					want := map[value]bool{vNum(0x223): true, vNum(0x204): true, vNum(0x209): true, vNum(0xb2): true}
					for _, element := range elements.(vArray) {
						page, _ := element.(vDict).get("UsagePage")
						usage, _ := element.(vDict).get("Usage")
						if page != vNum(0x0c) || !want[usage] {
							t.Fatalf("unexpected gamepad key: %v", element)
						}
						delete(want, usage)
					}
					if len(want) != 0 {
						t.Fatalf("missing gamepad consumer usages: %v", want)
					}
				}
				if class != vStr("AppleSmartBattery") {
					continue
				}
				found++
				id, _ := node.get("id")
				props, _ := node.get("props")
				serial, _ := props.(vDict).get("Serial")
				if serial != vStr("IDROIDBATTERY001") || (tc.hasBattery && id != vNum(batteryID)) {
					t.Fatalf("unexpected battery identity: id %v, serial %v", id, serial)
				}
			}
			if found != 1 {
				t.Fatalf("found %d battery services", found)
			}
			for _, name := range []string{"accel", "gyro", "compass", "devicemotion", "orientation", "mouse", "gamepad", "keyboard"} {
				if motion[vStr(name)] != 1 {
					t.Fatalf("found %d %s services", motion[vStr(name)], name)
				}
			}
			if made, err := refreshRegistry(root, ""); err != nil || made {
				t.Fatalf("second refresh: made %v, err %v", made, err)
			}
		})
	}
}

// The fuse state that lets a phone's firmware skip its activation is the phone's alone: a
// watch's tree keeps what its template has.
func TestFuseStateIsThePhonesAlone(t *testing.T) {
	tree := func(model string) *dtNode {
		return &dtNode{
			props: []dtProp{{name: "model", value: []byte(model + "\x00")}},
			children: []*dtNode{{props: []dtProp{
				{name: "name", value: []byte("chosen\x00")},
				{name: "effective-production-status-ap", value: u32(1)},
			}}},
		}
	}
	var find func(n *regNode) *regNode
	find = func(n *regNode) *regNode {
		if n.name == "chosen" {
			return n
		}
		for _, c := range n.children {
			if f := find(c); f != nil {
				return f
			}
		}
		return nil
	}
	chosen := func(model string) vDict {
		n := find(buildRegistry(tree(model), false))
		if n == nil {
			t.Fatalf("%s: no chosen", model)
		}
		return n.props
	}
	get := func(d vDict, k string) (value, bool) {
		v, i := d.get(k)
		return v, i >= 0
	}
	phone, watch := chosen("iPhone14,7"), chosen("Watch7,1")
	if v, ok := get(phone, "effective-production-status-ap"); !ok || !bytes.Equal([]byte(v.(vData)), u32(0)) {
		t.Errorf("phone: effective-production-status-ap = %v, want the demoted state", v)
	}
	if _, ok := get(phone, "certificate-production-status"); !ok {
		t.Error("phone: no certificate-production-status")
	}
	if v, ok := get(watch, "effective-production-status-ap"); !ok || !bytes.Equal([]byte(v.(vData)), u32(1)) {
		t.Errorf("watch: effective-production-status-ap = %v, want the template's", v)
	}
	if _, ok := get(watch, "certificate-production-status"); ok {
		t.Error("watch: certificate-production-status was added")
	}
	if v, ok := get(watch, "display-scale"); !ok || !bytes.Equal([]byte(v.(vData)), u32(2)) {
		t.Errorf("watch: display-scale = %v, want 2", v)
	}
	// An iPad has the phone's fuse state (SpringBoard, and an activation to be past) at @2x.
	pad := chosen("iPad14,1")
	if v, ok := get(pad, "effective-production-status-ap"); !ok || !bytes.Equal([]byte(v.(vData)), u32(0)) {
		t.Errorf("iPad: effective-production-status-ap = %v, want the demoted state", v)
	}
	if v, ok := get(pad, "display-scale"); !ok || !bytes.Equal([]byte(v.(vData)), u32(2)) {
		t.Errorf("iPad: display-scale = %v, want 2", v)
	}
	if v, ok := get(chosen("iPhone14,7"), "display-scale"); !ok || !bytes.Equal([]byte(v.(vData)), u32(3)) {
		t.Errorf("phone, after an iPad's registry: display-scale = %v, want 3", v)
	}
}

// The motion sensors' services are the phone's: nothing feeds a watch's.
func TestMotionServicesAreThePhonesAlone(t *testing.T) {
	tree := func(model string) *dtNode {
		return &dtNode{props: []dtProp{{name: "model", value: []byte(model + "\x00")}}}
	}
	var count func(n *regNode) int
	count = func(n *regNode) int {
		c := 0
		for _, m := range motionServices(&ids{}) {
			if n.name == m.name && n.class == m.class {
				c++
			}
		}
		for _, child := range n.children {
			c += count(child)
		}
		return c
	}
	want := len(motionServices(&ids{}))
	if n := count(buildRegistry(tree("iPhone14,7"), false)); n != want {
		t.Errorf("phone: %d motion services, want %d", n, want)
	}
	if n := count(buildRegistry(tree("Watch7,1"), false)); n != 0 {
		t.Errorf("watch: %d motion services, want none", n)
	}
	if n := count(buildRegistry(tree("iPad14,1"), false)); n != want {
		t.Errorf("iPad: %d motion services, want %d", n, want)
	}
}

// Both the LCD driver and the phone's virtual slider use the product's range.
func TestBacklightControl(t *testing.T) {
	tree := func(model string, lit bool) *dtNode {
		light := &dtNode{props: []dtProp{{name: "name", value: []byte("backlight\x00")},
			{name: "LmaxProduct", value: u32(500 << 16)}, {name: "LmidProduct", value: u32(140 << 16)},
			{name: "LminProduct", value: u32(2 << 16)}}}
		if lit {
			light.props = append(light.props, dtProp{name: "milliAmps2DACTablePart1", value: make([]byte, 512)})
		}
		return &dtNode{props: []dtProp{{name: "model", value: []byte(model + "\x00")}}, children: []*dtNode{light}}
	}
	var find func(n *regNode) *regNode
	find = func(n *regNode) *regNode {
		for _, c := range n.children {
			if c.class == "AppleARMBacklight" {
				if n.name != "backlight" {
					t.Errorf("the driver is under %q, want the tree's backlight node", n.name)
				}
				return c
			}
			if f := find(c); f != nil {
				return f
			}
		}
		return nil
	}
	if d := find(buildRegistry(tree("iPhone14,7", false), false)); d == nil {
		t.Error("phone: missing virtual brightness control")
	}
	if d := find(buildRegistry(tree("Watch6,1", false), false)); d != nil {
		t.Error("watch: unexpected brightness control")
	}
	d := find(buildRegistry(tree("iPad14,1", true), false))
	if d == nil {
		t.Fatal("iPad: no backlight driver")
	}
	if v, _ := d.props.get("backlight-control"); v != vBool(true) {
		t.Errorf("backlight-control = %v", v)
	}
	params, _ := d.props.get("IODisplayParameters")
	nits, _ := params.(vDict).get("BrightnessMilliNits")
	for k, want := range map[string]uint64{"min": 2000, "max": 500000, "value": 140000} {
		if v, _ := nits.(vDict).get(k); v != vNum(want) {
			t.Errorf("BrightnessMilliNits %s = %v, want %d", k, v, want)
		}
	}
	cal, _ := d.props.get("backlight-calibration-parameters")
	if v, _ := cal.(vDict).get("lMaxPanel"); v != vNum(500<<16) {
		t.Errorf("lMaxPanel = %v, want 500 nits in 16.16", v)
	}
}

// buildMacRegistry seeds housing-color and an empty syscfg-v2-data header on /chosen so
// libMobileGestalt does not wait 5 seconds per AppKit launch for AppleDiagnosticDataAccessReadOnly.
func TestMacChosenSysCfgAndHousingColor(t *testing.T) {
	chosenNode := &dtNode{props: []dtProp{{name: "name", value: []byte("chosen\x00")}}}
	dt := &dtNode{
		props: []dtProp{
			{name: "name", value: []byte("device-tree\x00")},
			{name: "model", value: []byte("MacBookAir10,1\x00")},
		},
		children: []*dtNode{chosenNode},
	}
	reg := buildMacRegistry(dt)
	var find func(n *regNode, name string) *regNode
	find = func(n *regNode, name string) *regNode {
		if n.name == name {
			return n
		}
		for _, c := range n.children {
			if f := find(c, name); f != nil {
				return f
			}
		}
		return nil
	}
	chosen := find(reg, "chosen")
	if chosen == nil {
		t.Fatal("chosen node missing from macOS registry")
	}
	wantHousing := []byte{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0}
	if v, idx := chosen.props.get("housing-color"); idx < 0 || !bytes.Equal([]byte(v.(vData)), wantHousing) {
		t.Errorf("housing-color = %v, want %x", v, wantHousing)
	}
	wantSysCfg := []byte{
		'g', 'f', 'C', 'S',
		24, 0, 0, 0,
		24, 0, 0, 0,
		2, 0, 2, 0,
		0, 0, 0, 0,
		0, 0, 0, 0,
	}
	if v, idx := chosen.props.get("syscfg-v2-data"); idx < 0 || !bytes.Equal([]byte(v.(vData)), wantSysCfg) {
		t.Errorf("syscfg-v2-data = %v, want %x", v, wantSysCfg)
	}
	if got := stampFor(dt); got != macRegistryVersion {
		t.Errorf("stampFor(Mac) = %q, want %q", got, macRegistryVersion)
	}
}

func TestMacTouchRegistry(t *testing.T) {
	dt, err := parseDT(tinyMacTree())
	if err != nil {
		t.Fatal(err)
	}
	var touch, framebuffer, pointer *regNode
	var visit func(*regNode)
	visit = func(n *regNode) {
		if n.class == "IOMobileFramebufferShim" {
			framebuffer = n
		} else if slices.Contains(n.chain, "IOHIDEventService") {
			switch n.name {
			case "touchscreen":
				touch = n
			case "pointer":
				pointer = n
			}
		}
		for _, child := range n.children {
			visit(child)
		}
	}
	visit(buildMacRegistry(dt))
	if touch == nil || framebuffer == nil || pointer == nil {
		t.Fatal("macOS requires a touchscreen and pointer alongside the framebuffer")
	}
	display, _ := framebuffer.props.get("IOMFBUUID")
	if display == nil {
		t.Fatal("framebuffer is missing its display UUID")
	}
	for _, want := range (vDict{{"displayUUID", display}, {"DisplayIntegrated", vBool(true)},
		{"PrimaryUsagePage", vNum(0x0D)}, {"PrimaryUsage", vNum(0x04)}}) {
		if got, _ := touch.props.get(want.k); got != want.v {
			t.Errorf("touchscreen %s = %v, want %v", want.k, got, want.v)
		}
	}
}

func tinyMacTree() []byte {
	prop := func(k string, v []byte) []byte {
		var p []byte
		name := make([]byte, 32)
		copy(name, k)
		p = append(p, name...)
		p = append(p, u32(uint32(len(v)))...)
		p = append(p, v...)
		for len(p)%4 != 0 {
			p = append(p, 0)
		}
		return p
	}
	// Root node: 2 props (name, model), 2 children (chosen and disp0).
	var b []byte
	b = append(b, u32(2)...)
	b = append(b, u32(2)...)
	b = append(b, prop("name", []byte("device-tree\x00"))...)
	b = append(b, prop("model", []byte("MacBookAir10,1\x00"))...)
	for _, name := range []string{"chosen", "disp0"} {
		b = append(b, u32(1)...)
		b = append(b, u32(0)...)
		b = append(b, prop("name", []byte(name+"\x00"))...)
	}
	return b
}

func TestRefreshMacRegistryUpgrades(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, registryTree), tinyMacTree(), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, old := range []struct {
		version  string
		registry []byte
	}{
		{"mac-1", []byte("old-mac-1-registry")},
		{"mac-2", []byte("old-mac-2-registry")},
		// A valid registry with the previous stamp still needs upgrading.
		{"mac-3", serializeRegistry(nodeValue(&regNode{name: "old-mac-3"}))},
	} {
		t.Run(old.version, func(t *testing.T) {
			if err := os.WriteFile(filepath.Join(dir, registryStamp), []byte(old.version+"\n"), 0o644); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(filepath.Join(dir, registryFile), old.registry, 0o644); err != nil {
				t.Fatal(err)
			}
			if made, err := refreshRegistry(root, ""); err != nil || !made {
				t.Fatalf("upgrade from retained device tree: made=%v, err=%v", made, err)
			}
			if b, err := os.ReadFile(filepath.Join(dir, registryStamp)); err != nil || string(b) != macRegistryVersion {
				t.Fatalf("stamp = %q (%v), want %q", b, err, macRegistryVersion)
			}
			rebuilt, err := os.ReadFile(filepath.Join(dir, registryFile))
			if err != nil {
				t.Fatal(err)
			}
			for _, want := range []string{"housing-color", "syscfg-v2-data", "AppleSmartBattery", "IOPMPowerSource", "displayUUID"} {
				if !bytes.Contains(rebuilt, []byte(want)) {
					t.Errorf("rebuilt macOS registry missing %q", want)
				}
			}
		})
	}

	// Second refresh with matching stamp and a valid registry.bin must be a no-op
	// and leave registry.bin untouched.
	sentinel := serializeRegistry(nodeValue(&regNode{name: "keep-current-mac-registry"}))
	if err := os.WriteFile(filepath.Join(dir, registryFile), sentinel, 0o644); err != nil {
		t.Fatal(err)
	}
	if made, err := refreshRegistry(root, ""); err != nil || made {
		t.Fatalf("second refresh: made=%v, err=%v (want no-op)", made, err)
	}
	if got, err := os.ReadFile(filepath.Join(dir, registryFile)); err != nil || !bytes.Equal(got, sentinel) {
		t.Fatalf("second refresh modified registry.bin: %q (%v)", got, err)
	}
}

func TestRefreshRegistryRebuildsCorruptOrMissing(t *testing.T) {
	root := t.TempDir()
	tree := filepath.Join(t.TempDir(), "DeviceTree")
	if err := os.WriteFile(tree, tinyTree(), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := installRegistry(root, tree); err != nil {
		t.Fatal(err)
	}
	regPath := filepath.Join(root, registryDir, registryFile)

	// Zero-filled registry.bin with matching registry.version must rebuild from kept DeviceTree.
	if err := os.WriteFile(regPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	if made, err := refreshRegistry(root, ""); err != nil || !made {
		t.Fatalf("zeroed registry.bin: made=%v, err=%v (want rebuild)", made, err)
	}
	if _, err := readRegistry(regPath); err != nil {
		t.Fatalf("rebuilt registry.bin invalid: %v", err)
	}

	// Missing registry.bin with matching registry.version must also rebuild from kept DeviceTree.
	if err := os.Remove(regPath); err != nil {
		t.Fatal(err)
	}
	if made, err := refreshRegistry(root, ""); err != nil || !made {
		t.Fatalf("missing registry.bin: made=%v, err=%v (want rebuild)", made, err)
	}
	if _, err := readRegistry(regPath); err != nil {
		t.Fatalf("rebuilt missing registry.bin invalid: %v", err)
	}
}

// The framebuffer service says it has one full-frame layer, in a registry made now and in one
// an older fwprep made without it, which the migration gives it.
func TestFramebufferHasOneLayer(t *testing.T) {
	want := serializeRegistry(framebufferLayers())
	// The framebuffer services under v, with their properties.
	var shims func(v value) []vDict
	shims = func(v value) []vDict {
		node, children, _ := registryNodes(v)
		var found []vDict
		if class, _ := node.get("class"); class == vStr("IOMobileFramebufferShim") {
			props, _ := node.get("props")
			found = append(found, props.(vDict))
		}
		for _, c := range children {
			found = append(found, shims(c)...)
		}
		return found
	}
	check := func(what string, v value) {
		t.Helper()
		found := shims(v)
		if len(found) != 1 {
			t.Fatalf("%s: %d framebuffer services", what, len(found))
		}
		got, _ := found[0].get("IOMFBNumLayers")
		if got == nil || !bytes.Equal(serializeRegistry(got), want) {
			t.Fatalf("%s: framebuffer layers %v", what, got)
		}
		if class, _ := found[0].get("IOClass"); class != vStr("IOMobileFramebufferShim") {
			t.Fatalf("%s: the framebuffer's other properties are gone: %v", what, found[0])
		}
	}

	// A tree with a display pipe, disp0, under its root.
	dt := &dtNode{props: []dtProp{{name: "name", value: []byte("device-tree\x00")}},
		children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("disp0\x00")}}}}}
	reg := buildRegistry(dt, false)
	check("made", nodeValue(reg))

	// An older registry: the same, with the framebuffer's layers taken away.
	var strip func(n *regNode)
	strip = func(n *regNode) {
		if n.class == "IOMobileFramebufferShim" {
			n.props.del("IOMFBNumLayers")
		}
		for _, c := range n.children {
			strip(c)
		}
	}
	strip(reg)
	old, err := readRegistryBytes(serializeRegistry(nodeValue(reg)))
	if err != nil {
		t.Fatal(err)
	}
	if found := shims(old); len(found) != 1 {
		t.Fatalf("old: %d framebuffer services", len(found))
	} else if v, _ := found[0].get("IOMFBNumLayers"); v != nil {
		t.Fatal("old registry still has the framebuffer's layers")
	}
	singleFramebufferLayer(old)
	check("migrated", old)
}

func readRegistryBytes(b []byte) (value, error) {
	r := registryReader{data: b[4:]}
	return r.value(0)
}

func TestMigrateBacklightControl(t *testing.T) {
	node := nodeValue(&regNode{name: "backlight", props: vDict{{"LmaxProduct", vData(u32(500 << 16))}}})
	next := &ids{42}
	addBacklightControl(node, next)
	addBacklightControl(node, next)
	_, children, _ := registryNodes(node)
	if len(children) != 1 {
		t.Fatalf("got %d controls", len(children))
	}
	driver, _, _ := registryNodes(children[0])
	if id, _ := driver.get("id"); id != vNum(42) {
		t.Errorf("driver ID %v", id)
	}
}
