// SPDX-License-Identifier: GPL-3.0-or-later

package main

import "golang.org/x/sys/unix"

const quarantineAttr = "user.com.apple.quarantine"
const noXattr = unix.ENODATA

// A download may have appeared under the same name while we were copying.
func publishApps(stage string, dir int, name string) error {
	return unix.Renameat2(unix.AT_FDCWD, stage, dir, name, unix.RENAME_NOREPLACE)
}
