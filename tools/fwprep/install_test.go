// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"errors"
	"flag"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func TestInstallRejectsOperands(t *testing.T) {
	if os.Getenv("FWPREP_INSTALL_HELPER") == "1" {
		if err := install(flag.Args()); err != nil {
			t.Fatal(err)
		}
		return
	}

	for _, extra := range [][]string{{"unexpected", "-keep"}, {"--", "unexpected"}} {
		t.Run(strings.Join(extra, " "), func(t *testing.T) {
			root := t.TempDir()
			sentinel := filepath.Join(root, "sentinel")
			if err := os.WriteFile(sentinel, []byte("intact"), 0600); err != nil {
				t.Fatal(err)
			}
			args := []string{"-test.run=^TestInstallRejectsOperands$", "--",
				"-firmware", t.TempDir(), "-root", root, "-ikernel", filepath.Join(root, "ikernel")}
			cmd := exec.Command(os.Args[0], append(args, extra...)...)
			cmd.Env = append(os.Environ(), "FWPREP_INSTALL_HELPER=1")
			var stderr bytes.Buffer
			cmd.Stderr = &stderr
			stdout, err := cmd.Output()
			if exit, ok := err.(*exec.ExitError); !ok || exit.ExitCode() != 2 || !strings.Contains(stderr.String(), "usage: fwprep install") {
				t.Errorf("want usage and exit 2, got %v, stderr %q", err, stderr.String())
			}
			if len(stdout) != 0 {
				t.Errorf("unexpected install output: %q", stdout)
			}
			if got, err := os.ReadFile(sentinel); err != nil || string(got) != "intact" {
				t.Errorf("install changed root: sentinel = %q, err = %v", got, err)
			}
		})
	}
}

// A phone that restarts right after an install keeps what was flushed: all of the root, before
// the images it was made of are deleted. A small update stands in for tvOS's.
func TestInstallFlushedBeforeImagesGo(t *testing.T) {
	flush := syncRoot
	defer func() { syncRoot = flush }()
	fw := firmwares[tvDevice]
	sysver, jobs := filepath.Join(t.TempDir(), "v"), filepath.Join(t.TempDir(), "j")
	if err := writePlist(sysver, map[string]any{"ProductName": "Apple TVOS", "ProductBuildVersion": "24K312"}); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(jobs, map[string]any{"LaunchDaemons": map[string]any{
		"/System/Library/LaunchDaemons/org.example.plist": map[string]any{"Label": "org.example"}}}); err != nil {
		t.Fatal(err)
	}
	var payload []byte
	for _, d := range []string{"System", "System/Library", "System/Library/CoreServices", "System/Library/xpc", "private", "private/var", "sbin"} {
		payload = append(payload, aaHeader("YAA1", aaUint("TYP", 1, 'D'), aaString("PAT", d), aaUint("MOD", 2, 0o755))...)
	}
	for name, from := range map[string]string{"System/Library/CoreServices/SystemVersion.plist": sysver, "System/Library/xpc/launchd.plist": jobs} {
		b, err := os.ReadFile(from)
		if err != nil {
			t.Fatal(err)
		}
		payload = append(payload, aaFile("YAA1", name, 0o644, b)...)
	}
	payload = append(payload, aaFile("YAA1", "sbin/launchd", 0o755, []byte("launchd"))...)
	tree := encodeDT(&dtNode{props: []dtProp{{name: "name", value: []byte("device-tree\x00")}, {name: "model", value: []byte(tvDevice + "\x00")}}})
	inner := aaFile("AA01", otaDeviceTreeDir+fw.deviceTree, 0o644, tree)
	inner = append(inner, aaFile("AA01", "AssetData/payloadv2/payload.000", 0o644, pbzStored('m', payload, 1<<20))...)
	inner = append(inner, aaFile("AA01", otaLinks, 0o644, []byte("=sbin/launchd\n"))...)
	update := aaHeader("AA01", aaUint("YOP", 1, 'M'), aaString("LBL", "main"))
	update = append(update, aaHeader("AA01", aaUint("YOP", 1, 'E'), aaBlobField("DAT", uint32(len(inner))))...)
	update = append(update, inner...)

	home := t.TempDir()
	image, root := filepath.Join(home, fw.ota), filepath.Join(home, "root.new")
	if err := os.WriteFile(image, update, 0o644); err != nil {
		t.Fatal(err)
	}
	// newfs_apfs's part of ikernel.
	ikernel := filepath.Join(home, "ikernel")
	if err := os.WriteFile(ikernel, []byte("#!/bin/sh\nprintf NXSB | dd of=disks/disk0s1 bs=1 seek=32 conv=notrunc 2>/dev/null\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	flushes := 0
	var failure error
	syncRoot = func(dir string) error {
		flushes++
		for _, f := range []string{image, filepath.Join(dir, "sbin/launchd"), filepath.Join(dir, "private/var/.data-volume")} {
			if _, err := os.Stat(f); err != nil {
				t.Errorf("at the flush: %v", err)
			}
		}
		if dir != root {
			t.Errorf("flushed %s", dir)
		}
		return errors.Join(failure, flush(dir))
	}
	run := func(more ...string) error {
		return install(append([]string{"-firmware", home, "-root", root, "-ikernel", ikernel, "-device", tvDevice}, more...))
	}
	failure = errors.New("no")
	if err := run(); !errors.Is(err, failure) {
		t.Errorf("a root that could not be flushed: %v", err)
	}
	failure = nil
	if err := run("-keep"); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(image); err != nil {
		t.Errorf("after a failed flush and -keep: %v", err)
	}
	if err := run(); err != nil {
		t.Fatal(err)
	}
	if flushes != 3 {
		t.Errorf("flushed %d times in 3 installs", flushes)
	}
	if _, err := os.Stat(image); !os.IsNotExist(err) {
		t.Errorf("the image is left: %v", err)
	}
}
