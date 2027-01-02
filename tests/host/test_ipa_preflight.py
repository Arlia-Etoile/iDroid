# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise install-ipa.sh without a device."""

import os
from pathlib import Path
import plistlib
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

INSTALL = Path(__file__).resolve().parents[2] / "scripts/install-ipa.sh"
# Mach-O interface values and layouts from the SDK headers mach/machine.h
# (CPU types), mach-o/fat.h (fat_header, fat_arch) and mach-o/loader.h
# (mach_header_64, load_command and encryption_info_command[_64]).
ARM64 = 0x0100000C
ARM = 12
MH_EXECUTE = 2
MH_DYLIB = 6


def thin(cryptid=0, cmd=0x2C, *, filetype=MH_EXECUTE):
    command = struct.pack("<6I", cmd, 24, 0, 0, cryptid, 0)
    return struct.pack("<8I", 0xFEEDFACF, ARM64, 0, filetype, 1, len(command), 0, 0) + command


def fat(*slices):
    table = struct.pack(">II", 0xCAFEBABE, len(slices))
    offset = 8 + 20 * len(slices)
    for cpu, data in slices:
        table += struct.pack(">5I", cpu, 0, offset, len(data), 0)
        offset += len(data)
    return table + b"".join(data for _, data in slices)


def unsigned_executable():
    # LC_SEGMENT_64 records and section_64 as in signtest.cpp's make_macho.
    segment = "<II16sQQQQIIII"
    text = struct.pack(segment, 0x19, 152, b"__TEXT", 0, 0x8000, 0, 0x8000, 5, 5, 1, 0)
    section = struct.pack("<16s16sQQI28x", b"__text", b"__TEXT", 0x4000, 0x4000, 0x4000)
    link = struct.pack(segment, 0x19, 72, b"__LINKEDIT", 0x8000, 0x4000, 0x8000, 0x100, 1, 1, 0, 0)
    commands = text + section + link
    header = struct.pack("<8I", 0xFEEDFACF, ARM64, 0, 2, 2, len(commands), 0, 0)
    return (header + commands).ljust(0x8100, b"\0")


class Installer(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        adb = self.root / "adb"
        adb.write_text("""#!/bin/sh
case "$4" in
  "su -c true") exit 1 ;;
  "run-as dev.idroid.panel true") exit 0 ;;
  *) cat > "$OUTPUT" ;;
esac
""")
        adb.chmod(0o755)
        self.ipa = self.root / "Demo.ipa"
        self.output = self.root / "input.tar"

    def run_installer(self, *args):
        env = dict(os.environ, PATH=str(self.root) + os.pathsep + os.environ["PATH"],
                   ANDROID_SERIAL="test", OUTPUT=str(self.output))
        return subprocess.run(["bash", INSTALL, *args, self.ipa],
                              env=env, capture_output=True, text=True)


class AppGroup(Installer):
    def install(self, group, extension="dev.demo.widget", prefix=""):
        with zipfile.ZipFile(self.ipa, "w") as archive:
            for path, identifier in [("", "dev.demo"), ("PlugIns/Widget.appex/", extension)]:
                bundle = prefix + "Payload/Demo.app/" + path
                info = dict(CFBundleIdentifier=identifier, CFBundleExecutable="Demo")
                archive.writestr(bundle + "Info.plist", plistlib.dumps(info))
                archive.writestr(bundle + "Demo", unsigned_executable())
        return self.run_installer("--app-group", group)

    def test_shared_group(self):
        result = self.install("group.dev.demo")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.output) as payload:
            for path, identifier in [("", "dev.demo"), ("PlugIns/Widget.appex/", "dev.demo.widget")]:
                data = payload.extractfile("Payload/Demo.app/" + path + "Demo").read()
                xml = data[data.index(b"<?xml"):data.index(b"</plist>") + len(b"</plist>")]
                entitlements = plistlib.loads(xml)
                self.assertEqual(entitlements["com.apple.security.application-groups"], ["group.dev.demo"])
                self.assertEqual(entitlements["keychain-access-groups"], ["IDROIDAPPS." + identifier])

    def test_reject_unrelated_group(self):
        result = self.install("group.other")
        self.assertIn("expected group.dev.demo", result.stderr)
        self.assertFalse(self.output.exists())

    def test_reject_unrelated_extension(self):
        result = self.install("group.dev.demo", "dev.demo2.widget")
        self.assertIn("unrelated extension", result.stderr)
        self.assertFalse(self.output.exists())

    def test_prefixed_shared_group(self):
        result = self.install("group.dev.demo", prefix="././")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.output) as payload:
            for path in ("Demo", "PlugIns/Widget.appex/Demo"):
                data = payload.extractfile("Payload/Demo.app/" + path).read()
                xml = data[data.index(b"<?xml"):data.index(b"</plist>") + len(b"</plist>")]
                self.assertEqual(plistlib.loads(xml)["com.apple.security.application-groups"],
                                 ["group.dev.demo"])


class Staging(Installer):
    def write_ipa(self, entries=(), prefix="", executable=None):
        root = prefix + "Payload/Demo.app/"
        with zipfile.ZipFile(self.ipa, "w") as archive:
            info = dict(CFBundleIdentifier="dev.demo", CFBundleExecutable="Demo")
            archive.writestr(root + "Info.plist", plistlib.dumps(info))
            archive.writestr(root + "Demo", thin() if executable is None else executable)
            for name, contents in entries:
                archive.writestr(name, contents)

    def preflight(self, *args):
        return subprocess.run([sys.executable, INSTALL.with_name("ipa-preflight.py"),
                               self.ipa, *args], capture_output=True, text=True)

    def test_usage_without_arguments(self):
        result = subprocess.run([sys.executable, INSTALL.with_name("ipa-preflight.py")],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("usage: ipa-preflight.py IPA [--extract DIR]", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_extract_needs_a_directory(self):
        self.write_ipa()
        result = self.preflight("--extract")
        self.assertEqual(result.returncode, 1)
        self.assertIn("usage: ipa-preflight.py IPA [--extract DIR]", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_rejects_an_unknown_argument(self):
        self.write_ipa()
        result = self.preflight("junk")
        self.assertEqual(result.returncode, 1)
        self.assertIn("usage: ipa-preflight.py IPA [--extract DIR]", result.stderr)

    def test_extract_needs_an_existing_directory(self):
        self.write_ipa()
        result = self.preflight("--extract", str(self.root / "missing"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("output directory does not exist", result.stderr)
        self.assertNotIn("cannot read IPA", result.stderr)

    def test_extract_refuses_a_file_as_the_output_path(self):
        self.write_ipa()
        target = self.root / "not-a-directory"
        target.write_text("")
        result = self.preflight("--extract", str(target))
        self.assertEqual(result.returncode, 1)
        self.assertIn("output path is not a directory", result.stderr)
        self.assertNotIn("does not exist", result.stderr)

    @unittest.skipIf(os.geteuid() == 0, "root reads a directory without permissions")
    def test_extract_names_an_inaccessible_directory(self):
        self.write_ipa()
        parent = self.root / "closed"
        (parent / "inner").mkdir(parents=True)
        parent.chmod(0o000)
        self.addCleanup(parent.chmod, 0o700)
        result = self.preflight("--extract", str(parent / "inner"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("Permission denied", result.stderr)
        self.assertNotIn("does not exist", result.stderr)

    def link(self, name):
        info = zipfile.ZipInfo(name)
        info.create_system = 3
        info.external_attr = (stat.S_IFLNK | 0o777) << 16
        return info

    def test_normalized_payload(self):
        executable = zipfile.ZipInfo("Payload/Demo.app/Resources/tool")
        executable.create_system = 3
        executable.external_attr = (stat.S_IFREG | 0o755) << 16
        self.write_ipa([
            ("./Payload/._Demo.app", b"metadata"),
            ("././Payload/Demo.app/._Info.plist", b"metadata"),
            ("Payload/Demo.app/Resources/._data", b"metadata"),
            ("Payload/ignored", b"not an app"),
            ("__MACOSX/Payload/Demo.app/Info.plist", b"metadata"),
            ("Payload/Demo.app/Resources/", b""),
            ("./Payload/Demo.app/./Resources//", b""),
            ("Payload/Demo.app/./Resources//data", b"resource"),
            (executable, b"tool"),
        ], prefix="././")
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.output) as payload:
            files = {item.name for item in payload if not item.isdir()}
            self.assertEqual(files, {
                "Payload/Demo.app/Info.plist", "Payload/Demo.app/Demo",
                "Payload/Demo.app/Resources/data", "Payload/Demo.app/Resources/tool",
            })
            self.assertEqual(payload.extractfile("Payload/Demo.app/Demo").read(), thin())
            self.assertEqual(payload.extractfile("Payload/Demo.app/Resources/data").read(), b"resource")
            self.assertEqual(payload.getmember("Payload/Demo.app/Resources/tool").mode & 0o777, 0o755)

    def test_extract_mode(self):
        self.write_ipa(prefix="././")
        result = self.preflight("--extract", self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "Demo.app\n")
        bundle = self.root / "Payload/Demo.app"
        self.assertEqual({path.name for path in bundle.iterdir()}, {"Info.plist", "Demo"})
        self.assertEqual((bundle / "Demo").read_bytes(), thin())

    def test_non_directory_parent(self):
        root = "Payload/Demo.app/"
        for parent in (root + "Resources", self.link(root + "Resources"),
                       self.link(root + "Resources/")):
            for reverse in (False, True):
                with self.subTest(parent=parent, reverse=reverse):
                    entries = [(parent, b"."), (root + "Resources/note", b"note")]
                    self.write_ipa(list(reversed(entries)) if reverse else entries)
                    result = self.preflight()
                    staged = self.run_installer()
                    self.assertEqual(staged.returncode, 1, staged.stderr)
                    self.assertFalse(self.output.exists())
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("below a non-directory", result.stderr)

    def test_ambiguous_members(self):
        root = "Payload/Demo.app/"
        for entries in (
            [(root + "data", b"one"), ("./" + root + "./data", b"two")],
            [(root + "Resources/", b""), (root + "Resources", b"file")],
            [(self.link(root + "Resources/"), b"."), ("./" + root + "Resources/", b"")],
        ):
            for reverse in (False, True):
                with self.subTest(entries=entries, reverse=reverse):
                    self.write_ipa(list(reversed(entries)) if reverse else entries)
                    result = self.preflight()
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("ambiguous app member", result.stderr)
                    result = self.run_installer()
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertFalse(self.output.exists())

    def test_internal_links(self):
        root = "Payload/Demo.app/"
        for reverse in (False, True):
            with self.subTest(reverse=reverse):
                entries = [(self.link(root + "Resources/current"), b"../Assets/data"),
                           (root + "Assets/data", b"resource")]
                self.write_ipa(list(reversed(entries)) if reverse else entries)
                result = self.run_installer()
                self.assertEqual(result.returncode, 0, result.stderr)
                with tarfile.open(self.output) as payload:
                    link = payload.getmember(root + "Resources/current")
                    self.assertTrue(link.issym())
                    self.assertEqual(link.linkname, "../Assets/data")
                    self.assertEqual(payload.extractfile(root + "Assets/data").read(), b"resource")

    def test_external_links_are_not_staged(self):
        root = "Payload/Demo.app/"
        self.write_ipa([
            (self.link(root + "absolute"), b"/outside"),
            (self.link(root + "relative"), b"../../outside"),
            (self.link(root + "too-long"), b"x" * 4097),
        ])
        result = self.run_installer()
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.output) as payload:
            self.assertEqual({item.name for item in payload if not item.isdir()},
                             {root + "Info.plist", root + "Demo"})

    def test_executable_link(self):
        root = "Payload/Demo.app/"
        for reverse in (False, True):
            with self.subTest(reverse=reverse):
                entries = [(self.link(root + "Demo"), b"Versions/current"),
                           (self.link(root + "Versions/current"), b"Demo.bin"),
                           (root + "Versions/Demo.bin", thin())]
                with zipfile.ZipFile(self.ipa, "w") as archive:
                    info = dict(CFBundleIdentifier="dev.demo", CFBundleExecutable="Demo")
                    archive.writestr(root + "Info.plist", plistlib.dumps(info))
                    for name, contents in reversed(entries) if reverse else entries:
                        archive.writestr(name, contents)
                result = self.run_installer()
                self.assertEqual(result.returncode, 0, result.stderr)
                with tarfile.open(self.output) as payload:
                    self.assertEqual(payload.getmember(root + "Demo").linkname, "Versions/current")
                    self.assertEqual(payload.getmember(root + "Versions/current").linkname, "Demo.bin")
                    self.assertEqual(payload.extractfile(root + "Versions/Demo.bin").read(), thin())

    def test_invalid_executable_link(self):
        root = "Payload/Demo.app/"
        for target in (b"Demo", b"../outside", b"/outside", b"x" * 4097):
            with self.subTest(target=target[:30]):
                with zipfile.ZipFile(self.ipa, "w") as archive:
                    info = dict(CFBundleIdentifier="dev.demo", CFBundleExecutable="Demo")
                    archive.writestr(root + "Info.plist", plistlib.dumps(info))
                    archive.writestr(self.link(root + "Demo"), target)
                result = self.run_installer()
                self.assertEqual(result.returncode, 3, result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertFalse(self.output.exists())

    def test_executable_link_before_dotdot(self):
        root = "Payload/Demo.app/"
        for reverse in (False, True):
            for parents in (1, 2):
                for cryptid in (0, 1):
                    with self.subTest(reverse=reverse, parents=parents, cryptid=cryptid):
                        target = "Alias/" + "../" * parents + "Real"
                        entries = [(self.link(root + "Alias"), b"Dir/Subdir"),
                                   (self.link(root + "Demo"), target)]
                        with zipfile.ZipFile(self.ipa, "w") as archive:
                            info = dict(CFBundleIdentifier="dev.demo", CFBundleExecutable="Demo")
                            archive.writestr(root + "Info.plist", plistlib.dumps(info))
                            archive.writestr(root + "Real", thin(cryptid if parents == 2 else 1 - cryptid))
                            archive.writestr(root + "Dir/Real", thin(cryptid if parents == 1 else 1 - cryptid))
                            archive.writestr(root + "Dir/Subdir/", b"")
                            for name, contents in reversed(entries) if reverse else entries:
                                archive.writestr(name, contents)
                        out = self.root / f"extract-{reverse}-{parents}-{cryptid}"
                        out.mkdir()
                        result = self.preflight("--extract", out)
                        self.assertEqual(result.returncode, 2 if cryptid else 0, result.stderr)
                        if cryptid:
                            self.assertFalse((out / "Payload").exists())
                        else:
                            self.assertEqual((out / root / "Demo").read_bytes(), thin())

    def test_trailing_slash_directory_link_before_dotdot(self):
        root = "Payload/Demo.app/"
        for reverse in (False, True):
            for cryptid in (None, 0, 1):
                with self.subTest(reverse=reverse, cryptid=cryptid):
                    entries = [(self.link(root + "Resources/"), b"Versions/Assets"),
                               (self.link(root + "Demo"), b"Resources/../Demo.bin")]
                    with zipfile.ZipFile(self.ipa, "w") as archive:
                        info = dict(CFBundleIdentifier="dev.demo", CFBundleExecutable="Demo")
                        archive.writestr(root + "Info.plist", plistlib.dumps(info))
                        archive.writestr(root + "Demo.bin", thin())
                        archive.writestr(root + "Versions/Assets/", b"")
                        if cryptid is not None:
                            archive.writestr(root + "Versions/Demo.bin", thin(cryptid))
                        for name, contents in reversed(entries) if reverse else entries:
                            archive.writestr(name, contents)
                    out = self.root / f"trailing-{reverse}-{cryptid}"
                    out.mkdir()
                    result = self.preflight("--extract", out)
                    code = 3 if cryptid is None else 2 if cryptid else 0
                    self.assertEqual(result.returncode, code, result.stderr)
                    if code:
                        self.assertFalse((out / "Payload").exists())
                    else:
                        self.assertEqual((out / root / "Demo").read_bytes(), thin())

    def test_indirect_external_link_is_not_staged(self):
        root = "Payload/Demo.app/"
        for reverse in (False, True):
            with self.subTest(reverse=reverse):
                entries = [(self.link(root + "Resources/escape"), b"../Alias/../outside"),
                           (self.link(root + "Alias"), b".")]
                self.write_ipa(list(reversed(entries)) if reverse else entries)
                result = self.run_installer()
                self.assertEqual(result.returncode, 0, result.stderr)
                with tarfile.open(self.output) as payload:
                    self.assertNotIn(root + "Resources/escape", payload.getnames())
                    self.assertTrue(payload.getmember(root + "Alias").issym())

    def test_invalid_executable_is_not_extracted(self):
        self.write_ipa(executable=thin(1))
        result = self.preflight("--extract", self.root)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertFalse((self.root / "Payload").exists())

    def test_dynamic_library_is_not_extracted_as_app_executable(self):
        dylib = thin(filetype=MH_DYLIB)
        for kind, executable in (("thin", dylib), ("fat", fat((ARM64, dylib)))):
            with self.subTest(kind=kind):
                out = self.root / kind
                out.mkdir()
                self.write_ipa(executable=executable)
                result = self.preflight("--extract", out)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("invalid Mach-O file type for the app executable", result.stderr)
                self.assertFalse((out / "Payload").exists())

    def test_nul_member_path_is_rejected(self):
        root = "Payload/Demo.app/"
        for where in ("central", "local", "both"):
            with self.subTest(where=where):
                self.write_ipa([(root + "badXname", b"data")])
                raw = bytearray(self.ipa.read_bytes())
                first = raw.find(b"badXname")
                second = raw.find(b"badXname", first + 1)
                self.assertNotEqual(first, -1)
                self.assertNotEqual(second, -1)
                if where in ("local", "both"):
                    raw[first:first + 8] = b"bad\x00name"
                if where in ("central", "both"):
                    raw[second:second + 8] = b"bad\x00name"
                self.ipa.write_bytes(raw)
                result = self.preflight()
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("invalid app member path", result.stderr)
                self.assertNotIn("Traceback", result.stderr)

    def test_nul_unicode_path_extra_field_is_rejected(self):
        import struct
        import zlib

        clean = b"Payload/Demo.app/clean"
        self.write_ipa([(clean.decode("ascii"), b"data")])
        raw = bytearray(self.ipa.read_bytes())
        eocd = raw.rfind(b"PK\x05\x06")
        self.assertNotEqual(eocd, -1)
        cd_offset = struct.unpack_from("<I", raw, eocd + 16)[0]
        cd_size = struct.unpack_from("<I", raw, eocd + 12)[0]
        # Walk to our entry's central directory header (last entry written).
        pos = cd_offset
        entry_pos = None
        while pos < cd_offset + cd_size:
            self.assertEqual(raw[pos:pos + 4], b"PK\x01\x02")
            fname_len, extra_len, comment_len = struct.unpack_from("<HHH", raw, pos + 28)
            name = bytes(raw[pos + 46:pos + 46 + fname_len])
            if name == clean:
                entry_pos = (pos, fname_len, extra_len, comment_len)
                break
            pos += 46 + fname_len + extra_len + comment_len
        self.assertIsNotNone(entry_pos)
        pos, fname_len, extra_len, comment_len = entry_pos
        unicode_name = b"Payload/Demo.app/bad\x00name"
        payload = struct.pack("<BI", 1, zlib.crc32(clean) & 0xFFFFFFFF) + unicode_name
        extra = struct.pack("<HH", 0x7075, len(payload)) + payload
        insert_at = pos + 46 + fname_len + extra_len
        raw[insert_at:insert_at] = extra
        struct.pack_into("<H", raw, pos + 30, extra_len + len(extra))
        new_eocd = eocd + len(extra)
        struct.pack_into("<I", raw, new_eocd + 12, cd_size + len(extra))
        self.ipa.write_bytes(raw)
        result = self.preflight()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("invalid app member path", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_nul_symlink_target_is_skipped(self):
        root = "Payload/Demo.app/"
        self.write_ipa([(self.link(root + "Resources/nul"), b"ok\x00bad")])
        result = self.preflight("--extract", self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.root / root / "Resources/nul").exists())

    def test_bounded_read_and_cleanup_on_extract_error(self):
        import importlib.util
        import io
        from unittest import mock

        spec = importlib.util.spec_from_file_location("ipa_preflight", INSTALL.parent / "ipa-preflight.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        class FakeArchive:
            def open(self, info):
                return io.BytesIO(b"x" * 64)

        fake_info = zipfile.ZipInfo("Payload/Demo.app/link")
        fake_info.file_size = 4  # Lies about uncompressed length.
        self.assertIsNone(mod.read_bounded(FakeArchive(), fake_info, 16))
        fake_info.file_size = 32
        self.assertIsNone(mod.read_bounded(FakeArchive(), fake_info, 16))
        self.assertEqual(len(mod.read_bounded(FakeArchive(), fake_info, 64)), 64)

        self.write_ipa()
        out = self.root / "cleanup"
        out.mkdir()
        with zipfile.ZipFile(self.ipa) as archive, mock.patch.object(mod.shutil, "copyfileobj", side_effect=OSError("boom")):
            with self.assertRaises(OSError):
                mod.preflight(archive, str(out))
        self.assertFalse((out / "Payload").exists())


class Preflight(unittest.TestCase):
    def check(self, executable, code, fmt=plistlib.FMT_BINARY, name="Demo", paths=("Demo",), prefix=""):
        with tempfile.TemporaryDirectory() as tmp:
            adb = Path(tmp) / "adb"
            adb.write_text('#!/bin/sh\necho called >&2\nexit 77\n')
            adb.chmod(0o755)
            ipa = Path(tmp) / "Test App.ipa"
            info = dict(CFBundleIdentifier="dev.demo", CFBundleVersion="2", MinimumOSVersion="15")
            if name:
                info["CFBundleExecutable"] = name
            with zipfile.ZipFile(ipa, "w", zipfile.ZIP_DEFLATED) as z:
                if fmt is not None:
                    z.writestr(prefix + "Payload/Demo.app/Info.plist", plistlib.dumps(info, fmt=fmt))
                if executable is not None:
                    for path in paths:
                        z.writestr("Payload/Demo.app/" + path, executable)
            env = dict(os.environ, PATH=tmp + os.pathsep + os.environ["PATH"], ANDROID_SERIAL="")
            result = subprocess.run(["bash", INSTALL, ipa], env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, code, result.stderr)
            self.assertNotIn("Traceback", result.stderr)
            if code == 77:
                self.assertIn("preflight: dev.demo 2 [arm64] minos=15 cryptid=0", result.stderr)
                self.assertIn("called", result.stderr)
            else:
                self.assertNotIn("called", result.stderr)

    def test_valid(self):
        self.check(thin(), 77)
        self.check(fat((ARM, bytes(28)), (ARM64, thin())), 77, plistlib.FMT_XML)

    def test_encrypted(self):
        self.check(thin(1), 2)
        self.check(thin(1, 0x21), 2)
        self.check(fat((ARM64, thin()), (ARM64, thin(1))), 2)

    def test_member_paths(self):
        self.check(thin(), 77, prefix="././")
        self.check(thin(), 1, prefix="../")
        self.check(thin(), 77, paths=("./Demo",))
        self.check(thin(), 1, paths=("Demo", "./Demo"))
        self.check(thin(), 1, paths=("../Demo",))

    def test_missing(self):
        self.check(thin(), 1, fmt=None)
        self.check(None, 3)
        self.check(thin(), 3, name=None)
        self.check(b"", 3)

    def test_unsupported(self):
        arm = struct.pack("<7I", 0xFEEDFACE, ARM, 9, 2, 0, 0, 0)
        self.check(arm, 4)
        self.check(fat((ARM, arm)), 4)

    def test_truncated(self):
        self.check(thin()[:-1], 1)
        self.check(fat((ARM64, thin()))[:-1], 1)


class DeviceSelection(unittest.TestCase):
    def run_for_device(self, script_path, device, init_dirs=("root", "phone18/root", "pad/root", "tv/root")):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            files = root / "files"
            files.mkdir()
            for rel in init_dirs:
                (files / rel).mkdir(parents=True)
            if device is not None:
                (files / "device").write_bytes(device)
            # Fake adb runs the decoded run-as script inside the temp directory
            # instead of touching a device, mapping `files` to the temp copy.
            adb = root / "adb"
            adb.write_text("""#!/bin/sh
case "$4" in
  "su -c true") exit 1 ;;
  "run-as dev.idroid.panel true") exit 0 ;;
  "run-as dev.idroid.panel sh -c "*)
    cmd="${4#run-as dev.idroid.panel sh -c }"
    cmd="${cmd#\\'}"
    cmd="${cmd%\\'}"
    (cd "$FAKE_HOME" && sh -c "$cmd")
    ;;
  *) exit 99 ;;
esac
""")
            adb.chmod(0o755)
            ipa = root / "Demo.ipa"
            with zipfile.ZipFile(ipa, "w") as archive:
                info = dict(CFBundleIdentifier="dev.demo", CFBundleVersion="1", CFBundleExecutable="Demo")
                archive.writestr("Payload/Demo.app/Info.plist", plistlib.dumps(info))
                archive.writestr("Payload/Demo.app/Demo", thin())
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ["PATH"],
                       ANDROID_SERIAL="test", FAKE_HOME=str(root))
            result = subprocess.run(["bash", script_path, ipa], env=env, capture_output=True, text=True)
            entries = {
                rel: sorted(p.name for p in (files / rel / "private/var/mobile/Media/iDroidInbox").iterdir())
                if (files / rel / "private/var/mobile/Media/iDroidInbox").is_dir() else []
                for rel in ("root", "phone18/root", "pad/root", "tv/root")
            }
            return result, entries

    def test_supported_devices_route_to_matching_inbox(self):
        for model, target in [
            (None, "root"),
            (b"iPhone14,7\n", "root"),
            (b"iPhone14,7@18.6.2", "phone18/root"),
            (b"  \tiPad14,1\r\n", "pad/root"),
            (b"AppleTV14,1\r\n", "tv/root"),
            (b" \r\n\t ", "root"),
        ]:
            with self.subTest(model=model):
                res, entries = self.run_for_device(INSTALL, model)
                self.assertEqual(res.returncode, 0, res.stderr)
                for rel, items in entries.items():
                    self.assertEqual(len(items), 1 if rel == target else 0, (rel, items))

    def test_apple_tv_does_not_fall_back_to_phone_root(self):
        res, entries = self.run_for_device(INSTALL, b"AppleTV14,1\n", init_dirs=("root",))
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("iDroid root is not initialized yet", res.stderr)
        self.assertEqual(entries["root"], [])

    def test_unsupported_and_unknown_devices_are_rejected(self):
        for model in (b"MacBookAir10,1\n", b"Watch7,1\n", b"HomeAccessory17,1\n"):
            with self.subTest(model=model):
                res, entries = self.run_for_device(INSTALL, model)
                self.assertEqual(res.returncode, 1, res.stderr)
                self.assertIn("does not support IPA installs", res.stderr)
                self.assertEqual(entries, {"root": [], "phone18/root": [], "pad/root": [], "tv/root": []})
        for model, expected in [
            (b"Unknown99,1\n", "unknown selected device: Unknown99,1"),
            (b"iPhone14,7@17.0\n", "unknown selected device: iPhone14,7@17.0"),
            (b"iPad 14,1\n", "unknown selected device: iPad 14,1"),
            (b"iPhone\t14,7\n", "unknown selected device: iPhone 14,7"),
            (b"AppleTV\n14,1\n", "unknown selected device: AppleTV 14,1"),
        ]:
            with self.subTest(model=model):
                res, entries = self.run_for_device(INSTALL, model)
                self.assertEqual(res.returncode, 1, res.stderr)
                self.assertIn(expected, res.stderr)
                self.assertEqual(entries, {"root": [], "phone18/root": [], "pad/root": [], "tv/root": []})


if __name__ == "__main__":
    unittest.main()
