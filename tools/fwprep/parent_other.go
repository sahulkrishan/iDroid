// SPDX-License-Identifier: GPL-3.0-or-later

//go:build !linux

package main

// endWithParent: on a computer, `fwprep dmg` is a command of its own (parent_linux.go).
func endWithParent() error { return nil }
