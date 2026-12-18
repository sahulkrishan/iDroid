// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestSyncPackageJobs(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	jobs := filepath.Join(root, "private/var/jb/Library/LaunchDaemons")
	for _, d := range []string{xpc, jobs} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	cache := filepath.Join(xpc, "launchd.plist")
	const lsdKey = "/System/Library/LaunchDaemons/com.apple.lsd.plist"
	firmware := map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd",
		"MachServices": map[string]any{"com.apple.lsd.open": true}}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{lsdKey: firmware}}); err != nil {
		t.Fatal(err)
	}
	read := func() map[string]any {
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
	put := func(name string, job map[string]any) {
		t.Helper()
		if err := writePlist(filepath.Join(jobs, name), job); err != nil {
			t.Fatal(err)
		}
	}

	good := map[string]any{"Label": "org.example.daemon",
		"ProgramArguments": []any{"/var/jb/usr/libexec/exampled", "serve"},
		"MachServices":     map[string]any{"org.example.daemon.xpc": true}, "RunAtLoad": true}
	put("org.example.daemon.plist", good)
	// As a package's file may be: XML, by hand.
	xml := `<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>
<key>Label</key><string>org.example.xml</string><key>Program</key><string>/var/jb/usr/bin/xmld</string>
</dict></plist>`
	if err := os.WriteFile(filepath.Join(jobs, "org.example.xml.plist"), []byte(xml), 0o644); err != nil {
		t.Fatal(err)
	}
	// What a package may not do: be a job of the system's, take a service one has, or
	// be no job at all.
	put("takes-label.plist", map[string]any{"Label": "com.apple.lsd", "Program": "/var/jb/usr/bin/x"})
	put("takes-service.plist", map[string]any{"Label": "org.example.thief", "Program": "/var/jb/usr/bin/x",
		"MachServices": map[string]any{"com.apple.lsd.open": true}})
	put("same-label.plist", map[string]any{"Label": "org.example.daemon", "Program": "/var/jb/usr/bin/x"})
	put("us.diatr.shshd.plist", map[string]any{"Label": "us.diatr.shshd", "Program": "/var/jb/bin/sh"})
	put("no-label.plist", map[string]any{"Program": "/var/jb/usr/bin/x"})
	put("no-program.plist", map[string]any{"Label": "org.example.none"})
	put("relative.plist", map[string]any{"Label": "org.example.relative", "ProgramArguments": []any{"x"}})
	put("disabled.plist", map[string]any{"Label": "org.example.off", "Program": "/var/jb/usr/bin/x", "Disabled": true})
	if err := os.WriteFile(filepath.Join(jobs, "broken.plist"), []byte("not a plist"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(jobs, "README"), []byte("not a job"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(lsdKey, filepath.Join(jobs, "link.plist")); err != nil {
		t.Fatal(err)
	}

	if err := syncPackageJobs(root, true); err != nil {
		t.Fatal(err)
	}
	lds := read()
	if len(lds) != 3 {
		t.Errorf("jobs = %v", reflect.ValueOf(lds).MapKeys())
	}
	if !reflect.DeepEqual(lds[packageJobKey+"org.example.daemon.plist"], good) {
		t.Errorf("package job = %#v", lds[packageJobKey+"org.example.daemon.plist"])
	}
	if job, _ := lds[packageJobKey+"org.example.xml.plist"].(map[string]any); job["Label"] != "org.example.xml" {
		t.Errorf("XML job = %#v", job)
	}
	if !reflect.DeepEqual(lds[lsdKey], firmware) {
		t.Errorf("firmware job changed: %#v", lds[lsdKey])
	}

	// Nothing new, nothing written.
	st, _ := os.Stat(cache)
	if err := os.Chtimes(cache, st.ModTime().Add(-3600e9), st.ModTime().Add(-3600e9)); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(cache)
	if err := syncPackageJobs(root, true); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.Stat(cache); !after.ModTime().Equal(before.ModTime()) {
		t.Error("the cache was written again")
	}

	// A removed package's job goes, a changed one is taken again.
	if err := os.Remove(filepath.Join(jobs, "org.example.xml.plist")); err != nil {
		t.Fatal(err)
	}
	good["RunAtLoad"] = false
	put("org.example.daemon.plist", good)
	if err := syncPackageJobs(root, true); err != nil {
		t.Fatal(err)
	}
	lds = read()
	if len(lds) != 2 || !reflect.DeepEqual(lds[packageJobKey+"org.example.daemon.plist"], good) {
		t.Errorf("after a change: %#v", lds)
	}

	// The setting off: the system's jobs only, the packages' files where they were.
	if err := syncPackageJobs(root, false); err != nil {
		t.Fatal(err)
	}
	lds = read()
	if len(lds) != 1 || !reflect.DeepEqual(lds[lsdKey], firmware) {
		t.Errorf("with packages off: %#v", lds)
	}
	if _, err := os.Stat(filepath.Join(jobs, "org.example.daemon.plist")); err != nil {
		t.Error(err)
	}
}

// A job's file may have any name: one with other than ASCII characters is stored
// differently in the cache, and is taken out all the same.
func TestSyncPackageJobsNonASCIIName(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	jobs := filepath.Join(root, "private/var/jb/Library/LaunchDaemons")
	for _, d := range []string{xpc, jobs} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	cache := filepath.Join(xpc, "launchd.plist")
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{
		"/System/Library/LaunchDaemons/com.apple.lsd.plist": map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"}}}); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(jobs, "café.plist"),
		map[string]any{"Label": "org.example.cafe", "Program": "/var/jb/usr/libexec/cafed"}); err != nil {
		t.Fatal(err)
	}
	count := func() int {
		t.Helper()
		raw, err := os.ReadFile(cache)
		if err != nil {
			t.Fatal(err)
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return len(doc["LaunchDaemons"].(map[string]any))
	}
	if err := syncPackageJobs(root, true); err != nil {
		t.Fatal(err)
	}
	if count() != 2 {
		t.Fatalf("%d jobs with the package's", count())
	}
	if err := syncPackageJobs(root, false); err != nil {
		t.Fatal(err)
	}
	if count() != 1 {
		t.Fatalf("%d jobs with packages off", count())
	}
}

func TestSyncPackageJobsNoCache(t *testing.T) {
	if err := syncPackageJobs(t.TempDir(), true); err != nil {
		t.Fatal(err)
	}
}

// A boot that is to have no package daemon (a safe boot) has none even when another step
// of the preparation fails: here a staged system app that is broken.
func TestJobRemovesPackageJobsDespiteOtherFailures(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	for _, d := range []string{xpc, filepath.Join(root, "private/var/staged_system_apps/Broken.app")} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	cache := filepath.Join(xpc, "launchd.plist")
	const lsdKey = "/System/Library/LaunchDaemons/com.apple.lsd.plist"
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{
		lsdKey: map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"},
		packageJobKey + "org.example.daemon.plist": map[string]any{
			"Label": "org.example.daemon", "Program": "/var/jb/usr/libexec/exampled", "RunAtLoad": true},
	}}); err != nil {
		t.Fatal(err)
	}
	// And a list of the daemons tweaks ask for, of a tweak that is no longer there.
	tweaks := filepath.Join(root, "private/var/jb/usr/lib/TweakInject")
	list := filepath.Join(root, tweakDaemonsPath)
	for _, d := range []string{tweaks, filepath.Dir(list)} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(list, []byte("akd\nmediaserverd\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(tweaks, "Left.plist"), []byte(`{ Filter = { Executables = ( akd ); }; }`), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(tweaks, "Left.dylib"), nil, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root, "-packages"}); err == nil {
		t.Fatal("the broken staged app went unreported")
	}
	if raw, err := os.ReadFile(list); err != nil || string(raw) != "akd\n" {
		t.Errorf("list after a failed preparation = %q, %v", raw, err)
	}
	if err := jobCmd([]string{"-root", root}); err == nil {
		t.Fatal("the broken staged app went unreported")
	}
	if _, err := os.Stat(list); !os.IsNotExist(err) {
		t.Error("the list is still there with packages off", err)
	}
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds := doc["LaunchDaemons"].(map[string]any)
	if _, there := lds[packageJobKey+"org.example.daemon.plist"]; there {
		t.Error("the package's daemon is still registered")
	}
	if _, there := lds[lsdKey]; !there {
		t.Error("the system's job is gone")
	}
}

func TestSyncTweakDaemons(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "private/var/jb/usr/lib/TweakInject")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	list := filepath.Join(root, tweakDaemonsPath)
	tweak := func(name, filter string, library bool) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(dir, name+".plist"), []byte(filter), 0o644); err != nil {
			t.Fatal(err)
		}
		if library {
			if err := os.WriteFile(filepath.Join(dir, name+".dylib"), nil, 0o755); err != nil {
				t.Fatal(err)
			}
		}
	}
	// No tweak: no list.
	if err := syncTweakDaemons(root, true); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(list); !os.IsNotExist(err) {
		t.Fatal("a list without tweaks", err)
	}

	// As tweaks write them: the old text form, and XML.
	tweak("Apps", `{ Filter = { Bundles = ( "com.apple.springboard" ); }; }`, true)
	tweak("Daemons", `{ Filter = { Executables = ( mediaserverd, "akd", launchd, "idroid-installd", "a/b", "" ); }; }`, true)
	tweak("Xml", `<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict><key>Filter</key><dict>
<key>Executables</key><array><string>akd</string><string>backboardd</string></array></dict></dict></plist>`, true)
	tweak("NoLibrary", `{ Filter = { Executables = ( locationd ); }; }`, false)
	tweak("Broken", `{ Filter = `, true)
	for range 2 {
		if err := syncTweakDaemons(root, true); err != nil {
			t.Fatal(err)
		}
		raw, err := os.ReadFile(list)
		if err != nil || string(raw) != "akd\nbackboardd\nmediaserverd\n" {
			t.Fatalf("list = %q, %v", raw, err)
		}
	}
	// The setting off: no list, and none to remove the next time.
	for range 2 {
		if err := syncTweakDaemons(root, false); err != nil {
			t.Fatal(err)
		}
		if _, err := os.Stat(list); !os.IsNotExist(err) {
			t.Fatal("a list with packages off", err)
		}
	}
}
