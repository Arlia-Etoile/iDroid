// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"os"

	"golang.org/x/sys/unix"
)

// syncRoot flushes the file system root is on, and says if something could not be written.
// Not sync(2), which says nothing and waits for the phone's SD card too. Replaced in tests.
var syncRoot = func(root string) error {
	d, err := os.Open(root)
	if err != nil {
		return err
	}
	defer d.Close()
	if err := unix.Syncfs(int(d.Fd())); err != nil {
		return fmt.Errorf("flush %s: %w", root, err)
	}
	return nil
}
