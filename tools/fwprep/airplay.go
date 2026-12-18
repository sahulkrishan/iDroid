// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"

	"github.com/blacktop/go-plist"
)

// AirPlay 2 times a HomePod's audio session with an 802.1AS (gPTP) network clock, which
// needs the kernel's IOTimeSync services. ikernel has none, so the session's upgrade for
// audio fails in "Failed to set up senderNetworkClock". AirPlaySender reads
// forceAirPlay2NTP (APSSettings, com.apple.airplay) in endpoint_getPreferredNetworkClockType
// and then times the same AirPlay 2 session over NTP. The real-time audio path also needs
// the code patch to rtPTPClockServer in cache.go. A value the user has set is kept.
const airplayClockKey = "forceAirPlay2NTP"

func seedAirPlayClock(root string) error {
	path := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.airplay.plist")
	if raw, err := os.ReadFile(path); err == nil {
		prefs := map[string]any{}
		if _, err := plist.Unmarshal(raw, &prefs); err == nil {
			if _, ok := prefs[airplayClockKey]; ok {
				return nil
			}
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	return mergePlist(path, map[string]any{airplayClockKey: 1})
}
