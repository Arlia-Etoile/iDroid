// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bufio"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"golang.org/x/sys/unix"
)

const (
	ownerXattrName = "user.idroid.owner"
	modeXattrName  = "user.idroid.mode"
)

type verifiedFileSpec struct {
	dir          string
	names        []string
	user         string
	uid          uint32
	gid          uint32
	repairDirOwn bool // also restore missing owner on dir itself
	require0600  bool // require host mode == 0600
}

// The keychain's database and its SQLite sidecars. Without an owner they are root's to the
// guest: securityd's access(2) fails, SQLite opens the shared memory read-only and its timed
// write locks keep failing with EBADF. `fwprep job` restores these before a phone's boot too.
var keychainOwnerSpec = verifiedFileSpec{
	dir:  "private/var/Keychains",
	user: "_securityd", uid: 64, gid: 64,
	require0600: true,
	names: []string{
		"keychain-2.db",
		"keychain-2.db-wal",
		"keychain-2.db-shm",
	},
}

// Verified iOS/iPadOS daemon databases under /private/var whose missing user.idroid.owner
// xattrs cause EACCES / SQLite shm deadlocks (e.g. securityd on keychain-2.db-shm, trustd on
// TrustStore/valid/ocspcache/pinningrules). Only named files and directories are touched,
// using symlink-safe openat(O_NOFOLLOW|O_NONBLOCK) + create-only Fsetxattr(XATTR_CREATE) so
// healthy root-owned files, explicit non-default owners, malformed xattrs, and guest mode
// overrides are never overwritten.
var verifiedOwnerSpecs = []verifiedFileSpec{
	keychainOwnerSpec,
	{
		dir:  "private/var/Keychains/Analytics",
		user: "_securityd", uid: 64, gid: 64,
		repairDirOwn: true,
		names: []string{
			"localkeychain.db", "localkeychain.db-wal", "localkeychain.db-shm",
			"ckks_analytics.db", "ckks_analytics.db-wal", "ckks_analytics.db-shm",
			"trust_analytics.db", "trust_analytics.db-wal", "trust_analytics.db-shm",
			"networking_analytics.db", "networking_analytics.db-wal", "networking_analytics.db-shm",
		},
	},
	{
		dir:  "private/var/protected/trustd",
		user: "_trustd", uid: 282, gid: 282,
		repairDirOwn: true,
		names: []string{
			"valid.sqlite3", "valid.sqlite3-wal", "valid.sqlite3-shm",
			"pinningrules.sqlite3", "pinningrules.sqlite3-wal", "pinningrules.sqlite3-shm",
		},
	},
	{
		dir:  "private/var/protected/trustd/private",
		user: "_trustd", uid: 282, gid: 282,
		repairDirOwn: true,
		names: []string{
			"TrustStore.sqlite3", "TrustStore.sqlite3-wal", "TrustStore.sqlite3-shm",
			"ocspcache.sqlite3", "ocspcache.sqlite3-wal", "ocspcache.sqlite3-shm",
			"CTExceptions.plist",
			"CARevocation.plist",
			"TransparentConnectionPins.plist",
			"com.apple.security.exception_reset_counter.plist",
		},
	},
}

type repairResult struct {
	repaired int
	skipped  int
}

func repairPermsCmd(args []string) error {
	fsFlags := flag.NewFlagSet("repair-perms", flag.ExitOnError)
	root := fsFlags.String("root", "", "guest root directory")
	fsFlags.Parse(args)
	if *root == "" {
		return errors.New("repair-perms: -root is required")
	}
	res, err := repairPermissions(*root)
	if err != nil {
		return err
	}
	fmt.Printf("repaired %d skipped %d\n", res.repaired, res.skipped)
	return nil
}

type uidgid struct {
	uid uint32
	gid uint32
}

// readPasswdOwners parses <root>/private/etc/passwd (or etc/passwd) to resolve canonical
// guest UID/GID pairs, falling back to the built-in defaults when absent.
func readPasswdOwners(root string) map[string]uidgid {
	out := map[string]uidgid{}
	for _, rel := range []string{"private/etc/passwd", "etc/passwd"} {
		f, err := os.Open(filepath.Join(root, rel))
		if err != nil {
			continue
		}
		sc := bufio.NewScanner(f)
		for sc.Scan() {
			line := strings.TrimSpace(sc.Text())
			if line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			fields := strings.Split(line, ":")
			if len(fields) < 4 {
				continue
			}
			uid, err1 := strconv.ParseInt(fields[2], 10, 32)
			gid, err2 := strconv.ParseInt(fields[3], 10, 32)
			if err1 != nil || err2 != nil || uid < 0 || gid < 0 {
				continue
			}
			out[fields[0]] = uidgid{uint32(uid), uint32(gid)}
		}
		f.Close()
		if len(out) > 0 {
			return out
		}
	}
	return out
}

func encodeOwnerXattr(uid, gid uint32) [8]byte {
	var b [8]byte
	binary.LittleEndian.PutUint32(b[0:4], uid)
	binary.LittleEndian.PutUint32(b[4:8], gid)
	return b
}

func isXattrMissing(err error) bool {
	return errors.Is(err, noXattr)
}

// openDirNoFollow walks each component of rel below root with O_NOFOLLOW | O_DIRECTORY so
// symlinks along the path are never followed.
func openDirNoFollow(root, rel string) (int, error) {
	cur, err := unix.Open(root, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		return -1, err
	}
	for _, part := range strings.Split(rel, "/") {
		if part == "" || part == "." {
			continue
		}
		next, err := unix.Openat(cur, part, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		unix.Close(cur)
		if err != nil {
			return -1, err
		}
		cur = next
	}
	return cur, nil
}

// hasAnyXattr returns true if attr exists on fd (even with malformed/zero length).
func hasAnyXattr(fd int, attr string) (bool, error) {
	_, err := unix.Fgetxattr(fd, attr, nil)
	if err == nil {
		return true, nil
	}
	if isXattrMissing(err) {
		return false, nil
	}
	return false, err
}

type ownerAction int

const (
	ownerHealthy ownerAction = iota
	ownerRepaired
	ownerSkipped
)

// createMissingOwner writes user.idroid.owner with XATTR_CREATE only when neither
// user.idroid.owner nor user.idroid.mode is already present on fd. Existing matching owners
// return ownerHealthy; conflicting/malformed owners or guest mode overrides return
// ownerSkipped without modifying the file.
func createMissingOwner(fd int, uid, gid uint32) (ownerAction, error) {
	if hasMode, err := hasAnyXattr(fd, modeXattrName); err != nil {
		return ownerHealthy, err
	} else if hasMode {
		return ownerSkipped, nil
	}
	want := encodeOwnerXattr(uid, gid)
	var cur [16]byte
	n, err := unix.Fgetxattr(fd, ownerXattrName, cur[:])
	if err == nil {
		if n == len(want) && [8]byte(cur[:8]) == want {
			return ownerHealthy, nil
		}
		return ownerSkipped, nil
	}
	if errors.Is(err, unix.ERANGE) {
		return ownerSkipped, nil
	}
	if !isXattrMissing(err) {
		return ownerHealthy, err
	}
	if err := unix.Fsetxattr(fd, ownerXattrName, want[:], unix.XATTR_CREATE); err != nil {
		if errors.Is(err, unix.EEXIST) {
			return ownerSkipped, nil
		}
		return ownerHealthy, err
	}
	return ownerRepaired, nil
}

// repairOwners restores the missing user.idroid.owner xattrs of specs' files and directories,
// and goes on past an entry that fails.
func repairOwners(root string, specs []verifiedFileSpec) (repairResult, error) {
	passwd := readPasswdOwners(root)
	var res repairResult
	var errs []error

	for _, spec := range specs {
		dirFD, err := openDirNoFollow(root, spec.dir)
		if err != nil {
			if errors.Is(err, unix.ENOENT) || errors.Is(err, unix.ELOOP) || errors.Is(err, unix.ENOTDIR) {
				continue
			}
			errs = append(errs, fmt.Errorf("%s: %w", spec.dir, err))
			continue
		}
		uid, gid := spec.uid, spec.gid
		if pw, ok := passwd[spec.user]; ok {
			uid, gid = pw.uid, pw.gid
		}
		if spec.repairDirOwn {
			switch act, err := createMissingOwner(dirFD, uid, gid); {
			case err != nil:
				errs = append(errs, fmt.Errorf("%s: %w", spec.dir, err))
			case act == ownerRepaired:
				res.repaired++
			case act == ownerSkipped:
				res.skipped++
			}
		}
		for _, name := range spec.names {
			// O_NONBLOCK ensures a FIFO at a target path returns immediately instead of
			// blocking before the S_IFREG check below.
			fd, err := unix.Openat(dirFD, name, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
			if err != nil {
				if errors.Is(err, unix.ENOENT) || errors.Is(err, unix.ELOOP) || errors.Is(err, unix.ENXIO) {
					continue
				}
				errs = append(errs, fmt.Errorf("%s/%s: %w", spec.dir, name, err))
				continue
			}
			var fst unix.Stat_t
			if err := unix.Fstat(fd, &fst); err != nil {
				unix.Close(fd)
				errs = append(errs, fmt.Errorf("%s/%s: fstat: %w", spec.dir, name, err))
				continue
			}
			// Require singly linked regular files.
			if fst.Mode&unix.S_IFMT != unix.S_IFREG || uint64(fst.Nlink) != 1 {
				unix.Close(fd)
				res.skipped++
				continue
			}
			perm := fs.FileMode(fst.Mode) & fs.ModePerm
			if spec.require0600 && perm != 0o600 {
				unix.Close(fd)
				res.skipped++
				continue
			}
			switch act, err := createMissingOwner(fd, uid, gid); {
			case err != nil:
				errs = append(errs, fmt.Errorf("%s/%s: %w", spec.dir, name, err))
			case act == ownerRepaired:
				res.repaired++
			case act == ownerSkipped:
				res.skipped++
			}
			unix.Close(fd)
		}
		unix.Close(dirFD)
	}
	return res, errors.Join(errs...)
}

// repairPermissions restores missing user.idroid.owner xattrs on verified Keychain and
// trustd database files (without ever overwriting existing/conflicting ownership or guest
// mode overrides) and ensures standard /private/var/tmp and /private/var/keybags directory modes.
func repairPermissions(root string) (repairResult, error) {
	st, err := os.Stat(root)
	if err != nil {
		return repairResult{}, fmt.Errorf("repair-perms: %w", err)
	}
	if !st.IsDir() {
		return repairResult{}, fmt.Errorf("repair-perms: %s is not a directory", root)
	}

	res, err := repairOwners(root, verifiedOwnerSpecs)
	errs := []error{err}

	// Standard /private/var directory modes expected by iOS services (matching data.go).
	for _, dm := range []struct {
		rel  string
		mode uint32
	}{
		{"private/var/tmp", 0o1777},
		{"private/var/keybags", 0o700},
	} {
		fd, err := openDirNoFollow(root, dm.rel)
		if err != nil {
			if errors.Is(err, unix.ENOENT) || errors.Is(err, unix.ELOOP) || errors.Is(err, unix.ENOTDIR) {
				continue
			}
			errs = append(errs, fmt.Errorf("%s: %w", dm.rel, err))
			continue
		}
		var fst unix.Stat_t
		if err := unix.Fstat(fd, &fst); err == nil {
			if uint32(fst.Mode)&0o7777 != dm.mode {
				if err := unix.Fchmod(fd, dm.mode); err != nil {
					errs = append(errs, fmt.Errorf("%s: fchmod: %w", dm.rel, err))
				} else {
					res.repaired++
				}
			}
		}
		unix.Close(fd)
	}

	return res, errors.Join(errs...)
}
