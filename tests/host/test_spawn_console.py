# SPDX-License-Identifier: GPL-3.0-or-later

"""Hold the spawn OPEN action to its console exception (#6170) and to nothing more.

The OPEN case body is extracted from kernel/proc.cpp unchanged and compiled against a host that
refuses one path, so the assertions are about the production code rather than a reimplementation.
The surrounding spawn is stubbed: this is not a full guest exec.
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def case_block(text, label):
    """The `case ...: { ... }` block whose label starts at `label`, braces balanced."""
    start = text.index(label)
    brace = text.index("{", start)
    end, depth = brace + 1, 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


class SpawnConsoleTest(unittest.TestCase):
    def test_refused_console_and_refused_open(self):
        if not sys.platform.startswith("linux"):
            self.skipTest("requires Linux descriptors")
        compiler = shutil.which("c++")
        if not compiler:
            self.skipTest("requires a host C++ compiler")
        proc = (ROOT / "kernel/proc.cpp").read_text()
        open_case = case_block(proc, "      case 0: {  // OPEN")
        source = r'''
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid {
namespace path {
constexpr size_t kMax = 4096;
int resolve(const char* guest, bool, char* host, char*, const char*, bool) {
  strcpy(host, guest);  // the fixture's host has the same paths as the guest
  return 0;
}
bool has_nofollow_prefix(const char*) { return false; }
}
namespace kevent { void fd_gone(int) {} }
namespace fsevents { void forget(int) {} }
namespace trap {
// A host that refuses one path, the way a non-root host refuses its console.
const char* refused_path = "/dev/console";
int refusal = EACCES;
int spawn_open(const char* name, int flags, unsigned mode) {
  if (!strcmp(name, refused_path)) { errno = refusal; return -1; }
  return ::open(name, flags, mode);
}
int replace_guest_slot(int nfd, int fd, int) {
  if (nfd == fd) return fd;
  if (dup2(nfd, fd) < 0) return -1;
  ::close(nfd);
  return fd;
}
void close_guest_slot(int fd) { ::close(fd); }
void net_fd_closed(int) {}
}
namespace d {
constexpr int O_NOFOLLOW_ = 0x01000000, O_SYMLINK_ = 0x02000000, O_NOFOLLOW_ANY_ = 0x04000000;
constexpr int ENAMETOOLONG_ = 63;
int err(int e) { return e; }
int open_flags_to_linux(int oflag, const char*) { return oflag & (O_WRONLY | O_RDWR | O_CREAT | O_DIRECTORY); }
}
}

using namespace idroid;

static int failures;
static void check(bool ok, const char* what) {
  if (!ok) { fprintf(stderr, "FAIL %s\n", what); ++failures; }
  else { printf("ok %s\n", what); }
}

// One POSIX_SPAWN file action, laid out as posix_spawn copies it: type, fd, oflag, mode, path.
static void action(int type, int fd, int oflag, const char* path, bool setexec) {
  uint8_t act[1040] = {};
  std::memcpy(act, &type, 4);
  std::memcpy(act + 4, &fd, 4);
  std::memcpy(act + 8, &oflag, 4);
  uint16_t mode = 0600;
  std::memcpy(act + 12, &mode, 2);
  std::strncpy(reinterpret_cast<char*>(act + 14), path, 1024 - 1);
  auto fail_setup = [&](int err) { throw err; };
  switch (type) {
__OPEN_CASE__
    default: break;
  }
}

int main() {
  char tmpl[] = "/tmp/spawnconsoleXXXXXX";
  const int file = mkstemp(tmpl);
  if (file < 0) { perror("mkstemp"); return 1; }
  if (write(file, "x", 1) != 1) return 1;
  struct stat want{}, got{}, null{};
  if (fstat(file, &want) != 0 || stat("/dev/null", &null) != 0) return 1;

  // 3. A normal open still opens the file itself, at the slot the action names.
  {
    int ends[2];
    if (pipe(ends) != 0) return 1;
    struct stat before{};
    fstat(ends[0], &before);
    action(0, ends[0], O_RDONLY, tmpl, false);
    check(fstat(ends[0], &got) == 0 && got.st_ino == want.st_ino && got.st_dev == want.st_dev,
          "a spawn OPEN of a file the host allows opens the file");
    check(got.st_rdev != null.st_rdev || !S_ISCHR(got.st_mode),
          "and not /dev/null");
    close(ends[0]); close(ends[1]);
  }

  // 2. The console the host refuses, on a standard descriptor: the one launchd names for its
  //    boot tasks, and the case that took the beta builds into the boot loop.
  {
    int ends[2];
    if (pipe(ends) != 0) return 1;
    struct stat before{};
    fstat(ends[0], &before);
    const int saved = dup(0);
    if (saved < 0 || dup2(ends[0], 0) < 0) return 1;
    int refused = 0;
    try { action(0, 0, O_RDONLY, "/dev/console", false); }
    catch (int e) { refused = e; }
    check(refused == 0, "a console the host refuses does not fail the spawn at a standard descriptor");
    check(fstat(0, &got) == 0 && got.st_ino == before.st_ino && got.st_dev == before.st_dev,
          "and leaves the parent's descriptor at a standard one");
    dup2(saved, 0); close(saved);
    close(ends[0]); close(ends[1]);
  }

  // 2. The console the host refuses, at a descriptor launchd does not name: the child keeps the
  //    parent's descriptor. The exception is keyed on the path alone, so this is not limited to
  //    the standard descriptors; the test pins that as the current behaviour.
  {
    int ends[2];
    if (pipe(ends) != 0) return 1;
    struct stat before{};
    fstat(ends[0], &before);
    const int high = dup(ends[0]);
    if (high < 3) return 1;
    int refused = 0;
    try { action(0, high, O_RDONLY, "/dev/console", false); }
    catch (int e) { refused = e; }
    check(refused == 0, "a console the host refuses does not fail the spawn at a high slot");
    check(fstat(high, &got) == 0 && got.st_ino == before.st_ino && got.st_dev == before.st_dev,
          "a console the host refuses leaves the parent's descriptor at a high slot");
    close(high); close(ends[0]); close(ends[1]);
  }

  // 2. And where the parent has nothing there, the child gets /dev/null instead of a failed spawn.
  {
    const int slot = dup(file);
    close(slot);
    int refused = 0;
    try { action(0, slot, O_WRONLY | O_CREAT, "/dev/console", false); }
    catch (int e) { refused = e; }
    check(refused == 0, "a console the host refuses does not fail the spawn with no descriptor");
    check(fstat(slot, &got) == 0 && got.st_rdev == null.st_rdev,
          "a console the host refuses opens /dev/null where the parent has no descriptor");
    close(slot);
  }

  // 1. A path that is not the console fails the spawn, whatever the host's error is.
  {
    int ends[2];
    if (pipe(ends) != 0) return 1;
    trap::refused_path = "/tmp/spawnconsole-missing";
    trap::refusal = ENOENT;
    int refused = 0;
    try { action(0, ends[0], O_RDONLY, "/tmp/spawnconsole-missing", false); }
    catch (int e) { refused = e; }
    check(refused == ENOENT, "a spawn OPEN the host refuses elsewhere fails the spawn");
    // The same error on the console does not.
    trap::refused_path = "/dev/console";
    refused = 0;
    try { action(0, ends[0], O_RDONLY, "/dev/console", false); }
    catch (int e) { refused = e; }
    check(refused == 0, "and the same error on the console does not");
    close(ends[0]); close(ends[1]);
  }

  unlink(tmpl);
  if (failures) { fprintf(stderr, "%d spawn console checks failed\n", failures); return 1; }
  printf("all spawn console checks passed\n");
  return 0;
}
'''.replace("__OPEN_CASE__", open_case)
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "spawnconsole.cpp"
            exe = Path(tmp) / "spawnconsole"
            cpp.write_text(source)
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-g", "-o", str(exe), str(cpp)],
                                   capture_output=True, text=True)
            if build.returncode:
                self.fail("fixture does not compile:\n" + build.stderr[-4000:])
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all spawn console checks passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
