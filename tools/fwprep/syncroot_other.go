// SPDX-License-Identifier: GPL-3.0-or-later

//go:build !linux

package main

import "syscall"

// syncRoot: syncroot_linux.go.
var syncRoot = func(string) error {
	syscall.Sync()
	return nil
}
