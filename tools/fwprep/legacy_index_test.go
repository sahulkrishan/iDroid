// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestLegacyStoreMigrationRetry(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root ignores directory modes")
	}
	root := t.TempDir()
	app := filepath.Join(root, "Applications/AppStore.app")
	cache := filepath.Join(root, "private/var/mobile/Containers/Data/InternalDaemon/F/Library/Caches")
	for _, dir := range []string{app, filepath.Join(root, "System/Library/AppPlaceholders/AppStore.app"), cache} {
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	db := filepath.Join(cache, "com.apple.LaunchServices-1-v2.csstore")
	if err := os.WriteFile(db, []byte("old"), 0o600); err != nil {
		t.Fatal(err)
	}
	run := func() error { return jobCmd([]string{"-root", root}) }
	if run() == nil {
		t.Fatal("accepted an app without Info.plist")
	}
	if _, err := os.Stat(db); err != nil {
		t.Fatal("removed index before validating the bundle")
	}
	writeTestApp(t, app, "org.example.store", "1")
	if err := os.Chmod(cache, 0o555); err != nil {
		t.Fatal(err)
	}
	err := run()
	if e := os.Chmod(cache, 0o755); e != nil {
		t.Fatal(e)
	}
	if err == nil {
		t.Error("missing invalidation error")
	}
	if _, err := os.Stat(filepath.Join(app, "Info.plist")); err != nil {
		t.Error("retry source lost")
	}
	if err := run(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(db); !os.IsNotExist(err) {
		t.Error("retry left stale LaunchServices index")
	}
	if _, err := os.Stat(app); !os.IsNotExist(err) {
		t.Error("retry did not migrate app")
	}
	bundles := existingBundleContainers(filepath.Join(root, "private/var/containers/Bundle/Application"))
	if len(bundles) != 1 || bundles["org.example.store"] == "" {
		t.Fatal("expected exactly one App Store container")
	}
	if _, err := os.Stat(filepath.Join(bundles["org.example.store"], "AppStore.app/Info.plist")); err != nil {
		t.Fatal(err)
	}
}

func TestLegacyStoreContainerPaths(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "private/var/containers/Data/InternalDaemon/F/Library/Caches")
	writeTestApp(t, filepath.Join(root, "Applications/Music.app"), "org.example.music", "1")
	for _, dir := range []string{filepath.Join(root, "System/Library/AppPlaceholders/Music.app"), cache} {
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	stale := []string{"com.apple.LaunchServices-1-v2.csstore", "SystemDataOnly-com.apple.LaunchServices-1-v2.csstore"}
	keep := []string{"other.csstore", "com.apple.LaunchServices.error", "test.sqlite", "test.sqlite-wal", "test.sqlite-shm"}
	for _, n := range append(stale, keep...) {
		if err := os.WriteFile(filepath.Join(cache, n), []byte("fixture"), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	if err := stageSystemApps(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(root, "Applications/Music.app")); !os.IsNotExist(err) {
		t.Error("old Music path retained")
	}
	for _, n := range stale {
		if _, err := os.Stat(filepath.Join(cache, n)); !os.IsNotExist(err) {
			t.Errorf("stale LS index retained: %s", n)
		}
	}
	for _, n := range keep {
		if b, err := os.ReadFile(filepath.Join(cache, n)); err != nil || string(b) != "fixture" {
			t.Errorf("unrelated file changed: %s", n)
		}
	}
}
