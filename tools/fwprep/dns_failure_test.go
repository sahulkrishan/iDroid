// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"github.com/blacktop/go-plist"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// A cache repair error must not strand DNS ownership on a later boot.
func TestDNSOwnershipAfterCacheFailure(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	cache := filepath.Join(xpc, "launchd.plist")
	dns := filepath.Join(root, "usr/libexec/idroid-dns")
	broken := filepath.Join(root, "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e")
	for _, dir := range []string{xpc, filepath.Dir(dns), broken} {
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	jobs := map[string]any{mdnsJobKey: map[string]any{
		"Label": "com.apple.mDNSResponder",
		"MachServices": map[string]any{
			"com.apple.dnssd.service":         true,
			"com.apple.mDNSResponder.control": true,
		},
	}}
	doc := map[string]any{"LaunchDaemons": jobs}
	for _, path := range []string{cache, cache + ".orig"} {
		if err := writePlist(path, doc); err != nil {
			t.Fatal(err)
		}
	}
	original, err := os.ReadFile(cache + ".orig")
	if err != nil {
		t.Fatal(err)
	}
	for _, present := range []bool{true, true, false, false, true} {
		if present {
			if err := os.WriteFile(dns, []byte("fixture"), 0o755); err != nil {
				t.Fatal(err)
			}
		} else if err := os.Remove(dns); err != nil && !os.IsNotExist(err) {
			t.Fatal(err)
		}
		if err := jobCmd([]string{"-root", root}); err == nil || !strings.Contains(err.Error(), filepath.Base(broken)) {
			t.Fatalf("cache repair failure not retained: %v", err)
		}
		raw, err := os.ReadFile(cache)
		if err != nil {
			t.Fatal(err)
		}
		var live map[string]any
		if _, err := plist.Unmarshal(raw, &live); err != nil {
			t.Fatal(err)
		}
		active := live["LaunchDaemons"].(map[string]any)
		mdns := active[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
		bridge, installed := active[dnsJobKey].(map[string]any)
		claims, _ := bridge["MachServices"].(map[string]any)
		if installed != present || (mdns["com.apple.dnssd.service"] == true) == present ||
			(claims["com.apple.dnssd.service"] == true) != present || mdns["com.apple.mDNSResponder.control"] != true {
			t.Fatalf("wrong DNS owner with bridge present=%v", present)
		}
		backup, err := os.ReadFile(cache + ".orig")
		if err != nil || !bytes.Equal(backup, original) {
			t.Fatal("original cache changed", err)
		}
	}
}
