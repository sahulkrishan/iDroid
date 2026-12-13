// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"syscall"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestPreferMacLoginJPEG(t *testing.T) {
	root := t.TempDir()
	const aerial = "/System/Library/Wallpapers/.default/DefaultAerial"
	dir := filepath.Join(root, "System/Library/CoreServices")
	jpeg := filepath.Join(root, aerial+".jpg")
	for _, d := range []string{dir, filepath.Dir(jpeg)} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	heic := filepath.Join(dir, "DefaultDesktop.heic")
	if err := os.Symlink(aerial+".heic", heic); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(aerial+".jpg", filepath.Join(dir, "DefaultBackground.jpg")); err != nil {
		t.Fatal(err)
	}
	if err := preferMacLoginJPEG(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(heic); err != nil {
		t.Fatal("lost selector without JPEG fallback", err)
	}
	if err := os.WriteFile(jpeg, []byte("jpeg"), 0o644); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if err := preferMacLoginJPEG(root); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := os.Lstat(heic); !os.IsNotExist(err) {
		t.Fatal("HEIC still selected", err)
	}
	if target, err := os.Readlink(heic + ".idroid-original"); err != nil || target != aerial+".heic" {
		t.Fatalf("original link = %q, %v", target, err)
	}
}

func TestEnsureOwnJobs(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	cache := filepath.Join(xpc, "launchd.plist")
	firmware := map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{
		"/System/Library/LaunchDaemons/com.apple.lsd.plist": firmware}}); err != nil {
		t.Fatal(err)
	}
	if err := ensureOwnJobs(root); err != nil {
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
	lds := doc["LaunchDaemons"].(map[string]any)
	if !reflect.DeepEqual(lds[installerJobKey], installerJob()) {
		t.Errorf("installer job = %#v", lds[installerJobKey])
	}
	if !reflect.DeepEqual(lds["/System/Library/LaunchDaemons/com.apple.lsd.plist"], firmware) {
		t.Errorf("firmware job changed: %#v", lds["/System/Library/LaunchDaemons/com.apple.lsd.plist"])
	}

	// Once there, the cache is left as it is.
	st, _ := os.Stat(cache)
	if err := os.Chtimes(cache, st.ModTime().Add(-3600e9), st.ModTime().Add(-3600e9)); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(cache)
	if err := ensureOwnJobs(root); err != nil {
		t.Fatal(err)
	}
	after, _ := os.Stat(cache)
	if !after.ModTime().Equal(before.ModTime()) {
		t.Error("the cache was written again")
	}
}

func TestEnsureOwnJobsNoCache(t *testing.T) {
	if err := ensureOwnJobs(t.TempDir()); err != nil {
		t.Fatal(err)
	}
}

func TestDNSJob(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
	daemon := filepath.Join(root, "usr/libexec/idroid-dns")
	for _, file := range []string{cache, daemon} {
		if err := os.MkdirAll(filepath.Dir(file), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	const service = "com.apple.dnssd.service"
	const control = "com.apple.mDNSResponder.control"
	mdns := map[string]any{"MachServices": map[string]any{service: true, control: true}}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{mdnsJobKey: mdns}}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(daemon, nil, 0o755); err != nil {
		t.Fatal(err)
	}
	for _, installed := range []bool{true, true, false} {
		if !installed {
			if err := os.Remove(daemon); err != nil {
				t.Fatal(err)
			}
		}
		if err := ensureOwnJobs(root); err != nil {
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
		jobs := doc["LaunchDaemons"].(map[string]any)
		services := jobs[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
		job, ok := jobs[dnsJobKey].(map[string]any)
		if ok != installed || services[control] != true || (services[service] == true) == installed {
			t.Fatalf("installed=%t: DNS job %#v, mDNS services %#v", installed, job, services)
		}
		if installed && job["MachServices"].(map[string]any)[service] != true {
			t.Fatal("bridge did not claim DNS-SD")
		}
		if installed && (job["RunAtLoad"] != true || job["KeepAlive"] != true) {
			t.Fatalf("bridge does not start with the system: %#v", job)
		}
	}
}

// `fwprep job` restores previously pruned jobs and extensions without a firmware install.
// v7 predates eager chronod, v10 still disabled photoanalysisd, v11 siriactionsd and linkd,
// v12 intelligentroutingd and generativeexperiencesd, v13 kept the iPad's fairplayd.A2, v14
// the App Store's daemons, and v15 duetexpertd and mobileassetd.
func TestJobRepruneOldRoot(t *testing.T) {
	for _, stamp := range []string{"p1-2-v3\n", "p1-2-v7\n", "p1-2-v10\n", "p1-2-v11\n", "p1-2-v12\n", "p1-2-v13\n", "p1-2-v14\n", "p1-2-v15\n", "p1-2-v16\n", ""} {
		name := strings.TrimSpace(stamp)
		if name == "" {
			name = "unstamped"
		}
		t.Run(name, func(t *testing.T) { repruneOldRoot(t, stamp) })
	}
}

// pruneLaunchdCache alone, as a failure after it would leave the cache: iDroid's jobs are in it.
func TestPruneKeepsOwnJobs(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	cache := filepath.Join(xpc, "launchd.plist")
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	raw, _ := os.ReadFile(cache)
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	if doc["LaunchDaemons"].(map[string]any)[installerJobKey] == nil {
		t.Error("installer job missing after prune")
	}
}

func repruneOldRoot(t *testing.T, stamp string) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	db := filepath.Join(root, "private/var/db/com.apple.xpc.launchd")
	for _, d := range []string{xpc, db} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	const chronodKey = "/System/Library/LaunchDaemons/com.apple.chronod.plist"
	onDemand := []string{
		"com.apple.photoanalysisd", "com.apple.siriactionsd", "com.apple.linkd",
		"com.apple.intelligentroutingd", "com.apple.generativeexperiencesd",
		"com.apple.amsaccountsd", "com.apple.appstored", "com.apple.itunesstored",
		"com.apple.jetpackassetd", "com.apple.duetexpertd", "com.apple.mobileassetd",
	}
	jobKey := func(label string) string { return "/System/Library/LaunchDaemons/" + label + ".plist" }
	original := map[string]any{
		chronodKey: map[string]any{
			"Label": "com.apple.chronod", "RunAtLoad": true,
			"MachServices": map[string]any{"com.apple.chronoservices": true}},
	}
	overrides := map[string]any{"com.apple.chronod": true, "com.example.kept": true}
	for _, label := range onDemand {
		original[jobKey(label)] = map[string]any{
			"Label": label, "MachServices": map[string]any{label + ".example": true},
			"RunAtLoad": true, "KeepAlive": true, "LaunchEvents": map[string]any{}}
		overrides[label] = true
	}
	const fairplay = "com.apple.fairplayd.A2"
	original[jobKey(fairplay)] = map[string]any{
		"Label": fairplay, "MachServices": map[string]any{"com.apple.fairplayd.versioned": true}}
	const poster = "/System/Library/ExtensionKit/Extensions/CollectionsPoster.appex"
	cache := filepath.Join(xpc, "launchd.plist")
	if err := writePlist(cache+".orig", map[string]any{
		"LaunchDaemons": original,
		"AppExtensions": map[string]any{poster: map[string]any{}},
	}); err != nil {
		t.Fatal(err)
	}
	// As the older prune left it.
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{}, "AppExtensions": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if stamp != "" {
		if err := os.WriteFile(filepath.Join(xpc, ".launchd.pruned"), []byte(stamp), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	if err := writePlist(filepath.Join(db, "disabled.plist"), overrides); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	raw, _ := os.ReadFile(cache)
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	jobs := doc["LaunchDaemons"].(map[string]any)
	job, ok := jobs[chronodKey].(map[string]any)
	if !ok || job["RunAtLoad"] != true || job["MachServices"] == nil {
		t.Errorf("chronod job = %#v, want its RunAtLoad kept and its Mach service", job)
	}
	for _, label := range onDemand {
		want := map[string]any{"Label": label, "MachServices": map[string]any{label + ".example": true}}
		if got := jobs[jobKey(label)]; !reflect.DeepEqual(got, want) {
			t.Errorf("%s job = %#v, want its Mach services only on demand", label, got)
		}
	}
	if jobs[installerJobKey] == nil {
		t.Error("installer job missing")
	}
	if jobs[jobKey(fairplay)] != nil {
		t.Error("fairplayd.A2 still holds its Mach services")
	}
	if _, ok := doc["AppExtensions"].(map[string]any)[poster]; !ok {
		t.Error("poster extension still pruned")
	}
	var disabled map[string]any
	raw, _ = os.ReadFile(filepath.Join(db, "disabled.plist"))
	if _, err := plist.Unmarshal(raw, &disabled); err != nil {
		t.Fatal(err)
	}
	if _, ok := disabled["com.apple.chronod"]; ok {
		t.Error("chronod still in disabled.plist")
	}
	for _, label := range onDemand {
		if _, ok := disabled[label]; ok {
			t.Errorf("%s still in disabled.plist", label)
		}
	}
	if disabled[fairplay] != true {
		t.Error("fairplayd.A2 not in disabled.plist")
	}
	if disabled["com.example.kept"] != true {
		t.Error("unrelated disabled override was lost")
	}
	if b, _ := os.ReadFile(filepath.Join(xpc, ".launchd.pruned")); string(b) != launchdPruneVersion {
		t.Errorf("stamp = %q", b)
	}
}

func TestPruneLaunchdCacheRebuildsZeroedOrMissing(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	cache := filepath.Join(xpc, "launchd.plist")
	orig := map[string]any{
		"LaunchDaemons": map[string]any{
			"/System/Library/LaunchDaemons/com.apple.chronod.plist": map[string]any{
				"Label":        "com.apple.chronod",
				"RunAtLoad":    true,
				"MachServices": map[string]any{"com.apple.chronod": true},
			},
		},
		"AppExtensions": map[string]any{},
	}
	if err := writePlist(cache, orig); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("initial prune: %v", err)
	}

	// Zero-filled launchd.plist with matching .launchd.pruned stamp must rebuild from .orig.
	if err := os.WriteFile(cache, make([]byte, 8192), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("rebuild zeroed launchd.plist: %v", err)
	}
	if !validBinaryPlist(cache) {
		t.Fatal("rebuilt launchd.plist is not a valid binary plist")
	}

	// Missing launchd.plist with intact .orig and matching stamp must also rebuild.
	if err := os.Remove(cache); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("rebuild missing launchd.plist: %v", err)
	}
	if !validBinaryPlist(cache) {
		t.Fatal("rebuilt missing launchd.plist is not a valid binary plist")
	}
}

// disableDaemons writes via temp+rename, so a failing update leaves existing overrides intact.
func TestDisableDaemonsPreservesExistingOnFailure(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root ignores directory write permissions")
	}
	db := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
	if err := os.MkdirAll(db, 0o755); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(db, "disabled.plist")
	if err := writePlist(path, map[string]any{
		"com.apple.chronod": true,
		"com.example.kept":  true,
	}); err != nil {
		t.Fatal(err)
	}
	before, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(db, 0o555); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(db, 0o755)

	if err := disableDaemons(db, false); err == nil {
		t.Fatal("expected error writing into read-only directory")
	}
	after, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if string(after) != string(before) {
		t.Errorf("disabled.plist was modified on failed write")
	}
	if _, err := os.Stat(filepath.Join(db, "disabled.migrated")); !os.IsNotExist(err) {
		t.Errorf("disabled.migrated created despite failed write: %v", err)
	}
}

// A watch's root gets its cache's patches of this version once; a phone's root is left alone,
// and so is a watch's root that has no cache yet.
func TestWatchCachePatchesAreRefreshedOnce(t *testing.T) {
	mk := func(product string, cache bool) string {
		root := t.TempDir()
		cs := filepath.Join(root, "System/Library/CoreServices")
		if err := os.MkdirAll(cs, 0o755); err != nil {
			t.Fatal(err)
		}
		b, err := plist.Marshal(map[string]any{"ProductName": product}, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(cs, "SystemVersion.plist"), b, 0o644); err != nil {
			t.Fatal(err)
		}
		if cache {
			dir := filepath.Join(root, "System/Library/Caches/com.apple.dyld")
			if err := os.MkdirAll(dir, 0o755); err != nil {
				t.Fatal(err)
			}
			// Not a cache's header: patchCache leaves such a file alone.
			if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), make([]byte, 4096), 0o644); err != nil {
				t.Fatal(err)
			}
		}
		return root
	}
	stamp := func(root string) string {
		b, _ := os.ReadFile(filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version"))
		return string(b)
	}
	for _, c := range []struct {
		product string
		cache   bool
		want    string
	}{
		{"iPhone OS", true, ""},
		{"Watch OS", false, ""},
		{"Watch OS", true, watchCachePatchVersion},
	} {
		root := mk(c.product, c.cache)
		for i := 0; i < 2; i++ {
			if err := refreshWatchCachePatches(root); err != nil {
				t.Fatalf("%s cache=%v: %v", c.product, c.cache, err)
			}
		}
		if got := stamp(root); got != c.want {
			t.Errorf("%s cache=%v: stamp %q, want %q", c.product, c.cache, got, c.want)
		}
	}

	// macOS roots refresh cache patches under System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld.
	for _, hasCache := range []bool{false, true} {
		root := mk("macOS", false)
		if hasCache {
			dir := filepath.Join(root, "System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld")
			if err := os.MkdirAll(dir, 0o755); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), make([]byte, 4096), 0o555); err != nil {
				t.Fatal(err)
			}
		}
		for i := 0; i < 2; i++ {
			if err := refreshMacCachePatches(root); err != nil {
				t.Fatalf("macOS cache=%v: %v", hasCache, err)
			}
		}
		want := ""
		if hasCache {
			want = macCachePatchVersion
		}
		if got := stamp(root); got != want {
			t.Errorf("macOS cache=%v: stamp %q, want %q", hasCache, got, want)
		}
	}
}

// What a cache's patches replaced is kept beside it, for the cache it was taken from; a word
// kept by an earlier run stays, and a cache without a list of its own keeps nothing.
func TestReplacedWordsAreKeptBesideTheCache(t *testing.T) {
	dir := t.TempDir()
	set := func(uuid string, words map[uint64]uint32) {
		replaced.Lock()
		replaced.uuid, replaced.words = uuid, words
		replaced.Unlock()
	}
	read := func() string {
		b, _ := os.ReadFile(filepath.Join(dir, restoreFile))
		return string(b)
	}
	defer set("", map[uint64]uint32{})

	set("", map[uint64]uint32{0x1000: 1})
	if err := saveReplaced(dir); err != nil || read() != "" {
		t.Fatalf("a cache without a list of its own: %v, %q", err, read())
	}
	set("aa", map[uint64]uint32{0x2000: 0x22, 0x1000: 0x11})
	if err := saveReplaced(dir); err != nil {
		t.Fatal(err)
	}
	if got, want := read(), "uuid aa\n1000 00000011\n2000 00000022\n"; got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
	// A later run that patches one more place, and finds 0x1000 already patched by itself.
	set("aa", map[uint64]uint32{0x3000: 0x33})
	if err := saveReplaced(dir); err != nil {
		t.Fatal(err)
	}
	if got, want := read(), "uuid aa\n1000 00000011\n2000 00000022\n3000 00000033\n"; got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
	// The same address again: the file's word is the firmware's and stays.
	set("aa", map[uint64]uint32{0x1000: 0x99})
	if err := saveReplaced(dir); err != nil {
		t.Fatal(err)
	}
	if got, want := read(), "uuid aa\n1000 00000011\n2000 00000022\n3000 00000033\n"; got != want {
		t.Fatalf("the kept word was replaced: %q", got)
	}
	// Another cache in the same place: its words alone.
	set("bb", map[uint64]uint32{0x1000: 0x44})
	if err := saveReplaced(dir); err != nil {
		t.Fatal(err)
	}
	if got, want := read(), "uuid bb\n1000 00000044\n"; got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
}

// The second file has the replaced words that are not the window server's, for a GPU that
// draws for the apps alone; a cache without a list of its own, or without the first file,
// gets none.
func TestTheAppsRestoreFileLeavesOutTheWindowServer(t *testing.T) {
	dir := t.TempDir()
	read := func() string {
		b, _ := os.ReadFile(filepath.Join(dir, appsRestoreFile))
		return string(b)
	}
	if err := saveAppsRestore(dir); err != nil || read() != "" {
		t.Fatalf("without the first file: %v, %q", err, read())
	}
	const uuid = "uuid 5d2c3c24243038ad87c8de1e45cab89c\n"
	all := uuid + "183aca964 00000001\n183e08b14 00000002\n183e08b18 00000003\n1c3c03cfc 00000004\n"
	if err := os.WriteFile(filepath.Join(dir, restoreFile), []byte(all), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := saveAppsRestore(dir); err != nil {
		t.Fatal(err)
	}
	if got, want := read(), uuid+"1c3c03cfc 00000004\n"; got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
	other := t.TempDir()
	if err := os.WriteFile(filepath.Join(other, restoreFile), []byte("uuid aa\n1000 00000011\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := saveAppsRestore(other); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(other, appsRestoreFile)); err == nil {
		t.Fatal("a cache without a list of its own got the second file")
	}
}

// What a fresh preparation and a run of the patches alone both end with: the words this run
// replaced go to the first file, and the second is made from it in the same step.
func TestBothRestoreFilesAreWrittenTogether(t *testing.T) {
	const uuid = "5d2c3c24243038ad87c8de1e45cab89c"
	if _, ok := patchesByCache[uuid]; !ok {
		t.Fatalf("no patches listed for %s", uuid)
	}
	replaced.Lock()
	oldUUID, oldWords := replaced.uuid, replaced.words
	replaced.uuid, replaced.words = uuid, map[uint64]uint32{0x183aca964: 1, 0x1c3c03cfc: 4}
	replaced.Unlock()
	defer func() {
		replaced.Lock()
		replaced.uuid, replaced.words = oldUUID, oldWords
		replaced.Unlock()
	}()
	dir := t.TempDir()
	if err := saveRestoreFiles(dir); err != nil {
		t.Fatal(err)
	}
	first, _ := os.ReadFile(filepath.Join(dir, restoreFile))
	if got, want := string(first), "uuid "+uuid+"\n183aca964 00000001\n1c3c03cfc 00000004\n"; got != want {
		t.Fatalf("the first file: got %q, want %q", got, want)
	}
	second, _ := os.ReadFile(filepath.Join(dir, appsRestoreFile))
	if got, want := string(second), "uuid "+uuid+"\n1c3c03cfc 00000004\n"; got != want {
		t.Fatalf("the second file: got %q, want %q", got, want)
	}
}

// locationd, back on for the phone's motion sensors, stays off on a watch, which has none.
func TestLocationdIsThePhonesAlone(t *testing.T) {
	for _, watch := range []bool{false, true} {
		db := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
		if err := disableDaemons(db, watch); err != nil {
			t.Fatal(err)
		}
		var disabled map[string]any
		raw, err := os.ReadFile(filepath.Join(db, "disabled.plist"))
		if err != nil {
			t.Fatal(err)
		}
		if _, err := plist.Unmarshal(raw, &disabled); err != nil {
			t.Fatal(err)
		}
		if _, off := disabled["com.apple.locationd"]; off != watch {
			t.Errorf("watch %t: locationd disabled %t", watch, off)
		}
	}
}

// sharingd is not disabled: it serves the share sheet's activity list, and an old root that
// has it disabled gets it back.
func TestSharingdServesTheShareSheet(t *testing.T) {
	for _, l := range launchdDisabledLabels {
		if l == "com.apple.sharingd" {
			t.Fatal("sharingd is in launchdDisabledLabels")
		}
	}
	db := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
	if err := os.MkdirAll(db, 0o755); err != nil {
		t.Fatal(err)
	}
	old, err := plist.MarshalIndent(map[string]any{"com.apple.sharingd": true}, plist.XMLFormat, "\t")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(db, "disabled.plist"), old, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := disableDaemons(db, false); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(db, "disabled.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var disabled map[string]any
	if _, err := plist.Unmarshal(raw, &disabled); err != nil {
		t.Fatal(err)
	}
	if _, off := disabled["com.apple.sharingd"]; off {
		t.Error("sharingd still disabled on a root that had it so")
	}
}

// siriactionsd and linkd are not disabled: a Control widget's action is made a
// CHSIntentReference through them, and an old root that has them disabled gets them back.
func TestControlWidgetIntentDaemons(t *testing.T) {
	labels := []string{"com.apple.siriactionsd", "com.apple.linkd"}
	for _, l := range launchdDisabledLabels {
		for _, want := range labels {
			if l == want {
				t.Fatalf("%s is in launchdDisabledLabels", want)
			}
		}
	}
	db := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
	if err := os.MkdirAll(db, 0o755); err != nil {
		t.Fatal(err)
	}
	old, err := plist.MarshalIndent(map[string]any{labels[0]: true, labels[1]: true}, plist.XMLFormat, "\t")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(db, "disabled.plist"), old, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := disableDaemons(db, false); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(db, "disabled.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var disabled map[string]any
	if _, err := plist.Unmarshal(raw, &disabled); err != nil {
		t.Fatal(err)
	}
	for _, l := range labels {
		if _, off := disabled[l]; off {
			t.Errorf("%s still disabled on a root that had it so", l)
		}
	}
}

func TestPrepareMacOSDataUmaskAndLaunchAgents(t *testing.T) {
	root := t.TempDir()
	// Seed minimal SSV layout: templates, launchd.plist, and 3 sample LaunchAgents (core, disabled, non-core).
	for _, d := range []string{
		"System/Library/Templates/Data/private/etc",
		"System/Library/Templates/Data/private/var/db",
		"System/Library/xpc",
		"System/Library/LaunchDaemons",
		"System/Library/LaunchAgents",
		"usr/bin",
		"usr/libexec",
	} {
		if err := os.MkdirAll(filepath.Join(root, d), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(root, "usr/bin/ruby"), []byte("x"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "usr/libexec/stub"), []byte("x"), 0o755); err != nil {
		t.Fatal(err)
	}
	agentSpec := func(label string) map[string]any {
		return map[string]any{
			"Label":        label,
			"Program":      "/usr/libexec/stub",
			"RunAtLoad":    true,
			"KeepAlive":    true,
			"LaunchEvents": map[string]any{"x": true},
		}
	}
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist"), map[string]any{
		"LaunchDaemons": map[string]any{
			"/System/Library/LaunchAgents/com.apple.Finder.plist":    agentSpec("com.apple.Finder"),
			"/System/Library/LaunchAgents/com.apple.Siri.plist":      agentSpec("com.apple.Siri.agent"),
			"/System/Library/LaunchAgents/com.apple.someother.plist": agentSpec("com.apple.someother"),
		},
	}); err != nil {
		t.Fatal(err)
	}
	writeAgent := func(name, label string) {
		p := filepath.Join(root, "System/Library/LaunchAgents", name)
		if err := writeXMLPlist(p, agentSpec(label)); err != nil {
			t.Fatal(err)
		}
	}
	writeAgent("com.apple.Finder.plist", "com.apple.Finder")
	writeAgent("com.apple.Siri.plist", "com.apple.Siri.agent")
	writeAgent("com.apple.someother.plist", "com.apple.someother")

	// Simulate Android Zygote's umask 0077.
	oldMask := syscall.Umask(0o077)
	defer syscall.Umask(oldMask)

	if err := prepareMacOSData(root); err != nil {
		t.Fatalf("prepareMacOSData: %v", err)
	}

	// Verify /.resolve/33 -> .. symlink and non-0700/0600 permissions.
	if target, err := os.Readlink(filepath.Join(root, ".resolve/33")); err != nil || target != ".." {
		t.Fatalf(".resolve/33 = %q (%v), want \"..\"", target, err)
	}
	for _, check := range []struct {
		rel  string
		want os.FileMode
	}{
		{"private/etc", 0o755},
		{"private/var", 0o755},
		{"private/var/db", 0o755},
		{"private/var/db/.AppleSetupDone", 0o644},
		{"Library/Preferences/com.apple.windowserver.plist", 0o644},
		{"private/var/db/dslocal/nodes/Default/users/darwin.plist", 0o600},
		{"Library/Preferences/com.apple.loginwindow.plist", 0o644},
	} {
		st, err := os.Stat(filepath.Join(root, check.rel))
		if err != nil {
			t.Fatalf("stat %s: %v", check.rel, err)
		}
		if st.Mode().Perm() != check.want {
			t.Errorf("%s mode = %#o, want %#o", check.rel, st.Mode().Perm(), check.want)
		}
	}

	// Verify 8-bit framebuffer prefs.
	rawWS, err := os.ReadFile(filepath.Join(root, "Library/Preferences/com.apple.windowserver.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var ws map[string]any
	if _, err := plist.Unmarshal(rawWS, &ws); err != nil {
		t.Fatal(err)
	}
	if ws["CAEnableDeepFramebuffer"] != false || ws["CADeviceUseCIF10"] != false || ws["CAUseSWCursor"] != true {
		t.Fatalf("windowserver prefs = %#v", ws)
	}

	// Verify LaunchAgents pruning: Finder kept with RunAtLoad, Siri removed, someother stripped to on-demand.
	if _, err := os.Stat(filepath.Join(root, "System/Library/LaunchAgents/com.apple.Siri.plist")); err == nil {
		t.Error("disabled agent com.apple.Siri.plist was not removed")
	}
	readAgent := func(name string) map[string]any {
		b, err := os.ReadFile(filepath.Join(root, "System/Library/LaunchAgents", name))
		if err != nil {
			t.Fatalf("read %s: %v", name, err)
		}
		var m map[string]any
		if _, err := plist.Unmarshal(b, &m); err != nil {
			t.Fatalf("unmarshal %s: %v", name, err)
		}
		return m
	}
	if finder := readAgent("com.apple.Finder.plist"); finder["RunAtLoad"] != true {
		t.Errorf("core agent Finder lost RunAtLoad: %#v", finder)
	}
	if other := readAgent("com.apple.someother.plist"); other["RunAtLoad"] != nil || other["KeepAlive"] != nil || other["LaunchEvents"] != nil {
		t.Errorf("non-core agent was not stripped to on-demand: %#v", other)
	}
	for _, retired := range []string{
		"System/Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		"Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		"Library/Application Support/iDroid/desktop-init.rb",
		"Library/Application Support/iDroid/wallpaper.jpg",
	} {
		if _, err := os.Stat(filepath.Join(root, retired)); err == nil {
			t.Errorf("retired desktop backdrop artifact still created: %s", retired)
		}
	}
	rawCache, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/launchd.plist"))
	if err != nil {
		t.Fatalf("read launchd.plist: %v", err)
	}
	var cacheDoc map[string]any
	if _, err := plist.Unmarshal(rawCache, &cacheDoc); err != nil {
		t.Fatalf("unmarshal launchd.plist: %v", err)
	}
	lds, _ := cacheDoc["LaunchDaemons"].(map[string]any)
	if lds["/System/Library/LaunchAgents/dev.idroid.macos.desktop.plist"] != nil {
		t.Error("retired desktop backdrop agent should not be registered in launchd.plist")
	}
	if lds["/System/Library/LaunchAgents/com.apple.Siri.plist"] != nil {
		t.Error("disabled agent Siri was not removed from launchd.plist")
	}
	if cachedFinder, _ := lds["/System/Library/LaunchAgents/com.apple.Finder.plist"].(map[string]any); cachedFinder["RunAtLoad"] != true {
		t.Errorf("core agent Finder lost RunAtLoad in launchd.plist: %#v", cachedFinder)
	}
	if cachedOther, _ := lds["/System/Library/LaunchAgents/com.apple.someother.plist"].(map[string]any); cachedOther["RunAtLoad"] != nil || cachedOther["KeepAlive"] != nil {
		t.Errorf("non-core agent was not stripped in launchd.plist: %#v", cachedOther)
	}

	// Verify repairMacOSData preserves unrelated user/system preferences while updating FB keys.
	gpPath := filepath.Join(root, "Library/Preferences/.GlobalPreferences.plist")
	if err := writePlist(gpPath, map[string]any{
		"AppleInterfaceStyle":     "Dark",
		"CAEnableDeepFramebuffer": true,
	}); err != nil {
		t.Fatal(err)
	}
	if err := repairMacOSData(root); err != nil {
		t.Fatalf("repairMacOSData: %v", err)
	}
	rawGP, err := os.ReadFile(gpPath)
	if err != nil {
		t.Fatal(err)
	}
	var gp map[string]any
	if _, err := plist.Unmarshal(rawGP, &gp); err != nil {
		t.Fatal(err)
	}
	if gp["AppleInterfaceStyle"] != "Dark" {
		t.Errorf("repairMacOSData discarded sentinel preference: %#v", gp)
	}
	if gp["CAEnableDeepFramebuffer"] != false || gp["CADeviceUseCIF10"] != false || gp["CAUseSWCursor"] != true {
		t.Errorf("repairMacOSData did not enforce 8-bit FB prefs: %#v", gp)
	}

	// Verify undecodable existing preference files return an error and are not clobbered.
	corrupt := []byte("not a valid plist")
	if err := os.WriteFile(gpPath, corrupt, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := ensureMacFramebufferPrefs(root); err == nil {
		t.Fatal("ensureMacFramebufferPrefs succeeded on undecodable plist")
	}
	gotCorrupt, err := os.ReadFile(gpPath)
	if err != nil {
		t.Fatal(err)
	}
	if string(gotCorrupt) != string(corrupt) {
		t.Fatalf("undecodable plist was modified: got %q, want %q", gotCorrupt, corrupt)
	}
}

// TestRefreshMacLaunchdPrunesOnce verifies that `fwprep job` re-prunes an older macOS root
// from its .orig backup under Android's umask 0077, strips newly disabled daemons/agents
// (including daemon-side PowerUIAgent, airportd, replayd, and axassetsd), removes legacy
// desktop backdrop helper files and jobs, stamps .launchd.pruned, and skips subsequent runs once current.
func TestRefreshMacLaunchdPrunesOnce(t *testing.T) {
	root := t.TempDir()
	for _, rel := range []string{
		"System/Library/CoreServices",
		"System/Library/xpc",
		"System/Library/LaunchDaemons",
		"System/Library/LaunchAgents",
		"Library/Apple/System/Library/LaunchDaemons",
		"Library/Apple/System/Library/LaunchAgents",
		"Library/Apple/System/Library/PrivateFrameworks/DeviceInterface.framework/Support",
		"Library/LaunchAgents",
		"Library/Application Support/iDroid",
		"System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/Contents",
	} {
		if err := os.MkdirAll(filepath.Join(root, rel), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	sysVer, err := plist.Marshal(map[string]any{"ProductName": "macOS"}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"), sysVer, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "Library/Application Support/iDroid/desktop-init.rb"), []byte("#!/usr/bin/ruby\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "Library/Application Support/iDroid/wallpaper.jpg"), []byte("legacy-jpg"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "Library/LaunchAgents/dev.idroid.macos.desktop.plist"), []byte("<plist/>"), 0o644); err != nil {
		t.Fatal(err)
	}

	origCache := map[string]any{
		"LaunchDaemons": map[string]any{
			"/System/Library/LaunchDaemons/com.apple.WindowServer.plist": map[string]any{
				"Label": "com.apple.WindowServer", "RunAtLoad": true,
			},
			"/System/Library/LaunchDaemons/com.apple.powerd.plist": map[string]any{
				"Label": "com.apple.powerd", "KeepAlive": true,
				"MachServices": map[string]any{"com.apple.PowerManagement.control": true},
			},
			"/System/Library/LaunchDaemons/com.apple.airportd.plist": map[string]any{
				"Label": "com.apple.airportd", "MachServices": map[string]any{"com.apple.airportd": true},
			},
			"/System/Library/LaunchDaemons/com.apple.PowerUIAgent.plist": map[string]any{
				"Label": "com.apple.PowerUIAgent", "MachServices": map[string]any{"com.apple.PowerUIAgent": true},
			},
			"/System/Library/LaunchAgents/com.apple.Finder.plist": map[string]any{
				"Label": "com.apple.Finder", "RunAtLoad": true,
			},
			"/System/Library/LaunchAgents/com.apple.replayd.plist": map[string]any{
				"Label": "com.apple.replayd", "MachServices": map[string]any{"com.apple.replayd": true},
			},
			"/System/Library/LaunchAgents/com.apple.accessibility.axassetsd.plist": map[string]any{
				"Label": "com.apple.accessibility.axassetsd", "MachServices": map[string]any{"com.apple.axassetsd": true},
			},
			"/System/Library/LaunchAgents/dev.idroid.macos.desktop.plist": map[string]any{
				"Label": "dev.idroid.macos.desktop", "KeepAlive": true,
			},
		},
	}
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	if err := writePlist(cachePath, origCache); err != nil {
		t.Fatal(err)
	}
	for name, job := range map[string]map[string]any{
		"com.apple.Finder.plist":                  {"Label": "com.apple.Finder", "RunAtLoad": true},
		"com.apple.replayd.plist":                 {"Label": "com.apple.replayd"},
		"com.apple.accessibility.axassetsd.plist": {"Label": "com.apple.accessibility.axassetsd"},
		"dev.idroid.macos.desktop.plist":          {"Label": "dev.idroid.macos.desktop", "KeepAlive": true},
	} {
		b, err := plist.Marshal(job, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(root, "System/Library/LaunchAgents", name), b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for name, job := range map[string]map[string]any{
		"com.apple.usbmuxd.plist": {
			"Label": "com.apple.usbmuxd", "RunAtLoad": true, "KeepAlive": true,
		},
		"com.apple.XProtect.daemon.scan.startup.plist": {
			"Label": "com.apple.XProtect.daemon.scan.startup", "RunAtLoad": true,
		},
	} {
		b, err := plist.Marshal(job, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(root, "Library/Apple/System/Library/LaunchDaemons", name), b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	deviceIfaceTarget := filepath.Join(root, "Library/Apple/System/Library/PrivateFrameworks/DeviceInterface.framework/Support/com.apple.deviceinterfaced.plist")
	deviceIfaceBytes, err := plist.Marshal(map[string]any{
		"Label":        "com.apple.deviceinterfaced",
		"MachServices": map[string]any{"com.apple.deviceinterfaced.device-interface-client": true},
		"LaunchEvents": map[string]any{"com.apple.iokit.matching": map[string]any{"usb": true}},
	}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(deviceIfaceTarget, deviceIfaceBytes, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("../PrivateFrameworks/DeviceInterface.framework/Support/com.apple.deviceinterfaced.plist",
		filepath.Join(root, "Library/Apple/System/Library/LaunchDaemons/com.apple.deviceinterfaced.plist")); err != nil {
		t.Fatal(err)
	}
	xpAgentBytes, err := plist.Marshal(map[string]any{
		"Label":     "com.apple.XProtect.agent.scan.startup",
		"RunAtLoad": true,
	}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "Library/Apple/System/Library/LaunchAgents/com.apple.XProtect.agent.scan.startup.plist"), xpAgentBytes, 0o644); err != nil {
		t.Fatal(err)
	}

	oldMask := syscall.Umask(0o077)
	err = jobCmd([]string{"-root", root})
	syscall.Umask(oldMask)
	if err != nil {
		t.Fatalf("jobCmd: %v", err)
	}

	stampPath := filepath.Join(root, "System/Library/xpc/.launchd.pruned")
	if b, err := os.ReadFile(stampPath); err != nil || string(b) != macLaunchdPruneVersion {
		t.Fatalf("stamp = %q (%v), want %q", b, err, macLaunchdPruneVersion)
	}
	for _, rel := range []string{
		"System/Library/LaunchDaemons",
		"System/Library/LaunchAgents",
		"Library/Apple/System/Library/LaunchDaemons",
		"Library/Apple/System/Library/LaunchAgents",
	} {
		st, err := os.Stat(filepath.Join(root, rel))
		if err != nil {
			t.Fatalf("stat %s: %v", rel, err)
		}
		if st.Mode().Perm() != 0o755 {
			t.Errorf("%s mode = %#o, want 0755", rel, st.Mode().Perm())
		}
	}

	raw, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds := doc["LaunchDaemons"].(map[string]any)
	for _, removed := range []string{
		"/System/Library/LaunchDaemons/com.apple.airportd.plist",
		"/System/Library/LaunchDaemons/com.apple.PowerUIAgent.plist",
		"/System/Library/LaunchAgents/com.apple.replayd.plist",
		"/System/Library/LaunchAgents/com.apple.accessibility.axassetsd.plist",
		"/System/Library/LaunchAgents/dev.idroid.macos.desktop.plist",
	} {
		if lds[removed] != nil {
			t.Errorf("expected %s pruned from launchd.plist", removed)
		}
	}
	if lds["/System/Library/LaunchDaemons/com.apple.WindowServer.plist"] == nil {
		t.Error("WindowServer was unexpectedly removed")
	}
	pd, _ := lds["/System/Library/LaunchDaemons/com.apple.powerd.plist"].(map[string]any)
	if pd == nil {
		t.Error("com.apple.powerd was unexpectedly removed")
	} else if _, hasKeepAlive := pd["KeepAlive"]; hasKeepAlive {
		t.Error("expected KeepAlive stripped from com.apple.powerd (on-demand via MachServices)")
	}
	if lds["/System/Library/LaunchAgents/com.apple.Finder.plist"] == nil {
		t.Error("Finder was unexpectedly removed")
	}
	for _, removed := range []string{
		"System/Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		"Library/LaunchAgents/dev.idroid.macos.desktop.plist",
		"Library/Application Support/iDroid/desktop-init.rb",
		"Library/Application Support/iDroid/wallpaper.jpg",
		"Library/Application Support/iDroid",
		"System/Library/LaunchAgents/com.apple.replayd.plist",
		"Library/Apple/System/Library/LaunchDaemons/com.apple.usbmuxd.plist",
	} {
		if _, err := os.Stat(filepath.Join(root, removed)); !os.IsNotExist(err) {
			t.Errorf("expected %s removed after refresh (err=%v)", removed, err)
		}
	}
	// XProtect startup scan definitions must keep their original startup triggers intact.
	for _, rel := range []string{
		"Library/Apple/System/Library/LaunchDaemons/com.apple.XProtect.daemon.scan.startup.plist",
		"Library/Apple/System/Library/LaunchAgents/com.apple.XProtect.agent.scan.startup.plist",
	} {
		b, err := os.ReadFile(filepath.Join(root, rel))
		if err != nil {
			t.Fatalf("read %s: %v", rel, err)
		}
		var job map[string]any
		if _, err := plist.Unmarshal(b, &job); err != nil {
			t.Fatalf("unmarshal %s: %v", rel, err)
		}
		if runAtLoad, _ := job["RunAtLoad"].(bool); !runAtLoad {
			t.Errorf("%s lost RunAtLoad; XProtect jobs must remain intact", rel)
		}
	}
	// Non-security hardware overlay jobs (including relative symlinks) lose LaunchEvents
	// while keeping their on-demand MachServices intact.
	{
		rel := "Library/Apple/System/Library/LaunchDaemons/com.apple.deviceinterfaced.plist"
		b, err := os.ReadFile(filepath.Join(root, rel))
		if err != nil {
			t.Fatalf("read %s: %v", rel, err)
		}
		var job map[string]any
		if _, err := plist.Unmarshal(b, &job); err != nil {
			t.Fatalf("unmarshal %s: %v", rel, err)
		}
		for _, k := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents", "StartInterval", "StartCalendarInterval"} {
			if _, exists := job[k]; exists {
				t.Errorf("%s still has %s after refresh", rel, k)
			}
		}
		if _, ok := job["MachServices"].(map[string]any); !ok {
			t.Error("com.apple.deviceinterfaced.plist lost MachServices")
		}
	}

	if _, err := os.Stat(filepath.Join(root, "System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver")); !os.IsNotExist(err) {
		t.Errorf("expected BTAudioHALPlugin.driver moved out of HAL dir (err=%v)", err)
	}
	if _, err := os.Stat(filepath.Join(root, "System/Library/Audio/Plug-Ins/HAL.disabled/BTAudioHALPlugin.driver")); err != nil {
		t.Errorf("expected BTAudioHALPlugin.driver archived under HAL.disabled: %v", err)
	}

	// Second run with matching stamp must be a no-op (overwrite launchd.plist with sentinel and ensure untouched).
	sentinel := []byte("sentinel-keep")
	if err := os.Chmod(cachePath, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(cachePath, sentinel, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("second jobCmd: %v", err)
	}
	got, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != string(sentinel) {
		t.Errorf("second jobCmd rewrote launchd.plist despite current stamp")
	}
}

func TestRefreshMacLoginHint(t *testing.T) {
	mkMacRoot := func(t *testing.T) string {
		t.Helper()
		root := t.TempDir()
		cs := filepath.Join(root, "System/Library/CoreServices")
		if err := os.MkdirAll(cs, 0o755); err != nil {
			t.Fatal(err)
		}
		b, err := plist.Marshal(map[string]any{"ProductName": "macOS"}, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(cs, "SystemVersion.plist"), b, 0o644); err != nil {
			t.Fatal(err)
		}
		return root
	}
	writeDarwinUser := func(t *testing.T, root, pw string, salt []byte, iter int, withHint bool) string {
		t.Helper()
		entropy := pbkdf2SHA512([]byte(pw), salt, iter, 128)
		shadowBytes, err := plist.Marshal(map[string]any{
			"SALTED-SHA512-PBKDF2": map[string]any{
				"entropy":    entropy,
				"iterations": iter,
				"salt":       salt,
			},
			"SRP-RFC5054-4096-SHA512-PBKDF2": map[string]any{
				"salt": salt,
			},
		}, plist.BinaryFormat)
		if err != nil {
			t.Fatal(err)
		}
		rec := map[string]any{
			"name":           []string{"darwin"},
			"ShadowHashData": [][]byte{shadowBytes},
		}
		if withHint {
			rec["hint"] = []string{"custom hint"}
		}
		p := filepath.Join(root, "private/var/db/dslocal/nodes/Default/users/darwin.plist")
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := writePlist(p, rec); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(p, 0o600); err != nil {
			t.Fatal(err)
		}
		return p
	}

	// 1. Existing root with re-salted "darwin" hash and prior loginwindow keys upgrades once under umask 0077.
	t.Run("upgrades default password once and respects later opt-out", func(t *testing.T) {
		root := mkMacRoot(t)
		userPath := writeDarwinUser(t, root, "darwin", []byte("resalted-by-opendirectoryd-32byt"), 1024, false)
		lwPath := filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")
		if err := os.MkdirAll(filepath.Dir(lwPath), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := writePlist(lwPath, map[string]any{
			"lastUserName": "darwin",
			"RecentUsers":  []string{"darwin"},
		}); err != nil {
			t.Fatal(err)
		}

		oldMask := syscall.Umask(0o077)
		defer syscall.Umask(oldMask)

		if err := refreshMacLoginHint(root); err != nil {
			t.Fatalf("refreshMacLoginHint: %v", err)
		}

		rawLW, err := os.ReadFile(lwPath)
		if err != nil {
			t.Fatal(err)
		}
		var lw map[string]any
		if _, err := plist.Unmarshal(rawLW, &lw); err != nil {
			t.Fatal(err)
		}
		if lw["LoginwindowText"] != macPasswordHint || lw["lastUserName"] != "darwin" {
			t.Errorf("com.apple.loginwindow.plist = %#v", lw)
		}
		if st, err := os.Stat(lwPath); err != nil || st.Mode().Perm() != 0o644 {
			t.Errorf("com.apple.loginwindow.plist mode = %v (%v), want 0644", st, err)
		}

		rawUser, err := os.ReadFile(userPath)
		if err != nil {
			t.Fatal(err)
		}
		var user map[string]any
		if _, err := plist.Unmarshal(rawUser, &user); err != nil {
			t.Fatal(err)
		}
		if !plistNonEmptyStringSlice(user["hint"]) {
			t.Errorf("darwin.plist hint not set: %#v", user)
		}
		if st, err := os.Stat(userPath); err != nil || st.Mode().Perm() != 0o600 {
			t.Errorf("darwin.plist mode = %v (%v), want 0600", st, err)
		}
		if b, _ := os.ReadFile(filepath.Join(root, macLoginHintStamp)); string(b) != macLoginHintVersion {
			t.Errorf("stamp = %q, want %q", b, macLoginHintVersion)
		}

		// User clears the lock-screen banner: subsequent boots must not re-add it.
		delete(lw, "LoginwindowText")
		if err := writePlist(lwPath, lw); err != nil {
			t.Fatal(err)
		}
		if err := refreshMacLoginHint(root); err != nil {
			t.Fatalf("repeat refreshMacLoginHint: %v", err)
		}
		rawLW, _ = os.ReadFile(lwPath)
		lw = nil
		_, _ = plist.Unmarshal(rawLW, &lw)
		if _, exists := lw["LoginwindowText"]; exists {
			t.Errorf("LoginwindowText was re-added after opt-out: %#v", lw)
		}
	})

	// 2. Changed password is left untouched and stamped.
	t.Run("skips custom password", func(t *testing.T) {
		root := mkMacRoot(t)
		userPath := writeDarwinUser(t, root, "custom-secret", []byte("custom-salt-1234"), 1024, false)
		if err := refreshMacLoginHint(root); err != nil {
			t.Fatalf("refreshMacLoginHint: %v", err)
		}
		if _, err := os.Stat(filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")); !os.IsNotExist(err) {
			t.Errorf("com.apple.loginwindow.plist written for custom password")
		}
		rawUser, _ := os.ReadFile(userPath)
		var user map[string]any
		_, _ = plist.Unmarshal(rawUser, &user)
		if plistNonEmptyStringSlice(user["hint"]) {
			t.Errorf("hint added for custom password: %#v", user)
		}
		if b, _ := os.ReadFile(filepath.Join(root, macLoginHintStamp)); string(b) != macLoginHintVersion {
			t.Errorf("stamp = %q, want %q", b, macLoginHintVersion)
		}
	})

	// 3. Existing custom LoginwindowText is preserved.
	t.Run("preserves custom LoginwindowText", func(t *testing.T) {
		root := mkMacRoot(t)
		writeDarwinUser(t, root, "darwin", []byte("salt-12345678901"), 1024, true)
		lwPath := filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")
		if err := os.MkdirAll(filepath.Dir(lwPath), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := writePlist(lwPath, map[string]any{"LoginwindowText": "Custom Banner"}); err != nil {
			t.Fatal(err)
		}
		if err := refreshMacLoginHint(root); err != nil {
			t.Fatalf("refreshMacLoginHint: %v", err)
		}
		rawLW, _ := os.ReadFile(lwPath)
		var lw map[string]any
		_, _ = plist.Unmarshal(rawLW, &lw)
		if lw["LoginwindowText"] != "Custom Banner" {
			t.Errorf("LoginwindowText = %#v, want Custom Banner", lw["LoginwindowText"])
		}
	})

	// 4. Corrupt loginwindow plist returns an error without clobbering or stamping.
	t.Run("corrupt loginwindow plist fails without mutating", func(t *testing.T) {
		root := mkMacRoot(t)
		userPath := writeDarwinUser(t, root, "darwin", []byte("salt-12345678901"), 1024, false)
		lwPath := filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")
		if err := os.MkdirAll(filepath.Dir(lwPath), 0o755); err != nil {
			t.Fatal(err)
		}
		corrupt := []byte("not a plist")
		if err := os.WriteFile(lwPath, corrupt, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := refreshMacLoginHint(root); err == nil {
			t.Fatal("expected error for corrupt com.apple.loginwindow.plist")
		}
		if got, _ := os.ReadFile(lwPath); !bytes.Equal(got, corrupt) {
			t.Errorf("corrupt plist was modified: %q", got)
		}
		rawUser, _ := os.ReadFile(userPath)
		var user map[string]any
		_, _ = plist.Unmarshal(rawUser, &user)
		if plistNonEmptyStringSlice(user["hint"]) {
			t.Errorf("darwin.plist was mutated before loginwindow validation failed")
		}
		if _, err := os.Stat(filepath.Join(root, macLoginHintStamp)); !os.IsNotExist(err) {
			t.Errorf("stamp created despite error")
		}
	})

	// 5. Uninitialized root without darwin.plist is a no-op and does not stamp.
	t.Run("missing darwin.plist does not stamp", func(t *testing.T) {
		root := mkMacRoot(t)
		if err := refreshMacLoginHint(root); err != nil {
			t.Fatalf("refreshMacLoginHint: %v", err)
		}
		if _, err := os.Stat(filepath.Join(root, macLoginHintStamp)); !os.IsNotExist(err) {
			t.Errorf("stamp created before darwin.plist exists")
		}
	})

	// 6. Existing explicitly empty LoginwindowText is preserved (not replaced).
	t.Run("preserves explicitly empty LoginwindowText", func(t *testing.T) {
		root := mkMacRoot(t)
		writeDarwinUser(t, root, "darwin", []byte("salt-12345678901"), 1024, true)
		lwPath := filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")
		if err := os.MkdirAll(filepath.Dir(lwPath), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := writePlist(lwPath, map[string]any{"LoginwindowText": ""}); err != nil {
			t.Fatal(err)
		}
		if err := refreshMacLoginHint(root); err != nil {
			t.Fatalf("refreshMacLoginHint: %v", err)
		}
		rawLW, _ := os.ReadFile(lwPath)
		var lw map[string]any
		_, _ = plist.Unmarshal(rawLW, &lw)
		got, exists := lw["LoginwindowText"]
		if !exists || got != "" {
			t.Errorf("LoginwindowText = %#v (exists=%v), want empty string", got, exists)
		}
	})

	// 7. A corrupt loginwindow plist must not block refreshMacCachePatches / repairMacOSData in jobCmd.
	t.Run("jobCmd runs cache repairs before failing on corrupt loginwindow plist", func(t *testing.T) {
		root := mkMacRoot(t)
		writeDarwinUser(t, root, "darwin", []byte("salt-12345678901"), 1024, false)
		lwPath := filepath.Join(root, "Library/Preferences/com.apple.loginwindow.plist")
		if err := os.MkdirAll(filepath.Dir(lwPath), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(lwPath, []byte("not a plist"), 0o644); err != nil {
			t.Fatal(err)
		}
		// Seed a dummy cache file + outdated stamp so refreshMacCachePatches runs repairMacOSData.
		dyldDir := filepath.Join(root, "System/Library/dyld")
		if err := os.MkdirAll(dyldDir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dyldDir, "dyld_shared_cache_arm64e"), []byte("not-a-cache"), 0o644); err != nil {
			t.Fatal(err)
		}
		stampPath := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
		if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(stampPath, []byte("old\n"), 0o644); err != nil {
			t.Fatal(err)
		}

		if err := jobCmd([]string{"-root", root}); err == nil {
			t.Fatal("expected jobCmd error for corrupt com.apple.loginwindow.plist")
		}
		if b, err := os.ReadFile(stampPath); err != nil || string(b) != macCachePatchVersion {
			t.Errorf("cache-patches.version = %q (%v), want %q (repairMacOSData should have run)", b, err, macCachePatchVersion)
		}
	})
}

func TestEnsureMacDNSJob(t *testing.T) {
	root := t.TempDir()
	for _, rel := range []string{
		"System/Library/CoreServices",
		"System/Library/xpc",
		"System/Library/LaunchDaemons",
		"usr/libexec",
		"usr/sbin",
	} {
		if err := os.MkdirAll(filepath.Join(root, rel), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	sysVer, err := plist.Marshal(map[string]any{"ProductName": "macOS"}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"), sysVer, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "usr/sbin/mDNSResponder"), []byte("bin"), 0o755); err != nil {
		t.Fatal(err)
	}
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	origCache := map[string]any{
		"LaunchDaemons": map[string]any{
			mdnsJobKey: map[string]any{
				"Label":            "com.apple.mDNSResponder.reloaded",
				"ProgramArguments": []any{"/usr/sbin/mDNSResponder"},
				"MachServices": map[string]any{
					"com.apple.dnssd.service":        true,
					"com.apple.mDNSResponder.control": true,
				},
			},
		},
	}
	if err := writePlist(cachePath, origCache); err != nil {
		t.Fatal(err)
	}

	// 1. Without /usr/libexec/idroid-dns, mDNSResponder keeps com.apple.dnssd.service.
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd without idroid-dns: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist")); !os.IsNotExist(err) {
		t.Fatalf("dev.idroid.dns.plist unexpectedly created without binary")
	}

	// 2. Installing /usr/libexec/idroid-dns hands com.apple.dnssd.service to dev.idroid.dns.
	dnsBin := filepath.Join(root, "usr/libexec/idroid-dns")
	if err := os.WriteFile(dnsBin, []byte("dns"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd with idroid-dns: %v", err)
	}
	raw, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds := doc["LaunchDaemons"].(map[string]any)
	dnsJob, _ := lds[dnsJobKey].(map[string]any)
	if dnsJob == nil || dnsJob["UserName"] != "root" {
		t.Fatalf("dns job = %#v, want UserName root", dnsJob)
	}
	mdnsServices := lds[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
	if mdnsServices["com.apple.dnssd.service"] != nil {
		t.Error("mDNSResponder still owns com.apple.dnssd.service in launchd.plist")
	}
	if mdnsServices["com.apple.mDNSResponder.control"] != true {
		t.Error("mDNSResponder lost unrelated MachService")
	}
	if _, err := os.Stat(filepath.Join(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist")); err != nil {
		t.Errorf("missing dev.idroid.dns.plist on disk: %v", err)
	}

	// 3. Removing /usr/libexec/idroid-dns restores mDNSResponder's service and removes plist.
	if err := os.Remove(dnsBin); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd after removing idroid-dns: %v", err)
	}
	raw, err = os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	doc = nil
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds = doc["LaunchDaemons"].(map[string]any)
	if lds[dnsJobKey] != nil {
		t.Error("dev.idroid.dns still in launchd.plist after binary removed")
	}
	mdnsServices = lds[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
	if mdnsServices["com.apple.dnssd.service"] != true {
		t.Error("mDNSResponder did not regain com.apple.dnssd.service")
	}
	if _, err := os.Stat(filepath.Join(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist")); !os.IsNotExist(err) {
		t.Errorf("dev.idroid.dns.plist still exists after binary removed (err=%v)", err)
	}

	// 4. An outdated cache-patches.version triggers repairMacOSData -> applyMacLaunchdPruning
	// inside refreshMacCachePatches; jobCmd must still leave dev.idroid.dns registered in a
	// single invocation (not wiped by re-pruning from launchd.plist.orig).
	if err := os.WriteFile(dnsBin, []byte("dns"), 0o755); err != nil {
		t.Fatal(err)
	}
	dyldDir := filepath.Join(root, "System/Library/dyld")
	if err := os.MkdirAll(dyldDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dyldDir, "dyld_shared_cache_arm64e"), []byte("not-a-cache"), 0o644); err != nil {
		t.Fatal(err)
	}
	stampPath := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(stampPath, []byte("old\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd with outdated cache-patches.version: %v", err)
	}
	raw, err = os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	doc = nil
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds = doc["LaunchDaemons"].(map[string]any)
	if lds[dnsJobKey] == nil {
		t.Error("dev.idroid.dns was wiped from launchd.plist after refreshMacCachePatches")
	}
	mdnsServices = lds[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
	if mdnsServices["com.apple.dnssd.service"] != nil {
		t.Error("mDNSResponder regained com.apple.dnssd.service after refreshMacCachePatches")
	}
	if _, err := os.Stat(filepath.Join(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist")); err != nil {
		t.Errorf("dev.idroid.dns.plist missing after refreshMacCachePatches: %v", err)
	}

	// 5. Removing both the binary and the standalone plist while dev.idroid.dns remains in
	// launchd.plist must still clean launchd.plist and restore mDNSResponder's service.
	if err := os.Remove(dnsBin); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist")); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd after removing binary and standalone plist: %v", err)
	}
	raw, err = os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	doc = nil
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds = doc["LaunchDaemons"].(map[string]any)
	if lds[dnsJobKey] != nil {
		t.Error("dev.idroid.dns still in launchd.plist after both binary and standalone plist removed")
	}
	mdnsServices = lds[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
	if mdnsServices["com.apple.dnssd.service"] != true {
		t.Error("mDNSResponder did not regain com.apple.dnssd.service after both binary and standalone plist removed")
	}
}

func TestRefreshMacDefaultWallpaper(t *testing.T) {
	mkRoot := func(t *testing.T, withPicture bool) string {
		t.Helper()
		root := t.TempDir()
		for _, rel := range []string{
			"System/Library/CoreServices",
			"Users/darwin/Library",
		} {
			if err := os.MkdirAll(filepath.Join(root, rel), 0o755); err != nil {
				t.Fatal(err)
			}
		}
		sysVer, err := plist.Marshal(map[string]any{"ProductName": "macOS"}, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"), sysVer, 0o644); err != nil {
			t.Fatal(err)
		}
		if withPicture {
			pic := filepath.Join(root, macDefaultWallpaperRelPath)
			if err := os.MkdirAll(filepath.Dir(pic), 0o755); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(pic, []byte("heic"), 0o444); err != nil {
				t.Fatal(err)
			}
		}
		return root
	}

	writeChoice := func(t *testing.T, root, provider string) string {
		t.Helper()
		idx := filepath.Join(root, macWallpaperStoreRelPath)
		if err := os.MkdirAll(filepath.Dir(idx), 0o700); err != nil {
			t.Fatal(err)
		}
		sec := map[string]any{
			"Type": "linked",
			"Linked": map[string]any{
				"Content": map[string]any{
					"Choices": []any{map[string]any{
						"Provider":      provider,
						"Files":         []any{},
						"Configuration": []byte{},
					}},
				},
			},
		}
		if err := writePlist(idx, map[string]any{
			"AllSpacesAndDisplays": sec,
			"SystemDefault":        sec,
			"Spaces":               map[string]any{},
			"Displays":             map[string]any{},
		}); err != nil {
			t.Fatal(err)
		}
		return idx
	}

	readProviderAndURL := func(t *testing.T, idx string) (string, string) {
		t.Helper()
		raw, err := os.ReadFile(idx)
		if err != nil {
			t.Fatal(err)
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		all := doc["AllSpacesAndDisplays"].(map[string]any)
		linked := all["Linked"].(map[string]any)
		content := linked["Content"].(map[string]any)
		choice := content["Choices"].([]any)[0].(map[string]any)
		prov, _ := choice["Provider"].(string)
		var urlStr string
		if cfgBytes, _ := choice["Configuration"].([]byte); len(cfgBytes) > 0 {
			var cfg map[string]any
			if _, err := plist.Unmarshal(cfgBytes, &cfg); err == nil {
				if u, ok := cfg["url"].(map[string]any); ok {
					urlStr, _ = u["relative"].(string)
				}
			}
		}
		return prov, urlStr
	}

	t.Run("seeds fresh root without existing Store directory or Index.plist", func(t *testing.T) {
		root := mkRoot(t, true)
		idx := filepath.Join(root, macWallpaperStoreRelPath)
		storeDir := filepath.Dir(idx)
		if _, err := os.Stat(storeDir); !os.IsNotExist(err) {
			t.Fatalf("expected no Store directory before seeding (err=%v)", err)
		}

		oldMask := syscall.Umask(0o077)
		err := refreshMacDefaultWallpaper(root)
		syscall.Umask(oldMask)
		if err != nil {
			t.Fatalf("refreshMacDefaultWallpaper: %v", err)
		}

		prov, urlStr := readProviderAndURL(t, idx)
		if prov != "com.apple.wallpaper.choice.image" || urlStr != macDefaultWallpaperURL {
			t.Fatalf("got (%q, %q), want (%q, %q)", prov, urlStr, "com.apple.wallpaper.choice.image", macDefaultWallpaperURL)
		}
		if st, err := os.Stat(storeDir); err != nil || st.Mode().Perm() != 0o700 {
			t.Errorf("Store dir mode = %#o (%v), want 0700", st.Mode().Perm(), err)
		}
		if st, err := os.Stat(idx); err != nil || st.Mode().Perm() != 0o600 {
			t.Errorf("Index.plist mode = %#o (%v), want 0600", st.Mode().Perm(), err)
		}
		if b, err := os.ReadFile(filepath.Join(root, macWallpaperDefaultStamp)); err != nil || string(b) != macWallpaperDefaultVersion {
			t.Errorf("stamp = %q (%v), want %q", b, err, macWallpaperDefaultVersion)
		}
	})

	t.Run("upgrades unmodified default once and respects later opt-out", func(t *testing.T) {
		root := mkRoot(t, true)
		idx := writeChoice(t, root, "default")

		oldMask := syscall.Umask(0o077)
		err := refreshMacDefaultWallpaper(root)
		syscall.Umask(oldMask)
		if err != nil {
			t.Fatalf("refreshMacDefaultWallpaper: %v", err)
		}

		prov, urlStr := readProviderAndURL(t, idx)
		if prov != "com.apple.wallpaper.choice.image" || urlStr != macDefaultWallpaperURL {
			t.Fatalf("got (%q, %q), want (%q, %q)", prov, urlStr, "com.apple.wallpaper.choice.image", macDefaultWallpaperURL)
		}
		st, err := os.Stat(idx)
		if err != nil || st.Mode().Perm() != 0o600 {
			t.Errorf("Index.plist mode = %#o (%v), want 0600", st.Mode().Perm(), err)
		}

		// User later switches back to default: stamp must prevent re-overwriting.
		writeChoice(t, root, "default")
		if err := refreshMacDefaultWallpaper(root); err != nil {
			t.Fatalf("second refreshMacDefaultWallpaper: %v", err)
		}
		if prov, _ := readProviderAndURL(t, idx); prov != "default" {
			t.Errorf("provider after second run = %q, want %q", prov, "default")
		}
	})

	t.Run("preserves custom user wallpaper", func(t *testing.T) {
		root := mkRoot(t, true)
		idx := writeChoice(t, root, "com.apple.wallpaper.choice.color")
		before, err := os.ReadFile(idx)
		if err != nil {
			t.Fatal(err)
		}
		if err := refreshMacDefaultWallpaper(root); err != nil {
			t.Fatalf("refreshMacDefaultWallpaper: %v", err)
		}
		after, err := os.ReadFile(idx)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(after, before) {
			t.Errorf("custom wallpaper store was modified")
		}
		if b, err := os.ReadFile(filepath.Join(root, macWallpaperDefaultStamp)); err != nil || string(b) != macWallpaperDefaultVersion {
			t.Errorf("stamp = %q (%v), want %q", b, err, macWallpaperDefaultVersion)
		}
	})

	t.Run("preserves per-Space, per-display, unlinked, and unrecognized stores", func(t *testing.T) {
		defaultLinked := func() map[string]any {
			return map[string]any{
				"Type": "linked",
				"Linked": map[string]any{
					"Content": map[string]any{
						"Choices": []any{map[string]any{
							"Provider":      "default",
							"Files":         []any{},
							"Configuration": []byte{},
						}},
					},
				},
			}
		}
		cases := []struct {
			name string
			doc  map[string]any
		}{
			{
				name: "per-Space override",
				doc: map[string]any{
					"AllSpacesAndDisplays": defaultLinked(),
					"SystemDefault":        defaultLinked(),
					"Spaces": map[string]any{
						"space-1": map[string]any{"Default": defaultLinked()},
					},
					"Displays": map[string]any{},
				},
			},
			{
				name: "per-display override",
				doc: map[string]any{
					"AllSpacesAndDisplays": defaultLinked(),
					"SystemDefault":        defaultLinked(),
					"Spaces":               map[string]any{},
					"Displays": map[string]any{
						"display-1": map[string]any{"Default": defaultLinked()},
					},
				},
			},
			{
				name: "unlinked individual desktop and idle",
				doc: map[string]any{
					"AllSpacesAndDisplays": map[string]any{
						"Type":    "individual",
						"Desktop": map[string]any{"Content": map[string]any{"Choices": []any{map[string]any{"Provider": "com.apple.wallpaper.choice.color"}}}},
						"Idle":    map[string]any{"Content": map[string]any{"Choices": []any{map[string]any{"Provider": "default"}}}},
					},
					"SystemDefault": defaultLinked(),
					"Spaces":        map[string]any{},
					"Displays":      map[string]any{},
				},
			},
			{
				name: "empty choices unrecognized layout",
				doc: map[string]any{
					"AllSpacesAndDisplays": map[string]any{
						"Type": "linked",
						"Linked": map[string]any{
							"Content": map[string]any{
								"Choices": []any{},
							},
						},
					},
					"Spaces":   map[string]any{},
					"Displays": map[string]any{},
				},
			},
			{
				name: "empty store document",
				doc:  map[string]any{},
			},
			{
				name: "non-default SystemDefault",
				doc: map[string]any{
					"AllSpacesAndDisplays": defaultLinked(),
					"SystemDefault": map[string]any{
						"Type": "linked",
						"Linked": map[string]any{
							"Content": map[string]any{
								"Choices": []any{map[string]any{"Provider": "com.apple.wallpaper.choice.color"}},
							},
						},
					},
					"Spaces":   map[string]any{},
					"Displays": map[string]any{},
				},
			},
		}

		for _, tc := range cases {
			t.Run(tc.name, func(t *testing.T) {
				root := mkRoot(t, true)
				idx := filepath.Join(root, macWallpaperStoreRelPath)
				if err := os.MkdirAll(filepath.Dir(idx), 0o700); err != nil {
					t.Fatal(err)
				}
				if err := writePlist(idx, tc.doc); err != nil {
					t.Fatal(err)
				}
				before, err := os.ReadFile(idx)
				if err != nil {
					t.Fatal(err)
				}
				if err := refreshMacDefaultWallpaper(root); err != nil {
					t.Fatalf("refreshMacDefaultWallpaper: %v", err)
				}
				after, err := os.ReadFile(idx)
				if err != nil {
					t.Fatal(err)
				}
				if !bytes.Equal(after, before) {
					t.Errorf("%s: Index.plist was unexpectedly modified", tc.name)
				}
				if b, err := os.ReadFile(filepath.Join(root, macWallpaperDefaultStamp)); err != nil || string(b) != macWallpaperDefaultVersion {
					t.Errorf("stamp = %q (%v), want %q", b, err, macWallpaperDefaultVersion)
				}
			})
		}
	})

	t.Run("skips when wallpaper asset absent without stamping", func(t *testing.T) {
		root := mkRoot(t, false)
		if err := refreshMacDefaultWallpaper(root); err != nil {
			t.Fatalf("refreshMacDefaultWallpaper: %v", err)
		}
		if _, err := os.Stat(filepath.Join(root, macWallpaperStoreRelPath)); !os.IsNotExist(err) {
			t.Errorf("expected no Index.plist when asset absent (err=%v)", err)
		}
		if _, err := os.Stat(filepath.Join(root, macWallpaperDefaultStamp)); !os.IsNotExist(err) {
			t.Errorf("expected no stamp when asset absent (err=%v)", err)
		}
	})
}
