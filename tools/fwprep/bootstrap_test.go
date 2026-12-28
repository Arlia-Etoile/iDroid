// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/klauspost/compress/zstd"
	"github.com/ulikunitz/xz"
)

type tarEntry struct {
	name, body, link string
	kind             byte
	mode             int64
}

func makeTar(t *testing.T, entries []tarEntry) []byte {
	t.Helper()
	var buf bytes.Buffer
	tw := tar.NewWriter(&buf)
	for _, e := range entries {
		h := &tar.Header{Typeflag: e.kind, Name: e.name, Linkname: e.link, Mode: e.mode, Size: int64(len(e.body))}
		if err := tw.WriteHeader(h); err != nil {
			t.Fatal(err)
		}
		if _, err := tw.Write([]byte(e.body)); err != nil {
			t.Fatal(err)
		}
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func makeXZ(t *testing.T, raw []byte) []byte {
	t.Helper()
	var buf bytes.Buffer
	w, err := xz.NewWriter(&buf)
	if err != nil {
		t.Fatal(err)
	}
	w.Write(raw)
	if err := w.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func makeDeb(members map[string][]byte, order []string) []byte {
	var buf bytes.Buffer
	buf.WriteString("!<arch>\n")
	for _, name := range order {
		body := members[name]
		fmt.Fprintf(&buf, "%-16s%-12d%-6d%-6d%-8s%-10d`\n", name, 0, 0, 0, "100644", len(body))
		buf.Write(body)
		if len(body)&1 == 1 {
			buf.WriteByte('\n')
		}
	}
	return buf.Bytes()
}

func bootstrapFixture(t *testing.T) (string, []bootstrapInput) {
	t.Helper()
	dir := t.TempDir()
	bootstrap := makeTar(t, []tarEntry{
		{name: "./", kind: tar.TypeDir, mode: 0755},
		{name: "./var/jb/", kind: tar.TypeDir, mode: 0755},
		{name: "./var/jb/usr/bin/dash", kind: tar.TypeReg, mode: 0755, body: "dash"},
		{name: "./var/jb/usr/sbin/setuid", kind: tar.TypeReg, mode: 04755, body: "s"},
		{name: "./var/jb/bin/sh", kind: tar.TypeSymlink, mode: 0777, link: "/var/jb/usr/bin/dash"},
		{name: "./var/jb/Library/dpkg/status", kind: tar.TypeReg, mode: 0644, body: "Package: launchctl\nVersion: 1:1.1.1\nDepends: libiosexec1\nStatus: install ok installed\n\n" +
			"Package: essential\nVersion: 0-5\nPre-Depends: dpkg\nDepends: cydia | openssh-server\nStatus: install ok installed\n\n" +
			"Package: dpkg\nVersion: 1.22.6\nDepends: tar\nStatus: install ok installed\n"},
		{name: "./etc/outside", kind: tar.TypeReg, mode: 0644, body: "no"},
		{name: "./var/jb/../../escape", kind: tar.TypeReg, mode: 0644, body: "no"},
	})
	var zst bytes.Buffer
	zw, _ := zstd.NewWriter(&zst)
	zw.Write(bootstrap)
	zw.Close()

	control := makeTar(t, []tarEntry{
		{name: "./control", kind: tar.TypeReg, mode: 0644, body: "Package: wiki.qaq.irisin\nVersion: 5.2.2\n"},
		{name: "./postinst", kind: tar.TypeReg, mode: 0755, body: "after"},
		{name: "./prerm", kind: tar.TypeReg, mode: 0755, body: "before"},
	})
	data := makeTar(t, []tarEntry{
		{name: "./var/jb/Applications/", kind: tar.TypeDir, mode: 0755},
		{name: "./var/jb/Applications/irisin.app/irisin", kind: tar.TypeReg, mode: 0755, body: "odd"},
	})
	deb := makeDeb(map[string][]byte{
		"debian-binary":  []byte("2.0\n"),
		"control.tar.xz": makeXZ(t, control),
		"data.tar.xz":    makeXZ(t, data),
	}, []string{"debian-binary", "control.tar.xz", "data.tar.xz"})

	var inputs []bootstrapInput
	for i, body := range [][]byte{zst.Bytes(), deb} {
		sum := sha256.Sum256(body)
		in := bootstrapInput{name: bootstrapInputs[i].name, size: int64(len(body)), sha256: hex.EncodeToString(sum[:]), url: "https://example.invalid/"}
		if err := os.WriteFile(filepath.Join(dir, in.name), body, 0644); err != nil {
			t.Fatal(err)
		}
		inputs = append(inputs, in)
	}
	return dir, inputs
}

func TestBootstrapTar(t *testing.T) {
	dir, inputs := bootstrapFixture(t)
	var out bytes.Buffer
	if err := bootstrapTar(dir, inputs, &out); err != nil {
		t.Fatal(err)
	}
	got := map[string]string{}
	modes := map[string]int64{}
	tr := tar.NewReader(&out)
	for {
		h, err := tr.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		body, _ := io.ReadAll(tr)
		got[h.Name] = string(body) + h.Linkname
		modes[h.Name] = h.Mode
		if strings.HasPrefix(h.Name, "/") || strings.Contains(h.Name, "..") || strings.HasPrefix(h.Name, "var/") {
			t.Errorf("member %q is not a path under var/jb", h.Name)
		}
	}
	for name, want := range map[string]string{
		"usr/bin/dash":                   "dash",
		"bin/sh":                         "/var/jb/usr/bin/dash",
		"Applications/irisin.app/irisin": "odd",
		"Library/dpkg/status": "Package: launchctl\nVersion: 99:1.2.0-idroid\nDepends: libiosexec1\nStatus: hold ok installed\n\n" +
			"Package: essential\nVersion: 99:0-5-idroid\nPre-Depends: dpkg\nDepends: wiki.qaq.irisin | cydia | openssh-server\nStatus: hold ok installed\n\n" +
			"Package: dpkg\nVersion: 1.22.6\nDepends: tar\nStatus: install ok installed\n\n" +
			"Package: wiki.qaq.irisin\nStatus: install ok installed\nVersion: 5.2.2\n",
		"Library/dpkg/info/wiki.qaq.irisin.list": "/var\n/var/jb\n/var/jb/Applications\n" +
			"/var/jb/Applications/irisin.app/irisin\n",
		"Library/dpkg/info/wiki.qaq.irisin.postinst": "after",
		"Library/dpkg/info/wiki.qaq.irisin.prerm":    "before",
		"Library/dpkg/info/launchctl.triggers":       "interest-noawait /var/jb/usr/libexec/irisind\n",
		"Library/dpkg/triggers/File": "/var/jb/Applications uikittools\n" +
			"/var/jb/usr/libexec/irisind launchctl/noawait\n",
	} {
		if got[name] != want {
			t.Errorf("%s = %q, want %q", name, got[name], want)
		}
	}
	for _, pkg := range []string{"wiki.qaq.irisin", "launchctl"} {
		if mode := modes["Library/dpkg/info/"+pkg+".postinst"]; mode != 0755 {
			t.Errorf("%s's postinst mode = %o", pkg, mode)
		}
	}
	if modes["usr/sbin/setuid"] != 04755 {
		t.Errorf("setuid mode = %o", modes["usr/sbin/setuid"])
	}
	for _, name := range []string{"etc/outside", "escape", "outside"} {
		if _, ok := got[name]; ok {
			t.Errorf("%s is from outside var/jb", name)
		}
	}
}

func TestBootstrapTarRefusesOtherFiles(t *testing.T) {
	dir, inputs := bootstrapFixture(t)
	path := filepath.Join(dir, inputs[1].name)
	raw, _ := os.ReadFile(path)
	raw[len(raw)-1] ^= 1
	os.WriteFile(path, raw, 0644)
	var out bytes.Buffer
	if err := bootstrapTar(dir, inputs, &out); err == nil {
		t.Fatal("a changed package was accepted")
	}
	if out.Len() != 0 {
		t.Fatalf("%d bytes written before the check", out.Len())
	}
}

func TestDebMembersBadTrailer(t *testing.T) {
	dir := t.TempDir()
	deb := makeDeb(map[string][]byte{
		"control.tar": makeTar(t, []tarEntry{{name: "control", kind: tar.TypeReg, mode: 0644, body: "Package: x\n"}}),
		"data.tar":    makeTar(t, nil),
	}, []string{"control.tar", "data.tar"})
	// Corrupt the ar header trailer at offset len("!<arch>\n") + 58.
	deb[8+58] = '!'
	p := filepath.Join(dir, "bad.deb")
	if err := os.WriteFile(p, deb, 0644); err != nil {
		t.Fatal(err)
	}
	if _, _, err := debMembers(p); err == nil {
		t.Fatal("debMembers accepted a corrupt ar header trailer")
	}
}

func TestDebControlHardening(t *testing.T) {
	controlTar := makeTar(t, []tarEntry{
		{name: "control", kind: tar.TypeDir, mode: 0755},
		{name: "./control", kind: tar.TypeReg, mode: 0644, body: "Package: com.example.test\nVersion: 1.0\n"},
	})
	var zst bytes.Buffer
	zw, err := zstd.NewWriter(&zst)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := zw.Write(controlTar); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	pkg, err := debControl(debMember{name: "control.tar.zst", body: zst.Bytes()})
	if err != nil {
		t.Fatalf("debControl zst failed: %v", err)
	}
	if pkg.name != "com.example.test" ||
		!strings.Contains(pkg.stanza, "Package: com.example.test\nStatus: install ok installed\n") {
		t.Fatalf("unexpected package: %+v", pkg)
	}

	var gz bytes.Buffer
	gw := gzip.NewWriter(&gz)
	if _, err := gw.Write(controlTar); err != nil {
		t.Fatal(err)
	}
	if err := gw.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := debControl(debMember{name: "control.tar.gz", body: gz.Bytes()}); err != nil {
		t.Fatalf("debControl gz failed: %v", err)
	}

	huge := makeTar(t, []tarEntry{
		{name: "control", kind: tar.TypeReg, mode: 0644, body: strings.Repeat("A", debMaxControlSize+1)},
	})
	if _, err := debControl(debMember{name: "control.tar", body: huge}); err == nil {
		t.Fatal("debControl accepted an oversized control file")
	}
}

func TestCopyJBSafety(t *testing.T) {
	// Fewer than 2 inputs must return an error without panicking.
	var out bytes.Buffer
	if err := bootstrapTar(t.TempDir(), nil, &out); err == nil {
		t.Fatal("bootstrapTar accepted 0 inputs")
	}

	// Empty symlink target must be rejected.
	emptyLink := makeTar(t, []tarEntry{
		{name: "./var/jb/usr/bin/bad", kind: tar.TypeSymlink, mode: 0777, link: ""},
	})
	if _, err := copyJB(tar.NewWriter(&out), tar.NewReader(bytes.NewReader(emptyLink)), nil); err == nil {
		t.Fatal("copyJB accepted an empty symlink target")
	}

	// NUL byte in linkname (patch placeholder in PAX extended header data) must be rejected.
	var raw bytes.Buffer
	tw := tar.NewWriter(&raw)
	if err := tw.WriteHeader(&tar.Header{
		Typeflag: tar.TypeSymlink,
		Name:     "./var/jb/usr/bin/nul",
		Linkname: "foo_bar",
		Mode:     0777,
		Format:   tar.FormatPAX,
		PAXRecords: map[string]string{
			"linkpath": "foo_bar",
		},
	}); err != nil {
		t.Fatal(err)
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	patched := bytes.ReplaceAll(raw.Bytes(), []byte("foo_bar"), []byte("foo\x00bar"))
	if _, err := copyJB(tar.NewWriter(&out), tar.NewReader(bytes.NewReader(patched)), nil); err == nil {
		t.Fatal("copyJB accepted a symlink with NUL in linkname")
	}
}

func TestPinStatusStopsAtBlankLine(t *testing.T) {
	status := strings.Join([]string{
		"Status: install ok installed",
		"Version: 1.0",
		"Package: before",
		"",
		"Package: launchctl",
		"Essential: yes",
		"Status: install ok installed",
		"Architecture: iphoneos-arm64",
		"Version: 1:1.1.1",
		"",
		"Status: install ok installed",
		"Version: 2.9.4-1",
		"Package: after-launchctl",
		"",
		"Package: essential",
		"Status: install ok installed",
		"Version: 0-5",
		"Depends: sileo | zebra",
		"",
		"Status: install ok installed",
		"Version: 3.1.0",
		"Depends: libc6",
		"Package: after-essential",
		"",
	}, "\n")
	want := strings.Join([]string{
		"Status: install ok installed",
		"Version: 1.0",
		"Package: before",
		"",
		"Package: launchctl",
		"Essential: yes",
		"Status: hold ok installed",
		"Architecture: iphoneos-arm64",
		"Version: 99:1.2.0-idroid",
		"",
		"Status: install ok installed",
		"Version: 2.9.4-1",
		"Package: after-launchctl",
		"",
		"Package: essential",
		"Status: hold ok installed",
		"Version: 99:0-5-idroid",
		"Depends: irisin | sileo | zebra",
		"",
		"Status: install ok installed",
		"Version: 3.1.0",
		"Depends: libc6",
		"Package: after-essential",
		"",
	}, "\n")
	got := string(pinStatus([]byte(status), "irisin"))
	if got != want {
		t.Fatalf("pinStatus modified neighboring stanza:\ngot:\n%s\nwant:\n%s", got, want)
	}
}
