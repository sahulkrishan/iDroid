// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// A device tree root node carrying the given string properties, NUL-terminated
// as the firmware's are.
func identityTree(props map[string]string) *dtNode {
	dt := &dtNode{}
	for name, value := range props {
		dt.props = append(dt.props, dtProp{name: name, value: []byte(value + "\x00")})
	}
	return dt
}

// writeIdentity in a fresh root, returning the identity file's lines (nil when
// there is no file).
func writtenIdentity(t *testing.T, dt *dtNode) []string {
	t.Helper()
	dir := filepath.Join(t.TempDir(), registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writeIdentity(dir, dt); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(filepath.Join(dir, identityFile))
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		t.Fatal(err)
	}
	return strings.Split(strings.TrimSuffix(string(b), "\n"), "\n")
}

func TestWriteIdentityPhone(t *testing.T) {
	// The phone's root has no identity file: ikernel answers as it always has.
	// A file left by another system's root is removed, not kept.
	dir := filepath.Join(t.TempDir(), registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, identityFile)
	for _, dt := range []*dtNode{
		identityTree(map[string]string{"model": phoneModel}),
		identityTree(nil),
	} {
		// Seed a stale identity before each case: the phone case removes it,
		// so the empty-model case must not inherit that removal.
		if err := os.WriteFile(path, []byte("machine=Watch7,5\n"), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := writeIdentity(dir, dt); err != nil {
			t.Fatal(err)
		}
		if _, err := os.Stat(path); !os.IsNotExist(err) {
			t.Fatalf("identity file kept for the phone: %v", err)
		}
	}
}

func TestWriteIdentityDevices(t *testing.T) {
	for _, c := range []struct {
		model, board, target string
		want                 []string
	}{
		{"Watch7,5", "Watch7,5", "Watch7,5", []string{
			"hostname=Apple-Watch",
			"panel_width=410", "panel_height=502", "panel_ppi=338",
		}},
		{"MacBookAir10,1", "MacBookAir10,1", "MacBookAir10,1", []string{
			"hostname=Mac",
			"panel_width=2560", "panel_height=1600", "panel_ppi=227",
		}},
		{"iPad14,1", "iPad14,1", "iPad14,1", []string{
			"hostname=iPad",
			"panel_width=1488", "panel_height=2266", "panel_ppi=326",
		}},
		// A model with no built-in panel on record gets no panel or hostname
		// lines: ikernel's defaults stand for those.
		{"iPhone15,2", "D73AP", "D73", nil},
	} {
		lines := writtenIdentity(t, identityTree(map[string]string{
			"model": c.model, "compatible": c.board, "target-type": c.target,
		}))
		want := append([]string{
			"machine=" + c.model, "board=" + c.board, "target_type=" + c.target,
		}, c.want...)
		if strings.Join(lines, "\n") != strings.Join(want, "\n") {
			t.Errorf("%s: identity %q, want %q", c.model, lines, want)
		}
	}
}

func TestWriteIdentitySystemVersion(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	coreServices := filepath.Join(root, "System/Library/CoreServices")
	if err := os.MkdirAll(coreServices, 0o755); err != nil {
		t.Fatal(err)
	}
	plist := `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0">
<dict>
	<key>ProductVersion</key>
	<string>26.0</string>
	<key>ProductBuildVersion</key>
	<string>25A100</string>
</dict>
</plist>
`
	if err := os.WriteFile(filepath.Join(coreServices, "SystemVersion.plist"), []byte(plist), 0o644); err != nil {
		t.Fatal(err)
	}
	dt := identityTree(map[string]string{
		"model": "Watch7,1", "compatible": "Watch7,1", "target-type": "Watch7,1",
	})
	if err := writeIdentity(dir, dt); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(filepath.Join(dir, identityFile))
	if err != nil {
		t.Fatal(err)
	}
	for _, line := range []string{"os_version=26.0", "os_build=25A100"} {
		if !strings.Contains(string(b), line+"\n") {
			t.Errorf("identity %q lacks %q", b, line)
		}
	}

	// A root whose SystemVersion.plist cannot be read still gets an identity,
	// without the version lines.
	if err := os.Remove(filepath.Join(coreServices, "SystemVersion.plist")); err != nil {
		t.Fatal(err)
	}
	if err := writeIdentity(dir, dt); err != nil {
		t.Fatal(err)
	}
	b, err = os.ReadFile(filepath.Join(dir, identityFile))
	if err != nil {
		t.Fatal(err)
	}
	for _, line := range []string{"os_version=", "os_build="} {
		if strings.Contains(string(b), line) {
			t.Errorf("identity %q kept a %s it could not read", b, line)
		}
	}
}

func TestWriteIdentityPropertyStrings(t *testing.T) {
	// compatible is a list of NUL-separated strings; the board is the first.
	// Bytes after a property's first NUL are not part of its value.
	dt := &dtNode{props: []dtProp{
		{name: "model", value: []byte("Watch7,3\x00trailing")},
		{name: "compatible", value: []byte("Watch7,3\x00AppleARM\x00")},
		{name: "target-type", value: []byte("Watch7,3\x00")},
	}}
	lines := writtenIdentity(t, dt)
	want := []string{
		"machine=Watch7,3", "board=Watch7,3", "target_type=Watch7,3",
		"hostname=Apple-Watch",
		"panel_width=352", "panel_height=430", "panel_ppi=326",
	}
	if strings.Join(lines, "\n") != strings.Join(want, "\n") {
		t.Errorf("identity %q, want %q", lines, want)
	}
}
