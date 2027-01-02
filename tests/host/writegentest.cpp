// SPDX-License-Identifier: GPL-3.0-or-later

// Host tests for iOS Data write generation counts (ATTR_CMN_GEN_COUNT,
// VOL_CAP_FMT_WRITE_GENERATION_COUNT, APFS ffsctl 0xc0284a20, and mtime updates).
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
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
#include "../../kernel/log.h"

using namespace idroid::trap;

static std::atomic<uint64_t> g_fail_read_ino{0};
static std::atomic<uint64_t> g_fail_setxattr_ino{0};
static std::atomic<int> g_fail_setxattr_err{0};
static std::atomic<int> g_sync_calls{0};
static std::atomic<int> g_last_sync_fd{-1};
static std::atomic<int> g_setxattr_calls{0};
static std::atomic<bool> g_hook_utimensat{false};
static int g_enter = -1, g_ack = -1;
static int g_swap_fd = -1, g_swap_to = -1;
static bool g_swap_ok;
static std::atomic<int> g_replace;
static ino_t g_original;

static std::atomic<bool> g_in_utimensat{false};
static std::atomic<bool> g_release_utimensat{false};

extern "C" ssize_t __real_getxattr(const char*, const char*, void*, size_t);
extern "C" ssize_t __wrap_getxattr(const char* p, const char* n, void* v, size_t s) {
  if (g_replace == 1 && !strcmp(n, "user.idroid.flags")) {
    struct stat st{};
    if (!stat(p, &st) && st.st_ino == g_original) {
      g_replace = 2;
      while (g_replace == 2) sched_yield();
    }
  }
  if (g_swap_fd >= 0 && !strcmp(n, "user.idroid.writegen")) {
    g_swap_ok = dup2(g_swap_to, g_swap_fd) == g_swap_fd;
    g_swap_fd = -1;
  }
  if (uint64_t ino = g_fail_read_ino.load(std::memory_order_relaxed);
      ino && !strcmp(n, "user.idroid.writegen")) {
    struct stat st{};
    if (stat(p, &st) == 0 && st.st_ino == ino) { errno = EIO; return -1; }
  }
  return __real_getxattr(p, n, v, s);
}

extern "C" int __real_setxattr(const char*, const char*, const void*, size_t, int);
extern "C" int __wrap_setxattr(const char* p, const char* n, const void* v, size_t s, int f) {
  if (!strcmp(n, "user.idroid.writegen")) g_setxattr_calls.fetch_add(1, std::memory_order_relaxed);
  if (uint64_t ino = g_fail_setxattr_ino.load(std::memory_order_relaxed);
      ino && (!strcmp(n, "user.idroid.writegen") || !strcmp(n, "user.idroid.crtime"))) {
    struct stat st{};
    if (stat(p, &st) == 0 && st.st_ino == ino) {
      errno = g_fail_setxattr_err.load(std::memory_order_relaxed);
      return -1;
    }
  }
  return __real_setxattr(p, n, v, s, f);
}

extern "C" int __real_sync_file_range(int, off64_t, off64_t, unsigned);
extern "C" int __wrap_sync_file_range(int fd, off64_t off, off64_t nb, unsigned fl) {
  g_sync_calls.fetch_add(1, std::memory_order_relaxed);
  g_last_sync_fd.store(fd, std::memory_order_relaxed);
  return __real_sync_file_range(fd, off, nb, fl);
}

extern "C" int __real_utimensat(int, const char*, const struct timespec[2], int);
extern "C" int __wrap_utimensat(int dirfd, const char* p, const struct timespec ts[2], int fl) {
  if (g_enter >= 0) {
    char c = 0;
    pollfd pfd{g_ack, POLLIN, 0};
    if (write(g_enter, &c, 1) != 1 || poll(&pfd, 1, 2000) != 1 || read(g_ack, &c, 1) != 1) _exit(2);
    usleep(20000);
  }
  if (g_hook_utimensat.exchange(false, std::memory_order_acq_rel)) {
    g_in_utimensat.store(true, std::memory_order_release);
    for (int i = 0; i < 400 && !g_release_utimensat.load(std::memory_order_acquire); ++i) {
      timespec pause{0, 1'000'000};
      nanosleep(&pause, nullptr);
    }
    timespec hold{0, 10'000'000};
    nanosleep(&hold, nullptr);
  }
  return __real_utimensat(dirfd, p, ts, fl);
}

static uint8_t* g_guest;

static void check(bool ok, const char* what) {
  if (!ok) { fprintf(stderr, "FAIL %s\n", what); ++g_failures; } else printf("ok   %s\n", what);
}
static uint64_t guest_at(size_t off) { return reinterpret_cast<uint64_t>(g_guest + off); }
static uint64_t put_guest(size_t off, const void* src, size_t n) { memcpy(g_guest + off, src, n); return guest_at(off); }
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

static uint32_t vol_fmt_caps(const char* gp, uint32_t* valid_out = nullptr) {
  uint32_t al[6] = {5, 0, 0x80020000u, 0, 0, 0}, buf[16]{};
  if (Sys r = call(B_getattrlist, put_text(guest_at(4096), gp), put_guest(0, al, sizeof al), guest_at(64), sizeof buf, 0); r.err)
    fatal("vol_fmt_caps %s err=%d", gp, r.err);
  memcpy(buf, g_guest + 64, sizeof buf);
  if (valid_out) *valid_out = buf[5];
  return buf[1];
}
static Sys query_gen_sys(int fd, const char* gp, uint32_t* gen_out, uint64_t opts = 0) {
  uint32_t al[6] = {5, 0x80000u, 0, 0, 0, 0}, buf[4]{};
  Sys r = fd >= 0 ? call(B_fgetattrlist, (uint64_t)fd, put_guest(0, al, sizeof al), guest_at(64), sizeof buf, opts)
                  : call(B_getattrlist, put_text(guest_at(4096), gp), put_guest(0, al, sizeof al), guest_at(64), sizeof buf, opts);
  if (!r.err) { memcpy(buf, g_guest + 64, sizeof buf); *gen_out = buf[1]; }
  return r;
}
static uint32_t query_gen(int fd, const char* gp, uint64_t opts = 0) {
  uint32_t g = 0;
  if (Sys r = query_gen_sys(fd, gp, &g, opts); r.err) fatal("query_gen err=%d", r.err);
  return g;
}
static Sys query_fsctl_gen(int fd, void* fields) {
  Sys r = call(B_ffsctl, fd, 0xc0284a20u, fields ? put_guest(3072, fields, 40) : 0);
  if (!r.err && fields) memcpy(fields, g_guest + 3072, 40);
  return r;
}
static bool child_sees_lock(const std::string& p) {
  pid_t c = fork();
  if (c < 0) fatal("fork");
  if (!c) {
    shm::clear_tid_cache(); shm::reset_after_fork();
    int f = open(p.c_str(), O_RDWR);
    if (f < 0) _exit(2);
    struct flock fl{}; fl.l_type = F_WRLCK; fl.l_whence = SEEK_SET; fl.l_len = 0;
    if (fcntl(f, F_GETLK, &fl) != 0) _exit(3);
    _exit(fl.l_type == F_RDLCK ? 0 : 1);
  }
  int st = 0;
  while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

template <typename F>
static int kill_after_utimensat(F f) {
  auto tr = [](long req, pid_t p, uintptr_t a, uintptr_t d) { return syscall(SYS_ptrace, req, (long)p, a, d); };
  struct Info { uint8_t op, pad[3]; uint32_t arch; uint64_t pc, sp, first; uint8_t is_error; };
  const pid_t child = fork();
  if (child < 0) fatal("fork: %s", strerror(errno));
  if (!child) {
    shm::clear_tid_cache(); shm::reset_after_fork();
    if (tr(PTRACE_TRACEME, 0, 0, 0)) _exit(77);
    raise(SIGSTOP); f(); _exit(0);
  }
  int st, res = 0;
  if (waitpid(child, &st, 0) != child || !WIFSTOPPED(st)) return -1;
  if (tr(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK |
                                          PTRACE_O_TRACECLONE | PTRACE_O_EXITKILL)) {
    res = -1; kill(child, SIGKILL);
  } else tr(PTRACE_SYSCALL, child, 0, 0);
  pid_t inside = 0;
  for (pid_t p; (p = waitpid(-1, &st, __WALL)) > 0 || errno == EINTR;) {
    if (p < 0 || !WIFSTOPPED(st)) continue;
    int sig = WSTOPSIG(st);
    if (sig == (SIGTRAP | 0x80)) {
      sig = 0; Info info{};
      if (tr(0x420e, p, sizeof info, reinterpret_cast<uintptr_t>(&info)) <= 0) res = -1;
      else if (info.op == 1 && info.first == SYS_utimensat) inside = p;
      else if (info.op == 2 && inside == p) { inside = 0; if (!info.is_error) res = 1; }
      if (res) { kill(p, SIGKILL); kill(child, SIGKILL); continue; }
    } else if (sig == SIGTRAP || sig == SIGSTOP) sig = 0;
    tr(PTRACE_SYSCALL, p, 0, static_cast<uintptr_t>(sig));
  }
  return res;
}

int main() {
  start("writegentest");
  darwin::g_ios_documents = true;
  init_ino_cache();
  g_guest = reinterpret_cast<uint8_t*>(guest_pages(65536));
  const char* root = path::root();
  auto mk = [&](const char* rel) { if (mkdir((std::string(root) + rel).c_str(), 0755) && errno != EEXIST) fatal("mkdir %s", rel); };
  mk("/private"); mk("/private/var"); mk("/private/var/wg"); mk("/private/var/bulk");
  mk("/System"); mk("/usr"); mk("/usr/libexec");

  make_signed_macho(std::string(root) + "/usr/libexec/fileproviderd", "com.apple.fileproviderd",
                    "<plist><dict><key>com.apple.private.vfs.dataless-manipulation</key><true/></dict></plist>");
  make_signed_macho(std::string(root) + "/usr/libexec/resolver", "com.apple.resolver",
                    "<plist><dict><key>com.apple.private.vfs.dataless-resolver</key><true/></dict></plist>");
  make_signed_macho(std::string(root) + "/usr/libexec/falseent", "com.apple.falseent",
                    "<plist><dict><key>com.apple.private.vfs.dataless-manipulation</key><false/></dict></plist>");
  make_signed_macho(std::string(root) + "/usr/libexec/plain", "com.apple.plain",
                    "<plist><dict><key>com.apple.other</key><true/></dict></plist>");

  // Only the opt-in FileProvider Data volume advertises VOL_CAP_FMT_WRITE_GENERATION_COUNT.
  uint32_t valid = 0;
  darwin::g_ios_write_gen = false;
  darwin::g_ios_fpfs = false;
  check(!(vol_fmt_caps("/private/var", &valid) & 0x100000u) && (valid & 0x100000u), "off: omits WRITE_GENERATION_COUNT");
  darwin::g_ios_write_gen = true;
  check(!(vol_fmt_caps("/private/var", &valid) & 0x100000u) && (valid & 0x100000u),
        "default iOS without fpfs switch omits WRITE_GENERATION_COUNT");
  darwin::g_ios_fpfs = true;
  check((vol_fmt_caps("/private/var", &valid) & 0x100000u) && (valid & 0x100000u),
        "fpfs on: /private/var advertises cap");
  check(!(vol_fmt_caps("/") & 0x100000u), "fpfs on: / omits WRITE_GENERATION_COUNT");
  darwin::g_ios_fpfs = false;

  // 2. Fast path for non-entitled callers vs entitled flush (using helper's own fd).
  const char* gfile = "/private/var/wg/doc";
  std::string hfile = std::string(root) + gfile;
  check(write_bytes(hfile, "aaaa1234", 8), "create file");
  int fd = open(hfile.c_str(), O_RDWR);
  int dfd = open((std::string(root) + "/private/var/wg").c_str(), O_RDONLY | O_DIRECTORY);

  strcpy(g_exe_path, "/usr/libexec/plain");
  uint32_t g1 = query_gen(-1, gfile);
  g_sync_calls = 0; g_setxattr_calls = 0;
  uint32_t al_at[6] = {5, 0x80000u, 0, 0, 0, 0}, at_buf[4]{};
  Sys atr = call(B_getattrlistat, (uint64_t)dfd, put_guest(128, "doc", 4),
                    put_guest(0, al_at, sizeof al_at), guest_at(64), sizeof at_buf, 0);
  memcpy(at_buf, g_guest + 64, sizeof at_buf);
  check(g1 != 0 && query_gen(-1, gfile) == g1 && query_gen(fd, nullptr) == g1 && !atr.err && at_buf[1] == g1 &&
            g_sync_calls == 0 && g_setxattr_calls == 0,
        "unentitled fast path skips flush and setxattr (path, fd, getattrlistat)");

  check(!call(B_chflags, put_text(guest_at(4096), gfile), darwin::UF_TRACKED_).err, "track document");
  uint32_t both_ids[6] = {5, 0x180000u};
  Sys ids = call(B_getattrlist, guest_at(4096), put_guest(0, both_ids, sizeof both_ids), guest_at(64), 16, 0);
  memcpy(at_buf, g_guest + 64, sizeof at_buf);
  check(!ids.err && at_buf[1] == g1 && at_buf[2], "document ID and generation share a pin");
  // Replace an untracked entry between the scan's identity and flag reads.
  mk("/private/var/mobile");
  mk("/private/var/mobile/Library");
  mk("/private/var/mobile/Library/CloudStorage");
  mk("/private/var/mobile/Library/CloudStorage.old");
  const std::string slot = std::string(root) + "/private/var/mobile/Library/CloudStorage/slot";
  const char* outside = "/private/var/mobile/Library/CloudStorage.old/slot";
  const std::string incoming = std::string(root) + outside;
  struct stat old{}, tracked{};
  check(write_bytes(slot, "a", 1) && write_bytes(incoming, "b", 1) &&
        !stat(slot.c_str(), &old) && !stat(incoming.c_str(), &tracked) &&
        !call(B_chflags, put_text(guest_at(4096), outside), darwin::UF_TRACKED_).err,
        "prepare document replacement");
  auto document = [&] {
    uint32_t attrs[6] = {5, 0x100000u}, id = 0;
    Sys r = call(B_getattrlist, put_text(guest_at(4096), outside), put_guest(0, attrs, sizeof attrs),
                 guest_at(64), 16, 0);
    if (!r.err) memcpy(&id, g_guest + 68, 4);
    return id;
  };
  struct { uint32_t id, version; uint64_t ino; } q{document(), 1, 0};
  auto lookup = [&] {
    Sys r = call(B_fsctl, put_text(guest_at(4096), "/private/var"), 0xc0104a5du, put_guest(512, &q, sizeof q));
    memcpy(&q, g_guest + 512, sizeof q);
    return r.err;
  };
  g_original = old.st_ino;
  g_replace = 1;
  std::thread replace([&] {
    while (g_replace == 1) sched_yield();
    if (g_replace == 2 && rename(incoming.c_str(), slot.c_str())) fatal("replace");
    g_replace = 3;
  });
  int lookup_error = lookup();
  bool replaced = g_replace == 3;
  g_replace = 4;
  replace.join();
  check(replaced && q.id && (lookup_error == darwin::ENOTSUP_ || (!lookup_error && q.ino == tracked.st_ino)),
        "scan never pairs an incoming ID with the replaced inode");
  check(!lookup() && q.ino == tracked.st_ino && !lookup() && q.ino == tracked.st_ino,
        "scan and cache find the incoming document");
  check(!rename(slot.c_str(), incoming.c_str()) && document() == q.id && lookup() == darwin::ENOTSUP_,
        "cache rejects a document moved to a sibling with the same prefix");

  strcpy(g_exe_path, "/usr/libexec/falseent");
  g_sync_calls = 0;
  check(query_gen(fd, nullptr) == g1 && g_sync_calls == 0, "false entitlement takes fast path");

  // Dirty mmap write: unentitled does not flush; entitled flushes via helper's own fd (not guest fd).
  void* m = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  check(m != MAP_FAILED, "mmap shared");
  static_cast<char*>(m)[0] = 'Z';
  strcpy(g_exe_path, "/usr/libexec/plain");
  g_sync_calls = 0;
  const uint32_t dirty = query_gen(fd, nullptr);
  check(dirty && g_sync_calls == 0, "unentitled does not flush dirty mmap");
  static_cast<char*>(m)[2] = 'R';
  strcpy(g_exe_path, "/usr/libexec/fileproviderd");
  g_sync_calls = 0; g_last_sync_fd = -1;
  uint32_t g2 = query_gen(fd, nullptr);
  check(g2 && g2 != dirty, "second store after an ordinary query advances the verified generation");
  check(g2 != g1 && g2 != 0 && g_sync_calls > 0 && g_last_sync_fd != fd,
        "entitled flushes via helper fd and advances gen on mmap");
  static_cast<char*>(m)[1] = 'Q';
  strcpy(g_exe_path, "/usr/libexec/resolver");
  g_sync_calls = 0;
  uint32_t g3 = query_gen(fd, nullptr);
  check(g3 != g2 && g_sync_calls > 0, "dataless-resolver entitlement flushes mmap");
  munmap(m, 4096);

  // 3. 0xc0284a20, pwrite, xattr hiding, clonefile skip, directory, symlink, non-Data.
  struct stat st{}; fstat(fd, &st);
  uint64_t f[5] = {1}, badv[5] = {0};
  check(!query_fsctl_gen(fd, f).err && f[3] == st.st_ino && f[4] == g3, "0xc0284a20 matches GEN_COUNT");
  check(query_fsctl_gen(fd, badv).err == darwin::ENOTSUP_ && query_fsctl_gen(fd, nullptr).err == darwin::EINVAL_,
        "0xc0284a20 validates version and data");
  check(call(B_fsctl, put_text(guest_at(256), gfile), 0xc0284a20u, put_guest(3072, f, 40)).err ==
            darwin::ENOTSUP_, "0xc0284a20 rejects path form");
  check(pwrite(fd, "bbbb", 4, 0) == 4 && query_gen(fd, nullptr) != g3, "pwrite advances gen");

  Sys lr = call(B_flistxattr, (uint64_t)fd, guest_at(1024), 256, 0);
  check(!lr.err && lr.v0 == 0, "writegen and crtime xattrs hidden from flistxattr");
  const char* gclone = "/private/var/wg/clone";
  Sys cr = call(B_clonefileat, (uint64_t)darwin::AT_FDCWD_, put_guest(256, gfile, strlen(gfile) + 1),
                   (uint64_t)darwin::AT_FDCWD_, put_guest(512, gclone, strlen(gclone) + 1), 0);
  check(!cr.err && getxattr((std::string(root) + gclone).c_str(), "user.idroid.writegen", nullptr, 0) < 0 && errno == ENODATA,
        "clonefile skips writegen xattr");
  unlink((std::string(root) + gclone).c_str());

  // 4. Birth time preservation across first bulk query + setxattr ENOSPC + bulk per-entry error.
  strcpy(g_exe_path, "/usr/libexec/plain");
  std::string bdir = std::string(root) + "/private/var/bulk";
  std::string ba = bdir + "/a_ok", bb = bdir + "/b_mid", bc = bdir + "/c_tail";
  check(write_bytes(ba, "1", 1) && write_bytes(bb, "2", 1) && write_bytes(bc, "3", 1), "create bulk files");
  auto birth = [&] {
    darwin::stat64_ st{};
    check(!call(B_stat64, put_text(guest_at(4096), "/private/var/bulk/a_ok"), guest_at(8192)).err, "stat64");
    memcpy(&st, g_guest + 8192, sizeof st);
    return st.birthtime;
  };
  const auto original_birth = birth();
  struct stat sa{}, sb{}, sc{};
  stat(ba.c_str(), &sa); stat(bb.c_str(), &sb); stat(bc.c_str(), &sc);
  timespec pause{0, 25'000'000}; nanosleep(&pause, nullptr);

  // Store ENOSPC on single getattrlist and bulk listing: returns 0, never fails or stalls.
  g_fail_setxattr_ino = sb.st_ino; g_fail_setxattr_err = ENOSPC;
  uint32_t single_g = 99;
  check(!query_gen_sys(-1, "/private/var/bulk/b_mid", &single_g).err && single_g == 0 &&
            getxattr(bb.c_str(), "user.idroid.writegen", nullptr, 0) < 0 && errno == ENODATA,
        "ENOSPC on setxattr returns 0 and leaves record absent");

  int bfd = open(bdir.c_str(), O_RDONLY | O_DIRECTORY);
  uint32_t bal[6] = {5, 0x80080001u, 0, 0, 0, 0};
  memset(g_guest + 512, 0, 1024);
  Sys br = call(B_getattrlistbulk, (uint64_t)bfd, put_guest(0, bal, sizeof bal), guest_at(512), 1024, 0);
  g_fail_setxattr_ino = 0;
  int seen_a = 0, seen_b = 0, seen_c = 0;
  uint32_t gen_a = 0, gen_b = 99, gen_c = 0;
  size_t off = 0;
  for (uint64_t i = 0; !br.err && i < br.v0; ++i) {
    uint32_t len = 0, g = 0; int32_t noff = 0;
    memcpy(&len, g_guest + 512 + off, 4);
    memcpy(&noff, g_guest + 512 + off + 24, 4);
    memcpy(&g, g_guest + 512 + off + 32, 4);
    const char* nm = reinterpret_cast<const char*>(g_guest + 512 + off + 24 + noff);
    if (!strcmp(nm, "a_ok")) { ++seen_a; gen_a = g; }
    else if (!strcmp(nm, "b_mid")) { ++seen_b; gen_b = g; }
    else if (!strcmp(nm, "c_tail")) { ++seen_c; gen_c = g; }
    off += len;
  }
  check(!br.err && br.v0 == 3 && seen_a == 1 && seen_b == 1 && seen_c == 1 && gen_a != 0 && gen_b == 0 && gen_c != 0,
        "bulk with setxattr ENOSPC returns all 3 entries with 0 for failing entry");

  // Limit just this process. Lookups must still make progress without a spare fd.
  rlimit limit{};
  if (getrlimit(RLIMIT_NOFILE, &limit)) fatal("getrlimit");
  rlimit full{0, limit.rlim_max};
  if (setrlimit(RLIMIT_NOFILE, &full)) fatal("setrlimit");
  single_g = 99;
  auto no_slot = query_gen_sys(-1, "/private/var/bulk/a_ok", &single_g);
  lseek(bfd, 0, SEEK_SET);
  auto full_bulk = call(B_getattrlistbulk, bfd, put_guest(0, bal, sizeof bal), guest_at(512), 1024, 0);
  if (setrlimit(RLIMIT_NOFILE, &limit)) fatal("restore rlimit");
  check(!no_slot.err && !single_g && !full_bulk.err && full_bulk.v0 == 3, "EMFILE keeps single and bulk readable");

  // Birth time of a_ok preserved despite first bulk query moving host ctime.
  struct stat sa_after{}; stat(ba.c_str(), &sa_after);
  int64_t cr_sec = 0, cr_nsec = 0;
  uint32_t cr_al[6] = {5, 0x200u, 0, 0, 0, 0}; int64_t cr_attr[2]{};
  Sys cr_r = call(B_getattrlist, put_text(guest_at(4096), "/private/var/bulk/a_ok"), put_guest(0, cr_al, sizeof cr_al), guest_at(64), 32, 0);
  memcpy(cr_attr, g_guest + 68, sizeof cr_attr);
  const auto after_birth = birth();
  check(original_birth.sec == after_birth.sec && original_birth.nsec == after_birth.nsec, "bulk keeps stat64 birthtime");
  check(!cr_r.err && darwin::get_guest_crtime(ba.c_str(), -1, true, &cr_sec, &cr_nsec) &&
            cr_sec == sa.st_ctim.tv_sec && cr_nsec == sa.st_ctim.tv_nsec &&
            cr_attr[0] == sa.st_ctim.tv_sec && cr_attr[1] == sa.st_ctim.tv_nsec &&
            (sa_after.st_ctim.tv_sec != sa.st_ctim.tv_sec || sa_after.st_ctim.tv_nsec != sa.st_ctim.tv_nsec),
        "first bulk query preserves stat birthtime and ATTR_CMN_CRTIME");

  // Unreadable existing record: single fails EIO; bulk reports per-entry ATTR_CMN_ERROR or omits bit without stalling.
  check(query_gen(-1, "/private/var/bulk/b_mid") != 0, "seed b_mid gen");
  g_fail_read_ino = sb.st_ino;
  check(query_gen_sys(-1, "/private/var/bulk/b_mid", &single_g).err == darwin::EIO_, "unreadable existing gen fails EIO");
  lseek(bfd, 0, SEEK_SET);
  uint32_t bal_err[6] = {5, 0xa0080001u, 0, 0, 0, 0};
  memset(g_guest + 512, 0, 1024);
  br = call(B_getattrlistbulk, (uint64_t)bfd, put_guest(0, bal_err, sizeof bal_err), guest_at(512), 1024, 0);
  auto partial = [&](Sys batch, bool error) {
    int ok = 0, bad = 0;
    size_t at = 512;
    for (uint64_t i = 0; !batch.err && i < batch.v0; ++i) {
      uint32_t fields[7];
      memcpy(fields, g_guest + at, sizeof fields);
      if (fields[1] & 0x80000u) ++ok;
      else if (error ? ((fields[1] & 0x20000000u) && fields[6] == darwin::EIO_)
                     : !(fields[1] & 0x20000000u)) ++bad;
      at += fields[0];
    }
    return !batch.err && batch.v0 == 3 && bad == 1 && ok == 2;
  };
  check(partial(br, true), "bulk reports per-entry EIO without stalling");
  lseek(bfd, 0, SEEK_SET);
  br = call(B_getattrlistbulk, bfd, put_guest(0, bal, sizeof bal), guest_at(512), 1024, 0);
  check(partial(br, false), "bulk omits unreadable count without ATTR_CMN_ERROR");
  g_fail_read_ino = 0;
  // Force descriptor reuse at the first read, before the potentially slow store.
  removexattr(bb.c_str(), "user.idroid.writegen");
  removexattr(bc.c_str(), "user.idroid.writegen");
  int orig = open(bb.c_str(), O_RDONLY), replacement = open(bc.c_str(), O_RDONLY);
  g_swap_fd = orig;
  g_swap_to = replacement;
  check(query_gen(orig, nullptr) && g_swap_ok &&
        getxattr(bb.c_str(), "user.idroid.writegen", nullptr, 0) > 0 &&
        getxattr(bc.c_str(), "user.idroid.writegen", nullptr, 0) < 0 && errno == ENODATA,
        "fgetattrlist pins the file across descriptor reuse");
  close(orig);
  close(replacement);
  close(bfd);

  // A directory update has no exclusive lease.
  uint32_t dg1 = query_gen(-1, "/private/var/wg");
  check(dg1 != 0 && query_fsctl_gen(dfd, f).err == darwin::ENOTSUP_, "dir has gen; 0xc0284a20 rejects dir");
  check(write_bytes(std::string(root) + "/private/var/wg/extra", "x", 1) && query_gen(-1, "/private/var/wg") != dg1,
        "dir gen advances on entry add");
  unlink((std::string(root) + "/private/var/wg/extra").c_str());
  uint32_t dg2 = query_gen(-1, "/private/var/wg");
  struct { int64_t sec; int32_t usec, pad; } dir_tv[2] = {{1700000000, 0, 0}, {1700000000, 0, 0}};
  check(!call(B_utimes, put_guest(2048, "/private/var/wg", 16), put_guest(2560, dir_tv, sizeof dir_tv)).err &&
            query_gen(-1, "/private/var/wg") != dg2,
        "dir utimes advances gen (not exclusive)");
  check(!symlink("doc", (std::string(root) + "/private/var/wg/lnk").c_str()) &&
            query_gen(-1, "/private/var/wg/lnk", 1) == 0 && query_gen(-1, "/System") == 0,
        "symlink and non-Data volume report 0");
  close(dfd); close(fd);

  // 6. POSIX record locks survive path getattrlist, fgetattrlist, 0xc0284a20, utimes, setattrlist.
  int ro_lock = open(hfile.c_str(), O_RDONLY);
  struct flock lk{}; lk.l_type = F_RDLCK; lk.l_whence = SEEK_SET; lk.l_len = 0;
  check(ro_lock >= 0 && fcntl(ro_lock, F_SETLK, &lk) == 0 && child_sees_lock(hfile), "acquire POSIX F_RDLCK");
  strcpy(g_exe_path, "/usr/libexec/fileproviderd");
  check(query_gen(-1, gfile) && child_sees_lock(hfile), "getattrlist preserves lock");
  check(query_gen(ro_lock, nullptr) && child_sees_lock(hfile), "fgetattrlist preserves lock");
  check(!query_fsctl_gen(ro_lock, f).err && child_sees_lock(hfile), "ffsctl preserves lock");
  const uint64_t p_addr = put_guest(2048, gfile, strlen(gfile) + 1);
  auto set_utimes = [&](const timespec* mt) {
    if (!mt) return call(B_utimes, p_addr, 0);
    struct { int64_t sec; int32_t usec, pad; } tv[2] = {{mt->tv_sec, (int32_t)(mt->tv_nsec / 1000), 0},
                                                        {mt->tv_sec, (int32_t)(mt->tv_nsec / 1000), 0}};
    return call(B_utimes, p_addr, put_guest(2560, tv, sizeof tv));
  };
  auto set_futimes = [&](int tfd, const timespec& mt) {
    struct { int64_t sec; int32_t usec, pad; } tv[2] = {{mt.tv_sec, (int32_t)(mt.tv_nsec / 1000), 0},
                                                        {mt.tv_sec, (int32_t)(mt.tv_nsec / 1000), 0}};
    return call(B_futimes, (uint64_t)tfd, put_guest(2560, tv, sizeof tv));
  };
  auto set_sal = [&](const timespec& mt) {
    uint32_t al[6] = {5, 0x400u, 0, 0, 0, 0};
    return call(B_setattrlist, p_addr, put_guest(2560, al, sizeof al), put_guest(2624, &mt, sizeof mt), sizeof mt, 0);
  };
  auto set_fsal = [&](int tfd, const timespec& mt) {
    uint32_t al[6] = {5, 0x400u, 0, 0, 0, 0};
    return call(B_fsetattrlist, (uint64_t)tfd, put_guest(2560, al, sizeof al), put_guest(2624, &mt, sizeof mt), sizeof mt, 0);
  };
  timespec t0{1700000000, 5000};
  check(!set_utimes(&t0).err && child_sees_lock(hfile), "utimes preserves lock");
  check(!set_sal({1700000100, 7000}).err && child_sees_lock(hfile), "setattrlist preserves lock");
  close(ro_lock);

  // 7. Time updates: lease required (fail on SKIP), touch, futimes/fsetattrlist on O_RDONLY vs O_RDWR,
  //    a nonblocking writer, concurrent writes, interruption and I/O errors.
  int pfd = open(hfile.c_str(), O_RDONLY);
  const bool lease_ok = pfd >= 0 && fcntl(pfd, F_SETLEASE, F_RDLCK) == 0;
  if (lease_ok) fcntl(pfd, F_SETLEASE, F_UNLCK);
  if (pfd >= 0) close(pfd);
  if (!lease_ok) { fprintf(stderr, "SKIP F_SETLEASE unavailable\n"); ++g_failures; }

  struct { int64_t sec; int32_t usec, pad; } bad_tv[2] = {{1700000000, 1000000, 0}, {1700000000, 0, 0}};
  check(call(B_utimes, p_addr, put_guest(2560, bad_tv, sizeof bad_tv)).err == darwin::EINVAL_, "utimes bad usec");
  check(call(B_futimes, (uint64_t)9999, put_guest(2560, bad_tv, sizeof bad_tv)).err == darwin::EBADF_,
        "futimes bad fd fails EBADF before usec check");

  if (lease_ok) {
    uint32_t base = query_gen(-1, gfile);
    timespec t1{1700000000, 5000}, t2{1700000100, 7000}, t3{1700000200, 9000}, t4{1700000300, 11000};
    check(!set_utimes(&t1).err && query_gen(-1, gfile) == base, "utimes without writer keeps gen");
    check(!set_sal(t2).err && query_gen(-1, gfile) == base, "setattrlist without writer keeps gen");
    check(!set_utimes(nullptr).err && query_gen(-1, gfile) == base, "touch utimes(NULL) keeps gen");
    int ro = open(hfile.c_str(), O_RDONLY);
    check(ro >= 0 && !set_futimes(ro, t3).err && query_gen(-1, gfile) == base &&
              !set_fsal(ro, t4).err && query_gen(-1, gfile) == base,
          "futimes and fsetattrlist on O_RDONLY keep gen");
    close(ro);

    // Own writable descriptor: F_SETLEASE fails, so generation conservatively advances.
    int wr = open(hfile.c_str(), O_RDWR);
    uint32_t b_wr = query_gen(-1, gfile);
    check(wr >= 0 && !set_futimes(wr, t1).err && query_gen(-1, gfile) != b_wr, "futimes on O_RDWR advances gen");
    b_wr = query_gen(-1, gfile);
    check(!set_fsal(wr, t2).err && query_gen(-1, gfile) != b_wr, "fsetattrlist on O_RDWR advances gen");
    close(wr);

    // A separate process first observes the lease and then uses the guest open.
    int enter[2], ack[2];
    if (pipe(enter) || pipe(ack)) fatal("pipe");
    pid_t child = fork();
    if (child < 0) fatal("fork");
    if (!child) {
      shm::clear_tid_cache();
      shm::reset_after_fork();
      char c = 0;
      pollfd pfd{enter[0], POLLIN, 0};
      if (poll(&pfd, 1, 3000) != 1 || read(enter[0], &c, 1) != 1) _exit(2);
      int raw = open(hfile.c_str(), O_RDWR | O_NONBLOCK);
      const bool blocked = raw < 0 && errno == EWOULDBLOCK;
      if (raw >= 0) close(raw);
      if (write(ack[1], &c, 1) != 1 || !blocked) _exit(3);
      Sys opened = call(B_open, p_addr, darwin::O_RDWR_ | darwin::O_NONBLOCK_);
      _exit(opened.err ? 4 : 0);
    }
    g_enter = enter[1];
    g_ack = ack[0];
    g_sync_calls = 0;
    check(!set_utimes(&t1).err && g_sync_calls == 1, "one preflush before taking lease");
    g_enter = -1;
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "another process gets EWOULDBLOCK then guest O_NONBLOCK succeeds");
    for (int p : {enter[0], enter[1], ack[0], ack[1]}) close(p);
  }

  for (int use_sal = 0; use_sal < 2; ++use_sal) {
    const timespec old_mt{1700000000, 5000}, both[2] = {old_mt, old_mt};
    auto reset = [&] { write_bytes(hfile, "12345678", 8); utimensat(AT_FDCWD, hfile.c_str(), both, 0); return query_gen(-1, gfile); };
    auto restore = [&] { return use_sal ? set_sal(old_mt).err : set_utimes(&old_mt).err; };

    uint32_t before = reset();
    int rw = open(hfile.c_str(), O_RDWR);
    check(pwrite(rw, "EDIT", 4, 0) == 4, "post-close edit"); close(rw);
    g_sync_calls = 0;
    check(!restore() && g_sync_calls == 0, use_sal ? "sal closed edit skips flush" : "utimes closed edit skips flush");
    rw = open(hfile.c_str(), O_RDWR);
    check(pwrite(rw, "ED2!", 4, 0) == 4, "second post-close edit"); close(rw);
    g_sync_calls = 0; g_setxattr_calls = 0;
    check(!restore() && g_sync_calls == 0 && g_setxattr_calls == 0 && query_gen(-1, gfile) != before,
          use_sal ? "sal repeated edit skips flush and setxattr" : "utimes repeated edit skips flush and setxattr");

    // The writer opens only after the helper reaches utimensat.
    before = reset();
    g_in_utimensat = false; g_release_utimensat = false; g_hook_utimensat = true;
    std::thread w([&] {
      for (int i = 0; i < 2000 && !g_in_utimensat; ++i) usleep(1000);
      if (!g_in_utimensat) fatal("writer missed utimensat");
      g_release_utimensat.store(true, std::memory_order_release);
      int wfd = open(hfile.c_str(), O_RDWR);
      if (wfd < 0 || pwrite(wfd, "RACE", 4, 0) != 4) abort();
      close(wfd);
    });
    int rerr = restore(); w.join();
    check(!rerr && query_gen(-1, gfile) != before, use_sal ? "sal lease-race edit advances" : "utimes lease-race edit advances");

    auto restored = [&] {
      struct stat s{};
      return !stat(hfile.c_str(), &s) && s.st_mtim.tv_sec == old_mt.tv_sec && s.st_mtim.tv_nsec == old_mt.tv_nsec;
    };
    for (bool writer : {false, true}) {
      before = reset();
      rw = open(hfile.c_str(), O_RDWR);
      if (pwrite(rw, "KILL", 4, 0) != 4) fatal("pwrite");
      if (!writer) close(rw);
      const int killed = kill_after_utimensat(restore);
      if (writer) close(rw);
      if (killed < 0) { fprintf(stderr, "SKIP ptrace unavailable\n"); ++g_failures; }
      else check(killed == 1 && restored() && query_gen(-1, gfile) != before,
                 writer ? "interruption with writer keeps edit" : "interruption under lease keeps edit");
    }
    before = reset();
    check(write_bytes(hfile, "NOSPACE!", 8), "same-length edit");
    struct stat held{};
    stat(hfile.c_str(), &held);
    char old[24]{}, now[24]{};
    const char* key = "user.idroid.writegen";
    check(getxattr(hfile.c_str(), key, old, sizeof old) == sizeof old, "read saved record");
    g_fail_setxattr_err = ENOSPC;
    g_fail_setxattr_ino = held.st_ino;
    check(query_gen(-1, gfile) == 0 && restore() == darwin::ENOSPC_ && !restored(),
          "failed generation store leaves times unchanged");
    g_fail_setxattr_ino = 0;
    check(getxattr(hfile.c_str(), key, now, sizeof now) == sizeof now && !memcmp(old, now, sizeof old),
          "storage failure keeps the old generation record");
    check(query_gen(-1, gfile) != before, "edit remains visible after failed store");

    before = reset(); rw = open(hfile.c_str(), O_RDWR);
    if (pwrite(rw, "IOER", 4, 0) != 4) fatal("pwrite");
    close(rw);
    struct stat hst{}; stat(hfile.c_str(), &hst);
    g_fail_read_ino = hst.st_ino; int ioerr = restore(); g_fail_read_ino = 0;
    struct stat after{}; stat(hfile.c_str(), &after);
    check(ioerr != 0 && after.st_mtim.tv_sec != old_mt.tv_sec, use_sal ? "sal unreadable gen fails" : "utimes unreadable gen fails");
    removexattr(hfile.c_str(), "user.idroid.writegen");
    g_fail_read_ino = hst.st_ino; check(restore() == 0, use_sal ? "sal absent gen succeeds" : "utimes absent gen succeeds"); g_fail_read_ino = 0;
  }

  return finish();
}
