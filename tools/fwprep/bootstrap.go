// SPDX-License-Identifier: GPL-3.0-or-later

package main

// The rootless bootstrap of the opt-in package manager setting. iDroid carries neither
// Procursus's bootstrap nor the package manager, Irisin: the app downloads both from their
// projects when the user turns the setting on, and this file says which files those are
// (bootstrapInputs: where each comes from, its size and its SHA-256) and makes of the two one
// tar archive of what goes under /private/var/jb, which the app unpacks (PackageBootstrap.java).
//
// The archive is the bootstrap's var/jb, then the package's var/jb over it, with the
// package entered in dpkg's status database, its file list and its maintainer scripts, as
// dpkg would have left them. The package's postinst is not run: launchd gets Irisin's daemon
// from pkgjobs.go, and idroid-installd registers the app.

import (
	"archive/tar"
	"bufio"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/klauspost/compress/zstd"
	"github.com/ulikunitz/xz"
)

type bootstrapInput struct {
	name   string // the file's name in the directory of downloads
	size   int64
	sha256 string
	url    string
}

// A new version of either is a new URL with its size and checksum, together.
var bootstrapInputs = []bootstrapInput{
	{
		name:   "bootstrap-iphoneos-arm64.tar.zst",
		size:   20772810,
		sha256: "8354c3aa1ecdad8ebc47d9a76dfca6f830a2b757278068bd33b98bf1d638a9cb",
		url:    "https://apt.procurs.us/bootstraps/1900/bootstrap-iphoneos-arm64.tar.zst",
	},
	{
		name:   "wiki.qaq.irisin_5.2.2_iphoneos-arm64.deb",
		size:   5046132,
		sha256: "d018308216dba42ee084eea5a18617efee920c101fa2736b1c53690eb726111c",
		url:    "https://github.com/Lakr233/Irisin/releases/download/v5.2.2/wiki.qaq.irisin_5.2.2_iphoneos-arm64.deb",
	},
}

func bootstrapCmd(args []string) error {
	switch {
	case len(args) == 1 && args[0] == "list":
		for _, in := range bootstrapInputs {
			fmt.Printf("%s\t%d\t%s\t%s\n", in.name, in.size, in.sha256, in.url)
		}
		return nil
	case len(args) == 2 && args[0] == "tar":
		// Standard output is the archive: an error is not to be written into it (main does).
		out := bufio.NewWriterSize(os.Stdout, 1<<20)
		err := bootstrapTar(args[1], bootstrapInputs, out)
		if err == nil {
			err = out.Flush()
		}
		if err != nil {
			fmt.Fprintln(os.Stderr, "fwprep:", err)
			os.Exit(1)
		}
		return nil
	}
	usage()
	return nil
}

// bootstrapTar writes the archive of /private/var/jb made of the downloads in dir. Nothing is
// written before both files are known to be the ones bootstrapInputs names.
func bootstrapTar(dir string, inputs []bootstrapInput, w io.Writer) error {
	if len(inputs) != 2 {
		return fmt.Errorf("expected 2 bootstrap inputs, got %d", len(inputs))
	}
	for _, in := range inputs {
		if err := bootstrapVerify(filepath.Join(dir, in.name), in); err != nil {
			return err
		}
	}
	control, data, err := debMembers(filepath.Join(dir, inputs[1].name))
	if err != nil {
		return err
	}
	pkg, err := debControl(control)
	if err != nil {
		return err
	}

	tw := tar.NewWriter(w)
	bootstrap, err := os.Open(filepath.Join(dir, inputs[0].name))
	if err != nil {
		return err
	}
	defer bootstrap.Close()
	zr, err := zstd.NewReader(bufio.NewReaderSize(bootstrap, 1<<20))
	if err != nil {
		return err
	}
	defer zr.Close()
	// The package's stanza goes into the bootstrap's status database where the archive has it.
	if _, err := copyJB(tw, tar.NewReader(zr), func(name string, body []byte) []byte {
		if name != "Library/dpkg/status" {
			return nil
		}
		body = pinStatus(body, pkg.name)
		if bytes.Contains(append([]byte("\n"), body...), []byte("\nPackage: "+pkg.name+"\n")) {
			return body
		}
		return appendStanza(body, pkg.stanza)
	}); err != nil {
		return fmt.Errorf("%s: %w", inputs[0].name, err)
	}

	dr, err := decompressed(data.name, data.body)
	if err != nil {
		return err
	}
	defer dr.Close()
	files, err := copyJB(tw, tar.NewReader(dr), nil)
	if err != nil {
		return fmt.Errorf("%s: %w", inputs[1].name, err)
	}
	// dpkg's list of the package's files: paths in the guest, the directories above them too.
	list := "/var\n/var/jb\n"
	for _, f := range files {
		list += "/var/jb/" + f + "\n"
	}
	info := "Library/dpkg/info/" + pkg.name + "."
	if err := tarFile(tw, info+"list", 0644, []byte(list)); err != nil {
		return err
	}
	if err := updateTrigger(tw); err != nil {
		return err
	}
	for _, s := range pkg.scripts {
		if err := tarFile(tw, info+s.name, 0755, s.body); err != nil {
			return err
		}
	}
	return tw.Close()
}

func bootstrapVerify(path string, in bootstrapInput) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	h := sha256.New()
	n, err := io.Copy(h, f)
	if err != nil {
		return err
	}
	if n != in.size || hex.EncodeToString(h.Sum(nil)) != in.sha256 {
		return fmt.Errorf("%s is not the file from %s (size or SHA-256 differs)", in.name, in.url)
	}
	return nil
}

// jbName is an archive member's path under var/jb, or "" for one that is not under it.
func jbName(name string) string {
	name = strings.TrimSuffix(filepath.ToSlash(filepath.Clean("/"+name)), "/")
	for _, prefix := range []string{"/private/var/jb/", "/var/jb/"} {
		if rest, ok := strings.CutPrefix(name, prefix); ok {
			return rest
		}
	}
	return ""
}

// copyJB copies the members under var/jb of one archive to another, named from var/jb.
// rewrite, if any, may give other contents for a regular file (nil leaves it as it is).
// It returns the names it wrote.
func copyJB(tw *tar.Writer, tr *tar.Reader, rewrite func(name string, body []byte) []byte) ([]string, error) {
	var names []string
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return names, nil
		}
		if err != nil {
			return nil, err
		}
		if strings.IndexByte(h.Name, 0) >= 0 || strings.IndexByte(h.Linkname, 0) >= 0 || h.Size < 0 {
			return nil, fmt.Errorf("invalid tar entry %q", h.Name)
		}
		name := jbName(h.Name)
		if name == "" {
			continue
		}
		out := &tar.Header{
			Typeflag: h.Typeflag,
			Name:     name,
			Linkname: h.Linkname,
			Mode:     h.Mode & 07777,
			ModTime:  h.ModTime,
			Format:   tar.FormatPAX,
		}
		var body io.Reader
		switch h.Typeflag {
		case tar.TypeDir:
			out.Name += "/"
		case tar.TypeSymlink:
			if out.Linkname == "" {
				return nil, fmt.Errorf("empty symlink target for %q", h.Name)
			}
		case tar.TypeLink:
			if out.Linkname = jbName(h.Linkname); out.Linkname == "" {
				continue
			}
		case tar.TypeReg:
			out.Size = h.Size
			body = tr
			if rewrite != nil && h.Size < 16<<20 {
				b, err := io.ReadAll(tr)
				if err != nil {
					return nil, err
				}
				if changed := rewrite(name, b); changed != nil {
					b = changed
				}
				out.Size = int64(len(b))
				body = bytes.NewReader(b)
			}
		default:
			continue
		}
		if err := tw.WriteHeader(out); err != nil {
			return nil, err
		}
		if body != nil {
			if _, err := io.Copy(tw, body); err != nil {
				return nil, err
			}
		}
		names = append(names, name)
	}
}

func tarFile(tw *tar.Writer, name string, mode int64, body []byte) error {
	if err := tw.WriteHeader(&tar.Header{
		Typeflag: tar.TypeReg, Name: name, Mode: mode, Size: int64(len(body)), Format: tar.FormatPAX,
	}); err != nil {
		return err
	}
	_, err := tw.Write(body)
	return err
}

// pinStatus holds two packages of the bootstrap at versions no repository has, so that nothing
// puts the repository's back: launchctl, whose command here is one that works, and essential,
// which wants one of the package managers it knows of or else an SSH server. The one that is
// installed counts too, and like the others is kept from being the last to go.
func pinStatus(status []byte, manager string) []byte {
	versions := map[string]string{"launchctl": "99:1.2.0-idroid", "essential": "99:0-5-idroid"}
	lines := strings.Split(string(status), "\n")
	pkg := ""
	for i, line := range lines {
		if line == "" {
			pkg = ""
			continue
		}
		if name, ok := strings.CutPrefix(line, "Package: "); ok {
			pkg = name
		}
		if versions[pkg] == "" {
			continue
		}
		if line == "Status: install ok installed" {
			lines[i] = "Status: hold ok installed"
		} else if strings.HasPrefix(line, "Version: ") {
			lines[i] = "Version: " + versions[pkg]
		} else if depends, ok := strings.CutPrefix(line, "Depends: "); ok && pkg == "essential" {
			lines[i] = "Depends: " + manager + " | " + depends
		}
	}
	return []byte(strings.Join(lines, "\n"))
}

// updateTrigger gives the held launchctl package a dpkg trigger that has idroid-installd look
// at the apps when Irisin was updated, which irisind's replacement says. Irisin leaves its own
// app out of what it registers, for the updated app to ask for as it exits; but irisind serves
// the app only while its bundle is the package's, and here the app that asks still runs from
// idroid-installd's copy of the one before. Until that copy is made again, Irisin can install
// nothing. dpkg itself reads the interests from triggers/File, which the bootstrap does not
// have, so uikittools' goes there too.
func updateTrigger(tw *tar.Writer) error {
	const daemon = "/var/jb/usr/libexec/irisind"
	for _, f := range []struct {
		name, body string
		mode       int64
	}{
		{"info/launchctl.triggers", "interest-noawait " + daemon + "\n", 0644},
		{"info/launchctl.postinst", "#!/var/jb/bin/sh\n[ \"$1\" = triggered ] && /var/jb/usr/bin/uicache -a\nexit 0\n", 0755},
		{"triggers/File", "/var/jb/Applications uikittools\n" + daemon + " launchctl/noawait\n", 0644},
	} {
		if err := tarFile(tw, "Library/dpkg/"+f.name, f.mode, []byte(f.body)); err != nil {
			return err
		}
	}
	return nil
}

// appendStanza adds a package's stanza to a status database, a blank line between stanzas.
func appendStanza(status []byte, stanza string) []byte {
	s := strings.TrimRight(string(status), "\n")
	if s != "" {
		s += "\n\n"
	}
	return []byte(s + stanza + "\n")
}

type debMember struct {
	name string
	body []byte
}

// debMembers reads a Debian package (an ar archive) for its control and data archives.
func debMembers(path string) (control, data debMember, err error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return control, data, err
	}
	const magic = "!<arch>\n"
	if !bytes.HasPrefix(raw, []byte(magic)) {
		return control, data, fmt.Errorf("%s: not a Debian package", filepath.Base(path))
	}
	for off := len(magic); off+60 <= len(raw); {
		hdr := raw[off : off+60]
		name := strings.TrimSuffix(strings.TrimRight(string(hdr[:16]), " "), "/")
		size, perr := strconv.Atoi(strings.TrimRight(string(hdr[48:58]), " "))
		trailer := string(hdr[58:60])
		off += 60
		if perr != nil || trailer != "`\n" || size < 0 || size > len(raw)-off {
			return control, data, fmt.Errorf("%s: damaged Debian package", filepath.Base(path))
		}
		m := debMember{name, raw[off : off+size]}
		switch {
		case strings.HasPrefix(name, "control.tar"):
			control = m
		case strings.HasPrefix(name, "data.tar"):
			data = m
		}
		off += size + size&1
	}
	if control.body == nil || data.body == nil {
		return control, data, fmt.Errorf("%s: no control or data archive", filepath.Base(path))
	}
	return control, data, nil
}

type zstdReadCloser struct {
	*zstd.Decoder
}

func (z zstdReadCloser) Close() error {
	z.Decoder.Close()
	return nil
}

func decompressed(name string, body []byte) (io.ReadCloser, error) {
	r := bytes.NewReader(body)
	switch filepath.Ext(name) {
	case ".tar":
		return io.NopCloser(r), nil
	case ".xz":
		xr, err := xz.NewReader(r)
		if err != nil {
			return nil, err
		}
		return io.NopCloser(xr), nil
	case ".gz":
		return gzip.NewReader(r)
	case ".zst":
		zr, err := zstd.NewReader(r)
		if err != nil {
			return nil, err
		}
		return zstdReadCloser{zr}, nil
	}
	return nil, fmt.Errorf("%s: compression not known", name)
}

const debMaxControlSize = 1 << 20

// debInfo is what dpkg keeps of an installed package besides its files.
type debInfo struct {
	name    string
	stanza  string      // for the status database: the control file, as installed
	scripts []debMember // the maintainer scripts: what an upgrade or a removal runs
}

var debScripts = map[string]bool{"preinst": true, "postinst": true, "prerm": true, "postrm": true}

func debControl(control debMember) (debInfo, error) {
	var pkg debInfo
	r, err := decompressed(control.name, control.body)
	if err != nil {
		return pkg, err
	}
	defer r.Close()
	tr := tar.NewReader(r)
	for {
		h, err := tr.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			return pkg, err
		}
		name := filepath.Clean(h.Name)
		if (h.Typeflag != tar.TypeReg && h.Typeflag != tar.TypeRegA) || (name != "control" && !debScripts[name]) {
			continue
		}
		raw, err := io.ReadAll(io.LimitReader(tr, debMaxControlSize+1))
		if err != nil {
			return pkg, err
		}
		if len(raw) > debMaxControlSize {
			return pkg, fmt.Errorf("Debian package %s file is too large", name)
		}
		if name != "control" {
			pkg.scripts = append(pkg.scripts, debMember{name, raw})
			continue
		}
		var b strings.Builder
		for _, line := range strings.Split(strings.TrimRight(string(raw), "\n"), "\n") {
			b.WriteString(line + "\n")
			if value, ok := strings.CutPrefix(line, "Package:"); ok {
				pkg.name = strings.TrimSpace(value)
				b.WriteString("Status: install ok installed\n")
			}
		}
		pkg.stanza = strings.TrimRight(b.String(), "\n")
	}
	if pkg.stanza == "" {
		return pkg, errors.New("Debian package without a control file")
	}
	if pkg.name == "" || strings.ContainsAny(pkg.name, "/\x00") {
		return pkg, fmt.Errorf("Debian package named %q", pkg.name)
	}
	return pkg, nil
}
