// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestSeedAirPlayClock(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.airplay.plist")

	// No preferences yet: the key is made.
	if err := seedAirPlayClock(root); err != nil {
		t.Fatal(err)
	}
	if v := readDict(t, path)[airplayClockKey]; v != uint64(1) {
		t.Fatalf("%s = %#v, want 1", airplayClockKey, v)
	}

	// Other preferences stay, and so does a value the user set.
	if err := writePlist(path, map[string]any{"alternateSenderListenerEnable": 1, airplayClockKey: 0}); err != nil {
		t.Fatal(err)
	}
	if err := seedAirPlayClock(root); err != nil {
		t.Fatal(err)
	}
	prefs := readDict(t, path)
	if prefs[airplayClockKey] != uint64(0) || prefs["alternateSenderListenerEnable"] != uint64(1) {
		t.Fatalf("preferences changed: %#v", prefs)
	}

	// Without the key, it is added beside the others.
	if err := writePlist(path, map[string]any{"alternateSenderListenerEnable": 1}); err != nil {
		t.Fatal(err)
	}
	if err := seedAirPlayClock(root); err != nil {
		t.Fatal(err)
	}
	prefs = readDict(t, path)
	if prefs[airplayClockKey] != uint64(1) || prefs["alternateSenderListenerEnable"] != uint64(1) {
		t.Fatalf("preferences: %#v", prefs)
	}

	// A file that is not a dictionary is left as it is.
	if err := os.WriteFile(path, []byte("not a plist"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := seedAirPlayClock(root); err == nil {
		t.Fatal("a damaged file was rewritten")
	}
}
