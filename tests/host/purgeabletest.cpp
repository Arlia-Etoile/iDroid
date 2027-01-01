// SPDX-License-Identifier: GPL-3.0-or-later

// Host tests for iOS APFS purgeable state (ATTR_CMNEXT_EXT_FLAGS / EF_IS_PURGEABLE
// and APFS 'J' purgeable fsctls 68/71/79/109/111/123).
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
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
#include "../../kernel/darwin.h"
#include "../../kernel/diskimage.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/kevent.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/sandbox.h"
#include "../../kernel/sem.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

#include <thread>
#include <vector>
#include "syscalls.h"
#include "../../kernel/log.h"

using namespace idroid::trap;

// Coordinate an actual writer with the last stat after writeback.
static std::atomic<int> stage, flushes;
static int lag;
static std::atomic<int> timestamp;
extern "C" int __real_utimensat(int, const char*, const timespec[2], int);
extern "C" int __wrap_utimensat(int dir, const char* name, const timespec ts[2], int flags) {
  if (timestamp == 1) {
    timestamp = 2;
    for (int i = 0; i < 500 && timestamp == 2; ++i) usleep(1000);
    usleep(50000);  // Keep the interim write generation visible to an unlocked reader.
  }
  return __real_utimensat(dir, name, ts, flags);
}
static ino_t watched;
extern "C" int __real_sync_file_range(int, off64_t, off64_t, unsigned);
extern "C" int __wrap_sync_file_range(int fd, off64_t off, off64_t n, unsigned flags) {
  ++flushes;
  if (stage == 1) stage = 2;
  return __real_sync_file_range(fd, off, n, flags);
}
extern "C" int __real_fstat(int, struct stat*);
extern "C" int __wrap_fstat(int fd, struct stat* st) {
  int rc = __real_fstat(fd, st);
  if (!rc && stage == 2 && st->st_ino == watched && !lag--) {
    stage = 3;
    while (stage == 3) sched_yield();
    rc = __real_fstat(fd, st);
  }
  return rc;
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

static Sys ffsctl_call(int fd, uint32_t req, void* data) {
  const size_t size = (req >> 16) & 0x1fff;
  Sys out = call(B_ffsctl, fd, req, data ? put_guest(8192, data, size) : 0);
  if (!out.err && data) memcpy(data, g_guest + 8192, size);
  return out;
}
static Sys fsctl_path(const char* gp, uint32_t req, void* data) {
  const size_t size = (req >> 16) & 0x1fff;
  Sys out = call(B_fsctl, put_text(guest_at(512), gp), req, put_guest(8192, data, size));
  if (!out.err) memcpy(data, g_guest + 8192, size);
  return out;
}
static uint64_t ext_flags(int fd, const char* gp, uint32_t* ret_fork = nullptr) {
  uint32_t al[6] = {5, 0x80000000u, 0, 0, 0, 0x200u};
  uint8_t buf[64]{};
  Sys r = fd >= 0 ? call(B_fgetattrlist, (uint64_t)fd, put_guest(0, al, sizeof al), guest_at(64), sizeof buf, 0x20u)
                  : getattrlist_path(gp, put_guest(0, al, sizeof al), guest_at(64), sizeof buf, 0x20u);
  if (r.err) fatal("ext_flags err=%d", r.err);
  memcpy(buf, g_guest + 64, sizeof buf);
  if (ret_fork) memcpy(ret_fork, buf + 20, 4);
  uint64_t ef = 0; memcpy(&ef, buf + 24, 8);
  return ef;
}

int main() {
  start("purgeabletest");
  darwin::g_ios_documents = true;
  init_ino_cache();
  g_guest = reinterpret_cast<uint8_t*>(guest_pages(65536));
  const char* root = path::root();
  auto mk = [&](const char* rel) { if (mkdir((std::string(root) + rel).c_str(), 0755) && errno != EEXIST) fatal("mkdir %s", rel); };
  mk("/private"); mk("/private/var"); mk("/private/var/pg");
  mk("/System"); mk("/usr"); mk("/usr/libexec");

  make_signed_macho(std::string(root) + "/usr/libexec/fileproviderd", "com.apple.fileproviderd",
                    "<plist><dict><key>com.apple.private.vfs.dataless-manipulation</key><true/></dict></plist>");
  make_signed_macho(std::string(root) + "/usr/libexec/resolver", "com.apple.resolver",
                    "<plist><dict><key>com.apple.private.vfs.dataless-resolver</key><true/></dict></plist>");
  make_signed_macho(std::string(root) + "/usr/libexec/falseent", "com.apple.falseent",
                    "<plist><dict><key>com.apple.private.vfs.dataless-manipulation</key><false/></dict></plist>");
  make_signed_macho(std::string(root) + "/usr/libexec/plain", "com.apple.plain",
                    "<plist><dict><key>com.apple.other</key><true/></dict></plist>");

  darwin::g_ios_write_gen = true;
  const char* gfile = "/private/var/pg/item";
  std::string hfile = std::string(root) + gfile;
  int rw = open(hfile.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644), ro = open(hfile.c_str(), O_RDONLY);
  check(rw >= 0 && ro >= 0 && write(rw, "hello123", 8) == 8, "create file");

  // 1. Initial state and null data argument check.
  uint32_t ret_fork = 0;
  uint64_t pflags = 1, ext[6]{1, 1, 1, 1, 1, 1}, pinfo[2]{1, 1};
  check(ext_flags(ro, nullptr, &ret_fork) == 0 && (ret_fork & 0x200u), "initial EXT_FLAGS is 0");
  check(!ffsctl_call(ro, 0x40084a47u, &pflags).err && !pflags &&
            !ffsctl_call(ro, 0x40304a6du, ext).err && !ext[0] && !ext[2] && !ext[3] && !ext[4] &&
            !ffsctl_call(ro, 0x40104a7bu, pinfo).err && !pinfo[0] && !pinfo[1],
        "initial getters return zero");
  check(ffsctl_call(ro, 0xc0084a44u, nullptr).err == darwin::EINVAL_ &&
            ffsctl_call(ro, 0x40084a47u, nullptr).err == darwin::EINVAL_,
        "null data rejected EINVAL");

  // 2. Non-fault purgeable (0xc0084a44 & 0xc0304a6f), bulk EXT_FLAGS, xattr hiding, clone skip.
  strcpy(g_exe_path, "/usr/libexec/falseent");
  uint64_t non_fault = 0x10205ull;
  check(!ffsctl_call(ro, 0xc0084a44u, &non_fault).err && non_fault == 0x10205ull, "0xc0084a44 non-fault");
  check((ext_flags(ro, nullptr) & 0x8ull) && (ext_flags(-1, gfile) & 0x8ull), "non-fault EF_IS_PURGEABLE");
  check(!ffsctl_call(ro, 0x40084a47u, &pflags).err && pflags == 0x10205ull &&
            !fsctl_path(gfile, 0x40084a47u, &pflags).err && pflags == 0x10205ull &&
            !ffsctl_call(ro, 0x40104a7bu, pinfo).err && !pinfo[0],
        "getters match non-fault mark");

  int dfd = open((std::string(root) + "/private/var/pg").c_str(), O_RDONLY | O_DIRECTORY);
  uint32_t bal[6] = {5, 0x80000001u, 0, 0, 0, 0x200u};
  memset(g_guest + 1024, 0, 512);
  Sys br = call(B_getattrlistbulk, (uint64_t)dfd, put_guest(0, bal, sizeof bal), guest_at(1024), 512, 0);
  uint64_t bulk_ef = 0; memcpy(&bulk_ef, g_guest + 1024 + 32, 8);
  check(!br.err && br.v0 == 1 && (bulk_ef & 0x8ull), "getattrlistbulk reports EF_IS_PURGEABLE");
  uint32_t attr[6] = {5, 0, 0, 0, 0, 0x200u};
  Sys at = call(B_getattrlistat, dfd, put_text(guest_at(512), "item"), put_guest(0, attr, sizeof attr),
                guest_at(64), 64, 0x20u);
  uint64_t flags = 0;
  memcpy(&flags, g_guest + 68, 8);
  check(!at.err && flags == 8, "getattrlistat reports the mark");
  close(dfd);

  Sys lr = call(B_flistxattr, (uint64_t)ro, guest_at(2048), 256, 0);
  check(!lr.err && lr.v0 == 0, "purgeable xattr hidden from flistxattr");
  const char* gclone = "/private/var/pg/clone";
  Sys cr = call(B_clonefileat, (uint64_t)darwin::AT_FDCWD_, put_guest(512, gfile, strlen(gfile) + 1),
                   (uint64_t)darwin::AT_FDCWD_, put_guest(768, gclone, strlen(gclone) + 1), 0);
  check(!cr.err && ext_flags(-1, gclone) == 0, "clonefile does not inherit EF_IS_PURGEABLE");
  unlink((std::string(root) + gclone).c_str());

  uint64_t ext_set[6] = {0x10405ull}, bad_mark = 0x205ull, clear = 0;
  check(!ffsctl_call(ro, 0xc0304a6fu, ext_set).err && !ffsctl_call(ro, 0x40084a47u, &pflags).err && pflags == 0x10405ull,
        "0xc0304a6f sets non-fault flags");
  check(ffsctl_call(ro, 0xc0084a44u, &bad_mark).err == darwin::EINVAL_, "missing mark bit fails EINVAL");
  check(!ffsctl_call(ro, 0xc0084a44u, &clear).err && ext_flags(ro, nullptr) == 0, "0xc0084a44(0) clears non-fault");

  uint64_t special[3] = {0x10205, 0, 0};
  check(ffsctl_call(ro, 0xc0184a4fu, special).err == darwin::EPERM_,
        "sync-root request requires entitlement even for ordinary marks");

  // 3. Fault-purgeable: entitlement enforcement, CHECK_GEN, urgency update, no resurrection.
  uint64_t ev_args[3] = {0x10104ull | 0x800ull | (5ull << 28), 0x123456ull, 0}, fault_only = 0x10104ull;
  check(ffsctl_call(ro, 0xc0184a4fu, ev_args).err == darwin::EPERM_ &&
            ffsctl_call(ro, 0xc0084a44u, &fault_only).err == darwin::EPERM_,
        "unprivileged fault-purgeable denied EPERM");

  strcpy(g_exe_path, "/usr/libexec/fileproviderd");

  uint64_t no_purge[4]{};
  check(call(B_ffsctl, ro, 0xc0204a5fu, put_guest(2560, no_purge, 32)).err == darwin::ENOTSUP_ &&
        call(B_fsctl, put_text(guest_at(4096), gfile), 0xc0204a5fu, guest_at(2560)).err == darwin::ENOTSUP_,
        "single file purge requires opt-in");
  check(!ffsctl_call(ro, 0xc0184a4fu, ev_args).err && !ffsctl_call(ro, 0x40304a6du, ext).err &&
        ext[3] != 0, "first fault mark creates and binds a generation");
  uint64_t gen = ext[3];
  uint64_t bad_gen[3] = {ev_args[0] | ((gen + 1) << 32) | 0x20000ull, ev_args[1], 0};
  uint64_t ok_gen[3] = {ev_args[0] | (gen << 32) | 0x20000ull, ev_args[1], 0};
  check(ffsctl_call(ro, 0xc0184a4fu, bad_gen).err == darwin::EBUSY_ && !ffsctl_call(ro, 0xc0184a4fu, ok_gen).err,
        "CHECK_GEN rejects mismatch EBUSY and accepts match");
  check((ext_flags(ro, nullptr) & 0x8ull) && !ffsctl_call(ro, 0x40304a6du, ext).err &&
            (ext[0] & 0x100ull) && ext[2] != 0 && ext[3] == gen && ext[4] == 0x123456ull,
        "0x40304a6d reports flags, pristine_ns, gen, syncroot");
  uint64_t orig_ns = ext[2];
  check(!ffsctl_call(ro, 0x40104a7bu, pinfo).err && ((pinfo[0] >> 48) & 0xffu) == (1u | (5u << 2)) && pinfo[1] == orig_ns,
        "0x40104a7b reports residency and pristine_ns");

  uint64_t upd[3] = {0x10104ull | 0x400ull | 0x400000ull, 0, 0};
  check(!ffsctl_call(ro, 0xc0184a4fu, upd).err && !ffsctl_call(ro, 0x40304a6du, ext).err &&
            (ext[0] & 0x8e00ull) == 0x400ull && ext[2] == orig_ns && ext[4] == 0x123456ull,
        "0x400000 update preserves pristine_ns and syncroot");

  for (uint32_t req : {0xc0084a44u, 0xc0304a6fu, 0xc0184a4fu}) {
    uint64_t args[6] = {0x400000ull | 0x10000ull | 0x800ull | (3ull << 28), 77};
    check(!ffsctl_call(ro, req, args).err && !ffsctl_call(ro, 0x40304a6du, ext).err &&
          ext[0] == 0x10904ull && ext[2] == orig_ns && ext[3] == gen && ext[4] == 0x123456ull &&
          !ffsctl_call(ro, 0x40104a7bu, pinfo).err && (pinfo[0] >> 48) == (1u | (5u << 2)),
          "urgency alone preserves fault, generation, root, residency and time");
  }

  strcpy(g_exe_path, "/usr/libexec/falseent"); clear = 0;
  check(ffsctl_call(ro, 0xc0084a44u, &clear).err == darwin::EPERM_, "unpriv clear of fault-purgeable denied EPERM");
  strcpy(g_exe_path, "/usr/libexec/fileproviderd"); clear = 0;
  check(!ffsctl_call(ro, 0xc0084a44u, &clear).err && ext_flags(ro, nullptr) == 0 &&
            ffsctl_call(ro, 0xc0184a4fu, upd).err == darwin::ENOTSUP_,
        "entitled clear works and blocks 0x400000 resurrection");


  struct stat st{};
  fstat(ro, &st);
  watched = st.st_ino;
  strcpy(g_exe_path, "/usr/libexec/resolver");
  void* map = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
  if (map == MAP_FAILED) fatal("mmap");
  auto* bytes = static_cast<volatile char*>(map);
  bytes[0] = 'M';
  strcpy(g_exe_path, "/usr/libexec/falseent");
  uint32_t attrs[6] = {5, 0x80000u}, dirty = 0;
  Sys sampled = call(B_fgetattrlist, ro, put_guest(0, attrs, sizeof attrs), guest_at(64), 16, 0);
  memcpy(&dirty, g_guest + 68, 4);
  bytes[1] = 'N';
  strcpy(g_exe_path, "/usr/libexec/resolver");
  uint64_t stale[3] = {ev_args[0] | (uint64_t(dirty) << 32) | 0x20000ull, ev_args[1], 0};
  check(!sampled.err && dirty && ffsctl_call(ro, 0xc0184a4fu, stale).err == darwin::EBUSY_,
        "CHECK_GEN rejects an ordinary sample between two stores");
  flushes = 0;
  check(!ffsctl_call(ro, 0xc0184a4fu, ev_args).err && flushes > 0 && ext_flags(ro, nullptr) == 8,
        "resolver marks an already dirty mapping after writeback");
  check(!ffsctl_call(ro, 0x40304a6du, ext).err && ext[3], "read current generation");
  uint64_t current[3] = {ev_args[0] | (ext[3] << 32) | 0x20000ull, ev_args[1], 0};
  bytes[1] = 'Y';
  check(ffsctl_call(ro, 0xc0184a4fu, current).err == darwin::EBUSY_,
        "same generation cannot hide dirty contents");
  check(!ext_flags(ro, nullptr) && !ffsctl_call(ro, 0x40084a47u, &pflags).err && !pflags,
        "second mmap write invalidates mark");
  munmap(map, 4096);
  check(ffsctl_call(ro, 0xc0184a4fu, ok_gen).err == darwin::EBUSY_, "stale CHECK_GEN fails");
  // A writer changes the file between the two stats after writeback.
  lag = 1;
  stage = 1;
  std::thread writer([&] {
    while (stage < 3) sched_yield();
    if (stage == 3 && pwrite(rw, "X", 1, 0) != 1) fatal("pwrite");
    stage = 4;
  });
  Sys race = ffsctl_call(ro, 0xc0184a4fu, ev_args);
  bool wrote = stage == 4;
  stage = 5;
  writer.join();
  check(wrote && race.err == darwin::EBUSY_, "recheck under lock after concurrent write");
  std::atomic<bool> stop{false};
  std::atomic<int> writes{0};
  std::thread busy([&] {
    while (!stop) {
      if (pwrite(rw, "B", 1, 0) != 1) fatal("busy writer");
      ++writes;
    }
  });
  while (!writes) sched_yield();
  Sys during = ffsctl_call(ro, 0xc0184a4fu, ev_args);
  stop = true;
  busy.join();
  check(during.err == darwin::EBUSY_, "cannot mark during continuous writes");
  close(rw);
  check(!ffsctl_call(ro, 0xc0184a4fu, ev_args).err, "mark after writer exits");
  struct { int64_t sec; int32_t usec, pad; } tv[2] = {{946684800, 0, 0}, {946684800, 0, 0}};
  auto restore = [&] {
    return call(B_utimes, put_text(guest_at(4096), gfile), put_guest(2560, tv, sizeof tv)).err;
  };
  for (bool info : {false, true}) {
    timestamp = 1;
    int err = -1;
    std::thread change([&] { err = restore(); });
    for (int i = 0; i < 1000 && timestamp == 1; ++i) usleep(1000);
    const bool reached = timestamp == 2;
    timestamp = 3;
    const bool marked = info ? (!ffsctl_call(ro, 0x40104a7bu, pinfo).err && pinfo[0] && pinfo[1])
                             : ext_flags(ro, nullptr) == 8;
    change.join();
    check(reached && !err && marked, info ? "residency survives a concurrent leased time change"
                                         : "EXT_FLAGS survives a concurrent leased time change");
    ++tv[1].sec;
  }
  check(!restore() && ext_flags(ro, nullptr) == 8, "time-only change preserves fault mark");
  check(!ffsctl_call(ro, 0xc0184a4fu, ev_args).err, "mark with fixed timestamp");
  rw = open(hfile.c_str(), O_WRONLY);
  check(pwrite(rw, "Z", 1, 0) == 1, "same length edit");
  close(rw);
  check(!restore() && !ext_flags(ro, nullptr) && !ffsctl_call(ro, 0x40084a47u, &pflags).err &&
        !pflags, "restoring mtime cannot hide same length edit");
  // 5. Directory target, non-Data volume, and g_ios_write_gen=false passthrough.
  mk("/private/var/pg/pkg");
  int pfd = open((std::string(root) + "/private/var/pg/pkg").c_str(), O_RDONLY | O_DIRECTORY);
  clear = 0;
  check(pfd >= 0 && !ffsctl_call(pfd, 0xc0184a4fu, ev_args).err && (ext_flags(pfd, nullptr) & 0x8ull) &&
            !ffsctl_call(pfd, 0xc0084a44u, &clear).err && ext_flags(pfd, nullptr) == 0,
        "directory fault-purgeable set and clear");
  close(pfd);
  int sfd = open((std::string(root) + "/System").c_str(), O_RDONLY | O_DIRECTORY);
  check(sfd >= 0 && ffsctl_call(sfd, 0xc0184a4fu, ev_args).err == darwin::ENOTSUP_, "non-Data volume fails ENOTSUP");
  close(sfd);

  darwin::g_ios_write_gen = false;
  Sys unhandled{};
  check(!apfs_fsctl(ro, 0, 0x40084a47u, reinterpret_cast<uint64_t>(&pflags), 0, &unhandled) && ext_flags(ro, nullptr) == 0,
        "g_ios_write_gen=false leaves fsctl unhandled and ext_flags 0");

  close(ro);
  return finish();
}
