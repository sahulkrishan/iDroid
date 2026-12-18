// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestSyncPackageServices(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "private/var/jb/Library/idroid/IOKitServices")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	out := filepath.Join(root, packageServicesPath)
	put := func(name string, manifest map[string]any) {
		t.Helper()
		if err := writePlist(filepath.Join(dir, name), manifest); err != nil {
			t.Fatal(err)
		}
	}
	// No manifest: no file.
	if _, err := syncPackageServices(root, true); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(out); !os.IsNotExist(err) {
		t.Fatal("a file without manifests", err)
	}

	put("a-example.plist", map[string]any{
		"IOClass": "org_example_Driver", "Socket": "/var/jb/var/run/example.sock",
		"Properties": map[string]any{"Version": uint64(2), "Name": "example", "On": true,
			"Blob": []byte{1, 2}, "List": []any{"x", uint64(1)}, "Sub": map[string]any{"b": "2", "a": "1"}},
	})
	// As a package's file may be: the old text form, with its own client class.
	text := `{ IOClass = "org.example.Other"; IOUserClientClass = OtherClient; Socket = "/var/jb/tmp/other.sock"; }`
	if err := os.WriteFile(filepath.Join(dir, "b-other.plist"), []byte(text), 0o644); err != nil {
		t.Fatal(err)
	}
	// What is no service: no class, a name that is none, a socket outside the packages'
	// tree or not a plain path, an identity set among the properties, a second manifest for
	// a class, a value the registry has no kind for, and files that are no manifests.
	put("c-noclass.plist", map[string]any{"Socket": "/var/jb/tmp/x.sock"})
	put("c-badclass.plist", map[string]any{"IOClass": "has space", "Socket": "/var/jb/tmp/x.sock"})
	put("c-outside.plist", map[string]any{"IOClass": "Outside", "Socket": "/var/run/x.sock"})
	put("c-dots.plist", map[string]any{"IOClass": "Dots", "Socket": "/var/jb/../run/x.sock"})
	put("c-nosocket.plist", map[string]any{"IOClass": "NoSocket"})
	put("c-identity.plist", map[string]any{"IOClass": "Identity", "Socket": "/var/jb/tmp/x.sock",
		"Properties": map[string]any{"IOProviderClass": "AppleARMPE"}})
	put("c-second.plist", map[string]any{"IOClass": "org_example_Driver", "Socket": "/var/jb/tmp/second.sock"})
	put("c-float.plist", map[string]any{"IOClass": "Float", "Socket": "/var/jb/tmp/x.sock",
		"Properties": map[string]any{"Ratio": 1.5}})
	if err := os.WriteFile(filepath.Join(dir, "c-broken.plist"), []byte("{ IOClass = "), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "README"), []byte("no manifest"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(filepath.Join(dir, "a-example.plist"), filepath.Join(dir, "c-link.plist")); err != nil {
		t.Fatal(err)
	}

	want := serializeRegistry(vDict{{"services", vArray{
		vDict{{"class", vStr("org_example_Driver")}, {"socket", vStr("/var/jb/var/run/example.sock")},
			{"props", vDict{{"IOClass", vStr("org_example_Driver")}, {"IOProviderClass", vStr("IOResources")},
				{"IOMatchCategory", vStr("org_example_Driver")}, {"IOUserClientClass", vStr("org_example_DriverUserClient")},
				{"Blob", vData{1, 2}}, {"List", vArray{vStr("x"), vNum(1)}}, {"Name", vStr("example")}, {"On", vBool(true)},
				{"Sub", vDict{{"a", vStr("1")}, {"b", vStr("2")}}}, {"Version", vNum(2)}}}},
		vDict{{"class", vStr("org.example.Other")}, {"socket", vStr("/var/jb/tmp/other.sock")},
			{"props", vDict{{"IOClass", vStr("org.example.Other")}, {"IOProviderClass", vStr("IOResources")},
				{"IOMatchCategory", vStr("org.example.Other")}, {"IOUserClientClass", vStr("OtherClient")}}}},
	}}})
	if _, err := syncPackageServices(root, true); err != nil {
		t.Fatal(err)
	}
	have, err := os.ReadFile(out)
	if err != nil || !bytes.Equal(have, want) {
		t.Fatalf("services file: %v\n have %q\n want %q", err, have, want)
	}

	// Nothing new, nothing written.
	st, _ := os.Stat(out)
	if err := os.Chtimes(out, st.ModTime().Add(-3600e9), st.ModTime().Add(-3600e9)); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(out)
	if _, err := syncPackageServices(root, true); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.Stat(out); !after.ModTime().Equal(before.ModTime()) {
		t.Error("the file was written again")
	}

	// The setting off: no file, and none to remove the next time; the manifests stay.
	for range 2 {
		if _, err := syncPackageServices(root, false); err != nil {
			t.Fatal(err)
		}
		if _, err := os.Stat(out); !os.IsNotExist(err) {
			t.Fatal("a file with packages off", err)
		}
	}
	if _, err := os.Stat(filepath.Join(dir, "a-example.plist")); err != nil {
		t.Error(err)
	}
}

// A service brings back the firmware's jobs that are disabled for want of it, and only
// those; without packages they are disabled again.
func TestPackageServiceRestoresJobs(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	manifests := filepath.Join(root, "private/var/jb/Library/idroid/IOKitServices")
	db := filepath.Join(root, "private/var/db/com.apple.xpc.launchd")
	for _, d := range []string{xpc, manifests} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	const (
		wanted   = "com.apple.fairplayd.H2" // disabled by fwprep, and named by the manifest
		unwanted = "com.apple.lskdd"        // disabled by fwprep, named by no manifest
		lsdKey   = "/System/Library/LaunchDaemons/com.apple.lsd.plist"
		fpKey    = "/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist"
		lskdKey  = "/System/Library/LaunchDaemons/com.apple.lskdd.plist"
	)
	firmware := map[string]any{"LaunchDaemons": map[string]any{
		lsdKey: map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"},
		fpKey: map[string]any{"Label": wanted, "Program": "/usr/sbin/fairplayd.H2", "RunAtLoad": true,
			"KeepAlive": true, "MachServices": map[string]any{"com.apple.fairplayd.versioned": true}},
		lskdKey: map[string]any{"Label": unwanted, "Program": "/usr/libexec/lskdd"},
	}}
	cache := filepath.Join(xpc, "launchd.plist")
	if err := writePlist(cache, firmware); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(manifests, "fp.plist"), map[string]any{
		"IOClass": "org_example_Driver", "Socket": "/var/jb/tmp/x.sock",
		"LaunchDaemons": []any{wanted, "com.apple.lsd", "org.example.none"}}); err != nil {
		t.Fatal(err)
	}
	jobs := func() map[string]any {
		t.Helper()
		raw, err := os.ReadFile(cache)
		if err != nil {
			t.Fatal(err)
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return doc["LaunchDaemons"].(map[string]any)
	}
	overrides := func() map[string]any {
		t.Helper()
		raw, err := os.ReadFile(filepath.Join(db, "disabled.plist"))
		if err != nil {
			t.Fatal(err)
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return doc
	}

	// The first run keeps the firmware's cache as .orig and prunes it; the service's job is
	// back in it, to be started by its Mach service, and no longer overridden as disabled.
	for range 2 {
		if err := jobCmd([]string{"-root", root, "-packages"}); err != nil {
			t.Fatal(err)
		}
		lds := jobs()
		want := map[string]any{"Label": wanted, "Program": "/usr/sbin/fairplayd.H2",
			"MachServices": map[string]any{"com.apple.fairplayd.versioned": true}}
		if !reflect.DeepEqual(lds[fpKey], want) {
			t.Fatalf("the job brought back = %#v", lds[fpKey])
		}
		if _, there := lds[lskdKey]; there {
			t.Error("a disabled job no manifest names is in the cache")
		}
		if _, there := lds[lsdKey]; !there {
			t.Error("the system's job is gone")
		}
		o := overrides()
		if _, disabled := o[wanted]; disabled {
			t.Errorf("%s is still overridden as disabled", wanted)
		}
		if o[unwanted] != true {
			t.Errorf("%s is not disabled", unwanted)
		}
		if _, touched := o["com.apple.lsd"]; touched {
			t.Error("a job fwprep does not disable was overridden")
		}
	}

	// Without packages: disabled again, both ways.
	for range 2 {
		if err := jobCmd([]string{"-root", root}); err != nil {
			t.Fatal(err)
		}
		if _, there := jobs()[fpKey]; there {
			t.Fatal("the job is still in the cache with packages off")
		}
		if overrides()[wanted] != true {
			t.Fatalf("%s is not disabled with packages off", wanted)
		}
	}
}
