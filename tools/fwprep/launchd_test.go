// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"syscall"
	"testing"
	"time"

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
// the App Store's daemons, v15 duetexpertd and mobileassetd, v16 the Apple Account, iCloud
// and Find My services, v17 bookassetd, v18 the Wallet and Screen Time widgets' data
// services, v19 dmd, v20 homed, v21 biomed and spotlight.IndexAgent, and v22 searchd
// and rapportd. v23 kept lskdd. v24 still pruned weatherd's background events.
// v25 disabled accessoryd. v26 still pruned the RunAtLoad of remindd and mobiletimerd (#740).
// v27 kept com.apple.fileindexerd, which crash-loops on ENODEV during boot.
// v29 still removed corespeechd and disabled its Mach services. v30 still disabled gamepolicyd.
func TestJobRepruneOldRoot(t *testing.T) {
	for _, stamp := range []string{"p1-2-v3\n", "p1-2-v7\n", "p1-2-v10\n", "p1-2-v11\n", "p1-2-v12\n", "p1-2-v13\n", "p1-2-v14\n", "p1-2-v15\n", "p1-2-v16\n", "p1-2-v17\n", "p1-2-v18\n", "p1-2-v19\n", "p1-2-v20\n", "p1-2-v21\n", "p1-2-v22\n", "p1-2-v23\n", "p1-2-v24\n", "p1-2-v25\n", "p1-2-v26\n", "p1-2-v27\n", "p1-2-v29\n", "p1-2-v30\n", "p1-2-v31\n", ""} {
		name := strings.TrimSpace(stamp)
		if name == "" {
			name = "unstamped"
		}
		t.Run(name, func(t *testing.T) { repruneRoot(t, stamp, false, false) })
	}
	t.Run("fresh", func(t *testing.T) { repruneRoot(t, "", true, false) })
	t.Run("broken-staged-app", func(t *testing.T) { repruneRoot(t, "p1-2-v14\n", false, true) })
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

func TestPruneRejectsIncompleteFirstBackup(t *testing.T) {
	for _, bad := range []map[string]any{
		{},
		{"LaunchDaemons": []any{}},
	} {
		root := t.TempDir()
		xpc := filepath.Join(root, "System/Library/xpc")
		if err := os.MkdirAll(xpc, 0o755); err != nil {
			t.Fatal(err)
		}
		cache := filepath.Join(xpc, "launchd.plist")
		if err := writePlist(cache, bad); err != nil {
			t.Fatal(err)
		}
		if err := pruneLaunchdCache(root); err == nil {
			t.Error("accepted an input without a LaunchDaemons dictionary")
		}
		for _, path := range []string{cache + ".orig", filepath.Join(xpc, ".launchd.pruned")} {
			if _, err := os.Stat(path); !os.IsNotExist(err) {
				t.Errorf("invalid input left %s: %v", path, err)
			}
		}
		const key = "/System/Library/LaunchDaemons/test.kept.plist"
		job := map[string]any{"Label": "test.kept", "MachServices": map[string]any{"test.kept": true}}
		if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{key: job}}); err != nil {
			t.Fatal(err)
		}
		if err := pruneLaunchdCache(root); err != nil {
			t.Fatal(err)
		}
		// A later prune must also use the corrected source, not the first bad input.
		if err := os.Remove(filepath.Join(xpc, ".launchd.pruned")); err != nil {
			t.Fatal(err)
		}
		if err := pruneLaunchdCache(root); err != nil {
			t.Fatal(err)
		}
		jobs, _ := readDict(t, cache)["LaunchDaemons"].(map[string]any)
		if _, ok := jobs[key]; !ok {
			t.Error("retry lost the corrected input's native job")
		}
	}
}

func repruneRoot(t *testing.T, stamp string, fresh, brokenApp bool) {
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
		"com.apple.corespeechd",
		"com.apple.photoanalysisd", "com.apple.siriactionsd", "com.apple.linkd",
		"com.apple.intelligentroutingd", "com.apple.generativeexperiencesd",
		"com.apple.amsaccountsd", "com.apple.appstored", "com.apple.itunesstored",
		"com.apple.jetpackassetd", "com.apple.duetexpertd", "com.apple.mobileassetd",
		"com.apple.cloudd", "com.apple.apsd", "com.apple.appleaccountd",
		"com.apple.appleidsetupd", "com.apple.akd", "com.apple.cdpd",
		"com.apple.followupd", "com.apple.adid", "com.apple.ctkd",
		"com.apple.identityservicesd", "com.apple.syncdefaultsd",
		"com.apple.findmy.findmylocated", "com.apple.icloud.findmydeviced",
		"com.apple.icloud.searchpartyd",
		"com.apple.financed", "com.apple.ScreenTimeAgent", "com.apple.dmd", "com.apple.homed",
		"com.apple.rapportd",
		"com.apple.biomed", "com.apple.searchd", "com.apple.spotlight.IndexAgent",
		"com.apple.accessoryd",
	}
	jobKey := func(label string) string { return "/System/Library/LaunchDaemons/" + label + ".plist" }
	weather := map[string]any{
		"Label":        "com.apple.weatherd",
		"MachServices": map[string]any{"example.weather": true},
		"LaunchEvents": map[string]any{
			"com.apple.xpc.activity":         map[string]any{"example.task": map[string]any{"Repeating": false}},
			"com.apple.nsurlsessiond-events": map[string]any{"example.download": map[string]any{}},
		},
	}
	original := map[string]any{
		jobKey("com.apple.weatherd"): weather,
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
	const policyKey = "/System/Library/LaunchDaemons/com.apple.gamepolicyd.plist"
	policy := map[string]any{"Label": "com.apple.gamepolicyd", "MachServices": map[string]any{"com.example.policy": true}}
	original[policyKey] = policy
	overrides["com.apple.gamepolicyd"] = true
	alertDaemons := []string{"com.apple.remindd", "com.apple.mobiletimerd"}
	for _, label := range alertDaemons {
		original[jobKey(label)] = map[string]any{
			"Label": label, "MachServices": map[string]any{label + ".example": true},
			"RunAtLoad": true, "KeepAlive": true, "LaunchEvents": map[string]any{}}
	}
	const fairplay = "com.apple.fairplayd.A2"
	original[jobKey(fairplay)] = map[string]any{
		"Label": fairplay, "MachServices": map[string]any{"com.apple.fairplayd.versioned": true}}
	const lskdd = "com.apple.lskdd"
	original[jobKey(lskdd)] = map[string]any{
		"Label": lskdd, "MachServices": map[string]any{"com.apple.lskdd.xpc": true}}
	const fileindexerd = "com.apple.fileindexerd"
	original[jobKey(fileindexerd)] = map[string]any{
		"Label": fileindexerd, "MachServices": map[string]any{"com.apple.FileIndexer": true}}
	const intelFlow = "com.apple.intelligenceflowd"
	original[jobKey(intelFlow)] = map[string]any{
		"Label": intelFlow, "MachServices": map[string]any{"com.apple.intelligenceflow.orchestrator": true}}
	const symptomsDiag = "com.apple.symptomsd-diag"
	original[jobKey(symptomsDiag)] = map[string]any{
		"Label": symptomsDiag, "MachServices": map[string]any{"com.apple.aps.diagnosticpipeline.tasking": true}}
	const poster = "/System/Library/ExtensionKit/Extensions/CollectionsPoster.appex"
	cache := filepath.Join(xpc, "launchd.plist")
	firmware := map[string]any{
		"LaunchDaemons": original,
		"AppExtensions": map[string]any{poster: map[string]any{}},
	}
	source := cache + ".orig"
	if fresh {
		source = cache
	}
	if err := writePlist(source, firmware); err != nil {
		t.Fatal(err)
	}
	originalBytes, err := os.ReadFile(source)
	if err != nil {
		t.Fatal(err)
	}
	if !fresh {
		// 旧根目录的缓存已被裁剪，原始固件只保存在 .orig 中。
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
	}
	stagedApp := filepath.Join(root, "private/var/staged_system_apps/Broken.app")
	if brokenApp {
		if err := os.MkdirAll(stagedApp, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	checkJob := func() {
		t.Helper()
		err := jobCmd([]string{"-root", root})
		if brokenApp {
			if err == nil || !strings.Contains(err.Error(), "Broken.app") || !errors.Is(err, os.ErrNotExist) {
				t.Fatalf("lost staging error: %v", err)
			}
		} else if err != nil {
			t.Fatal(err)
		}
	}
	checkJob()
	if backup, err := os.ReadFile(cache + ".orig"); err != nil || !bytes.Equal(backup, originalBytes) {
		t.Fatalf("firmware backup changed: %v", err)
	}
	var doc map[string]any
	raw, _ := os.ReadFile(cache)
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	jobs := doc["LaunchDaemons"].(map[string]any)
	job, ok := jobs[chronodKey].(map[string]any)
	if !reflect.DeepEqual(jobs[policyKey], policy) {
		t.Errorf("gamepolicyd job = %#v, want its Mach services restored", jobs[policyKey])
	}
	if !ok || job["RunAtLoad"] != true || job["MachServices"] == nil {
		t.Errorf("chronod job = %#v, want its RunAtLoad kept and its Mach service", job)
	}
	if got := jobs[jobKey("com.apple.weatherd")]; !reflect.DeepEqual(got, weather) {
		t.Errorf("weatherd job = %#v, want original events and Mach services", got)
	}
	for _, label := range onDemand {
		want := map[string]any{"Label": label, "MachServices": map[string]any{label + ".example": true}}
		if got := jobs[jobKey(label)]; !reflect.DeepEqual(got, want) {
			t.Errorf("%s job = %#v, want its Mach services only on demand", label, got)
		}
	}
	for _, label := range alertDaemons {
		want := map[string]any{"Label": label, "MachServices": map[string]any{label + ".example": true},
			"RunAtLoad": true}
		if got := jobs[jobKey(label)]; !reflect.DeepEqual(got, want) {
			t.Errorf("%s job = %#v, want its RunAtLoad and Mach services, no KeepAlive or LaunchEvents", label, got)
		}
	}
	if jobs[installerJobKey] == nil {
		t.Error("installer job missing")
	}
	if jobs[jobKey(fairplay)] != nil {
		t.Error("fairplayd.A2 still holds its Mach services")
	}
	if jobs[jobKey(lskdd)] != nil {
		t.Error("lskdd still holds its Mach services")
	}
	if jobs[jobKey(fileindexerd)] != nil {
		t.Error("fileindexerd still holds its Mach services")
	}
	if jobs[jobKey(intelFlow)] != nil {
		t.Error("intelligenceflowd still holds its Mach services")
	}
	if jobs[jobKey(symptomsDiag)] != nil {
		t.Error("symptomsd-diag still holds its Mach services")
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
	if _, ok := disabled["com.apple.gamepolicyd"]; ok {
		t.Error("gamepolicyd still in disabled.plist")
	}
	if disabled[fairplay] != true {
		t.Error("fairplayd.A2 not in disabled.plist")
	}
	if disabled[lskdd] != true {
		t.Error("lskdd not in disabled.plist")
	}
	if disabled[fileindexerd] != true {
		t.Error("fileindexerd not in disabled.plist")
	}
	if disabled[intelFlow] != true {
		t.Error("intelligenceflowd not in disabled.plist")
	}
	if disabled[symptomsDiag] != true {
		t.Error("symptomsd-diag not in disabled.plist")
	}
	if !fresh && disabled["com.example.kept"] != true {
		t.Error("unrelated disabled override was lost")
	}
	if b, _ := os.ReadFile(filepath.Join(xpc, ".launchd.pruned")); string(b) != launchdPruneVersion {
		t.Errorf("stamp = %q", b)
	}

	// 对比再次启动前后的修改时间和文件身份，检查原子替换是否被重复触发。
	paths := []string{cache, filepath.Join(db, "disabled.plist"), cache + ".orig"}
	before := make(map[string]os.FileInfo)
	for _, path := range paths {
		before[path], err = os.Stat(path)
		if err != nil {
			t.Fatal(err)
		}
	}
	checkJob()
	for _, path := range paths {
		after, err := os.Stat(path)
		if err != nil {
			t.Fatal(err)
		}
		if !os.SameFile(before[path], after) || !before[path].ModTime().Equal(after.ModTime()) {
			t.Errorf("重复启动时重写了 %s", path)
		}
	}
	if brokenApp {
		if err := writePlist(filepath.Join(stagedApp, "Info.plist"), map[string]any{"CFBundleIdentifier": "com.example.broken"}); err != nil {
			t.Fatal(err)
		}
		if err := jobCmd([]string{"-root", root}); err != nil {
			t.Fatalf("retry after repairing app: %v", err)
		}
		bundles := filepath.Join(root, "private/var/containers/Bundle/Application")
		dir := existingBundleContainers(bundles)["com.example.broken"]
		if dir == "" {
			t.Fatal("repaired app was not staged")
		}
		if _, err := os.Stat(filepath.Join(dir, "Broken.app/Info.plist")); err != nil {
			t.Fatal(err)
		}
		if _, err := os.Lstat(stagedApp); !os.IsNotExist(err) {
			t.Fatalf("repaired app left in staging: %v", err)
		}
	}
}

func TestJobStagingAndMigrationErrors(t *testing.T) {
	for _, step := range []string{"overrides", "cache"} {
		t.Run(step, func(t *testing.T) {
			root := t.TempDir()
			xpc := filepath.Join(root, "System/Library/xpc")
			disabled := filepath.Join(root, "private/var/db/com.apple.xpc.launchd/disabled.plist")
			for _, dir := range []string{xpc, filepath.Join(root, "private/var/staged_system_apps/Broken.app")} {
				if err := os.MkdirAll(dir, 0o755); err != nil {
					t.Fatal(err)
				}
			}
			cache := filepath.Join(xpc, "launchd.plist")
			if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
				t.Fatal(err)
			}
			want := "disabled.plist"
			if step == "overrides" {
				// A directory is an invalid override file even when the test runs as root.
				if err := os.MkdirAll(disabled, 0o755); err != nil {
					t.Fatal(err)
				}
			} else {
				want = "unmarshal launchd.plist"
				if err := os.WriteFile(cache, []byte("not a plist"), 0o644); err != nil {
					t.Fatal(err)
				}
			}
			err := jobCmd([]string{"-root", root})
			if err == nil || !strings.Contains(err.Error(), "Broken.app") || !strings.Contains(err.Error(), want) {
				t.Fatalf("lost staging or %s error: %v", step, err)
			}
			if !errors.Is(err, os.ErrNotExist) {
				t.Fatalf("lost wrapped staging error: %v", err)
			}
			for _, path := range []string{cache + ".orig", filepath.Join(xpc, ".launchd.pruned")} {
				if _, err := os.Lstat(path); !os.IsNotExist(err) {
					t.Errorf("cache advanced after %s failure: %s, %v", step, path, err)
				}
			}
			if step == "cache" {
				if _, err := os.Stat(disabled); err != nil {
					t.Fatalf("overrides were not written before pruning: %v", err)
				}
			}
		})
	}
}

func TestWeatherLaunchEvents(t *testing.T) {
	for _, watch := range []bool{false, true} {
		for _, hasEvents := range []bool{false, true} {
			job := map[string]any{"Label": "com.apple.weatherd", "RunAtLoad": true, "KeepAlive": true}
			if hasEvents {
				job["LaunchEvents"] = map[string]any{"example": true}
			}
			jobs := map[string]any{"weather": job}
			pruneLaunchdDocFor(map[string]any{"LaunchDaemons": jobs}, watch)
			_, kept := job["LaunchEvents"]
			if kept != (hasEvents && !watch) || job["RunAtLoad"] != nil || job["KeepAlive"] != nil {
				t.Errorf("watch=%t hasEvents=%t: unexpected weather job %#v", watch, hasEvents, job)
			}
		}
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

func TestPruneLaunchdCacheRebuildsInteriorCorruption(t *testing.T) {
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
	sumPath := filepath.Join(xpc, launchdCacheSumFile)
	beforeSum, err := os.ReadFile(sumPath)
	if err != nil {
		t.Fatalf("expected checksum stamp after prune: %v", err)
	}

	// Corrupt a nested object inside the binary plist while preserving the bplist00
	// header, 32-byte trailer, offset table, and root dictionary marker (0xD*).
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	trailer := raw[len(raw)-32:]
	offSize := int(trailer[6])
	numObjects := int(binary.BigEndian.Uint64(trailer[8:16]))
	topObject := int(binary.BigEndian.Uint64(trailer[16:24]))
	offTableOff := int(binary.BigEndian.Uint64(trailer[24:32]))
	readObjOff := func(idx int) int {
		pos := offTableOff + idx*offSize
		var off int
		for i := 0; i < offSize; i++ {
			off = (off << 8) | int(raw[pos+i])
		}
		return off
	}
	topOff := readObjOff(topObject)
	if (raw[topOff] & 0xF0) != 0xD0 {
		t.Fatalf("unexpected root marker 0x%x", raw[topOff])
	}
	corrupted := append([]byte(nil), raw...)
	corruptedObj := false
	for idx := 0; idx < numObjects; idx++ {
		if idx == topObject {
			continue
		}
		off := readObjOff(idx)
		if off <= topOff || off >= offTableOff {
			continue
		}
		// 0x7F is not a valid bplist00 object marker; header, trailer, offset table,
		// and root marker remain untouched.
		corrupted[off] = 0x7F
		corruptedObj = true
		break
	}
	if !corruptedObj {
		t.Fatal("failed to locate an interior object to corrupt")
	}
	var checkDoc map[string]any
	if _, err := plist.Unmarshal(corrupted, &checkDoc); err == nil {
		t.Fatal("test setup error: corrupted interior object unexpectedly decoded")
	}
	if err := os.WriteFile(cache, corrupted, 0o644); err != nil {
		t.Fatal(err)
	}
	if validBinaryPlist(cache) {
		t.Fatal("validBinaryPlist accepted launchd.plist with corrupted interior object")
	}

	// With matching .launchd.pruned and stale .launchd.sha256, pruneLaunchdCache must
	// detect the mismatch, fail full decode, and rebuild a valid cache from .orig.
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("rebuild after interior corruption: %v", err)
	}
	rebuilt, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(rebuilt, &doc); err != nil {
		t.Fatalf("rebuilt launchd.plist does not decode: %v", err)
	}
	lds, _ := doc["LaunchDaemons"].(map[string]any)
	if lds["/System/Library/LaunchDaemons/com.apple.chronod.plist"] == nil || lds[installerJobKey] == nil {
		t.Fatalf("rebuilt launchd.plist missing expected jobs: %#v", lds)
	}
	afterSum, err := os.ReadFile(sumPath)
	if err != nil || string(afterSum) != launchdChecksum(rebuilt) || string(afterSum) != string(beforeSum) {
		t.Fatalf("checksum stamp not refreshed after rebuild: got=%q want=%q err=%v", afterSum, beforeSum, err)
	}

	// Missing checksum stamp on an intact cache must backfill the stamp without rebuilding.
	if err := os.Remove(sumPath); err != nil {
		t.Fatal(err)
	}
	if !validBinaryPlist(cache) {
		t.Fatal("validBinaryPlist rejected intact launchd.plist without checksum stamp")
	}
	if backfilled, err := os.ReadFile(sumPath); err != nil || string(backfilled) != string(afterSum) {
		t.Fatalf("checksum stamp was not backfilled: got=%q err=%v", backfilled, err)
	}

	// Matching checksum stamp takes the fast path without reading/rebuilding from .orig.
	if err := os.WriteFile(cache+".orig", []byte("not-a-plist"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("fast path unexpectedly touched .orig: %v", err)
	}
}

func TestValidBinaryPlistStructuralChecks(t *testing.T) {
	dir := t.TempDir()
	valid := filepath.Join(dir, "valid.plist")
	if err := writePlist(valid, map[string]any{"LaunchDaemons": map[string]any{"a": "b"}}); err != nil {
		t.Fatal(err)
	}
	if !validBinaryPlist(valid) {
		t.Fatal("rejected valid binary plist dict")
	}

	raw, err := os.ReadFile(valid)
	if err != nil {
		t.Fatal(err)
	}
	cases := []struct {
		name string
		data []byte
	}{
		{"empty", nil},
		{"short", []byte("bplist00")},
		{"zeroed", make([]byte, 8192)},
		{"xml", []byte(`<?xml version="1.0"?><plist version="1.0"><dict/></plist>`)},
		{"truncated", raw[:len(raw)-16]},
		{"trailing_garbage", append(append([]byte{}, raw...), 0x00)},
	}
	for _, tc := range cases {
		p := filepath.Join(dir, tc.name+".plist")
		if err := os.WriteFile(p, tc.data, 0o644); err != nil {
			t.Fatal(err)
		}
		if validBinaryPlist(p) {
			t.Errorf("accepted invalid binary plist case %q", tc.name)
		}
	}

	arrPath := filepath.Join(dir, "array.plist")
	arrBytes, err := plist.Marshal([]any{"not", "a", "dict"}, plist.BinaryFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(arrPath, arrBytes, 0o644); err != nil {
		t.Fatal(err)
	}
	if validBinaryPlist(arrPath) {
		t.Error("accepted binary plist whose top object is an array")
	}
	if validBinaryPlist(filepath.Join(dir, "missing.plist")) {
		t.Error("accepted missing file")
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

// A root gets its cache's patches of this version once, a phone's where its cache is (the OS
// cryptex) and a watch's too; a root that has no cache yet is left alone.
func TestCachePatchesAreRefreshedOnce(t *testing.T) {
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
			if product == "iPhone OS" {
				dir = filepath.Join(root, "private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld")
			}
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
		{"iPhone OS", false, ""},
		{"iPhone OS", true, phoneCachePatchVersion},
		{"Watch OS", false, ""},
		{"Watch OS", true, watchCachePatchVersion},
	} {
		root := mk(c.product, c.cache)
		for i := 0; i < 2; i++ {
			if err := refreshCachePatches(root); err != nil {
				t.Fatalf("%s cache=%v: %v", c.product, c.cache, err)
			}
		}
		if got := stamp(root); got != c.want {
			t.Errorf("%s cache=%v: stamp %q, want %q", c.product, c.cache, got, c.want)
		}
	}

	// An existing installation must pick up new patches on upgrade.
	root := mk("iPhone OS", true)
	old := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if err := os.MkdirAll(filepath.Dir(old), 0755); err != nil {
		t.Fatal(err)
	}
	for _, previous := range []string{"phone-1\n", "phone-2\n", "phone-3\n", "phone-4\n", "phone-5\n", "phone-6\n", "phone-7-library\n", "phone-7-bases\n"} {
		if err := os.WriteFile(old, []byte(previous), 0644); err != nil {
			t.Fatal(err)
		}
		if err := refreshCachePatches(root); err != nil {
			t.Fatal(err)
		}
		if got := stamp(root); got == previous || got != phoneCachePatchVersion {
			t.Fatalf("phone cache stamp after refresh from %q: %q", previous, got)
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

func TestWatchKeepsAccountServicesDisabled(t *testing.T) {
	jobs := make(map[string]any)
	for _, label := range accountServiceLabels {
		jobs[label] = map[string]any{"Label": label}
	}
	pruneLaunchdDocFor(map[string]any{"LaunchDaemons": jobs}, true)
	if len(jobs) != 0 {
		t.Fatalf("手表保留了账户任务 %v", jobs)
	}
	db := t.TempDir()
	if err := disableDaemons(db, true); err != nil {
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
	for _, label := range accountServiceLabels {
		if disabled[label] != true {
			t.Errorf("手表缺失禁用记录 %s", label)
		}
	}
}

// A watch uses neither the phone's motion sensors nor its accessory transports.
func TestPhoneLocationServices(t *testing.T) {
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
		for _, label := range []string{"com.apple.locationd", "com.apple.accessoryd"} {
			if _, off := disabled[label]; off != watch {
				t.Errorf("watch %t: %s disabled %t", watch, label, off)
			}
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

// bookassetd is not disabled: Apple Books imports and opens local EPUB/PDF files through
// its Mach service, and an old root that had it disabled gets it back on demand.
func TestBookassetdReenabled(t *testing.T) {
	const label = "com.apple.bookassetd"
	for _, l := range launchdDisabledLabels {
		if l == label {
			t.Fatalf("%s is in launchdDisabledLabels", label)
		}
	}
	db := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
	if err := os.MkdirAll(db, 0o755); err != nil {
		t.Fatal(err)
	}
	old, err := plist.MarshalIndent(map[string]any{label: true}, plist.XMLFormat, "\t")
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
	if _, off := disabled[label]; off {
		t.Errorf("%s still disabled on a root that had it so", label)
	}

	const key = "/System/Library/LaunchDaemons/com.apple.bookassetd.plist"
	doc := map[string]any{
		"LaunchDaemons": map[string]any{
			key: map[string]any{
				"Label":        label,
				"RunAtLoad":    true,
				"KeepAlive":    true,
				"LaunchEvents": map[string]any{"x": true},
				"MachServices": map[string]any{"com.apple.bookassetd": true},
			},
		},
	}
	pruneLaunchdDoc(doc)
	lds := doc["LaunchDaemons"].(map[string]any)
	job, ok := lds[key].(map[string]any)
	if !ok {
		t.Fatalf("%s was removed from launchd.plist", label)
	}
	if _, ok := job["MachServices"]; !ok {
		t.Errorf("%s lost MachServices after prune", label)
	}
	for _, eager := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
		if _, present := job[eager]; present {
			t.Errorf("%s kept eager key %s after prune", label, eager)
		}
	}
}

// searchd serves com.apple.spotlight.IndexAgent (looked up by assetsd) and rapportd serves
// com.apple.CompanionLink (looked up by homed): both are removed from disabled.plist on
// existing iOS roots and kept strictly on demand in launchd.plist.
func TestSearchdAndRapportdReenabled(t *testing.T) {
	labels := []string{"com.apple.searchd", "com.apple.rapportd"}

	disabledSet := make(map[string]bool, len(launchdDisabledLabels))
	for _, l := range launchdDisabledLabels {
		disabledSet[l] = true
	}
	reenabledSet := make(map[string]bool, len(launchdReenabledLabels))
	for _, l := range launchdReenabledLabels {
		reenabledSet[l] = true
		if disabledSet[l] {
			t.Errorf("%s is in both launchdDisabledLabels and launchdReenabledLabels", l)
		}
	}
	for _, label := range labels {
		if disabledSet[label] {
			t.Errorf("%s is still in launchdDisabledLabels", label)
		}
		if !reenabledSet[label] {
			t.Errorf("%s is missing from launchdReenabledLabels", label)
		}
	}
	if !reenabledSet["com.apple.spotlight.IndexAgent"] {
		t.Error("com.apple.spotlight.IndexAgent missing from launchdReenabledLabels")
	}

	// Existing iOS roots clear both from disabled.plist during disableDaemons.
	db := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
	if err := os.MkdirAll(db, 0o755); err != nil {
		t.Fatal(err)
	}
	old, err := plist.MarshalIndent(map[string]any{
		"com.apple.searchd":              true,
		"com.apple.rapportd":             true,
		"com.apple.spotlight.IndexAgent": true,
		"com.example.kept":               true,
	}, plist.XMLFormat, "\t")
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
	for _, label := range []string{"com.apple.searchd", "com.apple.rapportd", "com.apple.spotlight.IndexAgent"} {
		if _, off := disabled[label]; off {
			t.Errorf("%s still in disabled.plist after disableDaemons", label)
		}
	}
	if disabled["com.example.kept"] != true {
		t.Error("unrelated disabled override was lost")
	}

	// watchOS roots keep both disabled.
	watchDB := filepath.Join(t.TempDir(), "com.apple.xpc.launchd")
	if err := disableDaemons(watchDB, true); err != nil {
		t.Fatal(err)
	}
	raw, err = os.ReadFile(filepath.Join(watchDB, "disabled.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var watchDisabled map[string]any
	if _, err := plist.Unmarshal(raw, &watchDisabled); err != nil {
		t.Fatal(err)
	}
	for _, label := range labels {
		if watchDisabled[label] != true {
			t.Errorf("%s not kept disabled on watchOS", label)
		}
	}

	// pruneLaunchdCache keeps both in launchd.plist strictly on demand (MachServices kept,
	// LaunchEvents/RunAtLoad/KeepAlive stripped).
	const searchdKey = "/System/Library/LaunchDaemons/com.apple.searchd.plist"
	const rapportdKey = "/System/Library/LaunchDaemons/com.apple.rapportd.plist"
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	cache := filepath.Join(xpc, "launchd.plist")
	orig := map[string]any{
		"LaunchDaemons": map[string]any{
			searchdKey: map[string]any{
				"Label":               "com.apple.searchd",
				"EnableTransactions":  true,
				"EnablePressuredExit": true,
				"RunAtLoad":           true,
				"KeepAlive":           true,
				"LaunchEvents":        map[string]any{"com.apple.notifyd.matching": map[string]any{}},
				"MachServices": map[string]any{
					"com.apple.searchd":              true,
					"com.apple.spotlight.IndexAgent": true,
				},
			},
			rapportdKey: map[string]any{
				"Label":               "com.apple.rapportd",
				"EnableTransactions":  true,
				"EnablePressuredExit": true,
				"RunAtLoad":           true,
				"KeepAlive":           true,
				"LaunchEvents":        map[string]any{"com.apple.xpc.activity": map[string]any{}},
				"MachServices": map[string]any{
					"com.apple.CompanionLink": true,
				},
			},
		},
	}
	if err := writePlist(cache, orig); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("pruneLaunchdCache: %v", err)
	}
	raw, err = os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	lds := doc["LaunchDaemons"].(map[string]any)
	for _, tc := range []struct {
		key     string
		label   string
		service string
	}{
		{searchdKey, "com.apple.searchd", "com.apple.spotlight.IndexAgent"},
		{rapportdKey, "com.apple.rapportd", "com.apple.CompanionLink"},
	} {
		job, ok := lds[tc.key].(map[string]any)
		if !ok {
			t.Fatalf("%s was removed from launchd.plist", tc.label)
		}
		services, ok := job["MachServices"].(map[string]any)
		if !ok || services[tc.service] != true {
			t.Errorf("%s MachServices = %#v, want %s kept", tc.label, job["MachServices"], tc.service)
		}
		if job["EnableTransactions"] != true || job["EnablePressuredExit"] != true {
			t.Errorf("%s lost transaction/pressured-exit flags: %#v", tc.label, job)
		}
		for _, eager := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
			if _, present := job[eager]; present {
				t.Errorf("%s kept eager key %s after prune", tc.label, eager)
			}
		}
	}
	if b, err := os.ReadFile(filepath.Join(xpc, ".launchd.pruned")); err != nil || string(b) != launchdPruneVersion {
		t.Errorf("stamp = %q (%v), want %q", b, err, launchdPruneVersion)
	}

	// watchOS prune removes both from launchd.plist.
	watchDoc := map[string]any{
		"LaunchDaemons": map[string]any{
			searchdKey: map[string]any{
				"Label":        "com.apple.searchd",
				"MachServices": map[string]any{"com.apple.spotlight.IndexAgent": true},
			},
			rapportdKey: map[string]any{
				"Label":        "com.apple.rapportd",
				"MachServices": map[string]any{"com.apple.CompanionLink": true},
			},
		},
	}
	pruneLaunchdDocFor(watchDoc, true)
	if len(watchDoc["LaunchDaemons"].(map[string]any)) != 0 {
		t.Errorf("watchOS kept searchd/rapportd in launchd.plist: %#v", watchDoc["LaunchDaemons"])
	}
}

// lskdd relies on SEP FairPlay and crash-loops without it, so it stays disabled and stripped
// from launchd.plist so launchd never holds com.apple.lskdd.xpc open.
func TestLskddDisabled(t *testing.T) {
	const label = "com.apple.lskdd"
	found := false
	for _, l := range launchdDisabledLabels {
		if l == label {
			found = true
			break
		}
	}
	if !found {
		t.Fatalf("%s missing from launchdDisabledLabels", label)
	}

	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	const key = "/System/Library/LaunchDaemons/com.apple.lskdd.plist"
	cache := filepath.Join(xpc, "launchd.plist")
	if err := writePlist(cache, map[string]any{
		"LaunchDaemons": map[string]any{
			key: map[string]any{
				"Label":        label,
				"MachServices": map[string]any{"com.apple.lskdd.xpc": true},
			},
		},
		"AppExtensions": map[string]any{},
	}); err != nil {
		t.Fatal(err)
	}
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("pruneLaunchdCache: %v", err)
	}
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	if doc["LaunchDaemons"].(map[string]any)[key] != nil {
		t.Errorf("%s was not stripped from launchd.plist", label)
	}

	db := filepath.Join(root, "private/var/db/com.apple.xpc.launchd")
	if err := disableDaemons(db, false); err != nil {
		t.Fatalf("disableDaemons: %v", err)
	}
	raw, err = os.ReadFile(filepath.Join(db, "disabled.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var disabled map[string]any
	if _, err := plist.Unmarshal(raw, &disabled); err != nil {
		t.Fatal(err)
	}
	if disabled[label] != true {
		t.Errorf("%s not marked disabled in disabled.plist", label)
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

	adminRaw, err := os.ReadFile(filepath.Join(root, macAdminGroupRel))
	if err != nil {
		t.Fatalf("read admin group: %v", err)
	}
	var adminGroup map[string]any
	if _, err := plist.Unmarshal(adminRaw, &adminGroup); err != nil {
		t.Fatalf("unmarshal admin group: %v", err)
	}
	if members := macPlistStrings(adminGroup["users"]); !reflect.DeepEqual(members, []string{"darwin"}) {
		t.Fatalf("admin users = %#v, want [darwin]", members)
	}
	if guids := macPlistStrings(adminGroup["groupmembers"]); !reflect.DeepEqual(guids, []string{"DAC00501-0000-4000-8000-000000000501"}) {
		t.Fatalf("admin groupmembers = %#v, want darwin GUID", guids)
	}

	// Apps is only useful if the launcher has a service to handle its request.
	dock, err := os.ReadFile(filepath.Join(root, "Users/darwin/Library/Preferences/com.apple.dock.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var prefs map[string]any
	if _, err := plist.Unmarshal(dock, &prefs); err != nil {
		t.Fatal(err)
	}
	tiles, _ := prefs["persistent-apps"].([]any)
	if len(tiles) < 2 {
		t.Fatalf("missing Dock apps: %v", tiles)
	}
	first := tiles[0].(map[string]any)["tile-data"].(map[string]any)
	if first["file-data"].(map[string]any)["_CFURLString"] != "file:///System/Applications/Apps.app" {
		t.Errorf("first Dock app: %v", first)
	}
	flags := filepath.Join(root, "Library/Preferences/FeatureFlags/Domain/IntelligenceFlow.plist")
	checkFlags := func(want map[string]any) {
		t.Helper()
		b, err := os.ReadFile(flags)
		if err != nil {
			t.Fatal(err)
		}
		var got map[string]any
		if _, err := plist.Unmarshal(b, &got); err != nil || !reflect.DeepEqual(got, want) {
			t.Fatalf("IntelligenceFlow: got %v (%v), want %v", got, err, want)
		}
	}
	checkFlags(map[string]any{"Campo": map[string]any{"Enabled": false}})
	if err := writePlist(flags, map[string]any{"Other": true, "Campo": map[string]any{"Enabled": true, "Extra": "keep"}}); err != nil {
		t.Fatal(err)
	}
	if err := enableMacApps(root); err != nil {
		t.Fatal(err)
	}
	checkFlags(map[string]any{"Other": true, "Campo": map[string]any{"Enabled": false, "Extra": "keep"}})

	// Verify 8-bit framebuffer prefs.
	rawWS, err := os.ReadFile(filepath.Join(root, "Library/Preferences/com.apple.windowserver.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var ws map[string]any
	if _, err := plist.Unmarshal(rawWS, &ws); err != nil {
		t.Fatal(err)
	}
	if ws["CAEnableDeepFramebuffer"] != false || ws["CADeviceUseCIF10"] != false || ws["CAUseSWCursor"] != false {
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
	if gp["CAEnableDeepFramebuffer"] != false || gp["CADeviceUseCIF10"] != false || gp["CAUseSWCursor"] != false {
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
// (including daemon-side PowerUIAgent, replayd, and axassetsd), keeps the host Wi-Fi bridge's
// airportd triggers, restores on-demand services, removes legacy desktop backdrop helper files
// and jobs, stamps .launchd.pruned, and skips subsequent runs once current.
func TestRefreshMacLaunchdPrunesOnce(t *testing.T) {
	for _, previous := range []string{"mac-7", "mac-8", "mac-9"} {
		t.Run(previous, func(t *testing.T) { checkMacLaunchdUpgrade(t, previous) })
	}
}

func checkMacLaunchdUpgrade(t *testing.T, previous string) {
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
			"/System/Library/LaunchDaemons/com.apple.softwareupdated.plist": map[string]any{
				"Label": "com.apple.softwareupdated", "UserName": "_softwareupdate",
				"MachServices": map[string]any{"com.apple.softwareupdated": true},
				"LaunchEvents": map[string]any{"com.apple.xpc.activity": map[string]any{"scan": true}},
			},
			"/System/Library/LaunchDaemons/com.apple.airportd.plist": map[string]any{
				"Label": "com.apple.airportd", "KeepAlive": true,
				"LaunchEvents": map[string]any{"com.apple.iokit.matching": map[string]any{}},
				"MachServices": map[string]any{"com.apple.airportd": true, "com.apple.corewlan-xpc": true},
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
			"/System/Library/LaunchAgents/com.apple.siriactionsd.plist": map[string]any{
				"Label": "com.apple.siriactionsd", "MachServices": map[string]any{"com.apple.siri.VoiceShortcuts.xpc": true},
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
	const airportPath = "/System/Library/LaunchDaemons/com.apple.airportd.plist"
	const updateKey = "/System/Library/LaunchDaemons/com.apple.softwareupdated.plist"
	if err := writePlist(cachePath+".orig", origCache); err != nil {
		t.Fatal(err)
	}
	// mac-8 retained airportd. Development roots stamped mac-9 retained
	// softwareupdated but predated the airportd change. mac-7 kept neither.
	jobs := origCache["LaunchDaemons"].(map[string]any)
	if previous != "mac-8" {
		delete(jobs, airportPath)
	}
	if previous != "mac-9" {
		delete(jobs, updateKey)
	}
	if err := writePlist(cachePath, origCache); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned"), []byte(previous+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	for name, job := range map[string]map[string]any{
		"com.apple.Finder.plist":                  {"Label": "com.apple.Finder", "RunAtLoad": true},
		"com.apple.replayd.plist":                 {"Label": "com.apple.replayd"},
		"com.apple.siriactionsd.plist":            {"Label": "com.apple.siriactionsd"},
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
	airport, _ := lds[airportPath].(map[string]any)
	services, _ := airport["MachServices"].(map[string]any)
	if services["com.apple.corewlan-xpc"] != true || services["com.apple.airportd"] != true ||
		airport["KeepAlive"] == nil || airport["LaunchEvents"] == nil {
		t.Errorf("expected CoreWLAN service with the host Wi-Fi bridge triggers, got %v", airport)
	}
	var fileJob map[string]any
	if b, err := os.ReadFile(filepath.Join(root, airportPath)); err != nil {
		t.Fatal(err)
	} else if _, err := plist.Unmarshal(b, &fileJob); err != nil || !reflect.DeepEqual(airport, fileJob) {
		t.Errorf("airportd job differs from launchd cache: %v, %v", fileJob, err)
	}
	for _, removed := range []string{
		"/System/Library/LaunchDaemons/com.apple.PowerUIAgent.plist",
		"/System/Library/LaunchAgents/com.apple.replayd.plist",
		"/System/Library/LaunchAgents/com.apple.siriactionsd.plist",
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
	if lds["/System/Library/LaunchDaemons/com.apple.airportd.plist"] == nil {
		t.Error("airportd was unexpectedly removed")
	}
	pd, _ := lds["/System/Library/LaunchDaemons/com.apple.powerd.plist"].(map[string]any)
	if pd == nil {
		t.Error("com.apple.powerd was unexpectedly removed")
	} else if _, hasKeepAlive := pd["KeepAlive"]; hasKeepAlive {
		t.Error("expected KeepAlive stripped from com.apple.powerd (on-demand via MachServices)")
	}
	update, _ := lds[updateKey].(map[string]any)
	updateServices, _ := update["MachServices"].(map[string]any)
	if updateServices["com.apple.softwareupdated"] != true || update["UserName"] != "_softwareupdate" {
		t.Error("Safari needs the Mac update service on demand under its original account")
	}
	if update["LaunchEvents"] != nil || update["RunAtLoad"] != nil || update["KeepAlive"] != nil {
		t.Error("softwareupdated must not run periodically or at boot")
	}
	if _, err := os.Stat(filepath.Join(root, updateKey)); err != nil {
		t.Errorf("Mac update service plist was not restored: %v", err)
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
		"System/Library/LaunchAgents/com.apple.siriactionsd.plist",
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

// TestRefreshMacLaunchdRestoresChronodFromOrig verifies an existing root pruned by the old
// rules (mac-6), where the LaunchAgent and cache entry live only in .orig, and that a prune
// with the new stamp restores them.
func TestRefreshMacLaunchdRestoresChronodFromOrig(t *testing.T) {
	if macDisabledAgents["com.apple.chronod"] {
		t.Fatal("com.apple.chronod must not be disabled: WidgetKit desktop widgets need it")
	}
	if !macCoreAgents["com.apple.chronod"] {
		t.Fatal("com.apple.chronod should keep its original triggers as a core macOS agent")
	}

	root := t.TempDir()
	for _, rel := range []string{
		"System/Library/xpc",
		"System/Library/LaunchAgents",
		"System/Library/LaunchAgents.orig",
		"System/Library/LaunchDaemons",
	} {
		if err := os.MkdirAll(filepath.Join(root, rel), 0o755); err != nil {
			t.Fatal(err)
		}
	}

	const program = "System/Library/PrivateFrameworks/ChronoCore.framework/Support/chronod"
	if err := os.MkdirAll(filepath.Join(root, filepath.Dir(program)), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, program), []byte("chronod"), 0o755); err != nil {
		t.Fatal(err)
	}

	chronod := map[string]any{
		"Label":            "com.apple.chronod",
		"ProgramArguments": []string{"/" + program},
		"RunAtLoad":        false,
		"KeepAlive":        map[string]any{"Crashed": true},
		"LaunchEvents":     map[string]any{"com.apple.notifyd.matching": map[string]any{"clock": true}},
		"MachServices":     map[string]any{"com.apple.chrono.controlcenter": true},
	}
	rawChronod, err := plist.Marshal(chronod, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	const key = "/System/Library/LaunchAgents/com.apple.chronod.plist"
	if err := os.WriteFile(filepath.Join(root, "System/Library/LaunchAgents.orig/com.apple.chronod.plist"),
		rawChronod, 0o444); err != nil {
		t.Fatal(err)
	}
	origCache := map[string]any{
		"LaunchDaemons": map[string]any{key: chronod},
	}
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist.orig"), origCache); err != nil {
		t.Fatal(err)
	}
	// The current cache represents a root pruned by the old rules: chronod is gone.
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist"),
		map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned"),
		[]byte("mac-6\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	if err := refreshMacLaunchd(root); err != nil {
		t.Fatalf("refreshMacLaunchd: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned")); err != nil ||
		string(b) != macLaunchdPruneVersion {
		t.Fatalf("stamp = %q (%v), want %q", b, err, macLaunchdPruneVersion)
	}
	active, err := os.ReadFile(filepath.Join(root, "System/Library/LaunchAgents/com.apple.chronod.plist"))
	if err != nil {
		t.Fatalf("chronod LaunchAgent not restored: %v", err)
	}
	if !bytes.Equal(active, rawChronod) {
		t.Fatal("chronod LaunchAgent was rewritten instead of restored with its original triggers")
	}

	rawCache, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/launchd.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(rawCache, &doc); err != nil {
		t.Fatal(err)
	}
	lds, _ := doc["LaunchDaemons"].(map[string]any)
	job, _ := lds[key].(map[string]any)
	if job == nil {
		t.Fatal("chronod job was not restored to launchd.plist")
	}
	if job["KeepAlive"] == nil || job["LaunchEvents"] == nil {
		t.Fatalf("chronod lost its original KeepAlive/LaunchEvents: %#v", job)
	}
	if services, _ := job["MachServices"].(map[string]any); services == nil {
		t.Fatal("chronod lost its MachServices")
	}
}

// TestRefreshMacLaunchdRestoresMenuBarAgent verifies that an existing root switches from
// the old menu bar fallback (MenuBarQFA off and MenuBarAgent pruned) to the macOS 27
// MenuBarAgent job and feature flag.  Without this, ControlCenter's lookup for
// com.apple.MenuBarAgent.systemservices fails, third-party AppKit status-item scenes never
// appear, and the right-side status items are only partially clickable.
func TestRefreshMacLaunchdRestoresMenuBarAgent(t *testing.T) {
	if !macCoreAgents["com.apple.MenuBarAgent"] {
		t.Fatal("com.apple.MenuBarAgent must be a core macOS agent")
	}
	if macDisabledAgents["com.apple.MenuBarAgent"] {
		t.Fatal("com.apple.MenuBarAgent must not be disabled")
	}

	root := t.TempDir()
	for _, rel := range []string{
		"System/Library/xpc",
		"System/Library/LaunchAgents",
		"System/Library/LaunchAgents.orig",
		"System/Library/LaunchDaemons",
		"Library/Preferences/FeatureFlags/Domain",
	} {
		if err := os.MkdirAll(filepath.Join(root, rel), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	const program = "System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS/MenuBarAgent"
	if err := os.MkdirAll(filepath.Join(root, filepath.Dir(program)), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, program), []byte("MenuBarAgent"), 0o755); err != nil {
		t.Fatal(err)
	}

	job := map[string]any{
		"Label":     "com.apple.MenuBarAgent",
		"Program":   "/" + program,
		"RunAtLoad": true,
		"KeepAlive": true,
		"Disabled": map[string]any{
			"#IfFeatureFlagDisabled": "MenuBar/MenuBarQFA",
			"#Then":                  true,
		},
		"MachServices": map[string]any{"com.apple.MenuBarAgent.systemservices": true},
	}
	rawJob, err := plist.Marshal(job, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	const key = "/System/Library/LaunchAgents/com.apple.MenuBarAgent.plist"
	if err := os.WriteFile(filepath.Join(root, "System/Library/LaunchAgents.orig/com.apple.MenuBarAgent.plist"),
		rawJob, 0o444); err != nil {
		t.Fatal(err)
	}
	origCache := map[string]any{
		"LaunchDaemons": map[string]any{key: job},
	}
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist.orig"), origCache); err != nil {
		t.Fatal(err)
	}
	// The old rules pruned MenuBarAgent and kept the feature flag off.
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist"),
		map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned"),
		[]byte("mac-10\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := writeXMLPlist(filepath.Join(root, "Library/Preferences/FeatureFlags/Domain/MenuBar.plist"),
		map[string]any{"MenuBarQFA": map[string]any{"Enabled": false}}); err != nil {
		t.Fatal(err)
	}

	if err := refreshMacLaunchd(root); err != nil {
		t.Fatalf("refreshMacLaunchd: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned")); err != nil ||
		string(b) != macLaunchdPruneVersion {
		t.Fatalf("stamp = %q (%v), want %q", b, err, macLaunchdPruneVersion)
	}
	active, err := os.ReadFile(filepath.Join(root, "System/Library/LaunchAgents/com.apple.MenuBarAgent.plist"))
	if err != nil {
		t.Fatalf("MenuBarAgent LaunchAgent not restored: %v", err)
	}
	if !bytes.Equal(active, rawJob) {
		t.Fatal("MenuBarAgent LaunchAgent lost its original definition")
	}
	rawCache, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/launchd.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(rawCache, &doc); err != nil {
		t.Fatal(err)
	}
	lds, _ := doc["LaunchDaemons"].(map[string]any)
	restored, _ := lds[key].(map[string]any)
	if restored == nil {
		t.Fatal("MenuBarAgent job was not restored to launchd.plist")
	}
	if services, _ := restored["MachServices"].(map[string]any); services == nil {
		t.Fatal("MenuBarAgent lost its MachServices")
	}

	rawFlags, err := os.ReadFile(filepath.Join(root, "Library/Preferences/FeatureFlags/Domain/MenuBar.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var flags map[string]any
	if _, err := plist.Unmarshal(rawFlags, &flags); err != nil {
		t.Fatal(err)
	}
	qfa, _ := flags["MenuBarQFA"].(map[string]any)
	enabled, _ := qfa["Enabled"].(bool)
	if !enabled {
		t.Fatal("MenuBarQFA was not enabled for the restored MenuBarAgent")
	}
}

// System Settings' Apple Intelligence pane waits for XPC replies from daemons the prune
// would otherwise cut out of the cache: they stay on demand, everything else stays pruned.
func TestMacSettingsServicesStayOnDemand(t *testing.T) {
	root := t.TempDir()
	for _, rel := range []string{
		"System/Library/CoreServices",
		"System/Library/xpc",
		"System/Library/LaunchDaemons",
		"System/Library/LaunchAgents",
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

	const storedKey = "/System/Library/LaunchDaemons/com.apple.contextstored.plist"
	const assistantKey = "/System/Library/LaunchAgents/com.apple.assistantd.plist"
	const usbmuxKey = "/System/Library/LaunchDaemons/com.apple.usbmuxd.plist"
	origCache := map[string]any{
		"LaunchDaemons": map[string]any{
			storedKey: map[string]any{
				"Label": "com.apple.contextstored", "RunAtLoad": true, "KeepAlive": true,
				"LaunchEvents": map[string]any{"com.apple.notifyd.matching": map[string]any{}},
				"MachServices": map[string]any{"com.apple.contextstored": true},
			},
			usbmuxKey: map[string]any{
				"Label": "com.apple.usbmuxd", "RunAtLoad": true,
				"MachServices": map[string]any{"com.apple.usbmuxd": true},
			},
			assistantKey: map[string]any{
				"Label": "com.apple.assistantd", "RunAtLoad": true, "KeepAlive": true,
				"LaunchEvents": map[string]any{"com.apple.notifyd.matching": map[string]any{}},
				"MachServices": map[string]any{"com.apple.assistant_service": true},
			},
		},
	}
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	if err := writePlist(cachePath, origCache); err != nil {
		t.Fatal(err)
	}
	agent, err := plist.Marshal(map[string]any{
		"Label": "com.apple.assistantd", "RunAtLoad": true, "KeepAlive": true,
		"MachServices": map[string]any{"com.apple.assistant_service": true},
	}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/LaunchAgents/com.apple.assistantd.plist"), agent, 0o644); err != nil {
		t.Fatal(err)
	}

	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned")); err != nil || string(b) != macLaunchdPruneVersion {
		t.Errorf("stamp = %q (%v), want %q", b, err, macLaunchdPruneVersion)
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
	stored, ok := lds[storedKey].(map[string]any)
	if !ok {
		t.Fatal("com.apple.contextstored pruned out of the cache")
	}
	if stored["MachServices"] == nil {
		t.Error("com.apple.contextstored lost its Mach service")
	}
	for _, k := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
		if _, on := stored[k]; on {
			t.Errorf("com.apple.contextstored keeps %s", k)
		}
	}
	cachedAgent, ok := lds[assistantKey].(map[string]any)
	if !ok {
		t.Fatal("com.apple.assistantd pruned out of the cache")
	}
	if cachedAgent["MachServices"] == nil {
		t.Error("com.apple.assistantd lost its Mach service in the cache")
	}
	for _, k := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
		if _, on := cachedAgent[k]; on {
			t.Errorf("com.apple.assistantd keeps %s in the cache", k)
		}
	}
	if lds[usbmuxKey] != nil {
		t.Error("com.apple.usbmuxd still in the cache")
	}

	agentDir := filepath.Join(root, "System/Library/LaunchAgents")
	agentRaw, err := os.ReadFile(filepath.Join(agentDir, "com.apple.assistantd.plist"))
	if err != nil {
		t.Fatalf("com.apple.assistantd.plist missing: %v", err)
	}
	var agentJob map[string]any
	if _, err := plist.Unmarshal(agentRaw, &agentJob); err != nil {
		t.Fatal(err)
	}
	if agentJob["MachServices"] == nil {
		t.Error("com.apple.assistantd lost its Mach service")
	}
	for _, k := range []string{"RunAtLoad", "KeepAlive"} {
		if _, on := agentJob[k]; on {
			t.Errorf("com.apple.assistantd keeps %s", k)
		}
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

func TestMacInputJob(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
	agent := filepath.Join(root, macInputJobKey)
	bin := filepath.Join(root, macInputProgram)
	for _, path := range []string{cache, agent, bin} {
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	// No mDNSResponder here. A macOS-only build can carry just the input agent.
	original := map[string]any{"LaunchDaemons": map[string]any{"other": map[string]any{"Label": "other"}}}
	if err := writePlist(cache, original); err != nil {
		t.Fatal(err)
	}
	check := func(want bool) {
		t.Helper()
		if err := ensureMacGuestJobs(root); err != nil {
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
		job, present := jobs[macInputJobKey].(map[string]any)
		if present != want || jobs["other"] == nil {
			t.Fatalf("unexpected cached jobs: %#v", jobs)
		}
		b, err := os.ReadFile(agent)
		if !want {
			if !os.IsNotExist(err) {
				t.Fatalf("stale agent: %v", err)
			}
			return
		}
		var onDisk map[string]any
		if err != nil {
			t.Fatal(err)
		}
		if _, err := plist.Unmarshal(b, &onDisk); err != nil {
			t.Fatal(err)
		}
		if !reflect.DeepEqual(job, onDisk) || job["RunAtLoad"] != true || job["UserName"] != nil ||
			job["LimitLoadToSessionType"] != "Aqua" || macJobProgram(job) != macInputProgram {
			t.Fatalf("wrong user agent: cached %#v, on disk %#v", job, onDisk)
		}
	}
	check(false)
	if err := os.WriteFile(bin, []byte("bin"), 0o755); err != nil {
		t.Fatal(err)
	}
	check(true)
	before, err := os.Stat(cache)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(agent); err != nil {
		t.Fatal(err)
	}
	check(true)
	if after, err := os.Stat(cache); err != nil || !os.SameFile(before, after) {
		t.Fatal("repairing only the agent should not rewrite the cache")
	}
	if err := os.Remove(bin); err != nil {
		t.Fatal(err)
	}
	check(false)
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
					"com.apple.dnssd.service":         true,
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

func TestLocationJob(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
	daemon := filepath.Join(root, "usr/libexec/idroid-location")
	for _, file := range []string{cache, daemon} {
		if err := os.MkdirAll(filepath.Dir(file), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(daemon, nil, 0o755); err != nil {
		t.Fatal(err)
	}
	read := func() map[string]any {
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
	if err := ensureOwnJobs(root); err != nil {
		t.Fatal(err)
	}
	if job := read()[locationJobKey]; !reflect.DeepEqual(job, locationJob()) {
		t.Fatalf("location job = %#v", job)
	}
	// Once there, the cache is left as it is.
	old := time.Now().Add(-time.Hour)
	if err := os.Chtimes(cache, old, old); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(cache)
	if err := ensureOwnJobs(root); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.Stat(cache); !after.ModTime().Equal(before.ModTime()) {
		t.Error("the cache was written again")
	}
	// Without the daemon, no job.
	if err := os.Remove(daemon); err != nil {
		t.Fatal(err)
	}
	if err := ensureOwnJobs(root); err != nil {
		t.Fatal(err)
	}
	if _, ok := read()[locationJobKey]; ok {
		t.Fatal("the location job stayed without its daemon")
	}
}

func TestEnsureMacDisplayOverride(t *testing.T) {
	root := t.TempDir()
	// Mark as macOS root for jobCmd without requiring a full launchd cache.
	if err := os.MkdirAll(filepath.Join(root, "System/Library/CoreServices"), 0o755); err != nil {
		t.Fatal(err)
	}
	sysVer, err := plist.Marshal(map[string]any{"ProductName": "macOS"}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"), sysVer, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(root, "System/Library/Caches/idroid"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version"), []byte(macCachePatchVersion), 0o644); err != nil {
		t.Fatal(err)
	}

	if err := ensureMacDisplayOverride(root); err != nil {
		t.Fatalf("ensureMacDisplayOverride: %v", err)
	}

	ovrPath := filepath.Join(root, "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-a045")
	raw, err := os.ReadFile(ovrPath)
	if err != nil {
		t.Fatalf("read override: %v", err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatalf("decode override: %v", err)
	}
	if doc["DisplayVendorID"] != uint64(0x0610) || doc["DisplayProductID"] != uint64(0xA045) {
		t.Fatalf("DisplayIDs = (%#v, %#v), want (0x610, 0xa045)", doc["DisplayVendorID"], doc["DisplayProductID"])
	}
	if doc["IOGFlags"] != uint64(4) {
		t.Errorf("IOGFlags = %#v, want 4", doc["IOGFlags"])
	}
	// The fallback MacBookAir10,1 panel (2560x1600@227) keeps its half-size 2.0x
	// default, so target-default-ppmm is derived from the panel PPI.
	if ppmm, ok := doc["target-default-ppmm"].(float64); !ok || math.Abs(ppmm-8.94) > 0.001 {
		t.Errorf("target-default-ppmm = %#v, want 8.94", doc["target-default-ppmm"])
	}
	// Without mac-panel or identity the override follows the default MacBookAir10,1 panel,
	// 2560x1600, as 12-byte (width, height, 1) entries WindowServer turns into 1x and 2x modes.
	scales, _ := doc["scale-resolutions"].([]any)
	want := [][2]uint32{{2560, 1600}, {2400, 1500}, {2240, 1400}, {2048, 1280}, {1920, 1200}, {1680, 1050}, {1600, 1000}, {1440, 900}, {1280, 800}}
	if len(scales) != len(want) {
		t.Fatalf("scale-resolutions len = %d, want %d", len(scales), len(want))
	}
	for i, item := range scales {
		b, ok := item.([]byte)
		if !ok || len(b) != 12 {
			t.Fatalf("scale-resolutions[%d] = %T (len %d), want 12-byte []byte", i, item, len(b))
		}
		w := uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3])
		h := uint32(b[4])<<24 | uint32(b[5])<<16 | uint32(b[6])<<8 | uint32(b[7])
		flag := uint32(b[8])<<24 | uint32(b[9])<<16 | uint32(b[10])<<8 | uint32(b[11])
		if w != want[i][0] || h != want[i][1] || flag != 1 {
			t.Errorf("scale-resolutions[%d] = %dx%d flag %#x, want %dx%d flag 1", i, w, h, flag, want[i][0], want[i][1])
		}
	}

	// The list follows the booted panel geometry: mac-panel beside the root gets 4:3
	// resolutions fitting 2560x1920, without other aspects' modes; the identity file is
	// the fallback (16:9 1920x1080).
	checkPanel := func(name, macPanel, identity string, wantPPMM float64, want [][2]uint32, reject [][2]uint32) {
		t.Helper()
		base := t.TempDir()
		root := filepath.Join(base, "root")
		if err := os.MkdirAll(filepath.Join(root, "System/Library/Caches/idroid"), 0o755); err != nil {
			t.Fatal(err)
		}
		if macPanel != "" {
			if err := os.WriteFile(filepath.Join(base, "mac-panel"), []byte(macPanel+"\n"), 0o600); err != nil {
				t.Fatal(err)
			}
		}
		if identity != "" {
			if err := os.WriteFile(filepath.Join(root, "System/Library/Caches/idroid/identity"), []byte(identity), 0o644); err != nil {
				t.Fatal(err)
			}
		}
		if err := ensureMacDisplayOverride(root); err != nil {
			t.Fatalf("%s: ensureMacDisplayOverride: %v", name, err)
		}
		raw, err := os.ReadFile(filepath.Join(root, "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-a045"))
		if err != nil {
			t.Fatalf("%s: read override: %v", name, err)
		}
		var d map[string]any
		if _, err := plist.Unmarshal(raw, &d); err != nil {
			t.Fatalf("%s: decode override: %v", name, err)
		}
		if ppmm, ok := d["target-default-ppmm"].(float64); !ok || math.Abs(ppmm-wantPPMM) > 0.001 {
			t.Errorf("%s: target-default-ppmm = %#v, want %v", name, d["target-default-ppmm"], wantPPMM)
		}
		arr, _ := d["scale-resolutions"].([]any)
		if len(arr) != len(want) {
			t.Fatalf("%s: scale-resolutions len = %d, want %d", name, len(arr), len(want))
		}
		for i, item := range arr {
			b, ok := item.([]byte)
			if !ok || len(b) != 12 {
				t.Fatalf("%s: scale-resolutions[%d] = %T (len %d), want 12-byte []byte", name, i, item, len(b))
			}
			got := [2]uint32{
				uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3]),
				uint32(b[4])<<24 | uint32(b[5])<<16 | uint32(b[6])<<8 | uint32(b[7]),
			}
			if got != want[i] {
				t.Errorf("%s: scale-resolutions[%d] = %dx%d, want %dx%d", name, i, got[0], got[1], want[i][0], want[i][1])
			}
		}
		for _, r := range reject {
			for _, item := range arr {
				b := item.([]byte)
				w := uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3])
				h := uint32(b[4])<<24 | uint32(b[5])<<16 | uint32(b[6])<<8 | uint32(b[7])
				if w == r[0] && h == r[1] {
					t.Errorf("%s: scale-resolutions has foreign-aspect %dx%d", name, w, h)
				}
			}
		}
	}
	checkPanel("mac-panel 4:3", "2560x1920@440", "", 17.32,
		[][2]uint32{{2560, 1920}, {2400, 1800}, {2304, 1728}, {2240, 1680}, {2048, 1536}, {1920, 1440}, {1600, 1200}, {1440, 1080}, {1280, 960}},
		[][2]uint32{{1280, 800}, {1920, 1080}, {1280, 720}})
	checkPanel("identity 16:9", "",
		"machine=MacBookAir10,1\npanel_width=1920\npanel_height=1080\npanel_ppi=160\n", 12.6,
		[][2]uint32{{1920, 1080}, {1600, 900}, {1440, 810}, {1280, 720}},
		[][2]uint32{{1280, 800}, {2560, 1920}})

	// Idempotent rewrite check (mtime must not change).
	old := time.Now().Add(-time.Hour)
	if err := os.Chtimes(ovrPath, old, old); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(ovrPath)
	if err := ensureMacDisplayOverride(root); err != nil {
		t.Fatalf("second ensureMacDisplayOverride: %v", err)
	}
	after, _ := os.Stat(ovrPath)
	if !after.ModTime().Equal(before.ModTime()) {
		t.Error("ensureMacDisplayOverride rewrote identical file")
	}

	// jobCmd on a macOS root should also recreate it if missing.
	if err := os.Remove(ovrPath); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd: %v", err)
	}
	if _, err := os.Stat(ovrPath); err != nil {
		t.Errorf("jobCmd did not create override: %v", err)
	}
}

func TestMacDisplayOverrideStartupDefault(t *testing.T) {
	type mode struct{ lw, lh, pw, ph uint32 }
	cases := []struct {
		name                           string
		w, h, ppi                      uint32
		wantPPMM                       float64
		wantLW, wantLH, wantPW, wantPH uint32
	}{
		{"Full HD 1920x1080@160", 1920, 1080, 160, 12.6, 1920, 1080, 1920, 1080},
		{"WUXGA 1920x1200@160", 1920, 1200, 160, 12.6, 1920, 1200, 1920, 1200},
		{"WXGA 1440x900@144", 1440, 900, 144, 11.34, 1440, 900, 1440, 900},
		{"HD 1280x720@120", 1280, 720, 120, 9.45, 1280, 720, 1280, 720},
		{"QHD 2560x1440@220", 2560, 1440, 220, 8.66, 1280, 720, 2560, 1440},
		{"WQXGA 2560x1600@220", 2560, 1600, 220, 8.66, 1280, 800, 2560, 1600},
		{"MacBookAir10,1 2560x1600@227", 2560, 1600, 227, 8.94, 1280, 800, 2560, 1600},
		{"4:3 2560x1920@440", 2560, 1920, 440, 17.32, 1280, 960, 2560, 1920},
	}
	for _, c := range cases {
		ppmm := macTargetDefaultPPMM(c.ppi)
		if math.Abs(ppmm-c.wantPPMM) > 0.001 {
			t.Errorf("%s: target-default-ppmm = %v, want %v", c.name, ppmm, c.wantPPMM)
		}
		// CoreDisplay chooses the mode whose logical width is closest to the target
		// points across the panel's physical width. Build the modes each 12-byte
		// scale-resolutions entry adds (1.0x and its half-size 2.0x mode).
		target := ppmm / 2 * (float64(c.w) / float64(c.ppi) * 25.4)
		var modes []mode
		for _, r := range macScaleResolutions(c.w, c.h) {
			modes = append(modes, mode{r[0], r[1], r[0], r[1]})
			modes = append(modes, mode{r[0] / 2, r[1] / 2, r[0], r[1]})
		}
		if len(modes) == 0 {
			t.Fatalf("%s: no generated modes", c.name)
		}
		best := math.Inf(1)
		for _, m := range modes {
			if d := math.Abs(float64(m.lw) - target); d < best {
				best = d
			}
		}
		var closest []mode
		for _, m := range modes {
			if math.Abs(math.Abs(float64(m.lw)-target)-best) < 1e-6 {
				closest = append(closest, m)
			}
		}
		found := false
		for _, m := range closest {
			if m.lw != c.wantLW || m.lh != c.wantLH {
				t.Errorf("%s: target %v picks logical %dx%d, want %dx%d", c.name, target, m.lw, m.lh, c.wantLW, c.wantLH)
			}
			if m.lw == c.wantLW && m.lh == c.wantLH && m.pw == c.wantPW && m.ph == c.wantPH {
				found = true
			}
		}
		if !found {
			t.Errorf("%s: target %v does not pick intended mode %dx%d backing %dx%d", c.name, target, c.wantLW, c.wantLH, c.wantPW, c.wantPH)
		}
		if c.ppi < 190 && len(closest) != 1 {
			t.Errorf("%s: native mode is not the unique closest default: %v", c.name, closest)
		}
	}
}

func TestPruneMacSystemLibraryTreeState(t *testing.T) {
	root := t.TempDir()
	xpcDir := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpcDir, 0o755); err != nil {
		t.Fatal(err)
	}
	makeSB := func(bid, serviceType string) map[string]any {
		return map[string]any{
			"_executablePath": "/System/Library/XPC/" + bid,
			"_infoPlist": map[string]any{
				"CFBundleIdentifier": bid,
				"XPCService":         map[string]any{"ServiceType": serviceType},
			},
		}
	}
	cache := filepath.Join(xpcDir, "launchd.plist")
	doc := map[string]any{
		"LaunchDaemons": map[string]any{},
		"SystemLibraryTreeState": map[string]any{
			"/System/Library/PrivateFrameworks/CascadeSets.framework/Versions/A/CascadeSets": map[string]any{
				"_serviceBundles": []any{
					makeSB("com.apple.SetStoreUpdateService", "Application"),
				},
			},
			"/System/Library/Frameworks/AudioToolbox.framework/Versions/A/AudioToolbox": map[string]any{
				"_serviceBundles": []any{
					makeSB("com.apple.audio.CarbonComponentScanner.x86-64", "Application"),
					makeSB("com.apple.audio.AUHostingService.x86-64", "Application"),
					makeSB("com.apple.audio.AUHostingService.arm64e", "Application"),
					makeSB("com.apple.audio.SandboxHelper", "Application"),
					makeSB("com.apple.audio.ComponentTagHelper", "Application"),
					makeSB("com.apple.audio.InfoHelper", "Application"),
				},
			},
			"/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit": map[string]any{
				"_serviceBundles": []any{
					makeSB("com.apple.appkit.xpc.LegacyExternalColorPickerService.x86_64", "Application"),
				},
			},
		},
	}
	if err := writePlist(cache, doc); err != nil {
		t.Fatal(err)
	}
	// Also seed one on-disk Info.plist to verify mirror consolidation.
	diskPlist := filepath.Join(root, "System/Library/Frameworks/AudioToolbox.framework/XPCServices/com.apple.audio.SandboxHelper.xpc/Contents/Info.plist")
	if err := os.MkdirAll(filepath.Dir(diskPlist), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writeXMLPlist(diskPlist, map[string]any{
		"CFBundleIdentifier": "com.apple.audio.SandboxHelper",
		"XPCService":         map[string]any{"ServiceType": "Application"},
	}); err != nil {
		t.Fatal(err)
	}

	if err := applyMacLaunchdPruning(root); err != nil {
		t.Fatalf("applyMacLaunchdPruning: %v", err)
	}
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var out map[string]any
	if _, err := plist.Unmarshal(raw, &out); err != nil {
		t.Fatal(err)
	}
	tree := out["SystemLibraryTreeState"].(map[string]any)
	gotType := map[string]string{}
	for _, rawEntry := range tree {
		for _, rawSB := range rawEntry.(map[string]any)["_serviceBundles"].([]any) {
			ip := rawSB.(map[string]any)["_infoPlist"].(map[string]any)
			gotType[ip["CFBundleIdentifier"].(string)] = ip["XPCService"].(map[string]any)["ServiceType"].(string)
		}
	}
	for _, consolidated := range []string{
		"com.apple.SetStoreUpdateService",
		"com.apple.audio.SandboxHelper",
		"com.apple.audio.ComponentTagHelper",
		"com.apple.audio.InfoHelper",
	} {
		if gotType[consolidated] != "User" {
			t.Errorf("%s ServiceType = %q, want User", consolidated, gotType[consolidated])
		}
	}
	for _, dropped := range []string{
		"com.apple.audio.CarbonComponentScanner.x86-64",
		"com.apple.audio.AUHostingService.x86-64",
		"com.apple.appkit.xpc.LegacyExternalColorPickerService.x86_64",
	} {
		if _, exists := gotType[dropped]; exists {
			t.Errorf("x86-64 XPC %s should have been dropped", dropped)
		}
	}
	if gotType["com.apple.audio.AUHostingService.arm64e"] != "Application" {
		t.Errorf("unrelated arm64e XPC ServiceType = %q, want Application", gotType["com.apple.audio.AUHostingService.arm64e"])
	}
	diskRaw, err := os.ReadFile(diskPlist)
	if err != nil {
		t.Fatal(err)
	}
	var diskDoc map[string]any
	if _, err := plist.Unmarshal(diskRaw, &diskDoc); err != nil {
		t.Fatal(err)
	}
	if st := diskDoc["XPCService"].(map[string]any)["ServiceType"]; st != "User" {
		t.Errorf("on-disk Info.plist ServiceType = %v, want User", st)
	}
}

// Reminders' and Clock's daemons keep their RunAtLoad on a phone or an iPad (issue #740), so an alert set
// before a reboot fires without the app being opened; KeepAlive and LaunchEvents still go, and
// any other daemon (and a watch) is fully on demand. liveactivitiesd stays enabled and on demand.
func TestAlertDaemonsStartWithTheSystem(t *testing.T) {
	for _, watch := range []bool{false, true} {
		for _, label := range []string{"com.apple.remindd", "com.apple.mobiletimerd", "com.apple.liveactivitiesd", "org.example.other"} {
			job := map[string]any{"Label": label, "MachServices": map[string]any{"x": true},
				"RunAtLoad": true, "KeepAlive": true, "LaunchEvents": map[string]any{}}
			jobs := map[string]any{label: job}
			pruneLaunchdDocFor(map[string]any{"LaunchDaemons": jobs}, watch)
			want := !watch && (label == "com.apple.remindd" || label == "com.apple.mobiletimerd")
			if jobs[label] == nil || (job["RunAtLoad"] == true) != want || job["KeepAlive"] != nil ||
				job["LaunchEvents"] != nil || job["MachServices"] == nil {
				t.Errorf("watch=%t %s: %#v, want RunAtLoad %t", watch, label, job, want)
			}
		}
	}
	for _, l := range launchdDisabledLabels {
		if l == "com.apple.liveactivitiesd" || l == "com.apple.remindd" || l == "com.apple.mobiletimerd" {
			t.Errorf("%s is disabled", l)
		}
	}
}

// TestRefreshMacLaunchdEnablesMacWifiStack verifies the upgrade path for roots pruned before
// the Android Wi-Fi bridge was enabled for macOS: airportd and WiFiAgent live only in .orig
// and must regain their original triggers.
func TestRefreshMacLaunchdEnablesMacWifiStack(t *testing.T) {
	if macDisabledDaemons["com.apple.airportd"] {
		t.Fatal("airportd must not be disabled: macOS Wi-Fi status needs it")
	}
	if !macCoreDaemons["com.apple.airportd"] {
		t.Fatal("airportd should keep its IO80211Controller LaunchEvents")
	}
	if !macCoreAgents["com.apple.wifi.WiFiAgent"] {
		t.Fatal("WiFiAgent should keep its wifi-watch KeepAlive")
	}

	root := t.TempDir()
	for _, rel := range []string{
		"System/Library/xpc",
		"System/Library/LaunchDaemons",
		"System/Library/LaunchDaemons.orig",
		"System/Library/LaunchAgents",
		"System/Library/LaunchAgents.orig",
	} {
		if err := os.MkdirAll(filepath.Join(root, rel), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	for _, program := range []string{
		"usr/libexec/airportd",
		"System/Library/CoreServices/WiFiAgent.app/Contents/MacOS/WiFiAgent",
	} {
		if err := os.MkdirAll(filepath.Join(root, filepath.Dir(program)), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(root, program), []byte("binary"), 0o755); err != nil {
			t.Fatal(err)
		}
	}

	airportd := map[string]any{
		"Label":     "com.apple.airportd",
		"Program":   "/usr/libexec/airportd",
		"KeepAlive": map[string]any{"Crashed": true},
		"LaunchEvents": map[string]any{
			"com.apple.iokit.matching": map[string]any{
				"com.apple.wifi.controller": map[string]any{
					"IOMatchLaunchStream": true,
					"IOProviderClass":     "IO80211Controller",
				},
			},
		},
		"MachServices": map[string]any{"com.apple.airportd": true},
	}
	rawAirportd, err := plist.Marshal(airportd, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/LaunchDaemons.orig/com.apple.airportd.plist"),
		rawAirportd, 0o444); err != nil {
		t.Fatal(err)
	}
	wifiAgent := map[string]any{
		"Label":        "com.apple.wifi.WiFiAgent",
		"Program":      "/System/Library/CoreServices/WiFiAgent.app/Contents/MacOS/WiFiAgent",
		"KeepAlive":    map[string]any{"PathState": map[string]any{"/private/var/run/wifi": true}},
		"MachServices": map[string]any{"com.apple.wifi.WiFiAgent": true},
	}
	rawAgent, err := plist.Marshal(wifiAgent, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/LaunchAgents.orig/com.apple.wifi.WiFiAgent.plist"),
		rawAgent, 0o444); err != nil {
		t.Fatal(err)
	}
	origCache := map[string]any{"LaunchDaemons": map[string]any{
		"/System/Library/LaunchDaemons/com.apple.airportd.plist":      airportd,
		"/System/Library/LaunchAgents/com.apple.wifi.WiFiAgent.plist": wifiAgent,
	}}
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist.orig"), origCache); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist"),
		map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned"),
		[]byte("mac-11\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := refreshMacLaunchd(root); err != nil {
		t.Fatalf("refreshMacLaunchd: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/.launchd.pruned")); err != nil ||
		string(b) != macLaunchdPruneVersion {
		t.Fatalf("stamp = %q (%v), want %q", b, err, macLaunchdPruneVersion)
	}
	for path, want := range map[string][]byte{
		"System/Library/LaunchDaemons/com.apple.airportd.plist":      rawAirportd,
		"System/Library/LaunchAgents/com.apple.wifi.WiFiAgent.plist": rawAgent,
	} {
		got, err := os.ReadFile(filepath.Join(root, path))
		if err != nil {
			t.Fatalf("%s not restored: %v", path, err)
		}
		if !bytes.Equal(got, want) {
			t.Fatalf("%s lost its original triggers", path)
		}
	}
	rawCache, err := os.ReadFile(filepath.Join(root, "System/Library/xpc/launchd.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(rawCache, &doc); err != nil {
		t.Fatal(err)
	}
	lds, _ := doc["LaunchDaemons"].(map[string]any)
	for _, key := range []string{
		"/System/Library/LaunchDaemons/com.apple.airportd.plist",
		"/System/Library/LaunchAgents/com.apple.wifi.WiFiAgent.plist",
	} {
		job, _ := lds[key].(map[string]any)
		if job == nil {
			t.Fatalf("%s missing from launchd.plist", key)
		}
		if job["KeepAlive"] == nil {
			t.Fatalf("%s lost KeepAlive", key)
		}
	}
	if job, _ := lds["/System/Library/LaunchDaemons/com.apple.airportd.plist"].(map[string]any); job["LaunchEvents"] == nil {
		t.Fatal("airportd lost its IO80211Controller LaunchEvents")
	}
}
