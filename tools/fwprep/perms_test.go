// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"

	"golang.org/x/sys/unix"
)

func readOwnerXattr(t *testing.T, path string) (uint32, uint32, bool) {
	t.Helper()
	var buf [16]byte
	n, err := unix.Lgetxattr(path, ownerXattrName, buf[:])
	if err != nil {
		return 0, 0, false
	}
	if n != 8 {
		t.Fatalf("%s: owner xattr length = %d, want 8", path, n)
	}
	return binary.LittleEndian.Uint32(buf[0:4]), binary.LittleEndian.Uint32(buf[4:8]), true
}

func requireUserXattrSupport(t *testing.T, dir string) {
	t.Helper()
	probe := filepath.Join(dir, ".probe")
	if err := os.WriteFile(probe, []byte("p"), 0o600); err != nil {
		t.Fatal(err)
	}
	z := encodeOwnerXattr(64, 64)
	if err := unix.Setxattr(probe, ownerXattrName, z[:], unix.XATTR_CREATE); err != nil {
		t.Skipf("filesystem does not support user.* xattrs: %v", err)
	}
	os.Remove(probe)
}

func TestRepairPermissions(t *testing.T) {
	root := t.TempDir()

	etcDir := filepath.Join(root, "private/etc")
	if err := os.MkdirAll(etcDir, 0o755); err != nil {
		t.Fatal(err)
	}
	passwd := "mobile:*:501:501:Mobile:/var/mobile:/bin/sh\n" +
		"_securityd:*:64:64:securityd:/var/empty:/usr/bin/false\n" +
		"_trustd:*:282:282:trustd:/var/empty:/usr/bin/false\n"
	if err := os.WriteFile(filepath.Join(etcDir, "passwd"), []byte(passwd), 0o644); err != nil {
		t.Fatal(err)
	}

	kcDir := filepath.Join(root, "private/var/Keychains")
	kcAnalytics := filepath.Join(kcDir, "Analytics")
	trustDir := filepath.Join(root, "private/var/protected/trustd")
	trustPriv := filepath.Join(trustDir, "private")
	tmpDir := filepath.Join(root, "private/var/tmp")
	keybagsDir := filepath.Join(root, "private/var/keybags")
	for _, d := range []string{kcDir, kcAnalytics, trustDir, trustPriv, tmpDir, keybagsDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	requireUserXattrSupport(t, kcDir)

	// Verified Keychain & trustd files with missing user.idroid.owner.
	kcDB := filepath.Join(kcDir, "keychain-2.db")
	kcWal := filepath.Join(kcDir, "keychain-2.db-wal")
	kcShm := filepath.Join(kcDir, "keychain-2.db-shm")
	kcLocal := filepath.Join(kcAnalytics, "localkeychain.db")
	trustValid := filepath.Join(trustDir, "valid.sqlite3")
	trustStore := filepath.Join(trustPriv, "TrustStore.sqlite3")
	for _, f := range []string{kcDB, kcWal, kcShm, kcLocal, trustValid, trustStore} {
		if err := os.WriteFile(f, []byte("x"), 0o600); err != nil {
			t.Fatal(err)
		}
	}

	// 1. Healthy unrelated root-owned file in Keychains must stay untouched (no owner xattr added).
	unrelated := filepath.Join(kcDir, "unrelated-root.dat")
	if err := os.WriteFile(unrelated, []byte("r"), 0o600); err != nil {
		t.Fatal(err)
	}

	// 2. Existing explicit non-default owner must be preserved (never overwritten) and counted as skipped.
	mixedFile := filepath.Join(trustPriv, "CTExceptions.plist")
	if err := os.WriteFile(mixedFile, []byte("m"), 0o600); err != nil {
		t.Fatal(err)
	}
	otherOwner := encodeOwnerXattr(501, 501)
	if err := unix.Setxattr(mixedFile, ownerXattrName, otherOwner[:], 0); err != nil {
		t.Fatal(err)
	}

	// 3. Malformed owner xattr must be preserved (not overwritten) and counted as skipped.
	malformedFile := filepath.Join(trustPriv, "CARevocation.plist")
	if err := os.WriteFile(malformedFile, []byte("bad"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := unix.Setxattr(malformedFile, ownerXattrName, []byte{1, 2, 3, 4}, 0); err != nil {
		t.Fatal(err)
	}

	// 4. File with a guest mode override (user.idroid.mode) must be skipped/preserved.
	modeOverrideFile := filepath.Join(trustDir, "pinningrules.sqlite3")
	if err := os.WriteFile(modeOverrideFile, []byte("mo"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := unix.Setxattr(modeOverrideFile, modeXattrName, []byte{0x80, 0x01}, 0); err != nil {
		t.Fatal(err)
	}

	// 5. Hard-linked target file (nlink > 1) must be skipped.
	hardlinkTarget := filepath.Join(trustPriv, "ocspcache.sqlite3")
	if err := os.WriteFile(hardlinkTarget, []byte("hl"), 0o600); err != nil {
		t.Fatal(err)
	}
	hardlinked := os.Link(hardlinkTarget, filepath.Join(trustPriv, "ocspcache.hardlink")) == nil

	// 6. Symlink target must be skipped without error or following outside root.
	outside := filepath.Join(t.TempDir(), "outside.sqlite3")
	if err := os.WriteFile(outside, []byte("out"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(trustPriv, "TransparentConnectionPins.plist")); err != nil {
		t.Fatal(err)
	}

	// 7. FIFO at a target path must not block openat and must be skipped cleanly.
	fifoPath := filepath.Join(trustPriv, "com.apple.security.exception_reset_counter.plist")
	if err := unix.Mkfifo(fifoPath, 0o600); err != nil {
		t.Fatalf("mkfifo: %v", err)
	}

	// First run repairs missing xattrs on verified targets + tmp/keybags modes without hanging on FIFO.
	res, err := repairPermissions(root)
	if err != nil {
		t.Fatalf("repairPermissions: %v", err)
	}
	if res.repaired == 0 {
		t.Fatal("repairPermissions repaired 0 items, expected > 0")
	}
	if res.skipped < 4 {
		t.Errorf("repairPermissions skipped = %d, want >= 4 (mixed, malformed, mode override, FIFO)", res.skipped)
	}

	// Verified targets got exact canonical ownership.
	for _, tc := range []struct {
		path string
		uid  uint32
		gid  uint32
	}{
		{kcDB, 64, 64},
		{kcWal, 64, 64},
		{kcShm, 64, 64},
		{kcAnalytics, 64, 64},
		{kcLocal, 64, 64},
		{trustDir, 282, 282},
		{trustValid, 282, 282},
		{trustPriv, 282, 282},
		{trustStore, 282, 282},
	} {
		uid, gid, ok := readOwnerXattr(t, tc.path)
		if !ok || uid != tc.uid || gid != tc.gid {
			t.Errorf("%s owner = (%d:%d, ok=%v), want (%d:%d, true)", tc.path, uid, gid, ok, tc.uid, tc.gid)
		}
	}

	// Preservation invariants:
	if _, _, ok := readOwnerXattr(t, kcDir); ok {
		t.Error("private/var/Keychains dir should not have owner xattr added")
	}
	if _, _, ok := readOwnerXattr(t, unrelated); ok {
		t.Error("unrelated root-owned file should not have owner xattr added")
	}
	if uid, gid, ok := readOwnerXattr(t, mixedFile); !ok || uid != 501 || gid != 501 {
		t.Errorf("existing owner overwritten: got (%d:%d, ok=%v), want (501:501, true)", uid, gid, ok)
	}
	var malBuf [16]byte
	if mn, merr := unix.Lgetxattr(malformedFile, ownerXattrName, malBuf[:]); merr != nil || mn != 4 {
		t.Errorf("malformed owner xattr changed: n=%d err=%v, want n=4", mn, merr)
	}
	if _, _, ok := readOwnerXattr(t, modeOverrideFile); ok {
		t.Error("file with user.idroid.mode override should be skipped")
	}
	if hardlinked {
		if _, _, ok := readOwnerXattr(t, hardlinkTarget); ok {
			t.Error("hard-linked file should be skipped")
		}
	}
	if _, _, ok := readOwnerXattr(t, outside); ok {
		t.Error("symlink target outside root was modified")
	}
	if fi, err := os.Stat(tmpDir); err != nil || fi.Mode()&(os.ModePerm|os.ModeSticky) != (0o777|os.ModeSticky) {
		t.Errorf("tmp mode = %v, want 01777", fi.Mode())
	}
	if fi, err := os.Stat(keybagsDir); err != nil || fi.Mode().Perm() != 0o700 {
		t.Errorf("keybags mode = %o, want 0700", fi.Mode().Perm())
	}

	// Second run must perform 0 repairs while still reporting preserved conflicts.
	res2, err := repairPermissions(root)
	if err != nil {
		t.Fatalf("second repairPermissions: %v", err)
	}
	if res2.repaired != 0 {
		t.Errorf("second repairPermissions repaired %d items, want 0", res2.repaired)
	}
	if res2.skipped != res.skipped {
		t.Errorf("second repairPermissions skipped = %d, want %d", res2.skipped, res.skipped)
	}
}

func TestRepairPermissionsReportsMalformedKeychainOwner(t *testing.T) {
	root := t.TempDir()
	kcDir := filepath.Join(root, "private/var/Keychains")
	if err := os.MkdirAll(kcDir, 0o755); err != nil {
		t.Fatal(err)
	}
	requireUserXattrSupport(t, kcDir)

	secOwner := encodeOwnerXattr(64, 64)
	for _, name := range []string{"keychain-2.db", "keychain-2.db-wal"} {
		p := filepath.Join(kcDir, name)
		if err := os.WriteFile(p, []byte("ok"), 0o600); err != nil {
			t.Fatal(err)
		}
		if err := unix.Setxattr(p, ownerXattrName, secOwner[:], 0); err != nil {
			t.Fatal(err)
		}
	}
	// Malformed 4-byte owner xattr on keychain-2.db-shm while other targets are healthy.
	badShm := filepath.Join(kcDir, "keychain-2.db-shm")
	if err := os.WriteFile(badShm, []byte("bad"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := unix.Setxattr(badShm, ownerXattrName, []byte{0x40, 0, 0, 0}, 0); err != nil {
		t.Fatal(err)
	}

	res, err := repairPermissions(root)
	if err != nil {
		t.Fatalf("repairPermissions: %v", err)
	}
	if res.repaired != 0 || res.skipped != 1 {
		t.Fatalf("got repaired=%d skipped=%d, want repaired=0 skipped=1", res.repaired, res.skipped)
	}
	var got [16]byte
	if n, err := unix.Lgetxattr(badShm, ownerXattrName, got[:]); err != nil || n != 4 {
		t.Errorf("malformed keychain-2.db-shm owner xattr changed: n=%d err=%v, want n=4", n, err)
	}
}

// `fwprep job` runs before every boot: a phone's keychain gets its owner back without anyone
// asking, and nothing else does (Settings' Repair permissions has the rest, and the iPad).
func TestJobRestoresPhoneKeychainOwner(t *testing.T) {
	keychain := []string{"keychain-2.db", "keychain-2.db-wal", "keychain-2.db-shm"}
	for _, tc := range []struct {
		name, machine string
		files         []string
		restored      bool
	}{
		{"phone", "", keychain, true},
		{"phone without the sidecars", "", keychain[:1], true},
		{"iPad", "iPad14,1", keychain, false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			write := func(rel, data string, mode os.FileMode) string {
				t.Helper()
				p := filepath.Join(root, rel)
				if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(p, []byte(data), mode); err != nil {
					t.Fatal(err)
				}
				return p
			}
			version := write("System/Library/CoreServices/SystemVersion.plist", "", 0o644)
			if err := writePlist(version, map[string]any{"ProductName": "iPhone OS"}); err != nil {
				t.Fatal(err)
			}
			if tc.machine != "" {
				write("System/Library/Caches/idroid/"+identityFile, "machine="+tc.machine+"\n", 0o644)
			}
			var files []string
			for _, name := range tc.files {
				files = append(files, write("private/var/Keychains/"+name, "unchanged", 0o600))
			}
			trust := write("private/var/protected/trustd/valid.sqlite3", "x", 0o600)
			requireUserXattrSupport(t, filepath.Dir(files[0]))

			for range 2 {
				if err := jobCmd([]string{"-root", root}); err != nil {
					t.Fatal(err)
				}
				for _, f := range files {
					uid, gid, ok := readOwnerXattr(t, f)
					if ok != tc.restored || ok && (uid != 64 || gid != 64) {
						t.Errorf("%s owner = (%d:%d, ok=%v), want restored=%v", f, uid, gid, ok, tc.restored)
					}
					if b, err := os.ReadFile(f); err != nil || string(b) != "unchanged" {
						t.Errorf("%s changed: %q, %v", f, b, err)
					}
				}
				if _, _, ok := readOwnerXattr(t, trust); ok {
					t.Error("trustd's file was given an owner before a boot")
				}
			}
		})
	}
}
