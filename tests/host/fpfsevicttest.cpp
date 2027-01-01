// SPDX-License-Identifier: GPL-3.0-or-later

// Host regression tests for FPFS eviction eligibility & concurrency in kernel/bsd_fs.cpp:
// 1. Metadata-only utimes / setattrlist without an open writer preserves write generation &
//    EF_IS_PURGEABLE;
// 2. Concurrent same-size pwrite versus utimes or setattrlist restoring an older mtime
//    invalidates purgeability, advances write generation, and causes purge_file to refuse
//    with EBUSY while preserving the local edit;
// 3. Keep Downloaded clear (0xc0084a44(0)) discards staged purge records (ENOTSUP) while
//    post-pin staged records and pinned#PX xattrs refuse purge_file with EBUSY, keeping bytes;
// 4. Concurrent path setxattr and O_PATH-fd fsetxattr for com.apple.fileprovider.pinned#PX
//    serialize with purge_file under AttrHold so eviction never succeeds after pin observed
//    a materialized file;
// 5. A same-size edit whose mtime is restored while the opt-in file is gone is still seen once
//    it is back;
// 6. A process that ends right after the host changed the mtime leaves no file that hides an edit
//    and may be evicted, and no times are set when the write generation cannot be kept.
//   scripts/test-host.sh
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <vector>
#include "syscalls.h"
#include "../../kernel/dataless.h"
#include "../../kernel/log.h"

using namespace idroid::trap;

static std::atomic<int> pin_phase{0};
static bool authorized = true, fail_pin, fail_marker_sync;
static int cut_failure, replace_on_sync = -1, replace_with;
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
  if (fail_marker_sync && fgetxattr(fd, idroid::dataless::key, nullptr, 0) >= 0) {
    errno = EIO;
    return -1;
  }
  const int rc = __real_fsync(fd);
  if (!rc && fd == replace_on_sync && dup2(replace_with, fd) < 0) return -1;
  return rc;
}
extern "C" int __real_truncate(const char*, off_t);
extern "C" int __wrap_truncate(const char* path, off_t n) {
  if (!cut_failure) return __real_truncate(path, n);
  if (cut_failure == 2 && __real_truncate(path, n) != 0) return -1;
  errno = EIO;
  return -1;
}
// Stand between the kernel under test and the host's calls.
static std::atomic<bool> g_fail_count_reads{false}, g_slow_removal{false}, g_removal_near{false};
extern "C" ssize_t __real_getxattr(const char* path, const char* name, void* value, size_t size);
extern "C" ssize_t __wrap_getxattr(const char* path, const char* name, void* value, size_t size) {
  if (fail_pin && !strcmp(name, "user.com.apple.fileprovider.pinned#PX")) {
    errno = EIO;
    return -1;
  }
  if (g_fail_count_reads && !strcmp(name, "user.idroid.writegen")) {
    errno = EIO;
    return -1;
  }
  const ssize_t len = __real_getxattr(path, name, value, size);
  const int saved = errno;
  if (pin_phase == 1 && !strcmp(name, "user.com.apple.fileprovider.pinned#PX")) {
    pin_phase = 2;
    for (int i = 0; i < 2000 && pin_phase == 2; ++i) usleep(100);
    usleep(20000);
  }
  errno = saved;
  return len;
}
extern "C" int __real_removexattr(const char* path, const char* name);
extern "C" int __wrap_removexattr(const char* path, const char* name) {
  if (g_slow_removal && !strcmp(name, idroid::dataless::key)) {
    g_removal_near = true;
    usleep(20000);
  }
  return __real_removexattr(path, name);
}

static bool write_bytes(const std::string& p, const void* data, size_t n) {
  int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return false;
  ssize_t w = write(fd, data, n); close(fd);
  return w == static_cast<ssize_t>(n);
}
static void put_be32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
  b[off] = v >> 24; b[off + 1] = v >> 16; b[off + 2] = v >> 8; b[off + 3] = v;
}
static void put_le32(std::vector<uint8_t>& b, size_t off, uint32_t v) { memcpy(b.data() + off, &v, 4); }
// Builds a minimal arm64 Mach-O with LC_CODE_SIGNATURE and XML entitlements for codesign.cpp.
static void make_signed_macho(const std::string& host_path, const char* ident, const char* xml) {
  const size_t ilen = strlen(ident) + 1;
  std::vector<uint8_t> cd(56 + ilen, 0);
  put_be32(cd, 0, 0xfade0c02u); put_be32(cd, 4, cd.size()); put_be32(cd, 8, 0x20100u);
  cd[37] = 2; put_be32(cd, 20, 56); memcpy(cd.data() + 56, ident, ilen);
  const size_t xlen = xml ? strlen(xml) : 0;
  std::vector<uint8_t> eb(xlen ? 8 + xlen : 0, 0);
  if (xlen) { put_be32(eb, 0, 0xfade7171u); put_be32(eb, 4, eb.size()); memcpy(eb.data() + 8, xml, xlen); }
  const uint32_t nslots = xlen ? 2 : 1;
  const size_t sb_hdr = 12 + nslots * 8;
  std::vector<uint8_t> sb(sb_hdr + cd.size() + eb.size(), 0);
  put_be32(sb, 0, 0xfade0cc0u); put_be32(sb, 4, sb.size()); put_be32(sb, 8, nslots);
  put_be32(sb, 12, 0); put_be32(sb, 16, sb_hdr);
  memcpy(sb.data() + sb_hdr, cd.data(), cd.size());
  if (xlen) {
    put_be32(sb, 20, 5); put_be32(sb, 24, sb_hdr + cd.size());
    memcpy(sb.data() + sb_hdr + cd.size(), eb.data(), eb.size());
  }
  std::vector<uint8_t> img(256 + sb.size(), 0);
  put_le32(img, 0, 0xfeedfacfu); put_le32(img, 16, 1); put_le32(img, 20, 16);
  put_le32(img, 32, 0x1du); put_le32(img, 36, 16); put_le32(img, 40, 256); put_le32(img, 44, sb.size());
  memcpy(img.data() + 256, sb.data(), sb.size());
  if (!write_bytes(host_path, img.data(), img.size())) fatal("write macho %s", host_path.c_str());
}

static uint8_t* g_guest = nullptr;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  } else {
    printf("ok   %s\n", what);
  }
}

static bool authorized_provider() { return authorized; }

static Sys call_fs(int n, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0,
                   uint64_t a4 = 0, uint64_t a5 = 0) {
  return ::call(n, a0, a1, a2, a3, a4, a5);
}

static Sys call_ffsctl(int fd, uint32_t req, void* data, uint64_t opts = 0) {
  const size_t size = (req >> 16) & 0x1fff;
  memcpy(g_guest + 8192, data, size);
  auto r = ::call(B_ffsctl, fd, req, reinterpret_cast<uint64_t>(g_guest + 8192), opts);
  if (!r.err) memcpy(data, g_guest + 8192, size);
  return r;
}

static uint64_t prov_count(int fd) {
  uint64_t f[5] = {1};  // version
  Sys r = call_ffsctl(fd, 0xc0284a20u, f, 0);
  if (r.err != 0) fatal("prov_count failed err=%d", r.err);
  return f[4];
}

static void mark_evictable(int fd, uint64_t gen) {
  uint64_t args[3] = {
      0x10104ull | 0x800ull | (5ull << 28) | (gen << 32) | 0x20000ull,
      0x123456ull,
      0,
  };
  Sys r = call_ffsctl(fd, 0xc0184a4fu, args, 0);
  if (r.err != 0) fatal("mark_evictable failed err=%d", r.err);
}

static uint64_t get_purgeable_flags(int fd) {
  uint64_t fl = 0xdeadbeefull;
  Sys r = call_ffsctl(fd, 0x40084a47u, &fl, 0);
  if (r.err != 0) fatal("get_purgeable_flags failed err=%d", r.err);
  return fl;
}

static Sys stage_decmpfs(int fd, uint64_t logical_size, uint8_t tag = 0x71) {
  uint8_t rec[36];
  uint32_t head[2] = {0x636d7066u, 0x80000001u};
  uint32_t flags = 6;
  memcpy(rec, head, 8);
  memcpy(rec + 8, &logical_size, 8);
  memcpy(rec + 16, &flags, 4);
  memset(rec + 20, tag, 16);
  memcpy(g_guest + 8192, rec, sizeof rec);
  return ::call(B_fsetxattr, fd, put_text(reinterpret_cast<uint64_t>(g_guest + 8100), "com.apple.decmpfs"),
                reinterpret_cast<uint64_t>(g_guest + 8192), sizeof rec);
}

static Sys try_purge(int fd) {
  uint8_t arg[32] = {};
  return call_ffsctl(fd, 0xc0204a5fu, arg, 0);
}

static bool write_pattern(const std::string& host_path, size_t len, uint8_t byte) {
  unlink(host_path.c_str());
  int fd = open(host_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
  if (fd < 0) return false;
  std::string buf(len, static_cast<char>(byte));
  ssize_t w = write(fd, buf.data(), buf.size());
  close(fd);
  return w == static_cast<ssize_t>(len);
}

static bool check_head(const std::string& host_path, const void* want, size_t n) {
  int fd = open(host_path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  uint8_t got[64];
  ssize_t r = pread(fd, got, n, 0);
  close(fd);
  return r == static_cast<ssize_t>(n) && memcmp(got, want, n) == 0;
}

// Runs `f` in a process of its own that is killed, with every helper it started, as soon as a
// utimensat of one of them has succeeded. 1: so it went, 0: it ended by itself, -1: the host
// cannot tell (no ptrace, or a Linux before 5.3).
template <typename F>
static int kill_after_utimensat(F f) {
  // The C libraries disagree on the type of a request and on who declares the last one.
  auto trace = [](long request, pid_t pid, uintptr_t addr, uintptr_t data) {
    return syscall(SYS_ptrace, request, static_cast<long>(pid), addr, data);
  };
  constexpr long kGetSyscallInfo = 0x420e;
  struct SyscallInfo {  // struct ptrace_syscall_info, up to what is read here
    uint8_t op, pad[3];  // op 1: entry, 2: exit
    uint32_t arch;
    uint64_t pc, sp, first;  // the number, or the result
    uint8_t is_error;
  };
  const pid_t child = fork();
  if (child < 0) fatal("fork: %s", strerror(errno));
  if (!child) {
    shm::clear_tid_cache();
    shm::reset_after_fork();
    if (trace(PTRACE_TRACEME, 0, 0, 0)) _exit(77);
    raise(SIGSTOP);
    f();
    _exit(0);
  }
  int status;
  if (waitpid(child, &status, 0) != child || !WIFSTOPPED(status)) return -1;
  int result = 0;
  if (trace(PTRACE_SETOPTIONS, child, 0,
            PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE |
                PTRACE_O_EXITKILL)) {
    result = -1;
    kill(child, SIGKILL);
  } else {
    trace(PTRACE_SYSCALL, child, 0, 0);
  }
  pid_t inside = 0;  // who is in a utimensat
  for (pid_t p; (p = waitpid(-1, &status, __WALL)) > 0 || errno == EINTR;) {
    if (p < 0 || !WIFSTOPPED(status)) continue;
    int sig = WSTOPSIG(status);
    if (sig == (SIGTRAP | 0x80)) {
      sig = 0;
      SyscallInfo info{};
      if (trace(kGetSyscallInfo, p, sizeof info, reinterpret_cast<uintptr_t>(&info)) <= 0) {
        result = -1;
      } else if (info.op == 1 && info.first == SYS_utimensat) {
        inside = p;
      } else if (info.op == 2 && inside == p) {
        inside = 0;
        if (!info.is_error) result = 1;
      }
      if (result) {
        kill(p, SIGKILL);
        kill(child, SIGKILL);
        continue;
      }
    } else if (sig == SIGTRAP || sig == SIGSTOP) {
      sig = 0;  // a new helper, or the event of its start
    }
    trace(PTRACE_SYSCALL, p, 0, static_cast<uintptr_t>(sig));
  }
  return result;
}

int main() {
  start("fpfsevicttest");
  darwin::g_ios_documents = darwin::g_ios_write_gen = darwin::g_ios_fpfs = true;
  init_ino_cache();
  g_guest = reinterpret_cast<uint8_t*>(guest_pages(65536));
  const char* root = path::root();

  auto mk = [&](const char* rel) {
    std::string p = std::string(root) + rel;
    if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) fatal("mkdir %s: %s", p.c_str(), strerror(errno));
  };
  mk("/private");
  mk("/private/var");
  mk("/private/var/idroid");
  mk("/private/var/mobile");
  mk("/private/var/mobile/Library");
  mk("/private/var/mobile/Library/CloudStorage");
  mk("/private/var/mobile/Library/CloudStorage/test");
  mk("/usr");
  mk("/usr/libexec");
  strcpy(g_exe_path, "/usr/libexec/fileproviderd");
  make_signed_macho(std::string(root) + g_exe_path, "com.apple.fileproviderd",
                    "<plist><dict><key>com.apple.private.vfs.dataless-manipulation</key><true/></dict></plist>");

  auto* dl_shared = shm::make<dataless::Shared>();
  std::string stamp = std::string(root) + "/private/var/idroid/dataless_active";
  dataless::init(dl_shared, true, stamp.c_str(), authorized_provider);

  // Confirm Linux F_SETLEASE works on this temp filesystem (required by purge_file).
  {
    std::string probe = std::string(root) + "/private/var/mobile/Library/CloudStorage/test/lease_probe";
    write_pattern(probe, 64, 0x11);
    int pfd = open(probe.c_str(), O_RDONLY);
    bool lease_ok = pfd >= 0 && fcntl(pfd, F_SETLEASE, F_WRLCK) == 0;
    if (lease_ok) fcntl(pfd, F_SETLEASE, F_UNLCK);
    if (pfd >= 0) close(pfd);
    unlink(probe.c_str());
    if (!lease_ok) {
      fprintf(stderr, "FAIL fpfsevicttest: host filesystem/environment does not permit F_SETLEASE (%s)\n",
              strerror(errno));
      return 1;
    }
  }

  // Guest buffer helpers (distinct slots so concurrent threads never alias).
  auto put_guest = [&](size_t off, const void* src, size_t n) -> uint64_t {
    memcpy(g_guest + off, src, n);
    return reinterpret_cast<uint64_t>(g_guest + off);
  };

  // -------------------------------------------------------------------------
  // Individually exercise each refusal on an otherwise eligible file.
  auto eligible = [&](const std::string& p, bool mark = true) {
    if (!write_pattern(p, 8192, 0x5a)) fatal("eligible: create");
    int fd = open(p.c_str(), O_RDONLY);
    if (fd < 0) fatal("eligible: open");
    if (mark) mark_evictable(fd, prov_count(fd));
    return fd;
  };
  auto intact = [](const std::string& p) {
    struct stat s{};
    const unsigned char head[4] = {0x5a, 0x5a, 0x5a, 0x5a};
    return !stat(p.c_str(), &s) && s.st_size == 8192 && !dataless::has_marker(p.c_str()) &&
           check_head(p, head, sizeof head);
  };
  std::string item = std::string(root) + "/private/var/check";
  auto stage = [&](int fd) {
    if (stage_decmpfs(fd, 8192).err) fatal("cannot stage");
  };
  int fd = eligible(item);
  stage(fd);
  darwin::g_ios_fpfs = false;
  check(try_purge(fd).err == darwin::ENOTSUP_ && intact(item), "off: staged data kept");
  darwin::g_ios_fpfs = true;
  authorized = false;
  check(try_purge(fd).err == darwin::EPERM_ && intact(item), "unprivileged: staged data kept");
  authorized = true;
  int reader = open(item.c_str(), O_RDONLY);
  check(reader >= 0 && try_purge(fd).err == darwin::EBUSY_ && intact(item), "reader blocks eviction");
  close(reader);
  check(!try_purge(fd).err && dataless::has_marker(item.c_str()) && !get_purgeable_flags(fd),
        "retry after reader leaves publishes the marker and clears purgeability");
  uint64_t mark[3] = {0x10104u};
  check(call_ffsctl(fd, 0xc0184a4fu, mark).err == darwin::ENOTSUP_, "placeholder refuses a fresh mark");
  close(fd);

  fd = eligible(item, false);
  check(!call_ffsctl(fd, 0xc0184a4fu, mark).err, "mark without asking for the generation");
  stage(fd);
  check(try_purge(fd).err == darwin::EBUSY_ && intact(item), "unseen generation refused");
  close(fd);

  fd = eligible(item, false);
  prov_count(fd);
  uint64_t plain = 0x10004ull | 0x20000ull | (prov_count(fd) << 32);
  check(!call_ffsctl(fd, 0xc0084a44u, &plain).err, "set ordinary mark with count");
  stage(fd);
  check(try_purge(fd).err == darwin::EBUSY_ && intact(item), "ordinary mark cannot evict");
  close(fd);

  fd = eligible(item);
  std::string linkname = item + "-link";
  if (link(item.c_str(), linkname.c_str())) fatal("link");
  stage(fd);
  check(try_purge(fd).err == darwin::err(EMLINK) && intact(item), "linked item refused");
  unlink(linkname.c_str());
  close(fd);

  for (const char* pin : {"1", "?", "0000", ""}) {
    fd = eligible(item);
    const char key[] = "user.com.apple.fileprovider.pinned#PX";
    if (fsetxattr(fd, key, pin, strlen(pin), 0)) fatal("pin");
    stage(fd);
    check(try_purge(fd).err == darwin::EBUSY_ && intact(item), "pinned or malformed pin refused");
    close(fd);
  }
  fd = eligible(item);
  stage(fd);
  fail_pin = true;
  check(try_purge(fd).err == darwin::EBUSY_ && intact(item), "unreadable pin refused");
  fail_pin = false;
  close(fd);

  fd = eligible(item);
  stage(fd);
  fail_pin = false;
  fail_marker_sync = true;
  check(try_purge(fd).err == darwin::EIO_ && intact(item), "failed marker sync keeps the bytes");
  fail_marker_sync = false;
  close(fd);
  for (int partial : {0, 1}) {
    fd = eligible(item);
    stage(fd);
    cut_failure = 1 + partial;
    const auto r = try_purge(fd);
    cut_failure = 0;
    check(r.err == darwin::EIO_ && (partial ? dataless::has_marker(item.c_str()) : intact(item)),
          partial ? "truncate failure after cut keeps the marker" : "truncate failure before cut keeps the bytes");
    close(fd);
  }

  fd = eligible(item);
  stage(fd);
  std::string victim = item + "-other";
  const int other = eligible(victim, false);
  replace_on_sync = fd;
  replace_with = other;
  const auto reused = try_purge(fd);
  replace_on_sync = -1;
  check(reused.err == darwin::EBADF_ && intact(item) && intact(victim), "descriptor reuse cannot redirect eviction");
  close(fd);
  close(other);

  fd = eligible(item);
  for (const char* key : {"idroid.writegen", "idroid.purgeable", "idroid.seen"}) {
    const auto name = put_text(reinterpret_cast<uint64_t>(g_guest + 10000), key);
    const auto value = put_text(reinterpret_cast<uint64_t>(g_guest + 10100), "x");
    check(::call(B_fsetxattr, fd, name, value, 1).err == darwin::EPERM_ &&
          ::call(B_fremovexattr, fd, name).err == darwin::EPERM_, "guest cannot edit private eviction metadata");
  }
  stage(fd);
  usleep(30000);
  if (fsetxattr(fd, "user.changed", "1", 1, 0)) fatal("change metadata");
  check(try_purge(fd).err == darwin::EBUSY_ && intact(item), "changed metadata invalidates a staged record");
  close(fd);

  fd = eligible(item);
  stage(fd);
  check(stage_decmpfs(fd, 8191).err != 0 && try_purge(fd).err == darwin::ENOTSUP_ && intact(item),
        "a size mismatch discards the old template");
  close(fd);

  fd = eligible(item);
  stage(fd);
  uint32_t bad[8] = {1};
  check(call_ffsctl(fd, 0xc0204a5fu, bad).err == darwin::EINVAL_ && intact(item),
        "unknown flags rejected before the cut");
  close(fd);

  // A pin request enters after the eviction reads the pin. It cannot
  // report success on a resident file and then have that file evicted.
  for (int by_fd : {0, 1}) {
    fd = eligible(item);
    stage(fd);
    int opath = open(item.c_str(), O_PATH | O_CLOEXEC);
    if (opath < 0) fatal("pin order: open");
    const auto name = put_text(reinterpret_cast<uint64_t>(g_guest + 10000), "com.apple.fileprovider.pinned#PX");
    const auto value = put_text(reinterpret_cast<uint64_t>(g_guest + 10100), "1");
    const auto path_arg = put_text(reinterpret_cast<uint64_t>(g_guest + 10200), "/private/var/check");
    pin_phase = 1;
    bool pinned_after = false;
    std::thread pinner([&] {
      for (int i = 0; i < 2000 && pin_phase == 1; ++i) usleep(100);
      if (pin_phase != 2) return;
      pin_phase = 3;
      auto r = by_fd ? ::call(B_fsetxattr, opath, name, value, 1)
                     : ::call(B_setxattr, path_arg, name, value, 1);
      pinned_after = !r.err && dataless::has_marker(item.c_str());
      pin_phase = 4;
    });
    const auto r = try_purge(fd);
    pinner.join();
    check(!r.err && pinned_after && pin_phase == 4, by_fd ? "fd pin waits for eviction" : "path pin waits for eviction");
    pin_phase = 0;
    close(opath);
    close(fd);
  }

  // 1. Metadata-only utimes / setattrlist without open writer preserves gen & purgeable.
  // -------------------------------------------------------------------------
  {
    const char* gfile = "/private/var/mobile/Library/CloudStorage/test/clean";
    std::string hfile = std::string(root) + gfile;
    check(write_pattern(hfile, 8192, 0x5a), "clean: create file");
    int ro = open(hfile.c_str(), O_RDONLY);
    check(ro >= 0, "clean: open ro");
    uint64_t gen1 = prov_count(ro);
    mark_evictable(ro, gen1);
    check((get_purgeable_flags(ro) & 0x100ull) != 0, "clean: initially purgeable");

    uint64_t p_addr = put_guest(0, gfile, strlen(gfile) + 1);
    struct { int64_t sec; int32_t usec; int32_t pad; } dtv[2] = {
        {1700000000, 0, 0}, {1700000000, 0, 0}
    };
    uint64_t tv_addr = put_guest(256, dtv, sizeof dtv);
    Sys ur = call_fs(gen::B_utimes, p_addr, tv_addr);
    check(ur.err == 0, "clean: utimes succeeds");
    check((get_purgeable_flags(ro) & 0x100ull) != 0, "clean: utimes without writer keeps purgeable");
    check(prov_count(ro) == gen1, "clean: utimes without writer keeps gen");

    uint32_t al[6] = {5, 0x400u /*ATTR_CMN_MODTIME*/, 0, 0, 0, 0};
    struct timespec mt{1700000100, 123000000};
    uint64_t al_addr = put_guest(512, al, sizeof al);
    uint64_t mt_addr = put_guest(576, &mt, sizeof mt);
    Sys sr = call_fs(gen::B_setattrlist, p_addr, al_addr, mt_addr, sizeof mt, 0);
    check(sr.err == 0, "clean: setattrlist succeeds");
    check((get_purgeable_flags(ro) & 0x100ull) != 0, "clean: setattrlist without writer keeps purgeable");
    check(prov_count(ro) == gen1, "clean: setattrlist without writer keeps gen");
    close(ro);
  }

  // -------------------------------------------------------------------------
  // 2. Concurrent same-size pwrite vs utimes AND setattrlist restoring old mtime.
  // -------------------------------------------------------------------------
  for (int use_sal = 0; use_sal < 2; ++use_sal) {
    const char* label = use_sal ? "setattrlist" : "utimes";
    const char* gfile = use_sal ? "/private/var/mobile/Library/CloudStorage/test/race_sal"
                                : "/private/var/mobile/Library/CloudStorage/test/race_ut";
    std::string hfile = std::string(root) + gfile;
    check(write_pattern(hfile, 8192, 0x5a), "time-race: create file");

    bool all_ok = true;
    for (int iter = 0; iter < 8; ++iter) {
      int ro = open(hfile.c_str(), O_RDONLY);
      uint64_t gen1 = prov_count(ro);
      mark_evictable(ro, gen1);
      struct stat before{};
      fstat(ro, &before);

      int rw = open(hfile.c_str(), O_RDWR);
      uint8_t mark[8];
      snprintf(reinterpret_cast<char*>(mark), sizeof mark, "E%d%d%04d", use_sal, iter, iter * 13);

      std::atomic<bool> go{false};
      bool write_ok = false;
      std::thread writer([&] {
        while (!go.load(std::memory_order_acquire)) {}
        if (iter % 4) usleep(static_cast<useconds_t>((iter % 4) * 15));
        write_ok = (pwrite(rw, mark, sizeof mark, 0) == static_cast<ssize_t>(sizeof mark));
      });

      uint64_t p_addr = put_guest(1024, gfile, strlen(gfile) + 1);
      go.store(true, std::memory_order_release);
      Sys tr{};
      if (use_sal) {
        uint32_t al[6] = {5, 0x400u /*ATTR_CMN_MODTIME*/, 0, 0, 0, 0};
        struct timespec mts = before.st_mtim;
        uint64_t al_addr = put_guest(1536, al, sizeof al);
        uint64_t mt_addr = put_guest(1600, &mts, sizeof mts);
        tr = call_fs(gen::B_setattrlist, p_addr, al_addr, mt_addr, sizeof mts, 0);
      } else {
        struct { int64_t sec; int32_t usec; int32_t pad; } dtv[2] = {
            {before.st_atim.tv_sec, static_cast<int32_t>(before.st_atim.tv_nsec / 1000), 0},
            {before.st_mtim.tv_sec, static_cast<int32_t>(before.st_mtim.tv_nsec / 1000), 0},
        };
        uint64_t tv_addr = put_guest(1536, dtv, sizeof dtv);
        tr = call_fs(gen::B_utimes, p_addr, tv_addr);
      }
      writer.join();
      close(rw);

      uint64_t gen2 = prov_count(ro);
      uint64_t pf = get_purgeable_flags(ro);
      Sys stg = stage_decmpfs(ro, static_cast<uint64_t>(before.st_size));
      Sys prg = try_purge(ro);
      bool kept = !dataless::has_marker(hfile.c_str()) && check_head(hfile, mark, sizeof mark);
      close(ro);

      if (tr.err != 0 || !write_ok || gen2 == gen1 || pf != 0 || stg.err != 0 ||
          prg.err != darwin::EBUSY_ || !kept) {
        fprintf(stderr, "time-race %s iter %d failed: tr=%d wok=%d g1=%llu g2=%llu pf=%#llx stg=%d prg=%d kept=%d\n",
                label, iter, tr.err, write_ok, (unsigned long long)gen1, (unsigned long long)gen2,
                (unsigned long long)pf, stg.err, prg.err, kept);
        all_ok = false;
        break;
      }
    }
    check(all_ok, use_sal ? "time-race: setattrlist vs concurrent pwrite invalidates eviction"
                          : "time-race: utimes vs concurrent pwrite invalidates eviction");

    // Also verify post-close same-size pwrite followed by mtime restore (no writer open at utimes).
    int ro = open(hfile.c_str(), O_RDONLY);
    uint64_t gen1 = prov_count(ro);
    mark_evictable(ro, gen1);
    struct stat before{};
    fstat(ro, &before);
    usleep(20000);
    int rw = open(hfile.c_str(), O_RDWR);
    const char mark2[8] = "CLOSED!";
    check(pwrite(rw, mark2, 7, 0) == 7, "time-race closed: pwrite");
    close(rw);
    uint64_t p_addr = put_guest(1024, gfile, strlen(gfile) + 1);
    if (use_sal) {
      uint32_t al[6] = {5, 0x400u, 0, 0, 0, 0};
      struct timespec mts = before.st_mtim;
      check(call_fs(gen::B_setattrlist, p_addr, put_guest(1536, al, sizeof al),
                    put_guest(1600, &mts, sizeof mts), sizeof mts, 0).err == 0,
            "time-race closed: setattrlist restore");
    } else {
      struct { int64_t sec; int32_t usec; int32_t pad; } dtv[2] = {
          {before.st_atim.tv_sec, static_cast<int32_t>(before.st_atim.tv_nsec / 1000), 0},
          {before.st_mtim.tv_sec, static_cast<int32_t>(before.st_mtim.tv_nsec / 1000), 0},
      };
      check(call_fs(gen::B_utimes, p_addr, put_guest(1536, dtv, sizeof dtv)).err == 0,
            "time-race closed: utimes restore");
    }
    uint64_t gen2 = prov_count(ro);
    check(gen2 != gen1 && get_purgeable_flags(ro) == 0, "time-race closed: gen advanced & purgeable cleared");
    check(stage_decmpfs(ro, static_cast<uint64_t>(before.st_size)).err == 0 &&
              try_purge(ro).err == darwin::EBUSY_ && !dataless::has_marker(hfile.c_str()) &&
              check_head(hfile, mark2, 7),
          "time-race closed: eviction refused EBUSY & edit preserved");
    close(ro);
  }

  // -------------------------------------------------------------------------
  // 3. Pinned eviction refusal contracts (ENOTSUP for discarded record, EBUSY for late/xattr).
  // -------------------------------------------------------------------------
  {
    const char* gfile = "/private/var/mobile/Library/CloudStorage/test/pin_contract";
    std::string hfile = std::string(root) + gfile;
    check(write_pattern(hfile, 8192, 0x5a), "pin-contract: create");
    int ro = open(hfile.c_str(), O_RDONLY);
    uint64_t gen = prov_count(ro);
    mark_evictable(ro, gen);
    check(stage_decmpfs(ro, 8192).err == 0, "pin-contract: stage before clear");
    uint64_t zero = 0;
    check(call_ffsctl(ro, 0xc0084a44u, &zero, 0).err == 0, "pin-contract: 0xc0084a44(0)");
    uint8_t expect[8];
    memset(expect, 0x5a, sizeof expect);
    check(try_purge(ro).err == darwin::ENOTSUP_ && !dataless::has_marker(hfile.c_str()) &&
              check_head(hfile, expect, sizeof expect),
          "pin-contract: record before pin returns ENOTSUP and preserves bytes");

    check(stage_decmpfs(ro, 8192).err == 0, "pin-contract: stage after pin");
    check(try_purge(ro).err == darwin::EBUSY_ && !dataless::has_marker(hfile.c_str()) &&
              check_head(hfile, expect, sizeof expect),
          "pin-contract: record after pin returns EBUSY and preserves bytes");
    close(ro);
  }

  // -------------------------------------------------------------------------
  // 4. Concurrent pinned#PX (path B_setxattr + O_PATH-fd B_fsetxattr) vs purge_file.
  // -------------------------------------------------------------------------
  {
    const char* gfile = "/private/var/mobile/Library/CloudStorage/test/pin_race";
    std::string hfile = std::string(root) + gfile;
    const char* pin_name = "com.apple.fileprovider.pinned#PX";
    const char pin_val[1] = {'1'};
    uint8_t expect[8];
    memset(expect, 0x5a, sizeof expect);

    uint64_t g_path = put_guest(4096, gfile, strlen(gfile) + 1);
    uint64_t g_xname = put_guest(4608, pin_name, strlen(pin_name) + 1);
    uint64_t g_xval = put_guest(5120, pin_val, sizeof pin_val);

    bool all_ok = true;
    int evicted_wins = 0, pin_wins = 0;
    for (int i = 0; i < 24; ++i) {
      check(write_pattern(hfile, 8192, 0x5a), "pin-race iter setup");
      int fd = open(hfile.c_str(), O_RDONLY);
      uint64_t gen = prov_count(fd);
      mark_evictable(fd, gen);
      if (stage_decmpfs(fd, 8192).err != 0) fatal("pin-race stage failed");

      const bool use_fd = (i & 1) != 0;
      int opath_fd = -1;
      if (use_fd) {
        opath_fd = open(hfile.c_str(), O_PATH | O_CLOEXEC);
        if (opath_fd < 0) fatal("pin-race open O_PATH: %s", strerror(errno));
      }

      std::atomic<bool> go{false};
      Sys pin_res{};
      bool dataless_after_pin = false;
      std::thread pinner([&] {
        while (!go.load(std::memory_order_acquire)) {}
        if (i % 4) usleep(static_cast<useconds_t>((i % 4) * 10));
        if (use_fd) {
          pin_res = call_fs(gen::B_fsetxattr, static_cast<uint64_t>(opath_fd), g_xname, g_xval, 1, 0, 0);
        } else {
          pin_res = call_fs(gen::B_setxattr, g_path, g_xname, g_xval, 1, 0, 0);
        }
        dataless_after_pin = dataless::has_marker(hfile.c_str());
      });

      go.store(true, std::memory_order_release);
      Sys purge_res = try_purge(fd);
      pinner.join();
      if (opath_fd >= 0) close(opath_fd);

      char pv[8] = {};
      ssize_t pn = getxattr(hfile.c_str(), "user.com.apple.fileprovider.pinned#PX", pv, sizeof pv);
      const bool now_dl = dataless::has_marker(hfile.c_str());
      if (pin_res.err != 0 || pn != 1 || pv[0] != '1') {
        fprintf(stderr, "pin-race iter %d pin failed: err=%d pn=%zd\n", i, pin_res.err, pn);
        all_ok = false;
        close(fd);
        break;
      }
      if (purge_res.err == 0) {
        ++evicted_wins;
        if (!now_dl || !dataless_after_pin) {
          fprintf(stderr, "pin-race iter %d: eviction won after pin saw materialized file (now_dl=%d after_pin=%d)\n",
                  i, now_dl, dataless_after_pin);
          all_ok = false;
          close(fd);
          break;
        }
      } else {
        ++pin_wins;
        if (purge_res.err != darwin::EBUSY_ || now_dl || dataless_after_pin ||
            !check_head(hfile, expect, sizeof expect)) {
          fprintf(stderr, "pin-race iter %d: pin won inconsistent state (perr=%d now_dl=%d after_pin=%d)\n",
                  i, purge_res.err, now_dl, dataless_after_pin);
          all_ok = false;
          close(fd);
          break;
        }
      }

      // Exercise serialized B_removexattr / B_fremovexattr on pinned#PX too.
      Sys rm_res = use_fd ? call_fs(gen::B_fremovexattr, static_cast<uint64_t>(fd), g_xname, 0)
                          : call_fs(gen::B_removexattr, g_path, g_xname, 0);
      if (rm_res.err != 0) {
        fprintf(stderr, "pin-race iter %d removexattr failed: err=%d\n", i, rm_res.err);
        all_ok = false;
        close(fd);
        break;
      }
      close(fd);
    }
    printf("pin-race summary: evicted_wins=%d pin_wins=%d\n", evicted_wins, pin_wins);
    check(all_ok, "pin-race: path & fd pinned#PX serialize cleanly with purge_file");
  }

  // -------------------------------------------------------------------------
  // 5. and 6. An edit whose mtime is restored with the opt-in file gone, by a process that ends
  // right after the time changed, and with a write generation that cannot be kept.
  // -------------------------------------------------------------------------
  for (int use_sal = 0; use_sal < 2; ++use_sal) {
    const char* gfile = "/private/var/mobile/Library/CloudStorage/test/hidden_edit";
    std::string hfile = std::string(root) + gfile;
    const uint64_t p_addr = put_guest(1024, gfile, strlen(gfile) + 1);
    const std::string call = use_sal ? "setattrlist" : "utimes";
    struct stat before{};
    uint64_t gen1 = 0;
    auto restore = [&] {
      if (use_sal) {
        uint32_t al[6] = {5, 0x400u /*ATTR_CMN_MODTIME*/, 0, 0, 0, 0};
        struct timespec mts = before.st_mtim;
        return call_fs(gen::B_setattrlist, p_addr, put_guest(1536, al, sizeof al),
                       put_guest(1600, &mts, sizeof mts), sizeof mts, 0).err;
      }
      struct { int64_t sec; int32_t usec; int32_t pad; } dtv[2] = {
          {before.st_atim.tv_sec, static_cast<int32_t>(before.st_atim.tv_nsec / 1000), 0},
          {before.st_mtim.tv_sec, static_cast<int32_t>(before.st_mtim.tv_nsec / 1000), 0},
      };
      return call_fs(gen::B_utimes, p_addr, put_guest(1536, dtv, sizeof dtv)).err;
    };
    // An evictable file whose time utimes can restore exactly.
    auto evictable = [&] {
      if (!write_pattern(hfile, 8192, 0x5a)) fatal("hidden-edit: create");
      const timespec old[2] = {{1700000000, 5000}, {1700000000, 7000}};
      if (utimensat(AT_FDCWD, hfile.c_str(), old, 0)) fatal("hidden-edit: %s", strerror(errno));
      const int fd = open(hfile.c_str(), O_RDONLY);
      if (fd < 0 || fstat(fd, &before)) fatal("hidden-edit: %s", strerror(errno));
      gen1 = prov_count(fd);
      mark_evictable(fd, gen1);
      if (!(get_purgeable_flags(fd) & 0x100ull)) fatal("hidden-edit: not purgeable");
      return fd;
    };
    auto edit = [&](const char* text) {
      const int fd = open(hfile.c_str(), O_RDWR);
      if (fd < 0 || pwrite(fd, text, 7, 0) != 7) fatal("hidden-edit: %s", strerror(errno));
      return fd;
    };
    auto time_restored = [&] {
      struct stat now{};
      return !stat(hfile.c_str(), &now) && now.st_mtim.tv_sec == before.st_mtim.tv_sec &&
             now.st_mtim.tv_nsec == before.st_mtim.tv_nsec;
    };
    // Before anybody asks for the count again, as eviction may be the first to look.
    auto kept = [&](int fd, const char* text, const std::string& what) {
      check(get_purgeable_flags(fd) == 0, (what + ": not purgeable").c_str());
      check(stage_decmpfs(fd, 8192).err == 0 && try_purge(fd).err == darwin::EBUSY_ &&
                !dataless::has_marker(hfile.c_str()) && check_head(hfile, text, 7),
            (what + ": eviction refused EBUSY & edit preserved").c_str());
      check(prov_count(fd) != gen1, (what + ": gen advanced").c_str());
    };

    int ro = evictable();
    darwin::g_ios_fpfs = false;
    close(edit("OFFMODE"));
    check(restore() == 0 && time_restored(), (call + " while off: time restored").c_str());
    darwin::g_ios_fpfs = true;
    kept(ro, "OFFMODE", call + " while off");
    close(ro);

    ro = evictable();
    darwin::g_ios_fpfs = false;
    check(restore() == 0, (call + " while off, no edit").c_str());
    darwin::g_ios_fpfs = true;
    check(prov_count(ro) == gen1 && (get_purgeable_flags(ro) & 0x100ull),
          (call + " while off, no edit: gen & purgeable kept").c_str());
    close(ro);

    // An open writer takes the way without a lease.
    for (int writer = 0; writer < 2; ++writer) {
      const std::string what = call + (writer ? " killed, file open for writing" : " killed");
      ro = evictable();
      const int rw = edit("KILLED!");
      if (!writer) close(rw);
      const int killed = kill_after_utimensat(restore);
      if (writer) close(rw);
      if (killed < 0) {
        check(false, "cannot observe interrupted time update");
      } else {
        check(killed == 1 && time_restored(), (what + ": right after the time changed").c_str());
        kept(ro, "KILLED!", what);
      }
      close(ro);
    }

    ro = evictable();
    close(edit("NOTREAD"));
    g_fail_count_reads = true;
    const int unread = restore();
    g_fail_count_reads = false;
    check(unread != 0 && !time_restored(), (call + " fails when the gen cannot be read").c_str());
    kept(ro, "NOTREAD", call + " without a read gen");
    close(ro);

    ro = evictable();
    if (removexattr(hfile.c_str(), "user.idroid.writegen")) fatal("hidden-edit: %s", strerror(errno));
    close(edit("NOCOUNT"));
    g_fail_count_reads = true;
    const int none = restore();
    g_fail_count_reads = false;
    check(none == 0 && time_restored(), (call + " of an unreadable file without a gen").c_str());
    close(ro);

    // The host keeps no user.* attribute of a file its owner may not write; root may always.
    if (geteuid()) {
      ro = evictable();
      close(edit("NOSPACE"));
      if (fchmod(ro, 0444)) fatal("hidden-edit: %s", strerror(errno));
      check(restore() != 0 && !time_restored(), (call + " fails when the gen cannot be kept").c_str());
      if (fchmod(ro, 0644)) fatal("hidden-edit: %s", strerror(errno));
      kept(ro, "NOSPACE", call + " without a kept gen");
      close(ro);
    }
  }

  // -------------------------------------------------------------------------
  // 7. removexattr of com.apple.decmpfs against an eviction that comes between its look at the
  // file and the removal.
  // -------------------------------------------------------------------------
  for (int use_fd = 0; use_fd < 2; ++use_fd) {
    const char* gfile = "/private/var/mobile/Library/CloudStorage/test/marker_race";
    std::string hfile = std::string(root) + gfile;
    const uint64_t g_path = put_guest(4096, gfile, strlen(gfile) + 1);
    const uint64_t g_name = put_guest(4608, "com.apple.decmpfs", sizeof "com.apple.decmpfs");
    bool ok = true;
    int evicted = 0;
    for (int i = 0; i < 4 && ok; ++i) {
      if (!write_pattern(hfile, 8192, 0x5a)) fatal("marker-race: create");
      const int fd = open(hfile.c_str(), O_RDONLY);
      mark_evictable(fd, prov_count(fd));
      if (stage_decmpfs(fd, 8192).err) fatal("marker-race: stage");
      const int by = open(hfile.c_str(), O_PATH | O_CLOEXEC);
      g_removal_near = false;
      g_slow_removal = true;
      Sys removed{};
      std::thread remover([&] {
        removed = use_fd ? call_fs(gen::B_fremovexattr, static_cast<uint64_t>(by), g_name, 0)
                         : call_fs(gen::B_removexattr, g_path, g_name, 0);
      });
      for (int n = 0; n < 2000 && !g_removal_near; ++n) usleep(10);
      const Sys purged = try_purge(fd);
      remover.join();
      g_slow_removal = false;
      uint8_t whole[8];
      memset(whole, 0x5a, sizeof whole);
      evicted += !purged.err;
      ok = g_removal_near && removed.err != 0 && (purged.err ? check_head(hfile, whole, sizeof whole)
                                           : dataless::has_marker(hfile.c_str()));
      if (!ok) fprintf(stderr, "marker-race iter %d: removed=%d purged=%d\n", i, removed.err, purged.err);
      close(by);
      close(fd);
    }
    check(ok && evicted, use_fd ? "marker-race: fremovexattr leaves an evicted file its marker"
                                : "marker-race: removexattr leaves an evicted file its marker");
  }

  return finish();
}
