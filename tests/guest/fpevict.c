// SPDX-License-Identifier: GPL-3.0-or-later
// Evict only unmodified, unpinned test data, then download it again.
// Use a disposable, offline Data volume. Run --cold, then --on, then --off.
// Install the same binary as fpevict-prov with the dataless-manipulation entitlement.

#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

// Raw commands and record offsets match the guest FileProvider calls.
#ifndef SF_DATALESS
#define SF_DATALESS 0x40000000u
#endif
#ifndef UF_COMPRESSED
#define UF_COMPRESSED 0x00000020u
#endif
#ifndef SYS_ffsctl
#define SYS_ffsctl 245
#endif

#ifndef XATTR_SHOWCOMPRESSION
#define XATTR_SHOWCOMPRESSION 0x20
#endif
#ifndef O_EVTONLY
#define O_EVTONLY 0x8000
#endif
#ifndef SYS_openbyid_np
#define SYS_openbyid_np 479
#endif
#define FAULT_MAGIC 0x636d7066u
#ifndef F_MOVEDATAEXTENTS
#define F_MOVEDATAEXTENTS 69
#endif
#define FPFS_UNSET_DATALESS 0x80044a7aul
#define FPFS_PURGE_SINGLE   0xc0204a5ful
#ifndef FSOPT_PACK_INVAL_ATTRS
#define FSOPT_PACK_INVAL_ATTRS 0x8
#endif
#ifndef FSOPT_ATTR_CMN_EXTENDED
#define FSOPT_ATTR_CMN_EXTENDED 0x20
#endif
#ifndef ATTR_CMNEXT_EXT_FLAGS
#define ATTR_CMNEXT_EXT_FLAGS 0x00000200u
#endif
#ifndef EF_IS_PURGEABLE
#define EF_IS_PURGEABLE 0x00000008ull
#endif
#define APFS_MARK_PURGEABLE_CTL      0xc0084a44ul
#define APFS_GET_PURGEABLE_FLAGS     0x40084a47ul
#define APFS_SET_EVICTABLE_CTL       0xc0184a4ful
#define APFS_GET_PRISTINE_INFO       0x40104a7bul

#define CHECK(cond, fmt, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: " fmt " (errno=%d %s)\n", __LINE__, ##__VA_ARGS__, errno, strerror(errno)); \
    exit(1); \
  } \
} while (0)

extern char** environ;

#define LAB "/private/var/tmp/fpevict-lab"
static char g_self_bin[1024], g_prov_bin[1024];

static void init_helpers(const char* argv0) {
  char path[1024];
  uint32_t size = sizeof path;
  if (_NSGetExecutablePath(path, &size) != 0) {
    CHECK(argv0 && strlen(argv0) < sizeof path, "executable path");
    strcpy(path, argv0);
  }
  char* slash = strrchr(path, '/');
  if (slash) *slash = 0;
  const char* dir = slash ? path : ".";
  if (access(dir, X_OK) < 0) dir = "/usr/lib";
  CHECK(strlen(dir) + 32 < sizeof path, "helper path too long");
  snprintf(g_self_bin, sizeof g_self_bin, "%s/fpevict", dir);
  snprintf(g_prov_bin, sizeof g_prov_bin, "%s/fpevict-prov", dir);
}

// Create a fresh private directory. Only a later phase can reopen our fixture.
static void lab(int create) {
  if (create) CHECK(mkdir(LAB, 0700) == 0, "fresh " LAB);
  struct stat st;
  CHECK(lstat(LAB, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 077) &&
        st.st_uid == geteuid(), "private lab directory");
  int fd = open(LAB "/owner", O_NOFOLLOW | (create ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY), 0600);
  CHECK(fd >= 0, "lab owner");
  const char cookie[] = "fpevict:1";
  char buf[sizeof cookie + 1];
  if (create) {
    CHECK(write(fd, cookie, sizeof cookie) == sizeof cookie, "write lab marker");
  } else {
    CHECK(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
          st.st_uid == geteuid() && read(fd, buf, sizeof buf) == sizeof cookie &&
          memcmp(buf, cookie, sizeof cookie) == 0, "wrong lab marker");
  }
  CHECK(close(fd) == 0, "close lab marker");
}

static void finish_lab(void) {
  CHECK(unlink(LAB "/owner") == 0 && rmdir(LAB) == 0, "remove lab");
}

static void check_switch(int enabled) {
  struct stat st;
  int rc = stat("/private/var/idroid/fpfs", &st);
  CHECK(enabled ? rc == 0 : (rc < 0 && errno == ENOENT), "unexpected fpfs switch");
}

static int replace_record(const char* path, int fd, uint32_t magic, uint64_t size, uint8_t tag, int options) {
  uint8_t hdr[36];
  memset(hdr, 0, sizeof hdr);
  uint32_t type = 0x80000001u, ver = 2u;
  memcpy(hdr + 0, &magic, 4);
  memcpy(hdr + 4, &type, 4);
  memcpy(hdr + 8, &size, 8);
  memcpy(hdr + 16, &ver, 4);
  memset(hdr + 20, tag, 16);
  return path ? setxattr(path, "com.apple.decmpfs", hdr, sizeof hdr, 0, options)
              : fsetxattr(fd, "com.apple.decmpfs", hdr, sizeof hdr, 0, options);
}

static uint64_t get_ext_flags(int fd) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS;
  al.forkattr = ATTR_CMNEXT_EXT_FLAGS;
  struct __attribute__((packed)) {
    uint32_t len;
    attribute_set_t ret;
    uint64_t ext_flags;
  } buf;
  memset(&buf, 0, sizeof buf);
  CHECK(fgetattrlist(fd, &al, &buf, sizeof buf, FSOPT_ATTR_CMN_EXTENDED | FSOPT_PACK_INVAL_ATTRS) == 0,
        "read residency flags");
  CHECK(buf.ret.forkattr & ATTR_CMNEXT_EXT_FLAGS, "missing residency flags");
  return buf.ext_flags;
}

static int unset_dataless(int fd) {
  uint32_t zero = 0;
  return (int)syscall(SYS_ffsctl, fd, FPFS_UNSET_DATALESS, &zero, 0);
}

static int open_by_id_flags(const char* path, int oflags) {
  struct stat st;
  CHECK(stat(path, &st) == 0, "stat for openbyid %s", path);
  struct statfs sfs;
  CHECK(statfs(path, &sfs) == 0, "statfs for openbyid %s", path);
  uint64_t objid = st.st_ino;
  return (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &objid, oflags);
}

static void make_pattern_file(const char* path, size_t len, uint8_t pat) {
  CHECK(unlink(path) == 0 || errno == ENOENT, "remove previous fixture");
  int fd = open(path, O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(fd >= 0, "create pattern file %s", path);
  if (len > 0) {
    uint8_t* buf = (uint8_t*)malloc(len);
    CHECK(buf != NULL, "malloc %zu", len);
    for (size_t i = 0; i < len; ++i) buf[i] = (uint8_t)(pat ^ (uint8_t)(i & 0xff));
    size_t off = 0;
    while (off < len) {
      ssize_t w = write(fd, buf + off, len - off);
      CHECK(w > 0, "write pattern file %s", path);
      off += (size_t)w;
    }
    free(buf);
  }
  close(fd);
}

static void check_pattern_buf(const uint8_t* buf, size_t len, uint8_t pat, const char* what) {
  for (size_t i = 0; i < len; ++i) {
    uint8_t want = (uint8_t)(pat ^ (uint8_t)(i & 0xff));
    CHECK(buf[i] == want, "%s mismatch at %zu (got %#x want %#x)", what, i, buf[i], want);
  }
}

static int run_helper(const char* bin, const char* mode, const char* arg1, const char* arg2) {
  char* argv[5] = { (char*)bin, (char*)mode, (char*)arg1, (char*)arg2, NULL };
  pid_t pid = -1;
  int rc = posix_spawn(&pid, bin, NULL, NULL, argv, environ);
  if (rc != 0) {
    errno = rc;
    return -1;
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return -1;
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void check_whole(const char* path, size_t len, uint8_t pat, const char* what) {
  struct stat st;
  int fd = open(path, O_RDONLY | O_NOFOLLOW);
  CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == len &&
        !(st.st_flags & SF_DATALESS), "%s size and flags", what);
  uint8_t buf[16384];
  size_t seen = 0;
  for (;;) {
    ssize_t n = read(fd, buf, sizeof buf);
    CHECK(n >= 0, "%s read", what);
    if (!n) break;
    for (ssize_t i = 0; i < n; ++i, ++seen)
      CHECK(buf[i] == (uint8_t)(pat ^ seen), "%s mismatch at %zu", what, seen);
  }
  CHECK(seen == len, "%s read %zu of %zu", what, seen, len);
  close(fd);
}

static int prov_dl_complete_mode(const char* file, const char* src_full) {
  int dst = open_by_id_flags(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
  CHECK(dst >= 0, "prov-dl-complete openbyid_np dst");
  struct stat dst_st;
  CHECK(fstat(dst, &dst_st) == 0, "prov-dl-complete fstat dst");
  CHECK((dst_st.st_flags & SF_DATALESS) != 0, "prov-dl-complete dst must start SF_DATALESS");
  CHECK(ftruncate(dst, 0) == 0, "prov-dl-complete ftruncate(0)");
  uint64_t expected_size = 0;
  if (src_full && src_full[0]) {
    int src = open(src_full, O_RDONLY);
    CHECK(src >= 0, "prov-dl-complete open src");
    struct stat src_st;
    CHECK(fstat(src, &src_st) == 0, "prov-dl-complete fstat src");
    expected_size = (uint64_t)src_st.st_size;
    if (expected_size > 0) {
      CHECK(fcntl(src, F_MOVEDATAEXTENTS, dst) == 0, "prov-dl-complete F_MOVEDATAEXTENTS");
    }
    close(src);
  }
  CHECK(unset_dataless(dst) == 0, "prov-dl-complete 0x80044a7a");
  // The provider asks to remove the same record a second time.
  errno = 0;
  CHECK(fremovexattr(dst, "com.apple.decmpfs", XATTR_SHOWCOMPRESSION) < 0 && errno == ENOATTR,
        "prov-dl-complete fremovexattr after 0x80044a7a expects ENOATTR");
  // Nothing to purge into: no record was written for the contents that are there now.
  uint8_t purge_buf[32];
  memset(purge_buf, 0, sizeof purge_buf);
  errno = 0;
  CHECK(syscall(SYS_ffsctl, dst, FPFS_PURGE_SINGLE, purge_buf, 0) < 0 && errno == ENOTSUP,
        "prov-dl-complete 0xc0204a5f without a record expects ENOTSUP");
  // Recording metadata must leave downloaded contents available.
  CHECK(replace_record(NULL, dst, FAULT_MAGIC, expected_size, 0x61, 0) == 0,
        "prov-dl-complete _fpfs_set_evictable fsetxattr(options=0) succeeds");
  CHECK(fstat(dst, &dst_st) == 0, "prov-dl-complete fstat after clear");
  CHECK((dst_st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0,
        "prov-dl-complete flags must stay clear (got %#x)", dst_st.st_flags);
  CHECK((uint64_t)dst_st.st_size == expected_size, "prov-dl-complete size %lld != %llu",
        (long long)dst_st.st_size, (unsigned long long)expected_size);
  close(dst);
  return 0;
}

// _fpfs_evict on a file: record, purge, the same record as a placeholder's. `how`: "ok", an errno
// the purge must fail with, or "write" to change the file in between.
static uint64_t prov_count(int fd) {
  uint64_t f[5] = { 1 };
  CHECK(syscall(SYS_ffsctl, fd, 0xc0284a20u, f, 0) == 0, "prov-count errno %d", errno);
  return f[4];
}

static void prov_mark_evictable(int fd, uint64_t gen) {
  uint64_t args[3] = {
    0x10104ull | 0x800ull | (5ull << 28) | (gen << 32) | 0x20000ull,
    0x777ull,
    0
  };
  CHECK(syscall(SYS_ffsctl, fd, APFS_SET_EVICTABLE_CTL, args, 0) == 0,
        "prov_mark_evictable errno %d", errno);
}

static int prov_dl_evict_mode(const char* file, const char* how) {
  int fd = open(file, strcmp(how, "ro") ? O_RDWR : O_RDONLY);
  struct stat before, st;
  CHECK(fd >= 0 && fstat(fd, &before) == 0, "prov-dl-evict open errno %d", errno);
  uint64_t gen = 0;
  if (strcmp(how, "unasked") != 0) {
    gen = prov_count(fd);
    CHECK(gen != 0, "prov-dl-evict count");
  }
  const int should_mark = strcmp(how, "unasked") != 0 && strcmp(how, "unmarked") != 0;
  if (should_mark) {
    prov_mark_evictable(fd, gen);
    CHECK(get_ext_flags(fd) & EF_IS_PURGEABLE, "residency missing before eviction");
  }

  uint8_t rec[36];
  uint32_t head[2] = { FAULT_MAGIC, 0x80000001u }, flags = 6;
  uint64_t size = (uint64_t)before.st_size;
  memcpy(rec, head, 8);
  memcpy(rec + 8, &size, 8);
  memcpy(rec + 16, &flags, 4);
  memset(rec + 20, 0x71, 16);

  int want = 0;
  if (!strcmp(how, "unasked") || !strcmp(how, "unmarked")) {
    CHECK(fsetxattr(fd, "com.apple.decmpfs", rec, sizeof rec, 0, 0) == 0, "prov-dl-evict record");
    want = EBUSY;
  } else if (!strcmp(how, "pinned")) {
    // Stage record first, then pin (Keep Downloaded ON -> 0xc0084a44(0)), which discards the
    // staged purge record so the subsequent purge returns ENOTSUP while preserving contents.
    CHECK(fsetxattr(fd, "com.apple.decmpfs", rec, sizeof rec, 0, 0) == 0, "prov-dl-evict record");
    uint64_t zero = 0;
    CHECK(syscall(SYS_ffsctl, fd, APFS_MARK_PURGEABLE_CTL, &zero, 0) == 0, "prov-dl-evict pin");
    want = ENOTSUP;
  } else if (!strcmp(how, "pinned-late")) {
    // Pin first, then a queued eviction stages its record after pinning.
    uint64_t zero = 0;
    CHECK(syscall(SYS_ffsctl, fd, APFS_MARK_PURGEABLE_CTL, &zero, 0) == 0, "prov-dl-evict pin-late");
    CHECK(fsetxattr(fd, "com.apple.decmpfs", rec, sizeof rec, 0, 0) == 0, "prov-dl-evict record late");
    want = EBUSY;
  } else if (!strcmp(how, "pinned-xattr")) {
    // Pinned xattr set before fileproviderd clears purgeable state.
    CHECK(fsetxattr(fd, "com.apple.fileprovider.pinned#PX", "1", 1, 0, 0) == 0, "prov-dl-evict pinned xattr");
    CHECK(fsetxattr(fd, "com.apple.decmpfs", rec, sizeof rec, 0, 0) == 0, "prov-dl-evict record xattr");
    want = EBUSY;
  } else if (!strcmp(how, "edit-queried")) {
    // Local edit followed by an entitled generation query (sets kSeenKey for new gen,
    // but new gen was never marked evictable!).
    usleep(30000);
    CHECK(pwrite(fd, "edited!", 7, 0) == 7, "prov-dl-evict edit");
    uint64_t gen2 = prov_count(fd);
    CHECK(gen2 != 0 && gen2 != gen, "prov-dl-evict edit gen");
    CHECK(fsetxattr(fd, "com.apple.decmpfs", rec, sizeof rec, 0, 0) == 0, "prov-dl-evict edit record");
    want = EBUSY;
  } else {
    CHECK(fsetxattr(fd, "com.apple.decmpfs", rec, sizeof rec, 0, 0) == 0, "prov-dl-evict record");
    want = atoi(how);
    if (!strcmp(how, "write")) {
      usleep(30000);
      CHECK(pwrite(fd, "changed", 7, 0) == 7, "prov-dl-evict write");
      want = EBUSY;
    }
  }
  union { uint8_t raw[32]; uint64_t q[4]; } arg;
  memset(&arg, 0, sizeof arg);
  errno = 0;
  int rc = (int)syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, &arg, 0);
  if (want) {
    CHECK(rc < 0 && errno == want, "prov-dl-evict %s: rc %d errno %d", how, rc, errno);
    CHECK(fstat(fd, &st) == 0 && !(st.st_flags & SF_DATALESS) && st.st_size == before.st_size, "prov-dl-evict kept");
    if (!strcmp(how, "pinned") || !strcmp(how, "pinned-late") || !strcmp(how, "pinned-xattr")) {
      uint8_t sample[64];
      size_t want_n = before.st_size < (off_t)sizeof sample ? (size_t)before.st_size : sizeof sample;
      if (want_n > 0) {
        CHECK(pread(fd, sample, want_n, 0) == (ssize_t)want_n, "prov-dl-evict %s read", how);
        for (size_t k = 0; k < want_n; ++k)
          CHECK(sample[k] == (uint8_t)(0x5a ^ k), "prov-dl-evict %s byte %zu corrupted", how, k);
      }
    }
    if (!strcmp(how, "pinned-xattr")) {
      CHECK(fremovexattr(fd, "com.apple.fileprovider.pinned#PX", 0) == 0, "clear test pin");
    }
    if (!strcmp(how, "edit-queried")) {
      char edit[7];
      CHECK(pread(fd, edit, sizeof edit, 0) == sizeof edit && !memcmp(edit, "edited!", 7), "edit was lost");
    }
    close(fd);
    return 0;
  }
  CHECK(rc == 0, "prov-dl-evict purge errno %d", errno);
  CHECK(arg.q[3] != 0 || before.st_size == 0, "purge freed space");
  CHECK(!(get_ext_flags(fd) & EF_IS_PURGEABLE), "purged file still evictable");
  uint64_t pflags = 1, pinfo[2] = {1, 1};
  CHECK(syscall(SYS_ffsctl, fd, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0,
        "purgeable metadata survived purge");
  CHECK(syscall(SYS_ffsctl, fd, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0 && pinfo[0] == 0,
        "pristine data survived purge");
  uint64_t retry[3] = {0x10904ull, 0, 0};
  CHECK(syscall(SYS_ffsctl, fd, APFS_SET_EVICTABLE_CTL, retry, 0) < 0 && errno == ENOTSUP,
        "marked a placeholder evictable");
  CHECK(fstat(fd, &st) == 0 && st.st_dev == before.st_dev && st.st_ino == before.st_ino,
        "purge changed inode");
  char byte;
  CHECK(pread(fd, &byte, 1, 0) < 0 && errno == EAGAIN, "read through old descriptor after purge");
  CHECK(fstat(fd, &st) == 0 && (st.st_flags & SF_DATALESS) && st.st_size == before.st_size, "prov-dl-evict dataless");
  CHECK(st.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec && st.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec,
        "prov-dl-evict mtime");
  if (strcmp(how, "ro")) {
    // The record once more, as metadata: another flags word is taken, another record is not.
    struct { uint64_t address, length; } in = { (uint64_t)rec, sizeof rec };
    flags = 2;
    memcpy(rec + 16, &flags, 4);
    CHECK(syscall(SYS_ffsctl, fd, 0x80104a39u, &in, 0) == 0, "prov-dl-evict metadata errno %d", errno);
    rec[24] ^= 1;
    errno = 0;
    CHECK(syscall(SYS_ffsctl, fd, 0x80104a39u, &in, 0) < 0 && errno == EBUSY, "prov-dl-evict other record");
    CHECK(fstat(fd, &st) == 0 && (st.st_flags & SF_DATALESS) && st.st_size == before.st_size, "prov-dl-evict after metadata");
  }
  close(fd);
  return 0;
}

// Concurrent same-size pwrite versus utimes/setattrlist restoring an older mtime must never
// leave a local edit evictable or invisible to generation queries.
struct TimeRaceArgs {
  int rw_fd;
  int delay_us;
  uint8_t mark[8];
  _Atomic int go;
  int write_ok;
};

static void* time_race_writer(void* arg) {
  struct TimeRaceArgs* a = (struct TimeRaceArgs*)arg;
  while (!atomic_load_explicit(&a->go, memory_order_acquire)) {}
  if (a->delay_us > 0) usleep((useconds_t)a->delay_us);
  a->write_ok = (pwrite(a->rw_fd, a->mark, sizeof a->mark, 0) == (ssize_t)sizeof a->mark);
  return NULL;
}

static int prov_dl_time_race_mode(const char* file) {
  for (int use_sal = 0; use_sal < 2; ++use_sal) {
    for (int iter = 0; iter < 8; ++iter) {
      int ro = open(file, O_RDONLY);
      CHECK(ro >= 0, "time-race open ro");
      uint64_t gen1 = prov_count(ro);
      CHECK(gen1 != 0, "time-race gen1");
      prov_mark_evictable(ro, gen1);
      struct stat before;
      CHECK(fstat(ro, &before) == 0, "time-race stat before");

      int rw = open(file, O_RDWR);
      CHECK(rw >= 0, "time-race open rw");
      struct TimeRaceArgs ta;
      memset(&ta, 0, sizeof ta);
      ta.rw_fd = rw;
      ta.delay_us = (iter % 4) * 15;
      snprintf((char*)ta.mark, sizeof ta.mark, "ED%d%d%03d", use_sal, iter, iter * 7);
      atomic_init(&ta.go, 0);

      pthread_t th;
      CHECK(pthread_create(&th, NULL, time_race_writer, &ta) == 0, "time-race pthread_create");
      atomic_store_explicit(&ta.go, 1, memory_order_release);
      if (use_sal) {
        struct attrlist al;
        memset(&al, 0, sizeof al);
        al.bitmapcount = ATTR_BIT_MAP_COUNT;
        al.commonattr = ATTR_CMN_MODTIME;
        struct timespec mts = before.st_mtimespec;
        CHECK(setattrlist(file, &al, &mts, sizeof mts, 0) == 0, "time-race setattrlist");
      } else {
        struct timeval tv[2] = {
          { before.st_atimespec.tv_sec, (suseconds_t)(before.st_atimespec.tv_nsec / 1000) },
          { before.st_mtimespec.tv_sec, (suseconds_t)(before.st_mtimespec.tv_nsec / 1000) }
        };
        CHECK(utimes(file, tv) == 0, "time-race utimes");
      }
      CHECK(pthread_join(th, NULL) == 0, "time-race pthread_join");
      CHECK(ta.write_ok == 1, "time-race pwrite");
      close(rw);

      // Generation must have advanced, purgeability must be cleared, and eviction must fail EBUSY.
      uint64_t gen2 = prov_count(ro);
      CHECK(gen2 != 0 && gen2 != gen1, "time-race %s iter %d gen unchanged (%llu)",
            use_sal ? "setattrlist" : "utimes", iter, (unsigned long long)gen1);
      CHECK((get_ext_flags(ro) & EF_IS_PURGEABLE) == 0,
            "time-race %s iter %d still purgeable", use_sal ? "setattrlist" : "utimes", iter);

      CHECK(replace_record(NULL, ro, FAULT_MAGIC, (uint64_t)before.st_size, 0x71, 0) == 0,
            "time-race stage record");
      uint8_t arg[32] = { 0 };
      errno = 0;
      CHECK(syscall(SYS_ffsctl, ro, FPFS_PURGE_SINGLE, arg, 0) < 0 && errno == EBUSY,
            "time-race %s iter %d purge should fail EBUSY (errno %d)",
            use_sal ? "setattrlist" : "utimes", iter, errno);

      struct stat after;
      uint8_t head[8];
      CHECK(fstat(ro, &after) == 0 && !(after.st_flags & SF_DATALESS) && after.st_size == before.st_size,
            "time-race kept materialized");
      CHECK(pread(ro, head, sizeof head, 0) == (ssize_t)sizeof head && memcmp(head, ta.mark, sizeof head) == 0,
            "time-race local edit preserved");
      close(ro);
    }
  }
  return 0;
}

// Concurrent pinned#PX (both path setxattr and fd fsetxattr) versus purge_file must serialize
// cleanly: eviction may never succeed after pin observed a materialized file.
struct PinRaceArgs {
  const char* path;
  int use_fd;
  int delay_us;
  _Atomic int go;
  int pin_rc;
  int pin_err;
  uint32_t flags_after_pin;
};

static void* pin_race_setter(void* arg) {
  struct PinRaceArgs* a = (struct PinRaceArgs*)arg;
  while (!atomic_load_explicit(&a->go, memory_order_acquire)) {}
  if (a->delay_us > 0) usleep((useconds_t)a->delay_us);
  if (a->use_fd) {
    int pfd = open(a->path, O_EVTONLY);
    if (pfd < 0) pfd = open(a->path, O_RDONLY);
    if (pfd < 0) {
      a->pin_rc = -1;
      a->pin_err = errno;
      return NULL;
    }
    a->pin_rc = fsetxattr(pfd, "com.apple.fileprovider.pinned#PX", "1", 1, 0, 0);
    a->pin_err = a->pin_rc < 0 ? errno : 0;
    struct stat st;
    CHECK(fstat(pfd, &st) == 0, "stat after pin");
    a->flags_after_pin = st.st_flags;
    close(pfd);
  } else {
    a->pin_rc = setxattr(a->path, "com.apple.fileprovider.pinned#PX", "1", 1, 0, 0);
    a->pin_err = a->pin_rc < 0 ? errno : 0;
    struct stat st;
    CHECK(stat(a->path, &st) == 0, "stat after path pin");
    a->flags_after_pin = st.st_flags;
  }
  return NULL;
}

static int prov_dl_pin_race_mode(const char* file, const char* src_full) {
  for (int i = 0; i < 20; ++i) {
    removexattr(file, "com.apple.fileprovider.pinned#PX", 0);
    struct stat st;
    CHECK(stat(file, &st) == 0, "pin-race stat");
    if (st.st_flags & SF_DATALESS) {
      CHECK(prov_dl_complete_mode(file, src_full) == 0, "pin-race re-materialize");
      CHECK(stat(file, &st) == 0 && !(st.st_flags & SF_DATALESS), "pin-race materialized");
    }
    int fd = open(file, O_RDONLY);
    CHECK(fd >= 0, "pin-race open");
    uint64_t gen = prov_count(fd);
    CHECK(gen != 0, "pin-race gen");
    prov_mark_evictable(fd, gen);
    CHECK(replace_record(NULL, fd, FAULT_MAGIC, (uint64_t)st.st_size, 0x71, 0) == 0, "pin-race record");

    struct PinRaceArgs pa = { file, i & 1, (i % 5) * 15, 0, -1, 0, 0 };
    atomic_init(&pa.go, 0);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, pin_race_setter, &pa) == 0, "pin-race pthread_create");
    atomic_store_explicit(&pa.go, 1, memory_order_release);
    uint8_t parg[32] = { 0 };
    errno = 0;
    int prc = (int)syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, parg, 0);
    int perr = prc < 0 ? errno : 0;
    CHECK(pthread_join(th, NULL) == 0, "pin-race pthread_join");
    CHECK(pa.pin_rc == 0, "pin-race setxattr iter %d failed errno %d", i, pa.pin_err);

    char pv[8] = { 0 };
    ssize_t pn = fgetxattr(fd, "com.apple.fileprovider.pinned#PX", pv, sizeof pv, 0, 0);
    CHECK(pn == 1 && pv[0] == '1', "pin-race xattr present iter %d", i);
    struct stat after;
    CHECK(fstat(fd, &after) == 0, "pin-race fstat after");
    if (prc == 0) {
      // Eviction won: must already be dataless before setxattr returned.
      CHECK((after.st_flags & SF_DATALESS) != 0, "pin-race evicted must be dataless");
      CHECK((pa.flags_after_pin & SF_DATALESS) != 0,
            "pin-race iter %d: eviction succeeded after pin saw materialized file!", i);
    } else {
      // Pin won: purge failed EBUSY and local content is intact.
      CHECK(perr == EBUSY, "pin-race iter %d unexpected purge errno %d", i, perr);
      CHECK(!(after.st_flags & SF_DATALESS) && after.st_size == st.st_size, "pin-race kept local");
      CHECK(!(pa.flags_after_pin & SF_DATALESS), "pin-race flags_after_pin materialized");
      uint8_t sample[64];
      CHECK(pread(fd, sample, sizeof sample, 0) == (ssize_t)sizeof sample, "pin-race read kept");
      for (size_t k = 0; k < sizeof sample; ++k)
        CHECK(sample[k] == (uint8_t)(0x5a ^ k), "pin-race byte %zu corrupted", k);
    }
    close(fd);
  }
  removexattr(file, "com.apple.fileprovider.pinned#PX", 0);
  struct stat st;
  if (stat(file, &st) == 0 && (st.st_flags & SF_DATALESS))
    CHECK(prov_dl_complete_mode(file, src_full) == 0, "pin-race final restore");
  return 0;
}

// Writes through one dirty page of a mapping: each is seen, and none is lost to a purge.
static int prov_dl_evict_map_mode(const char* file) {
  int fd = open(file, O_RDWR);
  uint8_t* map = (uint8_t*)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(fd >= 0 && map != MAP_FAILED, "prov-dl-evict-map open");
  map[0] = 'a';
  uint64_t one = prov_count(fd);
  CHECK(prov_count(fd) == one, "prov-dl-evict-map: no write, same count");
  usleep(30000);
  map[0] = 'b';
  uint64_t two = prov_count(fd);
  CHECK(two != one, "second mapped write is counted");
  prov_mark_evictable(fd, two);
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8192, 0x71, 0) == 0, "prov-dl-evict-map record");
  usleep(30000);
  map[0] = 'c';
  munmap(map, 4096);
  uint8_t arg[32] = { 0 }, c = 0;
  errno = 0;
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0) < 0 && errno == EBUSY, "prov-dl-evict-map purge errno %d", errno);
  // Setting the time by hand does not hide the write.
  struct timeval tv[2] = { { 1700000000, 0 }, { 1700000000, 0 } };
  CHECK(futimes(fd, tv) == 0, "prov-dl-evict-map futimes");
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8192, 0x71, 0) == 0, "prov-dl-evict-map record again");
  errno = 0;
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0) < 0 && errno == EBUSY, "prov-dl-evict-map unasked errno %d", errno);
  CHECK(pread(fd, &c, 1, 0) == 1 && c == 'c', "prov-dl-evict-map: last write is there");
  // A reader in the way, then the same record again without it.
  uint64_t g3 = prov_count(fd);
  CHECK(g3 != 0, "prov-dl-evict-map third count");
  prov_mark_evictable(fd, g3);
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8192, 0x71, 0) == 0, "prov-dl-evict-map record third");
  int r = open(file, O_RDONLY);
  CHECK(r >= 0, "open competing reader");
  errno = 0;
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0) < 0 && errno == EBUSY, "prov-dl-evict-map reader");
  close(r);
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0) == 0, "prov-dl-evict-map second try errno %d", errno);
  close(fd);
  return 0;
}

// Removing the marker and purging must agree on which version they saw.
struct Removal {
  int fd;
  const char* path;
  int delay_us;
  _Atomic int go;
};

static void* remove_marker(void* ptr) {
  struct Removal* r = ptr;
  while (!atomic_load_explicit(&r->go, memory_order_acquire)) {}
  if (r->delay_us) usleep((useconds_t)r->delay_us);
  int rc = r->path ? removexattr(r->path, "com.apple.decmpfs", 0)
                   : fremovexattr(r->fd, "com.apple.decmpfs", 0);
  CHECK(rc < 0 && (errno == ENOATTR || errno == EBUSY), "marker removed before download");
  return NULL;
}

static int race_removal(const char* file, const char* src_full) {
  int purges = 0;
  for (int i = 0; i < 16; ++i) {
    int fd = open(file, O_RDONLY);
    CHECK(fd >= 0, "open for marker removal");
    uint64_t gen = prov_count(fd);
    CHECK(gen != 0, "generation before removal");
    prov_mark_evictable(fd, gen);
    CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8192, 0x71, 0) == 0, "record before removal");
    struct Removal r = { fd, (i & 1) ? file : NULL, (i % 4) * 20, 0 };
    atomic_init(&r.go, 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, remove_marker, &r) == 0, "spawn remover");
    atomic_store_explicit(&r.go, 1, memory_order_release);
    uint64_t arg[4] = {0};
    int rc = (int)syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0);
    int err = errno;
    CHECK(pthread_join(thread, NULL) == 0, "join remover");
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == 8192, "lost content or size after removal");
    if (rc == 0) {
      ++purges;
      char b;
      CHECK((st.st_flags & SF_DATALESS) && pread(fd, &b, 1, 0) < 0 && errno == EAGAIN,
            "purged data lost its marker");
      close(fd);
      CHECK(prov_dl_complete_mode(file, src_full) == 0, "refill after removal race");
    } else {
      CHECK(err == EBUSY && !(st.st_flags & SF_DATALESS), "unexpected purge result %d", err);
      close(fd);
    }
    check_whole(file, 8192, 0x5a, "removal race bytes");
  }
  CHECK(purges > 0, "marker race never evicted");
  return 0;
}

static int check_requests(const char* file) {
  uint64_t args[4] = {0};
  int fd = open(file, O_RDWR);
  CHECK(fd >= 0, "open for validation");
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, args, 0) < 0 && errno == ENOTSUP,
        "missing record");
  uint64_t gen = prov_count(fd);
  CHECK(gen != 0, "generation for validation");
  prov_mark_evictable(fd, gen);
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8191, 0x71, 0) < 0 && errno == ENOTSUP,
        "record for a different length");
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8192, 0x71, 0) == 0, "record for validation");
  args[0] = 1;
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, args, 0) < 0 && errno == EINVAL, "invalid flags");
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, NULL, 0) < 0 && errno == EFAULT, "missing arguments");
  close(fd);
  int dir = open(LAB, O_RDONLY | O_DIRECTORY);
  args[0] = 0;
  CHECK(dir >= 0 && syscall(SYS_ffsctl, dir, FPFS_PURGE_SINGLE, args, 0) < 0 && errno == ENOTSUP,
        "purge accepted a directory");
  close(dir);
  return 0;
}

// Leave a resident, eligible file and an evicted one for the disabled run.
static int stage_for_off(const char* file) {
  int fd = open(file, O_RDONLY);
  CHECK(fd >= 0, "open before disabled run");
  uint64_t gen = prov_count(fd);
  CHECK(gen != 0, "generation before disabled run");
  prov_mark_evictable(fd, gen);
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 8192, 0x71, 0) == 0, "stage before disabled run");
  CHECK(get_ext_flags(fd) & EF_IS_PURGEABLE, "mark before disabled run");
  close(fd);
  return 0;
}

static int check_disabled(const char* file, const char* src_full) {
  const char* paths[] = {file, src_full};
  for (int i = 0; i < 2; ++i) {
    int fd = open(paths[i], O_RDONLY | O_NOFOLLOW);
    struct stat before, after;
    CHECK(fd >= 0 && fstat(fd, &before) == 0 && S_ISREG(before.st_mode) && before.st_nlink == 1,
          "disabled fixture");
    uint64_t args[4] = {0};
    CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, args, 0) < 0 && errno == ENOTSUP,
          "purge while disabled");
    CHECK(fstat(fd, &after) == 0 && before.st_size == after.st_size &&
          ((before.st_flags ^ after.st_flags) & SF_DATALESS) == 0, "disabled purge changed file");
    close(fd);
  }
  return 0;
}

static void run_on(const char* ph, const char* src_full) {
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-inputs", ph, "") == 0, "request validation");
  check_whole(ph, 8192, 0x5a, "bytes after validation");
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-remove", ph, "") == 0, "marker removal and eviction");
  const char* link2 = LAB "/ready";
  char ebusy[8], emlink[8], b[64];
  snprintf(ebusy, sizeof ebusy, "%d", EBUSY);
  snprintf(emlink, sizeof emlink, "%d", EMLINK);
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "ok") == 0, "evict");
  int old = open(ph, O_RDONLY);
  errno = 0;
  CHECK(old >= 0 && read(old, b, sizeof b) < 0 && errno == EAGAIN, "evict: a reader gets EAGAIN, errno %d", errno);
  close(old);
  errno = 0;
  CHECK(open(ph, O_RDWR) < 0 && errno == EBUSY, "evict: no writer");
  CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "evict: download again");
  check_whole(ph, 8192, 0x5a, "evict: again");
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "ro") == 0, "evict through a read-only descriptor");
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict-map", ph, "") == 0, "evict and a mapping");
  make_pattern_file(ph, 0, 0);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "ok") == 0, "evict empty");
  CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, "") == 0, "evict empty: download again");
  check_whole(ph, 0, 0, "evict empty: again");
  // Refusals leave the file whole.
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "unasked") == 0, "evict of contents the provider never asked about");
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "unmarked") == 0, "evict of file never marked evictable");
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "pinned") == 0, "evict after Keep Downloaded (record before pin)");
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "pinned-late") == 0, "evict after Keep Downloaded (record after pin)");
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "pinned-xattr") == 0, "evict with pinned#PX xattr");
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "edit-queried") == 0, "evict after local edit + gen query");
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-time-race", ph, "") == 0, "evict vs concurrent write + utimes/setattrlist");
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-pin-race", ph, src_full) == 0, "evict vs concurrent pinned#PX");
  make_pattern_file(ph, 8192, 0x5a);
  int w = open(ph, O_WRONLY);
  CHECK(w >= 0 && run_helper(g_prov_bin, "--prov-dl-evict", ph, ebusy) == 0, "evict with a writer");
  close(w);
  int r = open(ph, O_RDONLY);
  CHECK(r >= 0 && run_helper(g_prov_bin, "--prov-dl-evict", ph, ebusy) == 0, "evict with a reader");
  uint8_t* map = (uint8_t*)mmap(NULL, 8192, PROT_READ, MAP_SHARED, r, 0);
  CHECK(map != MAP_FAILED, "evict: map");
  close(r);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, ebusy) == 0, "evict while mapped");
  check_pattern_buf(map, 8192, 0x5a, "evict: mapped");
  munmap(map, 8192);
  CHECK(link(ph, link2) == 0 && run_helper(g_prov_bin, "--prov-dl-evict", ph, emlink) == 0, "evict with links");
  unlink(link2);
  check_whole(ph, 8192, 0x5a, "evict: refused");
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "write") == 0, "evict after a write");
  r = open(ph, O_RDWR);
  memset(b, 0, 32);
  errno = 0;
  CHECK(r >= 0 && syscall(SYS_ffsctl, r, FPFS_PURGE_SINGLE, b, 0) < 0 && errno == EPERM, "evict without the entitlement");
  CHECK(pread(r, b, 7, 0) == 7 && !memcmp(b, "changed", 7), "evict: the write is there");
  close(r);
  make_pattern_file(ph, 8192, 0x5a);
  CHECK(run_helper(g_prov_bin, "--prov-dl-evict", ph, "ok") == 0, "persist evicted file");
  CHECK(run_helper(g_prov_bin, "--prov-stage", src_full, "") == 0, "persist resident file");
}

int main(int argc, char** argv) {
  init_helpers(argv[0]);
  if (argc >= 4) {
    lab(0);
    const char* ph = LAB "/ph";
    const char* src_full = LAB "/src_full";
    if (argc == 4 && !strcmp(argv[1], "--prov-off")) {
      check_switch(0);
      return check_disabled(ph, src_full);
    }
    check_switch(1);
    CHECK(argc == 4, "provider arguments");
    if (!strcmp(argv[1], "--prov-inputs")) return check_requests(ph);
    if (!strcmp(argv[1], "--prov-stage")) return stage_for_off(src_full);
    if (!strcmp(argv[1], "--prov-remove")) return race_removal(ph, src_full);
    if (!strcmp(argv[1], "--prov-dl-evict")) return prov_dl_evict_mode(ph, argv[3]);
    if (!strcmp(argv[1], "--prov-dl-evict-map")) return prov_dl_evict_map_mode(ph);
    if (!strcmp(argv[1], "--prov-dl-time-race")) return prov_dl_time_race_mode(ph);
    if (!strcmp(argv[1], "--prov-dl-pin-race")) return prov_dl_pin_race_mode(ph, src_full);
    if (!strcmp(argv[1], "--prov-dl-complete")) return prov_dl_complete_mode(ph, *argv[3] ? src_full : "");
  }
  if (argc != 2 || (strcmp(argv[1], "--cold") && strcmp(argv[1], "--on") && strcmp(argv[1], "--off"))) {
    fprintf(stderr, "usage: fpevict --cold | --on | --off\n");
    return 2;
  }
  const int on = !strcmp(argv[1], "--on");
  const int off = !strcmp(argv[1], "--off");
  check_switch(on);
  lab(!off);
  CHECK(access(g_prov_bin, X_OK) == 0, "missing provider %s", g_prov_bin);
  const char* ph = LAB "/ph";
  const char* src_full = LAB "/src_full";
  if (!off) make_pattern_file(src_full, 8192, 0x5a);
  if (on) {
    run_on(ph, src_full);
  } else {
    if (!off) make_pattern_file(ph, 4096, 0x33);
    CHECK(run_helper(g_prov_bin, "--prov-off", ph, src_full) == 0, "disabled provider");
    if (off) {
      struct stat st;
      char b;
      int fd = open(ph, O_RDONLY | O_NOFOLLOW);
      CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 8192 && (st.st_flags & SF_DATALESS),
            "evicted file changed while disabled");
      CHECK(read(fd, &b, 1) < 0 && errno == EAGAIN, "evicted file read as empty");
      close(fd);
    } else {
      check_whole(ph, 4096, 0x33, "disabled ordinary file");
    }
    check_whole(src_full, 8192, 0x5a, "staging data intact");
    CHECK(unlink(ph) == 0 && unlink(src_full) == 0, "remove fixtures");
    finish_lab();
  }
  printf("LAB fpevict %s ok\n", argv[1]);
  puts("done");
  return 0;
}
