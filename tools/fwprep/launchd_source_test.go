// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestUpgradeLaunchdSource(t *testing.T) {
	native := map[string]any{"LaunchDaemons": map[string]any{"native": map[string]any{"Label": "fixture.native"}}}
	own := map[string]any{"LaunchDaemons": map[string]any{installerJobKey: installerJob()}}
	for _, kind := range []string{"empty-live", "own-live", "bad-original", "missing-original", "missing-original-old", "missing-original-empty", "disabled-original"} {
		t.Run(kind, func(t *testing.T) {
			root := t.TempDir()
			xpc := filepath.Join(root, "System/Library/xpc")
			if err := os.MkdirAll(xpc, 0o755); err != nil {
				t.Fatal(err)
			}
			live := filepath.Join(xpc, "launchd.plist")
			orig := live + ".orig"
			stamp := filepath.Join(xpc, ".launchd.pruned")
			liveDoc := native
			if kind == "empty-live" {
				liveDoc = map[string]any{}
			}
			if kind == "own-live" {
				liveDoc = own
			}
			if err := writePlist(live, liveDoc); err != nil {
				t.Fatal(err)
			}
			version := launchdPruneVersion
			if kind == "bad-original" || kind == "disabled-original" || kind == "missing-original-old" {
				version = "p1-2-v28\n"
			}
			if kind == "missing-original-empty" {
				version = ""
			}
			if err := os.WriteFile(stamp, []byte(version), 0o644); err != nil {
				t.Fatal(err)
			}
			if !strings.HasPrefix(kind, "missing-original") {
				doc := native
				if kind == "bad-original" {
					doc = own
				}
				if kind == "disabled-original" {
					doc = map[string]any{"LaunchDaemons": map[string]any{"disabled": map[string]any{"Label": "com.apple.fileindexerd"}}}
				}
				if err := writePlist(orig, doc); err != nil {
					t.Fatal(err)
				}
			}
			before, _ := os.ReadFile(live)
			backup, _ := os.ReadFile(orig)
			err := pruneLaunchdCache(root)
			if kind == "empty-live" || kind == "own-live" {
				if err != nil {
					t.Fatal(err)
				}
				jobs, ok := binaryLaunchdJobs(live)
				if !ok || !hasNativeJobs(jobs) {
					t.Fatal("stamped incomplete cache did not rebuild from original")
				}
			} else {
				if err == nil {
					t.Fatal("invalid upgrade source accepted")
				}
				if got, e := os.ReadFile(live); e != nil || !bytes.Equal(got, before) {
					t.Fatal("live cache changed after source error")
				}
				if got, e := os.ReadFile(stamp); e != nil || string(got) != version {
					t.Fatal("source error changed stamp")
				}
			}
			got, e := os.ReadFile(orig)
			if strings.HasPrefix(kind, "missing-original") {
				if !os.IsNotExist(e) {
					t.Fatal("promoted a pruned live cache to original")
				}
			} else if e != nil || !bytes.Equal(got, backup) {
				t.Fatal("original source changed")
			}
		})
	}
}

func TestUpgradeLaunchdStampReadError(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	stamp := filepath.Join(xpc, ".launchd.pruned")
	if err := os.MkdirAll(stamp, 0o755); err != nil {
		t.Fatal(err)
	}
	live := filepath.Join(xpc, "launchd.plist")
	doc := map[string]any{"LaunchDaemons": map[string]any{"native": map[string]any{"Label": "fixture.native"}}}
	if err := writePlist(live, doc); err != nil {
		t.Fatal(err)
	}
	before, err := os.ReadFile(live)
	if err != nil {
		t.Fatal(err)
	}
	err = pruneLaunchdCache(root)
	if err == nil || !strings.Contains(err.Error(), "read .launchd.pruned:") {
		t.Fatalf("unexpected stamp read error was not propagated: %v", err)
	}
	if after, err := os.ReadFile(live); err != nil || !bytes.Equal(before, after) {
		t.Fatal("stamp read error changed the live cache")
	}
	if _, err := os.Stat(live + ".orig"); !os.IsNotExist(err) {
		t.Fatal("stamp read error created an original")
	}
	if st, err := os.Stat(stamp); err != nil || !st.IsDir() {
		t.Fatal("stamp read error changed the stamp directory")
	}
}
