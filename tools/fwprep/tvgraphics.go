// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha1"
	"crypto/sha256"
	"debug/macho"
	"encoding/binary"
	"fmt"
	"hash"
	"io/fs"
	"os"
	"path/filepath"
)

// The Metal client of an Apple TV is the watch's (scripts/build-gpu.sh), which differs only
// in the system it says it is for. dyld loads neither into the other's processes, so the
// app makes the TV's of the watch's it carries, rather than carry another copy.

const (
	platformIOS     = 2
	platformTVOS    = 3
	platformWatchOS = 4
	platformXROS    = 11 // LC_BUILD_VERSION, device (the simulator is 12)

	lcCodeSignature = 0x1d
	lcBuildVersion  = 0x32

	csSuperBlob     = 0xfade0cc0
	csCodeDirectory = 0xfade0c02
	csInfoSlot      = 1 // the special slot of Info.plist's hash
)

func tvGraphicsCmd(args []string) error {
	if len(args) != 2 {
		usage()
	}
	return tvGraphics(args[0], args[1])
}

func tvBinaryCmd(args []string) error {
	if len(args) != 2 {
		usage()
	}
	return tvBinary(args[0], args[1])
}

// tvBinary makes a tvOS Mach-O binary `to` of the iOS binary `from` (e.g. iDroidAudio, idroid-installd).
// An identical destination is left untouched so caches and timestamps last.
func tvBinary(from, to string) error {
	b, err := os.ReadFile(from)
	if err != nil {
		return err
	}
	if err := retarget(b, platformIOS, platformTVOS, nil); err != nil {
		return fmt.Errorf("%s: %w", from, err)
	}
	if err := os.MkdirAll(filepath.Dir(to), 0o755); err != nil {
		return err
	}
	return replaceFile(to, b, 0o755)
}

// tvGraphics makes the bundle `to` of the watch's bundle `from`. Files that are as they
// should be are left alone, so that the system's caches of them last.
func tvGraphics(from, to string) error {
	return graphicsBundle(from, to, "WatchOS", "AppleTVOS", platformWatchOS, platformTVOS)
}

func visionGraphics(from, to string) error {
	st, err := os.Lstat(filepath.Join(from, "vision", "tiles.dylib"))
	if err != nil || !st.Mode().IsRegular() || st.Size() == 0 {
		return fmt.Errorf("missing visionOS Metal tile extension")
	}
	return graphicsBundle(from, to, "iPhoneOS", "XROS", platformIOS, platformXROS)
}

// Only retarget our own Metal client. Keep the bundle platform, Mach-O
// platform and ad hoc signature together, including the Info.plist slot.
func graphicsBundle(from, to, source, target string, oldPlatform, newPlatform uint32) error {
	info, err := os.ReadFile(filepath.Join(from, "Info.plist"))
	if err != nil {
		return err
	}
	old := []byte("<string>" + source + "</string>")
	if bytes.Count(info, old) != 1 {
		if oldPlatform == platformWatchOS {
			return fmt.Errorf("%s is not a watch's bundle", from)
		}
		return fmt.Errorf("%s is not a %s bundle", from, source)
	}
	info = bytes.Replace(info, old, []byte("<string>"+target+"</string>"), 1)

	want := map[string]bool{}
	err = filepath.WalkDir(from, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(from, path)
		if err != nil {
			return err
		}
		want[rel] = true
		if d.IsDir() {
			dir := filepath.Join(to, rel)
			if err := os.MkdirAll(dir, 0o755); err != nil {
				return err
			}
			return os.Chmod(dir, 0o755) // whatever the app's umask: backboardd is not root
		}
		b, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		mode := fs.FileMode(0o644)
		switch rel {
		case "Info.plist":
			b = info
		case "vision/tiles.dylib":
			if err := finishVisionTiles(b); err != nil {
				return fmt.Errorf("%s: %w", path, err)
			}
			mode = 0o755
		case "reims-graphics":
			mode = 0o755
			if err := retarget(b, oldPlatform, newPlatform, info); err != nil {
				return fmt.Errorf("%s: %w", path, err)
			}
		}
		return replaceFile(filepath.Join(to, rel), b, mode)
	})
	if err != nil {
		return err
	}
	// What an earlier build's had and this one's has not (wire-version-N).
	return filepath.WalkDir(to, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if rel, err := filepath.Rel(to, path); err != nil || d.IsDir() || want[rel] {
			return err
		}
		return os.Remove(path)
	})
}

// replaceFile gives the file these contents, whole or not at all.
func replaceFile(path string, b []byte, mode fs.FileMode) error {
	if fi, err := os.Lstat(path); err == nil && fi.Mode().IsRegular() {
		if old, err := os.ReadFile(path); err == nil && bytes.Equal(old, b) {
			return os.Chmod(path, mode)
		}
	}
	tmp := path + ".new"
	if err := os.Remove(tmp); err != nil && !os.IsNotExist(err) {
		return err
	}
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, mode)
	if err != nil {
		return err
	}
	if _, err := f.Write(b); err != nil {
		f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Chmod(mode); err != nil {
		f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

// retarget changes the platform a thin 64-bit Mach-O is built for, in place, and makes its ad
// hoc signature good again: the hashes of the page changed and of the new Info.plist.
func retarget(b []byte, from, to uint32, info []byte) error {
	f, err := macho.NewFile(bytes.NewReader(b))
	if err != nil {
		return err
	}
	if f.Magic != macho.Magic64 || f.ByteOrder != binary.LittleEndian {
		return fmt.Errorf("not a 64-bit little-endian Mach-O")
	}
	le := binary.LittleEndian
	at, changed, sig := 32, -1, []byte(nil)
	for _, l := range f.Loads {
		raw := l.Raw()
		if len(raw) < 8 {
			return fmt.Errorf("truncated load command")
		}
		switch le.Uint32(raw) {
		case lcBuildVersion:
			if len(raw) < 24 || changed >= 0 {
				return fmt.Errorf("malformed build version load command")
			}
			if got := le.Uint32(raw[8:]); got != from {
				return fmt.Errorf("built for platform %d, not %d", got, from)
			}
			if at+12 > len(b) {
				return fmt.Errorf("build version out of the file")
			}
			changed = at + 8
		case lcCodeSignature:
			if len(raw) < 16 {
				return fmt.Errorf("truncated code signature load command")
			}
			off, size := uint64(le.Uint32(raw[8:])), uint64(le.Uint32(raw[12:]))
			if off > uint64(len(b)) || size > uint64(len(b))-off {
				return fmt.Errorf("signature out of the file")
			}
			sig = b[off : off+size]
		}
		at += len(raw)
	}
	if changed < 0 || sig == nil {
		return fmt.Errorf("no build version or signature")
	}
	if to == platformXROS {
		// This is our own iOS Metal bundle. Append the dependency so all
		// existing library ordinals stay put. Xcode pads its first segment.
		const name = "@loader_path/vision/tiles.dylib"
		const size = (24 + len(name) + 1 + 7) &^ 7
		if f.Type != macho.TypeBundle || at != 32+int(f.Cmdsz) || len(b)-at < size {
			return fmt.Errorf("invalid visionOS Metal client header")
		}
		for _, sec := range f.Sections {
			if sec.Offset != 0 && int(sec.Offset) < at+size {
				return fmt.Errorf("no space before %s for the visionOS tile client", sec.Name)
			}
		}
		cmd := b[at : at+size]
		if !bytes.Equal(cmd, make([]byte, size)) {
			return fmt.Errorf("expected zero padding in Metal client")
		}
		le.PutUint32(cmd, 0xc) // LC_LOAD_DYLIB
		le.PutUint32(cmd[4:], uint32(size))
		le.PutUint32(cmd[8:], 24)
		copy(cmd[24:], name)
		le.PutUint32(b[16:], f.Ncmd+1)
		le.PutUint32(b[20:], f.Cmdsz+uint32(size))
		for _, off := range []int{0, at, at + size - 1} {
			if err := resign(b, sig, off, nil); err != nil {
				return err
			}
		}
	}
	le.PutUint32(b[changed:], to)
	return resign(b, sig, changed, info)
}

// resign puts the hashes of the page at `changed` (and of Info.plist when `info` is non-nil)
// into each code directory of the signature.
func resign(b, sig []byte, changed int, info []byte) error {
	be := binary.BigEndian
	bad := fmt.Errorf("malformed signature")
	if len(sig) < 12 || be.Uint32(sig) != csSuperBlob {
		return bad
	}
	slen := int(be.Uint32(sig[4:]))
	if slen < 12 || slen > len(sig) {
		return bad
	}
	sig = sig[:slen]
	count, found := int(be.Uint32(sig[8:])), false
	if count > 16 || count > (len(sig)-12)/8 {
		return bad
	}
	for i := range count {
		off := int(be.Uint32(sig[12+8*i+4:]))
		if off > len(sig)-8 {
			return bad
		}
		cd := sig[off:]
		if be.Uint32(cd) != csCodeDirectory {
			continue // the requirements, or the empty CMS signature of an ad hoc one
		}
		cdLen := int(be.Uint32(cd[4:]))
		if cdLen < 44 || cdLen > len(cd) {
			return bad
		}
		cd = cd[:cdLen]
		found = true
		hashes, special, code := int(be.Uint32(cd[16:])), int(be.Uint32(cd[24:])), int(be.Uint32(cd[28:]))
		limit, size, pageShift := int(be.Uint32(cd[32:])), int(cd[36]), cd[39]
		if pageShift == 0 || pageShift > 30 {
			return bad
		}
		page := 1 << pageShift
		var h hash.Hash
		switch cd[37] {
		case 1:
			h = sha1.New()
		case 2, 3: // 3: cut to 20 bytes
			h = sha256.New()
		default:
			return fmt.Errorf("signature of hash type %d", cd[37])
		}
		if size <= 0 || size > h.Size() || changed < 0 {
			return bad
		}
		n := changed / page
		pageStart := int64(n) * int64(page)
		if int64(limit) > int64(len(b)) || pageStart >= int64(limit) || n >= code ||
			int64(hashes) < 44 || int64(hashes)+int64(code)*int64(size) > int64(len(cd)) {
			return bad
		}
		if info != nil && (special < csInfoSlot || int64(hashes)-int64(csInfoSlot)*int64(size) < 44) {
			return bad
		}
		pageEnd := min(pageStart+int64(page), int64(limit))
		h.Write(b[pageStart:pageEnd])
		copy(cd[hashes+n*size:][:size], h.Sum(nil))
		if info != nil {
			h.Reset()
			h.Write(info)
			copy(cd[hashes-csInfoSlot*size:][:size], h.Sum(nil))
		}
	}
	if !found {
		return bad
	}
	return nil
}
