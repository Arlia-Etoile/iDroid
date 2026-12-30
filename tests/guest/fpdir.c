// SPDX-License-Identifier: GPL-3.0-or-later
// Offline test for dataless directory placeholders, stale fd cache, SCM_RIGHTS/
// fileport receive, unentitled marker removal, ATTR_DIR_ENTRYCOUNT, resolver
// entitlement, openbyid_np(O_RDONLY|O_TRUNC) on 0444 files, path lookup, rename/
// rmdir rules, and off-mode placeholder protection.
//
// Build (WSL cross-compile, arm64e iOS):
//   clang -target arm64e-apple-ios16.0 -isysroot <iPhoneOS.sdk> -O2 -c tests/guest/fpdir.c -o fpdir.o
//   ld64.lld -arch arm64e -platform_version ios 16.0 16.5 -syslibroot <iPhoneOS.sdk> \
//     -lSystem -adhoc_codesign fpdir.o -o fpdir
//   (Entitled helpers required by full run: fpdir-prov signed with
//    tests/guest/fpdir-provider.entitlements, and fpdir-res signed with
//    tests/guest/fpdir-resolver.entitlements.)

#include <aio.h>
#include <dirent.h>
#include <signal.h>
#include <sys/uio.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/xattr.h>
#include <unistd.h>

static char g_self_bin[1024] = "/usr/local/bin/fpdir";
static char g_prov_bin[1024] = "/usr/local/bin/fpdir-prov";
static char g_res_bin[1024] = "/usr/local/bin/fpdir-res";

static void resolve_helper_path(const char* self_dir, const char* name, char* out, size_t cap) {
  if (self_dir && self_dir[0]) {
    snprintf(out, cap, "%s/%s", self_dir, name);
    if (access(out, X_OK) == 0) return;
  }
  snprintf(out, cap, "/usr/local/bin/%s", name);
  if (access(out, X_OK) == 0) return;
  snprintf(out, cap, "/usr/lib/%s", name);
  if (access(out, X_OK) == 0) return;
  if (self_dir && self_dir[0]) snprintf(out, cap, "%s/%s", self_dir, name);
  else snprintf(out, cap, "/usr/local/bin/%s", name);
}

static void init_helper_paths(const char* argv0) {
  char self_path[1024] = {0};
  uint32_t sz = sizeof self_path;
  if (_NSGetExecutablePath(self_path, &sz) != 0 && argv0)
    snprintf(self_path, sizeof self_path, "%s", argv0);
  char self_dir[1024] = {0};
  const char* slash = strrchr(self_path, '/');
  if (slash && slash > self_path) {
    size_t n = (size_t)(slash - self_path);
    if (n >= sizeof self_dir) n = sizeof self_dir - 1;
    memcpy(self_dir, self_path, n);
    self_dir[n] = 0;
  }
  resolve_helper_path(self_dir, "fpdir", g_self_bin, sizeof g_self_bin);
  resolve_helper_path(self_dir, "fpdir-prov", g_prov_bin, sizeof g_prov_bin);
  resolve_helper_path(self_dir, "fpdir-res", g_res_bin, sizeof g_res_bin);
}

// Create an isolated test directory inside the real CloudStorage provider root,
// tracking which ancestors were created so cleanup removes only what we made.
typedef struct {
  char dir[256];
  int made[5];
} ProvTestDir;

static const char* const kProvAncestors[4] = {
  "/private/var/mobile",
  "/private/var/mobile/Library",
  "/private/var/mobile/Library/CloudStorage",
  NULL
};

static int prov_test_dir_create(ProvTestDir* t, const char* tag) {
  memset(t, 0, sizeof *t);
  for (int i = 0; kProvAncestors[i]; ++i) {
    if (mkdir(kProvAncestors[i], 0755) == 0) t->made[i] = 1;
    else if (errno != EEXIST) return -1;
  }
  snprintf(t->dir, sizeof t->dir, "/private/var/mobile/Library/CloudStorage/idroid-%s-%d",
           tag, (int)getpid());
  if (mkdir(t->dir, 0755) == 0) {
    t->made[3] = 1;
    return 0;
  }
  return errno == EEXIST ? 0 : -1;
}

static void prov_test_dir_cleanup(const ProvTestDir* t) {
  if (t->made[3]) rmdir(t->dir);
  for (int i = 2; i >= 0; --i) {
    if (t->made[i]) rmdir(kProvAncestors[i]);
  }
}

#ifndef UF_TRACKED
#define UF_TRACKED 0x40
#endif

// The next record has to be this document ID event, laid out as fseventsd reads it.
static int next_docid_event(int fd, int32_t type, int32_t dev, uint64_t from, uint64_t to, uint64_t* id) {
  struct pollfd pf = { fd, POLLIN, 0 };
  uint8_t b[2048];
  if (poll(&pf, 1, 1000) != 1) return 0;
  ssize_t n = read(fd, b, sizeof b);
  struct __attribute__((packed)) {
    int32_t type, pid;
    uint16_t t0, l0; int32_t dev;
    uint16_t t1, l1; uint64_t from;
    uint16_t t2, l2; uint64_t to;
    uint16_t t3, l3; uint64_t id;
    uint16_t done;
  } r;
  if (n != (ssize_t)sizeof r) return 0;
  memcpy(&r, b, sizeof r);
  *id = r.id;
  return r.type == type && r.t0 == 9 && r.l0 == 4 && r.dev == dev && r.t1 == 7 && r.l1 == 8 && r.from == from &&
         r.t2 == 7 && r.l2 == 8 && r.to == to && r.t3 == 5 && r.l3 == 8 && r.done == 0xb33f;
}

extern char** environ;

#ifndef SF_DATALESS
#define SF_DATALESS 0x40000000u
#endif
#ifndef UF_COMPRESSED
#define UF_COMPRESSED 0x00000020u
#endif
#ifndef UF_HIDDEN
#define UF_HIDDEN 0x00008000u
#endif
#ifndef AT_REMOVEDIR_DATALESS
#define AT_REMOVEDIR_DATALESS 0x0100
#endif
#ifndef O_EVTONLY
#define O_EVTONLY 0x8000
#endif
#ifndef O_SYMLINK
#define O_SYMLINK 0x200000
#endif
#ifndef O_SEARCH
#define O_SEARCH 0x40100000
#endif
#ifndef RENAME_SWAP
#define RENAME_SWAP 0x00000002
#endif
#ifndef IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES
#define IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES 3
#endif
#ifndef IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT
#define IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT 0
#endif
#ifndef IOPOL_MATERIALIZE_DATALESS_FILES_OFF
#define IOPOL_MATERIALIZE_DATALESS_FILES_OFF 1
#endif
#ifndef SYS_openbyid_np
#define SYS_openbyid_np 479
#endif
#ifndef SYS_ffsctl
#define SYS_ffsctl 245
#endif
#ifndef SYS_renameatx_np
#define SYS_renameatx_np 488
#endif
#ifndef SYS_getattrlistbulk
#define SYS_getattrlistbulk 461
#endif
#ifndef SYS_getdirentries64
#define SYS_getdirentries64 344
#endif
#ifndef SYS_fileport_makeport
#define SYS_fileport_makeport 430
#endif
#ifndef SYS_fileport_makefd
#define SYS_fileport_makefd 431
#endif

#ifndef XATTR_SHOWCOMPRESSION
#define XATTR_SHOWCOMPRESSION 0x20
#endif
#define CHECK(cond, fmt, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: " fmt " (errno=%d %s)\n", __LINE__, ##__VA_ARGS__, errno, strerror(errno)); \
    exit(1); \
  } \
} while (0)

struct fpfs_set_decmpfs {
  uint64_t address;
  uint64_t length;
};

static int set_decmpfs_hdr(int fd, uint64_t size, uint8_t tag) {
  uint8_t hdr[36];
  memset(hdr, 0, sizeof hdr);
  uint32_t magic = 0x636d7066u;
  uint32_t type = 0x80000001u;
  uint32_t ver = 2u;
  memcpy(hdr + 0, &magic, 4);
  memcpy(hdr + 4, &type, 4);
  memcpy(hdr + 8, &size, 8);
  memcpy(hdr + 16, &ver, 4);
  memset(hdr + 20, tag, 16);
  struct fpfs_set_decmpfs req = { (uint64_t)(uintptr_t)hdr, sizeof hdr };
  return (int)syscall(SYS_ffsctl, fd, 0x80104a39ul, &req, 0);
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

#define FAULT_MAGIC 0x636d7066u
#ifndef F_MOVEDATAEXTENTS
#define F_MOVEDATAEXTENTS 69
#endif
#ifndef F_PUNCHHOLE
#define F_PUNCHHOLE 99
#endif
#ifndef F_PREALLOCATE
#define F_PREALLOCATE 42
#endif
#define FPFS_UNSET_DATALESS 0x80044a7aul
#define FPFS_PURGE_SINGLE   0xc0204a5ful
#ifndef SYS_fsctl
#define SYS_fsctl 242
#endif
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
#define APFS_GET_PURGEABLE_FLAGS_EXT 0x40304a6dul
#define APFS_MARK_PURGEABLE_EXT_CTL  0xc0304a6ful
#define APFS_GET_PRISTINE_INFO       0x40104a7bul

static uint64_t get_ext_flags(int fd, const char* path, uint32_t* out_ret_fork) {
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
  uint64_t opts = FSOPT_ATTR_CMN_EXTENDED | FSOPT_PACK_INVAL_ATTRS;
  int r = fd >= 0 ? fgetattrlist(fd, &al, &buf, sizeof buf, opts)
                  : getattrlist(path, &al, &buf, sizeof buf, opts | FSOPT_NOFOLLOW);
  CHECK(r == 0, "get_ext_flags %s", path ? path : "<fd>");
  if (out_ret_fork) *out_ret_fork = buf.ret.forkattr;
  return (buf.ret.forkattr & ATTR_CMNEXT_EXT_FLAGS) ? buf.ext_flags : 0;
}

static int bulk_get_ext_flags(int dfd, const char* want_name, uint32_t* out_ret_fork, uint64_t* out_ef) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME;
  al.forkattr = ATTR_CMNEXT_EXT_FLAGS;
  uint8_t buf[4096];
  lseek(dfd, 0, SEEK_SET);
  for (;;) {
    int n = (int)syscall(SYS_getattrlistbulk, dfd, &al, buf, sizeof buf, 0);
    if (n <= 0) return n;
    uint8_t* ptr = buf;
    for (int i = 0; i < n; i++) {
      uint32_t rlen = 0;
      memcpy(&rlen, ptr, 4);
      attribute_set_t ret;
      memcpy(&ret, ptr + 4, sizeof ret);
      attrreference_t nref;
      memcpy(&nref, ptr + 24, sizeof nref);
      const char* nm = (const char*)(ptr + 24 + nref.attr_dataoffset);
      uint64_t ef = 0;
      if (ret.forkattr & ATTR_CMNEXT_EXT_FLAGS) memcpy(&ef, ptr + 32, 8);
      if (strcmp(nm, want_name) == 0) {
        if (out_ret_fork) *out_ret_fork = ret.forkattr;
        if (out_ef) *out_ef = ef;
        return 1;
      }
      ptr += rlen;
    }
  }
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
  unlink(path);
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

static void get_attr_size_flags(const char* path, int64_t* out_size, uint32_t* out_flags) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_FLAGS;
  al.fileattr = ATTR_FILE_DATALENGTH;
  struct __attribute__((packed)) {
    uint32_t len;
    uint32_t flags;
    int64_t datalength;
  } buf;
  memset(&buf, 0, sizeof buf);
  CHECK(getattrlist(path, &al, &buf, sizeof buf, FSOPT_NOFOLLOW) == 0, "getattrlist size+flags %s", path);
  if (out_flags) *out_flags = buf.flags;
  if (out_size) *out_size = buf.datalength;
}

static void check_aio_write_ebusy(int fd) {
  struct aiocb cb;
  memset(&cb, 0, sizeof cb);
  static char one = 'A';
  cb.aio_fildes = fd;
  cb.aio_buf = &one;
  cb.aio_nbytes = 1;
  cb.aio_offset = 0;
  errno = 0;
  int r = aio_write(&cb);
  if (r == 0) {
    while (aio_error(&cb) == EINPROGRESS) {}
    int ae = aio_error(&cb);
    CHECK(ae == EBUSY, "aio_write completion error=%d expected EBUSY", ae);
    CHECK(aio_return(&cb) < 0, "aio_return of a refused write");
  } else {
    CHECK(errno == EBUSY, "aio_write immediate expected EBUSY");
  }
}

static void check_direct_writes_blocked(int fd, int allow_read_eagain) {
  char b[16] = "hello";
  struct iovec iov = { b, 5 };
  errno = 0;
  CHECK(write(fd, b, 5) < 0 && errno == EBUSY, "write on placeholder EBUSY");
  errno = 0;
  CHECK(pwrite(fd, b, 5, 0) < 0 && errno == EBUSY, "pwrite on placeholder EBUSY");
  errno = 0;
  CHECK(writev(fd, &iov, 1) < 0 && errno == EBUSY, "writev on placeholder EBUSY");
  errno = 0;
  CHECK(pwritev(fd, &iov, 1, 0) < 0 && errno == EBUSY, "pwritev on placeholder EBUSY");
  check_aio_write_ebusy(fd);
  errno = 0;
  CHECK(ftruncate(fd, 123) < 0 && errno == EBUSY, "ftruncate(non-zero) on placeholder EBUSY");
  errno = 0;
  CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EAGAIN,
        "mmap RW on placeholder EAGAIN");
  struct { uint32_t flags, reserved; int64_t off, len; } ph = { 0, 0, 0, 4096 };
  errno = 0;
  CHECK(fcntl(fd, F_PUNCHHOLE, &ph) < 0 && errno == EBUSY, "F_PUNCHHOLE on placeholder EBUSY");
  struct { uint32_t flags; int32_t posmode; int64_t off, len, alloc; } fs = { 0, 3, 0, 4096, 0 };
  errno = 0;
  CHECK(fcntl(fd, F_PREALLOCATE, &fs) < 0 && errno == EBUSY, "F_PREALLOCATE on placeholder EBUSY");
  if (allow_read_eagain) {
    errno = 0;
    CHECK(read(fd, b, 5) < 0 && errno == EAGAIN, "read on O_RDWR placeholder EAGAIN");
    errno = 0;
    CHECK(pread(fd, b, 5, 0) < 0 && errno == EAGAIN, "pread on O_RDWR placeholder EAGAIN");
  }
}

static uint32_t get_attr_flags(const char* path) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_FLAGS;
  struct { uint32_t len; uint32_t flags; } buf;
  memset(&buf, 0, sizeof buf);
  int r = getattrlist(path, &al, &buf, sizeof buf, FSOPT_NOFOLLOW);
  CHECK(r == 0, "getattrlist(%s) failed", path);
  return buf.flags;
}

static uint32_t get_dir_entrycount(const char* path) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.dirattr = ATTR_DIR_ENTRYCOUNT;
  struct { uint32_t len; uint32_t count; } buf;
  memset(&buf, 0, sizeof buf);
  int r = getattrlist(path, &al, &buf, sizeof buf, FSOPT_NOFOLLOW);
  CHECK(r == 0, "getattrlist ENTRYCOUNT(%s) failed", path);
  return buf.count;
}

static int bulk_list_ex(int dfd, uint32_t* out_flags, uint32_t* out_count, const char* want_name) {
  struct attrlist al;
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_FLAGS;
  if (out_count) al.dirattr = ATTR_DIR_ENTRYCOUNT;
  uint8_t buf[4096];
  int n = (int)syscall(SYS_getattrlistbulk, dfd, &al, buf, sizeof buf, 0);
  if (n <= 0 || !want_name) return n;
  size_t off = 0;
  for (int i = 0; i < n; ++i) {
    uint32_t rlen = 0;
    memcpy(&rlen, buf + off, 4);
    uint8_t* p = buf + off + 4;
    attribute_set_t ret;
    memcpy(&ret, p, sizeof ret);
    p += sizeof ret;
    struct attrreference nr;
    memcpy(&nr, p, sizeof nr);
    const char* name = (const char*)(p + nr.attr_dataoffset);
    p += sizeof nr;
    uint32_t flags = 0;
    memcpy(&flags, p, 4);
    p += 4;
    uint32_t ec = 0;
    if (out_count && (ret.dirattr & ATTR_DIR_ENTRYCOUNT)) {
      memcpy(&ec, p, 4);
    }
    if (strcmp(name, want_name) == 0) {
      if (out_flags) *out_flags = flags;
      if (out_count) *out_count = ec;
    }
    off += rlen;
  }
  return n;
}

static int bulk_list(int dfd, uint32_t* out_flags, const char* want_name) {
  return bulk_list_ex(dfd, out_flags, NULL, want_name);
}

static int getdents_once(int dfd) {
  char buf[1024];
  int64_t pos = 0;
  return (int)syscall(SYS_getdirentries64, dfd, buf, sizeof buf, &pos);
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

static int send_recv_fd(int send_fd) {
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
  char byte = 'x';
  struct iovec iov = { &byte, 1 };
  union {
    struct cmsghdr hdr;
    char buf[CMSG_SPACE(sizeof(int))];
  } ctrl;
  memset(&ctrl, 0, sizeof ctrl);
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctrl.buf;
  msg.msg_controllen = sizeof ctrl.buf;
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &send_fd, sizeof(int));
  CHECK(sendmsg(sv[0], &msg, 0) == 1, "sendmsg SCM_RIGHTS");

  char rbyte = 0;
  struct iovec riov = { &rbyte, 1 };
  memset(&ctrl, 0, sizeof ctrl);
  memset(&msg, 0, sizeof msg);
  msg.msg_iov = &riov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctrl.buf;
  msg.msg_controllen = sizeof ctrl.buf;
  CHECK(recvmsg(sv[1], &msg, 0) == 1, "recvmsg SCM_RIGHTS");
  cmsg = CMSG_FIRSTHDR(&msg);
  CHECK(cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS, "SCM_RIGHTS cmsg");
  int out_fd = -1;
  memcpy(&out_fd, CMSG_DATA(cmsg), sizeof(int));
  close(sv[0]);
  close(sv[1]);
  return out_fd;
}

static void cleanup_tree(void) {
  unlink("/private/var/tmp/fpdir-lab/wharf/nonempty/child");
  rmdir("/private/var/tmp/fpdir-lab/wharf/nonempty");
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/wharf/d_zero", AT_REMOVEDIR_DATALESS);
  rmdir("/private/var/tmp/fpdir-lab/live/d1/sub");
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/wharf/d1", AT_REMOVEDIR_DATALESS);
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d1", AT_REMOVEDIR_DATALESS);
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d_rm", AT_REMOVEDIR_DATALESS);
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d_swap_a", AT_REMOVEDIR_DATALESS);
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d_swap_b", AT_REMOVEDIR_DATALESS);
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/replaced", AT_REMOVEDIR_DATALESS);
  rmdir("/private/var/tmp/fpdir-lab/live/replaced");
  rmdir("/private/var/tmp/fpdir-lab/live/otherdir");
  rmdir("/private/var/tmp/fpdir-lab/live/normdir");
  unlink("/private/var/tmp/fpdir-lab/live/normfile");
  unlink("/private/var/tmp/fpdir-lab/live/normfile2");
  unlink("/private/var/tmp/fpdir-lab/live/normzero");
  unlink("/private/var/tmp/fpdir-lab/live/normlink");
  unlink("/private/var/tmp/fpdir-lab/live/reg_ph");
  unlink("/private/var/tmp/fpdir-lab/live/reg_ph2");
  unlink("/private/var/tmp/fpdir-lab/live/reg_ph2_clone");
  unlink("/private/var/tmp/fpdir-lab/live/reg_new");
  chmod("/private/var/tmp/fpdir-lab/live/ro444", 0644);
  unlink("/private/var/tmp/fpdir-lab/live/ro444");
  rmdir("/private/var/tmp/fpdir-lab/wharf");
  rmdir("/private/var/tmp/fpdir-lab/live");
  rmdir("/private/var/tmp/fpdir-lab");
}

static int prov_sub_mode(const char* dir, const char* subname) {
  int dfd = open(dir, O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "prov open %s", dir);
  CHECK(getdents_once(dfd) >= 0, "prov getdirentries64 on dataless dir");
  CHECK(bulk_list(dfd, NULL, NULL) >= 0, "prov getattrlistbulk on dataless dir");
  CHECK(get_dir_entrycount(dir) == 0, "prov ENTRYCOUNT on empty dataless dir should be 0");
  close(dfd);

  char sub[512];
  snprintf(sub, sizeof sub, "%s/%s", dir, subname);
  CHECK(mkdir(sub, 0755) == 0, "prov mkdir %s", sub);
  struct stat st;
  CHECK(stat(sub, &st) == 0 && S_ISDIR(st.st_mode), "prov stat %s", sub);
  return 0;
}

static int prov_check_mode(const char* dir, const char* subname) {
  // Used by fpdir-res (only com.apple.private.vfs.dataless-resolver entitlement)
  int dfd = open(dir, O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "res open %s", dir);
  CHECK(getdents_once(dfd) >= 0, "res getdirentries64 on dataless dir");
  CHECK(bulk_list(dfd, NULL, NULL) >= 0, "res getattrlistbulk on dataless dir");
  close(dfd);
  char sub[512];
  snprintf(sub, sizeof sub, "%s/%s", dir, subname);
  struct stat st;
  CHECK(stat(sub, &st) == 0 && S_ISDIR(st.st_mode), "res stat child %s", sub);
  return 0;
}

static int prov_clear_mode(const char* dir) {
  int dfd = open(dir, O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "prov clear open %s", dir);
  CHECK(fremovexattr(dfd, "com.apple.decmpfs", 0) == 0, "prov fremovexattr com.apple.decmpfs");
  close(dfd);
  return 0;
}

static int prov_inplace_mode(const char* file) {
  // Entitled manipulator may open a regular placeholder for writing (without O_TRUNC),
  // but direct writes / O_TRUNC / non-zero ftruncate / mmap / aio / premature clear stay refused.
  int wfd = open(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
  CHECK(wfd >= 0, "prov open O_WRONLY|O_NONBLOCK|O_NOFOLLOW placeholder");
  char rbuf[8];
  errno = 0;
  CHECK(read(wfd, rbuf, sizeof rbuf) < 0 && errno == EBADF, "read on O_WRONLY placeholder EBADF");
  check_direct_writes_blocked(wfd, 0);
  CHECK(ftruncate(wfd, 0) == 0, "prov ftruncate(0) on placeholder");
  errno = 0;
  CHECK(unset_dataless(wfd) < 0 && errno == EINVAL, "prov 0x80044a7a on empty non-zero-logical placeholder EINVAL");
  errno = 0;
  CHECK(fremovexattr(wfd, "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "prov fremovexattr on empty non-zero-logical placeholder EBUSY");
  close(wfd);

  int rwfd = open(file, O_RDWR);
  CHECK(rwfd >= 0, "prov open O_RDWR placeholder");
  check_direct_writes_blocked(rwfd, 1);
  close(rwfd);

  int bid = open_by_id_flags(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
  CHECK(bid >= 0, "prov openbyid_np O_WRONLY|O_NONBLOCK|O_NOFOLLOW placeholder");
  close(bid);

  errno = 0;
  CHECK(open(file, O_WRONLY | O_TRUNC) < 0 && errno == EBUSY, "prov open O_WRONLY|O_TRUNC EBUSY");
  errno = 0;
  CHECK(open(file, O_RDWR | O_TRUNC) < 0 && errno == EBUSY, "prov open O_RDWR|O_TRUNC EBUSY");
  errno = 0;
  CHECK(open(file, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "prov open O_RDONLY|O_TRUNC EBUSY");
  errno = 0;
  CHECK(open_by_id_flags(file, O_WRONLY | O_TRUNC) < 0 && errno == EBUSY, "prov openbyid_np O_WRONLY|O_TRUNC EBUSY");
  errno = 0;
  CHECK(open_by_id_flags(file, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "prov openbyid_np O_RDONLY|O_TRUNC EBUSY");
  errno = 0;
  CHECK(truncate(file, 0) < 0 && errno == EBUSY, "prov truncate(path) placeholder EBUSY");
  errno = 0;
  CHECK(removexattr(file, "com.apple.decmpfs", 0) < 0 && errno == EBUSY, "prov removexattr placeholder EBUSY");
  return 0;
}

static int prov_dl_partial_mode(const char* file, const char* src_half, const char* ready_file) {
  int dst = open_by_id_flags(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
  CHECK(dst >= 0, "prov-dl-partial open dst");
  int src = open(src_half, O_RDONLY);
  CHECK(src >= 0, "prov-dl-partial open src");
  CHECK(ftruncate(dst, 0) == 0, "prov-dl-partial ftruncate(0)");
  CHECK(fcntl(src, F_MOVEDATAEXTENTS, dst) == 0, "prov-dl-partial F_MOVEDATAEXTENTS");
  close(src);
  // Without the bytes of a finished move the marker must stay.
  CHECK(ftruncate(dst, 0) == 0, "prov-dl-partial second ftruncate(0)");
  errno = 0;
  CHECK(unset_dataless(dst) < 0 && errno == EINVAL, "0x80044a7a after ftruncate(0) MUST fail EINVAL");
  errno = 0;
  CHECK(fremovexattr(dst, "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "fremovexattr after ftruncate(0) MUST fail EBUSY");
  src = open(src_half, O_RDONLY);
  CHECK(src >= 0 && fcntl(src, F_MOVEDATAEXTENTS, dst) == 0, "prov-dl-partial moves again");
  close(src);
  if (ready_file && ready_file[0]) {
    int rf = open(ready_file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    CHECK(rf >= 0, "create ready file");
    CHECK(write(rf, "1", 1) == 1, "write ready file");
    close(rf);
    for (;;) pause();
  }
  close(dst);
  return 0;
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
  // Exact _fpfs_unset_dataless_cmpfs_attrs tail: fremovexattr(XATTR_SHOWCOMPRESSION) -> ENOATTR
  errno = 0;
  CHECK(fremovexattr(dst, "com.apple.decmpfs", XATTR_SHOWCOMPRESSION) < 0 && errno == ENOATTR,
        "prov-dl-complete fremovexattr after 0x80044a7a expects ENOATTR");
  // Nothing to purge into: no record was written for the contents that are there now.
  uint8_t purge_buf[32];
  memset(purge_buf, 0, sizeof purge_buf);
  errno = 0;
  CHECK(syscall(SYS_ffsctl, dst, FPFS_PURGE_SINGLE, purge_buf, 0) < 0 && errno == ENOTSUP,
        "prov-dl-complete 0xc0204a5f without a record expects ENOTSUP");
  // Exact _fpfs_set_evictable call inside _fpfs_fset_metadata: fsetxattr(options=0) must succeed
  // as a safe no-op without re-marking the materialized file dataless!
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
  if (should_mark) prov_mark_evictable(fd, gen);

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
    if (!strcmp(how, "pinned-xattr")) fremovexattr(fd, "com.apple.fileprovider.pinned#PX", 0);
    close(fd);
    return 0;
  }
  CHECK(rc == 0, "prov-dl-evict purge errno %d", errno);
  CHECK(arg.q[3] != 0 || before.st_size == 0, "prov-dl-evict freed");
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

// Concurrent close/dup2 reuse against F_MOVEDATAEXTENTS must never truncate or overwrite an unrelated file.
struct ReuseArgs {
  int dst_fd;
  int victim_fd;
  int delay_us;
  _Atomic int go;
  int dup_res;
  int dup_err;
};

static void* reuse_racer(void* arg) {
  struct ReuseArgs* a = (struct ReuseArgs*)arg;
  while (!atomic_load_explicit(&a->go, memory_order_acquire)) {}
  if (a->delay_us > 0) usleep((useconds_t)a->delay_us);
  a->dup_res = dup2(a->victim_fd, a->dst_fd);
  a->dup_err = a->dup_res < 0 ? errno : 0;
  return NULL;
}

static int prov_dl_reuse_mode(const char* ph, const char* src_path) {
  const char* victim_path = "/private/var/tmp/fpdir-dl/reuse_victim";
  const size_t victim_len = 65536;
  unlink(victim_path);
  int vf = open(victim_path, O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(vf >= 0, "dl-reuse create victim");
  uint8_t vbuf[4096];
  memset(vbuf, 0x7e, sizeof vbuf);
  for (size_t off = 0; off < victim_len; off += sizeof vbuf)
    CHECK(pwrite(vf, vbuf, sizeof vbuf, (off_t)off) == (ssize_t)sizeof vbuf, "dl-reuse fill victim");

  int sfd = open(src_path, O_RDONLY);
  CHECK(sfd >= 0, "dl-reuse open src");
  struct stat sst;
  CHECK(fstat(sfd, &sst) == 0 && sst.st_size > 0, "dl-reuse stat src");

  for (int i = 0; i < 32; ++i) {
    unlink(ph);
    int dfd = open(ph, O_CREAT | O_RDWR | O_EXCL, 0644);
    CHECK(dfd >= 0 && set_decmpfs_hdr(dfd, (uint64_t)sst.st_size, (uint8_t)(0x30 + (i & 15))) == 0,
          "dl-reuse make ph %d", i);
    struct ReuseArgs ra = { dfd, vf, (i % 8) * 25, 0, -1, 0 };
    atomic_init(&ra.go, 0);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, reuse_racer, &ra) == 0, "dl-reuse pthread_create");
    atomic_store_explicit(&ra.go, 1, memory_order_release);
    (void)fcntl(sfd, F_MOVEDATAEXTENTS, dfd);
    CHECK(pthread_join(th, NULL) == 0, "dl-reuse pthread_join");
    CHECK(ra.dup_res == dfd, "dl-reuse dup2 iter %d failed: rc %d errno %d", i, ra.dup_res, ra.dup_err);
    close(dfd);

    // Victim file MUST remain completely untouched (same size and every byte == 0x7e).
    struct stat vst;
    CHECK(fstat(vf, &vst) == 0 && (size_t)vst.st_size == victim_len,
          "dl-reuse victim size corrupted at iter %d: %lld", i, (long long)vst.st_size);
    for (size_t off = 0; off < victim_len; off += sizeof vbuf) {
      uint8_t chk[4096];
      CHECK(pread(vf, chk, sizeof chk, (off_t)off) == (ssize_t)sizeof chk, "dl-reuse read victim");
      CHECK(memcmp(chk, vbuf, sizeof chk) == 0, "dl-reuse victim bytes corrupted at iter %d off %zu", i, off);
    }
  }
  close(sfd);
  close(vf);
  unlink(victim_path);
  unlink(ph);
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
      CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0,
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
      if (fstat(pfd, &st) == 0) a->flags_after_pin = st.st_flags;
      close(pfd);
    } else {
    a->pin_rc = setxattr(a->path, "com.apple.fileprovider.pinned#PX", "1", 1, 0, 0);
    a->pin_err = a->pin_rc < 0 ? errno : 0;
    struct stat st;
    if (stat(a->path, &st) == 0) a->flags_after_pin = st.st_flags;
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
  CHECK(two != one, "prov-dl-evict-map: second write is counted");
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
  errno = 0;
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0) < 0 && errno == EBUSY, "prov-dl-evict-map reader");
  close(r);
  CHECK(syscall(SYS_ffsctl, fd, FPFS_PURGE_SINGLE, arg, 0) == 0, "prov-dl-evict-map second try errno %d", errno);
  close(fd);
  return 0;
}

// APFS purgeable metadata & ATTR_CMNEXT_EXT_FLAGS (EF_IS_PURGEABLE) provider checks.
static int prov_dl_purgeable_mode(const char* file, const char* src_full) {
  int ro = open(file, O_RDONLY);
  CHECK(ro >= 0, "purgeable open ro");

  // 1. Initially not purgeable; ATTR_CMNEXT_EXT_FLAGS is reported as 0.
  uint32_t ret_fork = 0;
  uint64_t ef = get_ext_flags(ro, NULL, &ret_fork);
  CHECK((ret_fork & ATTR_CMNEXT_EXT_FLAGS) != 0 && ef == 0,
        "initial ext_flags ret_fork=%#x ef=%#llx", ret_fork, (unsigned long long)ef);
  uint64_t pflags = 0xdeadbeefull;
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0,
        "initial 0x40084a47 pflags=%#llx", (unsigned long long)pflags);
  uint64_t ext[6];
  memset(ext, 0xaa, sizeof ext);
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS_EXT, ext, 0) == 0, "initial 0x40304a6d");
  CHECK(ext[0] == 0 && ext[2] == 0 && ext[3] == 0 && ext[4] == 0, "initial ext nonzero");
  uint64_t pinfo[2] = { 0xdeadbeefull, 0xdeadbeefull };
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0 && pinfo[0] == 0 && pinfo[1] == 0,
        "initial 0x40104a7b");

  // 2. Ask GEN_COUNT, verify wrong gen_count fails with EBUSY, then mark via 0xc0184a4f on O_RDONLY.
  uint64_t gen = prov_count(ro);
  CHECK(gen != 0, "purgeable gen_count == 0");
  uint64_t set_args[3] = {
    0x10104ull | 0x800ull | (5ull << 28) | ((gen + 7) << 32) | 0x20000ull,
    0x123456789abcull,
    0
  };
  errno = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, set_args, 0) < 0 && errno == EBUSY,
        "0xc0184a4f wrong gen expected EBUSY");

  set_args[0] = 0x10104ull | 0x800ull | (5ull << 28) | (gen << 32) | 0x20000ull;
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, set_args, 0) == 0, "0xc0184a4f mark on O_RDONLY");

  // Verify ATTR_CMNEXT_EXT_FLAGS via fgetattrlist, getattrlist, and getattrlistbulk.
  ret_fork = 0;
  ef = get_ext_flags(ro, NULL, &ret_fork);
  CHECK((ret_fork & ATTR_CMNEXT_EXT_FLAGS) != 0 && (ef & EF_IS_PURGEABLE) != 0,
        "marked fgetattrlist ext_flags=%#llx", (unsigned long long)ef);
  ret_fork = 0;
  ef = get_ext_flags(-1, file, &ret_fork);
  CHECK((ret_fork & ATTR_CMNEXT_EXT_FLAGS) != 0 && (ef & EF_IS_PURGEABLE) != 0,
        "marked getattrlist ext_flags=%#llx", (unsigned long long)ef);
  int dfd = open("/private/var/tmp/fpdir-dl", O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "open fpdir-dl for bulk");
  ret_fork = 0;
  ef = 0;
  CHECK(bulk_get_ext_flags(dfd, "ph", &ret_fork, &ef) == 1 &&
        (ret_fork & ATTR_CMNEXT_EXT_FLAGS) != 0 && (ef & EF_IS_PURGEABLE) != 0,
        "marked bulk ext_flags ret_fork=%#x ef=%#llx", ret_fork, (unsigned long long)ef);
  close(dfd);

  // Verify 0x40084a47, 0x40304a6d, 0x40104a7b (and fsctl path form).
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0, "0x40084a47 after mark");
  CHECK((pflags & 0x100ull) != 0 && (pflags & 0x8e00ull) == 0x800ull,
        "0x40084a47 flags=%#llx", (unsigned long long)pflags);
  uint64_t pflags_path = 0;
  CHECK(syscall(SYS_fsctl, file, APFS_GET_PURGEABLE_FLAGS, &pflags_path, 0) == 0 && pflags_path == pflags,
        "fsctl 0x40084a47 path mismatch");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS_EXT, ext, 0) == 0, "0x40304a6d after mark");
  CHECK(ext[0] == pflags && ext[2] != 0 && ext[3] == gen && ext[4] == 0x123456789abcull,
        "0x40304a6d mismatch f=%#llx t=%llu g=%llu sr=%#llx",
        (unsigned long long)ext[0], (unsigned long long)ext[2],
        (unsigned long long)ext[3], (unsigned long long)ext[4]);
  uint64_t orig_ns = ext[2];
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0, "0x40104a7b after mark");
  uint8_t byte6 = (uint8_t)((pinfo[0] >> 48) & 0xffu);
  CHECK((byte6 & 1u) == 1u && ((byte6 >> 2) & 0xfu) == 5u && pinfo[1] == orig_ns,
        "0x40104a7b byte6=%#x ns=%llu", byte6, (unsigned long long)pinfo[1]);

  // Verify user.idroid.purgeable is hidden from flistxattr.
  char xbuf[1024];
  ssize_t xn = flistxattr(ro, xbuf, sizeof xbuf, 0);
  CHECK(xn >= 0, "flistxattr");
  for (ssize_t off = 0; off < xn; ) {
    CHECK(strstr(xbuf + off, "idroid") == NULL, "leaked internal xattr %s", xbuf + off);
    off += (ssize_t)strlen(xbuf + off) + 1;
  }

  // 3. _fpfs_update_purgency (0x410104 | new_urgency) preserves residency and pristine_ns.
  usleep(20000);
  uint64_t upd_args[3] = {
    0x410104ull | 0x400ull | (gen << 32) | 0x20000ull,
    ext[4],
    0
  };
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, upd_args, 0) == 0, "0xc0184a4f update urgency");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 &&
        (pflags & 0x100ull) != 0 && (pflags & 0x8e00ull) == 0x400ull,
        "updated urgency=%#llx", (unsigned long long)pflags);
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0, "0x40104a7b after update");
  byte6 = (uint8_t)((pinfo[0] >> 48) & 0xffu);
  CHECK((byte6 & 1u) == 1u && ((byte6 >> 2) & 0xfu) == 5u && pinfo[1] == orig_ns,
        "update urgency must preserve residency=5 & pristine_ns");

  // 4. Metadata-only fsetattrlist(MODTIME) keeps purgeability intact.
  struct attrlist sal;
  memset(&sal, 0, sizeof sal);
  sal.bitmapcount = ATTR_BIT_MAP_COUNT;
  sal.commonattr = ATTR_CMN_MODTIME;
  struct timespec new_mt = { 1700000000, 123456000 };
  CHECK(fsetattrlist(ro, &sal, &new_mt, sizeof new_mt, 0) == 0, "fsetattrlist modtime");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) != 0, "modtime must not clear EF_IS_PURGEABLE");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 &&
        (pflags & 0x8e00ull) == 0x400ull, "modtime must not clear 0x40084a47");

  // 5. Content modification (pwrite) immediately invalidates purgeability & rejects stale gen.
  int rw = open(file, O_RDWR);
  CHECK(rw >= 0, "open rw for write");
  usleep(30000);
  CHECK(pwrite(rw, "X", 1, 0) == 1, "pwrite invalidates purgeable");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "pwrite must clear EF_IS_PURGEABLE");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0,
        "pwrite must clear 0x40084a47");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS_EXT, ext, 0) == 0 && ext[0] == 0,
        "pwrite must clear 0x40304a6d");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0 && pinfo[0] == 0 && pinfo[1] == 0,
        "pwrite must clear 0x40104a7b");
  errno = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, set_args, 0) < 0 && errno == EBUSY,
        "0xc0184a4f stale gen after pwrite expected EBUSY");

  // Re-mark without CHECK_GEN_COUNT (gen == 0) — kernel settles and stores current gen_count.
  uint64_t nogen_args[3] = { 0x10104ull | 0x200ull | (3ull << 28), 0x55aaull, 0 };
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, nogen_args, 0) == 0, "0xc0184a4f without CHECK_GEN_COUNT");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS_EXT, ext, 0) == 0 &&
        (ext[0] & 0x8e00ull) == 0x200ull && ext[3] != 0 && ext[3] != gen && ext[4] == 0x55aaull,
        "nogen mark ext check");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) != 0, "nogen mark EF_IS_PURGEABLE");

  // 6. Content modification via mmap invalidates purgeability after GEN_COUNT+EXT_FLAGS query.
  uint8_t* map = (uint8_t*)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
  CHECK(map != MAP_FAILED, "mmap for invalidation");
  usleep(30000);
  map[1] = 'Y';
  munmap(map, 4096);
  close(rw);
  struct attrlist al_both;
  memset(&al_both, 0, sizeof al_both);
  al_both.bitmapcount = ATTR_BIT_MAP_COUNT;
  al_both.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_GEN_COUNT;
  al_both.forkattr = ATTR_CMNEXT_EXT_FLAGS;
  struct __attribute__((packed)) {
    uint32_t len;
    attribute_set_t ret;
    uint32_t gen_count;
    uint64_t ext_flags;
  } bbuf;
  memset(&bbuf, 0, sizeof bbuf);
  CHECK(fgetattrlist(ro, &al_both, &bbuf, sizeof bbuf, FSOPT_ATTR_CMN_EXTENDED | FSOPT_PACK_INVAL_ATTRS) == 0,
        "fgetattrlist GEN_COUNT+EXT_FLAGS after mmap");
  CHECK((bbuf.ret.forkattr & ATTR_CMNEXT_EXT_FLAGS) != 0 && (bbuf.ext_flags & EF_IS_PURGEABLE) == 0,
        "mmap write must clear EF_IS_PURGEABLE");
  CHECK(bbuf.gen_count != 0 && bbuf.gen_count != ext[3], "mmap write must bump gen_count");

  // 7. Mark again with bbuf.gen_count, then purge_file (0xc0204a5f) — must clear purgeability!
  uint64_t ev_args[3] = {
    0x10104ull | 0x800ull | (5ull << 28) | ((uint64_t)bbuf.gen_count << 32) | 0x20000ull,
    0x777ull,
    0
  };
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, ev_args, 0) == 0, "mark before purge");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) != 0, "marked before purge");
  struct stat st;
  CHECK(fstat(ro, &st) == 0, "fstat before purge");
  CHECK(replace_record(NULL, ro, FAULT_MAGIC, (uint64_t)st.st_size, 0x71, 0) == 0, "record before purge");
  uint8_t parg[32] = { 0 };
  CHECK(syscall(SYS_ffsctl, ro, FPFS_PURGE_SINGLE, parg, 0) == 0, "purge_file after mark");
  CHECK(fstat(ro, &st) == 0 && (st.st_flags & SF_DATALESS) != 0, "purged is dataless");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "purged must not report EF_IS_PURGEABLE");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0,
        "purged 0x40084a47 must be 0");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0 && pinfo[0] == 0,
        "purged 0x40104a7b must be 0");
  // Cannot mark dataless file purgeable.
  errno = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, nogen_args, 0) < 0 && errno == ENOTSUP,
        "0xc0184a4f on dataless expected ENOTSUP");
  close(ro);

  // 8. Re-materialize, mark evictable, then unset via 0xc0084a44(0) ("Keep Downloaded ON").
  CHECK(prov_dl_complete_mode(file, src_full) == 0, "re-materialize after purge");
  ro = open(file, O_RDONLY);
  CHECK(ro >= 0, "reopen ro after materialize");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "freshly materialized not purgeable yet");
  uint64_t gen_m = prov_count(ro);
  uint64_t m_args[3] = { 0x10104ull | 0x800ull | (5ull << 28) | (gen_m << 32) | 0x20000ull, 0x999ull, 0 };
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, m_args, 0) == 0, "mark after re-materialize");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) != 0, "EF_IS_PURGEABLE after re-materialize");
  uint64_t clear_flag = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_MARK_PURGEABLE_CTL, &clear_flag, 0) == 0 && clear_flag == 0,
        "0xc0084a44(0) Keep Downloaded ON");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "Keep Downloaded ON clears EF_IS_PURGEABLE");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0,
        "Keep Downloaded ON clears 0x40084a47");
  errno = 0;
  CHECK(fremovexattr(ro, "com.apple.decmpfs", 0) < 0 && errno == ENOATTR,
        "fremovexattr decmpfs on materialized expected ENOATTR");
  // Urgency-only update (0x410104) after Keep Downloaded ON must fail ENOTSUP, not resurrect purgeability.
  uint64_t stale_upd[3] = { 0x410104ull | 0x400ull | (gen_m << 32) | 0x20000ull, 0x999ull, 0 };
  errno = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, stale_upd, 0) < 0 && errno == ENOTSUP,
        "update urgency after clear expected ENOTSUP");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "failed update must not resurrect EF_IS_PURGEABLE");

  // 0-byte regular file (like untitled.txt): mark evictable, check ext_flags, purge, verify cleared.
  const char* empty_p = "/private/var/tmp/fpdir-dl/ph_empty";
  unlink(empty_p);
  int efd = open(empty_p, O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(efd >= 0, "create empty purgeable file");
  uint64_t egen = prov_count(efd);
  uint64_t eargs[3] = { 0x10104ull | 0x800ull | (5ull << 28) | (egen << 32) | 0x20000ull, 0x42ull, 0 };
  CHECK(syscall(SYS_ffsctl, efd, APFS_SET_EVICTABLE_CTL, eargs, 0) == 0, "mark empty file evictable");
  CHECK((get_ext_flags(efd, NULL, NULL) & EF_IS_PURGEABLE) != 0, "empty file EF_IS_PURGEABLE");
  CHECK(replace_record(NULL, efd, FAULT_MAGIC, 0, 0x72, 0) == 0, "empty file decmpfs record");
  uint8_t eparg[32] = { 0 };
  CHECK(syscall(SYS_ffsctl, efd, FPFS_PURGE_SINGLE, eparg, 0) == 0, "purge empty file");
  CHECK((get_ext_flags(efd, NULL, NULL) & EF_IS_PURGEABLE) == 0, "purged empty file EF_IS_PURGEABLE == 0");
  close(efd);
  unlink(empty_p);

  // 9. Non-evictable purgeable (0xc0084a44 & 0xc0304a6f), clonefile non-inheritance, package dir.
  uint64_t non_ev = 0x10205ull;
  CHECK(syscall(SYS_ffsctl, ro, APFS_MARK_PURGEABLE_CTL, &non_ev, 0) == 0, "0xc0084a44 non-evictable");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) != 0, "non-evictable EF_IS_PURGEABLE");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0x10205ull,
        "non-evictable 0x40084a47=%#llx", (unsigned long long)pflags);
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PRISTINE_INFO, pinfo, 0) == 0 && pinfo[0] == 0,
        "non-evictable pristine must be 0");
  const char* clone_p = "/private/var/tmp/fpdir-dl/ph_clone";
  unlink(clone_p);
  CHECK(clonefile(file, clone_p, 0) == 0, "clonefile purgeable");
  CHECK((get_ext_flags(-1, clone_p, NULL) & EF_IS_PURGEABLE) == 0, "clone must not inherit EF_IS_PURGEABLE");
  unlink(clone_p);

  uint64_t ext_set[6] = { 0x10405ull, 0, 0, 0, 0, 0 };
  CHECK(syscall(SYS_ffsctl, ro, APFS_MARK_PURGEABLE_EXT_CTL, ext_set, 0) == 0, "0xc0304a6f non-evictable");
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 && pflags == 0x10405ull,
        "0xc0304a6f flags=%#llx", (unsigned long long)pflags);
  clear_flag = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_MARK_PURGEABLE_CTL, &clear_flag, 0) == 0, "clear non-evictable");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "cleared non-evictable");
  close(ro);

  // Package directory (S_ISDIR) via 0xc0184a4f.
  const char* pkg = "/private/var/tmp/fpdir-dl/pkg_dir";
  rmdir(pkg);
  CHECK(mkdir(pkg, 0755) == 0, "mkdir pkg_dir");
  int pfd = open(pkg, O_RDONLY | O_DIRECTORY);
  CHECK(pfd >= 0, "open pkg_dir");
  uint64_t d_args[3] = { 0x10104ull | 0x800ull | (5ull << 28), 0x111ull, 0 };
  CHECK(syscall(SYS_ffsctl, pfd, APFS_SET_EVICTABLE_CTL, d_args, 0) == 0, "0xc0184a4f on pkg_dir");
  CHECK((get_ext_flags(pfd, NULL, NULL) & EF_IS_PURGEABLE) != 0, "pkg_dir EF_IS_PURGEABLE");
  CHECK(syscall(SYS_ffsctl, pfd, APFS_GET_PURGEABLE_FLAGS, &pflags, 0) == 0 &&
        (pflags & 0x100ull) != 0 && (pflags & 0x8e00ull) == 0x800ull, "pkg_dir 0x40084a47");
  clear_flag = 0;
  CHECK(syscall(SYS_ffsctl, pfd, APFS_MARK_PURGEABLE_CTL, &clear_flag, 0) == 0, "clear pkg_dir");
  CHECK((get_ext_flags(pfd, NULL, NULL) & EF_IS_PURGEABLE) == 0, "pkg_dir cleared");
  close(pfd);
  rmdir(pkg);

  // Leave `file` marked fault-purgeable so caller can verify unprivileged clear returns EPERM.
  ro = open(file, O_RDONLY);
  CHECK(ro >= 0, "reopen ro for unpriv test");
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, nogen_args, 0) == 0, "re-mark for unpriv test");
  close(ro);
  return 0;
}

// A new record drops the bytes of the old version, and does not make them complete.
static int prov_dl_replace_mode(const char* file, const char* src_half) {
  int dst = open_by_id_flags(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
  int src = open(src_half, O_RDONLY);
  CHECK(dst >= 0 && src >= 0, "prov-dl-replace open");
  CHECK(fcntl(src, F_MOVEDATAEXTENTS, dst) == 0, "prov-dl-replace move");
  CHECK(replace_record(NULL, dst, FAULT_MAGIC, 4096, 0x55, 0) == 0, "prov-dl-replace new record");
  errno = 0;
  CHECK(unset_dataless(dst) < 0 && errno == EINVAL, "prov-dl-replace clear after new record EINVAL");
  close(src);
  close(dst);
  return 0;
}

// Moves until killed (no `once`), or once and then clears. Exit 3: another fill took over.
static int prov_dl_loop_mode(const char* file, const char* from, int once) {
  int dst = open_by_id_flags(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
  int src = open(from, O_RDONLY);
  CHECK(dst >= 0 && src >= 0, "prov-dl-loop open");
  do {
    if (fcntl(src, F_MOVEDATAEXTENTS, dst) != 0) {
      CHECK(once && (errno == EBUSY || errno == ENOTSUP), "prov-dl-loop move errno %d", errno);
      return 3;
    }
  } while (!once);
  if (unset_dataless(dst) != 0) {
    CHECK(errno == EINVAL, "prov-dl-loop clear errno %d", errno);
    return 3;
  }
  return 0;
}

static int prov_dl_dir_clear_mode(const char* dir) {
  int dfd = open(dir, O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "prov-dl-dir-clear open");
  CHECK(unset_dataless(dfd) == 0, "prov-dl-dir-clear 0x80044a7a");
  CHECK(replace_record(NULL, dfd, FAULT_MAGIC, 0xfffd, 0x62, 0) == 0, "package folder set_evictable is accepted");
  struct stat dir_st;
  CHECK(fstat(dfd, &dir_st) == 0 && !(dir_st.st_flags & SF_DATALESS), "folder stays clear");
  close(dfd);
  return 0;
}

static int prov_dl_send_fd_mode(const char* file, const char* sock_str) {
  int sock = atoi(sock_str);
  int fd = open(file, O_RDWR | O_NONBLOCK | O_NOFOLLOW);
  CHECK(fd >= 0, "prov-dl-send-fd open O_RDWR");
  char byte = 'P';
  struct iovec iov = { &byte, 1 };
  union {
    struct cmsghdr hdr;
    char buf[CMSG_SPACE(sizeof(int))];
  } ctrl;
  memset(&ctrl, 0, sizeof ctrl);
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctrl.buf;
  msg.msg_controllen = sizeof ctrl.buf;
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  CHECK(sendmsg(sock, &msg, 0) == 1, "prov-dl-send-fd sendmsg");
  close(fd);
  close(sock);
  return 0;
}

static int prov_dl_fork_exec_mode(const char* file, const char* src_path) {
  int fd = open(file, O_RDWR | O_NONBLOCK | O_NOFOLLOW);
  CHECK(fd >= 0, "prov-dl-fork-exec open O_RDWR");
  int fl = fcntl(fd, F_GETFD);
  CHECK(fl >= 0 && fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC) == 0, "clear FD_CLOEXEC");
  pid_t pid = fork();
  CHECK(pid >= 0, "fork in prov-dl-fork-exec");
  if (pid == 0) {
    char fd_str[32];
    snprintf(fd_str, sizeof fd_str, "%d", fd);
    char* argv[5] = { (char*)g_self_bin, (char*)"--unpriv-fd", fd_str, (char*)src_path, NULL };
    execv(g_self_bin, argv);
    _exit(127);
  }
  close(fd);
  int st = 0;
  CHECK(waitpid(pid, &st, 0) == pid, "waitpid unpriv child");
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "unpriv-fd child failed (status=%#x)", st);
  return 0;
}

static int unpriv_fd_mode(const char* fd_str, const char* src_path) {
  int fd = atoi(fd_str);
  check_direct_writes_blocked(fd, 1);
  errno = 0;
  CHECK(ftruncate(fd, 0) < 0 && errno == EBUSY, "unpriv ftruncate(0) on inherited/passed placeholder EBUSY");
  errno = 0;
  CHECK(unset_dataless(fd) < 0 && errno == EPERM, "unpriv 0x80044a7a on inherited/passed placeholder EPERM");
  errno = 0;
  CHECK(fremovexattr(fd, "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "unpriv fremovexattr on inherited/passed placeholder EBUSY");
  int src = open(src_path, O_RDONLY);
  CHECK(src >= 0, "unpriv open src");
  errno = 0;
  CHECK(fcntl(src, F_MOVEDATAEXTENTS, fd) < 0 && errno == EPERM,
        "unpriv F_MOVEDATAEXTENTS on inherited/passed placeholder EPERM");
  close(src);
  close(fd);
  return 0;
}

static int prov_dl_off_mode(const char* file) {
  errno = 0;
  CHECK(open(file, O_WRONLY | O_NONBLOCK | O_NOFOLLOW) < 0 && errno == EBUSY,
        "prov off-mode open O_WRONLY placeholder EBUSY");
  int ro = open(file, O_RDONLY);
  CHECK(ro >= 0, "prov off-mode open RO");
  errno = 0;
  CHECK(unset_dataless(ro) < 0 && errno == ENOTSUP, "prov off-mode 0x80044a7a ENOTSUP");
  errno = 0;
  CHECK(fcntl(ro, F_MOVEDATAEXTENTS, ro) < 0 && errno == EPERM, "prov off-mode F_MOVEDATAEXTENTS EPERM");
  uint64_t off_args[3] = { 0x10904ull, 0, 0 };
  errno = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_SET_EVICTABLE_CTL, off_args, 0) < 0 && errno == ENOTSUP,
        "prov off-mode 0xc0184a4f ENOTSUP");
  uint64_t off_flag = 0x10104ull;
  errno = 0;
  CHECK(syscall(SYS_ffsctl, ro, APFS_MARK_PURGEABLE_CTL, &off_flag, 0) < 0 && errno == ENOTSUP,
        "prov off-mode 0xc0084a44 fault ENOTSUP");
  uint64_t off_out = 1;
  CHECK(syscall(SYS_ffsctl, ro, APFS_GET_PURGEABLE_FLAGS, &off_out, 0) == 0 && off_out == 0,
        "prov off-mode 0x40084a47 == 0");
  CHECK((get_ext_flags(ro, NULL, NULL) & EF_IS_PURGEABLE) == 0, "prov off-mode EF_IS_PURGEABLE == 0");
  close(ro);
  return 0;
}

// The provider rewrites the record of a placeholder; nothing else may be turned into one this way.
static int prov_replace_mode(const char* file, const char* ordinary) {
  // A folder that waits for its listing: the provider's own request (fsetxattr, options 0).
  const char* folder = "/private/var/tmp/fpdir-lab/live/replaced";
  CHECK(mkdir(folder, 0755) == 0, "mkdir folder");
  int dir = open(folder, O_RDONLY | O_DIRECTORY);
  CHECK(dir >= 0, "open folder");
  // As for a complete package folder: accepted, and nothing is recorded.
  struct stat plain;
  CHECK(replace_record(NULL, dir, FAULT_MAGIC, 3, 0x75, 0) == 0, "folder without a record");
  CHECK(fstat(dir, &plain) == 0 && !(plain.st_flags & SF_DATALESS), "folder without a record stays plain");
  CHECK(set_decmpfs_hdr(dir, 2, 0x75) == 0, "mark folder");
  CHECK(replace_record(NULL, dir, FAULT_MAGIC, 3, 0x76, 0) == 0, "prov replaces a folder's record");
  uint8_t record[64];
  uint64_t entries = 0;
  CHECK(fgetxattr(dir, "com.apple.decmpfs", record, sizeof record, 0, XATTR_SHOWCOMPRESSION) == 36, "folder's record");
  memcpy(&entries, record + 8, 8);
  CHECK(entries == 3 && record[20] == 0x76, "folder's record is the new one");
  CHECK(fremovexattr(dir, "com.apple.decmpfs", 0) == 0, "clear folder");
  close(dir);
  CHECK(rmdir(folder) == 0, "rmdir folder");
  struct stat st;
  int fd = open(file, O_RDONLY);
  CHECK(fd >= 0, "prov open RO placeholder");
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 12345, 0x71, XATTR_SHOWCOMPRESSION) == 0, "prov fsetxattr record");
  CHECK(stat(file, &st) == 0 && st.st_size == 12345 && (st.st_flags & SF_DATALESS), "record size %lld",
        (long long)st.st_size);
  CHECK(replace_record(file, -1, FAULT_MAGIC, 23456, 0x72, XATTR_SHOWCOMPRESSION | XATTR_REPLACE) == 0,
        "prov setxattr record");
  CHECK(stat(file, &st) == 0 && st.st_size == 23456 && (st.st_flags & SF_DATALESS), "record size by path");
  char b[8];
  errno = 0;
  CHECK(read(fd, b, sizeof b) < 0, "a replaced record must not read as an empty file");
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 23456, 0x73, 0) == 0, "prov fsetxattr record, options 0");
  errno = 0;
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 1, 0x73, XATTR_SHOWCOMPRESSION | XATTR_CREATE) < 0 && errno == ENOTSUP,
        "XATTR_CREATE");
  errno = 0;
  CHECK(replace_record(NULL, fd, 0x12345678u, 1, 0x73, XATTR_SHOWCOMPRESSION) < 0 && errno == ENOTSUP, "bad record");
  CHECK(stat(file, &st) == 0 && st.st_size == 23456, "refusals leave the record");
  close(fd);
  // Empty and with contents: neither has a record to replace.
  int of = open(ordinary, O_CREAT | O_RDWR | O_TRUNC, 0644);
  CHECK(of >= 0, "create ordinary");
  errno = 0;
  CHECK(replace_record(NULL, of, FAULT_MAGIC, 5, 0x74, XATTR_SHOWCOMPRESSION) < 0 && errno == ENOTSUP, "ordinary empty");
  CHECK(write(of, "hello", 5) == 5, "write ordinary");
  errno = 0;
  CHECK(replace_record(NULL, of, FAULT_MAGIC, 5, 0x74, XATTR_SHOWCOMPRESSION) < 0 && errno == ENOTSUP, "ordinary full");
  CHECK(pread(of, b, 5, 0) == 5 && !memcmp(b, "hello", 5), "ordinary keeps its contents");
  CHECK(fstat(of, &st) == 0 && !(st.st_flags & SF_DATALESS), "ordinary is no placeholder");
  close(of);
  CHECK(unlink(ordinary) == 0, "unlink ordinary");
  return 0;
}

static void test_stale_fd_cache_and_recv(void) {
  // Create ordinary non-empty file, ordinary 0-byte file, and dataless regular placeholder.
  int nf = open("/private/var/tmp/fpdir-lab/live/normfile", O_CREAT | O_RDWR | O_TRUNC, 0644);
  CHECK(nf >= 0 && write(nf, "abcdef", 6) == 6, "create normfile");
  close(nf);
  int nz = open("/private/var/tmp/fpdir-lab/live/normzero", O_CREAT | O_RDWR | O_TRUNC, 0644);
  CHECK(nz >= 0, "create normzero");
  close(nz);
  int ph = open("/private/var/tmp/fpdir-lab/live/reg_ph2", O_CREAT | O_RDWR | O_TRUNC, 0644);
  CHECK(ph >= 0 && set_decmpfs_hdr(ph, 8192, 0x66) == 0, "mark reg_ph2");
  close(ph);

  // 1A. Ordinary truncate -> immediately placeholder truncate / removexattr / open(O_RDWR)
  //     Must NOT reuse a stale 'clean' fd slot from raw-closed private fd!
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/normfile", 4) == 0, "truncate normfile");
  errno = 0;
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/reg_ph2", 10) < 0 && errno == EBUSY,
        "truncate placeholder right after norm truncate MUST fail EBUSY");
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/normfile", 3) == 0, "truncate normfile #2");
  errno = 0;
  CHECK(removexattr("/private/var/tmp/fpdir-lab/live/reg_ph2", "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "removexattr placeholder right after norm truncate MUST fail EBUSY");
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/normfile", 2) == 0, "truncate normfile #3");
  errno = 0;
  CHECK(open("/private/var/tmp/fpdir-lab/live/reg_ph2", O_RDWR) < 0 && errno == EBUSY,
        "open O_RDWR placeholder right after norm truncate MUST fail EBUSY");

  // 1B. Ordinary clonefile -> immediately placeholder clonefile (MUST fail EAGAIN!)
  unlink("/private/var/tmp/fpdir-lab/live/normfile2");
  unlink("/private/var/tmp/fpdir-lab/live/reg_ph2_clone");
  CHECK(clonefile("/private/var/tmp/fpdir-lab/live/normfile", "/private/var/tmp/fpdir-lab/live/normfile2", 0) == 0,
        "clonefile normfile");
  errno = 0;
  CHECK(clonefile("/private/var/tmp/fpdir-lab/live/reg_ph2", "/private/var/tmp/fpdir-lab/live/reg_ph2_clone", 0) < 0 &&
        errno == EAGAIN, "clonefile placeholder right after norm clonefile MUST fail EAGAIN");

  // 1C. Refused open(placeholder, O_WRONLY) -> immediately pipe() write/read,
  //     ordinary truncate, and ordinary 0-byte open(O_RDWR)
  errno = 0;
  CHECK(open("/private/var/tmp/fpdir-lab/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
        "refused open placeholder O_WRONLY");
  int pfd[2];
  CHECK(pipe(pfd) == 0, "pipe after refused placeholder open");
  CHECK(write(pfd[1], "Z", 1) == 1, "pipe write after refused placeholder open must NOT fail EBUSY");
  char pb = 0;
  CHECK(read(pfd[0], &pb, 1) == 1 && pb == 'Z', "pipe read after refused placeholder open");
  close(pfd[1]);
  CHECK(read(pfd[0], &pb, 1) == 0, "pipe EOF after refused placeholder open must NOT fail EAGAIN");
  close(pfd[0]);

  errno = 0;
  CHECK(open("/private/var/tmp/fpdir-lab/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
        "refused open placeholder O_WRONLY #2");
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/normfile", 1) == 0,
        "truncate ordinary file after refused placeholder open must NOT fail EBUSY");

  errno = 0;
  CHECK(open("/private/var/tmp/fpdir-lab/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
        "refused open placeholder O_WRONLY #3");
  int oz = open("/private/var/tmp/fpdir-lab/live/normzero", O_RDWR);
  CHECK(oz >= 0, "open ordinary 0-byte file O_RDWR after refused placeholder open must NOT fail EBUSY");
  close(oz);

  // 2. SCM_RIGHTS & fileport_makefd receive of a placeholder fd
  int ro_ph = open("/private/var/tmp/fpdir-lab/live/reg_ph2", O_RDONLY);
  CHECK(ro_ph >= 0, "open reg_ph2 RO");
  // Touch an ordinary file via truncate right before receiving to maximize slot reuse pressure
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/normfile", 1) == 0, "truncate norm before SCM_RIGHTS");
  int rfd = send_recv_fd(ro_ph);
  CHECK(rfd >= 0, "received SCM_RIGHTS fd");
  char rbuf[8];
  errno = 0;
  CHECK(read(rfd, rbuf, sizeof rbuf) < 0 && errno == EAGAIN, "SCM_RIGHTS placeholder fd read MUST fail EAGAIN");
  close(rfd);

  uint32_t fport = 0;
  CHECK(syscall(SYS_fileport_makeport, ro_ph, &fport) == 0 && fport != 0, "fileport_makeport");
  CHECK(truncate("/private/var/tmp/fpdir-lab/live/normfile", 1) == 0, "truncate norm before fileport_makefd");
  int fpfd = (int)syscall(SYS_fileport_makefd, fport);
  CHECK(fpfd >= 0, "fileport_makefd");
  errno = 0;
  CHECK(read(fpfd, rbuf, sizeof rbuf) < 0 && errno == EAGAIN, "fileport_makefd placeholder fd read MUST fail EAGAIN");
  close(fpfd);
  close(ro_ph);

  errno = 0;
  CHECK(replace_record("/private/var/tmp/fpdir-lab/live/reg_ph2", -1, FAULT_MAGIC, 1, 0x70, XATTR_SHOWCOMPRESSION) < 0 &&
        errno == ENOTSUP, "record replaced without the entitlement");
  CHECK(run_helper(g_prov_bin, "--prov-replace", "/private/var/tmp/fpdir-lab/live/reg_ph2",
                   "/private/var/tmp/fpdir-lab/live/ordinary") == 0, "fpdir-prov replaces the record");

  // Entitled provider in-place fill still returns EBUSY
  CHECK(run_helper(g_prov_bin, "--prov-inplace", "/private/var/tmp/fpdir-lab/live/reg_ph2", "") == 0,
        "fpdir-prov in-place fill still EBUSY");
}

static void test_openbyid_ro_trunc_0444(void) {
  // openbyid_np(O_RDONLY | O_TRUNC) on a 0444 file as non-root MUST fail EACCES
  // and MUST NOT empty the file!
  const char* p = "/private/var/tmp/fpdir-lab/live/ro444";
  chmod(p, 0644);
  unlink(p);
  int fd = open(p, O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(fd >= 0 && write(fd, "keep", 4) == 4, "create ro444");
  close(fd);
  CHECK(chmod(p, 0444) == 0, "chmod ro444 0444");

  struct stat st;
  CHECK(stat(p, &st) == 0 && st.st_size == 4, "stat ro444");
  struct statfs sfs;
  CHECK(statfs(p, &sfs) == 0, "statfs ro444");
  uint64_t ino = st.st_ino;

  pid_t child = fork();
  CHECK(child >= 0, "fork for non-root ro444 check");
  if (child == 0) {
    if (geteuid() == 0) {
      if (setgid(501) != 0 || setuid(501) != 0) _exit(90);
    }
    errno = 0;
    int h = (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &ino, O_RDONLY | O_TRUNC);
    if (h >= 0) {
      close(h);
      _exit(91);
    }
    if (errno != EACCES) _exit(92);
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child, "waitpid ro444");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "non-root openbyid_np(O_RDONLY|O_TRUNC) on 0444 failed check (exit=%d)",
        WIFEXITED(status) ? WEXITSTATUS(status) : -1);
  CHECK(stat(p, &st) == 0 && st.st_size == 4, "ro444 file was truncated! size=%lld", (long long)st.st_size);
}

static void verify_unpriv_sees_dataless(const char* ph_path, int ro_fd, int64_t logical_sz, const char* tag) {
  struct stat st;
  CHECK(stat(ph_path, &st) == 0, "%s stat", tag);
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED),
        "%s stat flags=%#x", tag, st.st_flags);
  CHECK(st.st_size == logical_sz, "%s stat size=%lld want=%lld", tag, (long long)st.st_size, (long long)logical_sz);

  CHECK(fstat(ro_fd, &st) == 0, "%s fstat", tag);
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED),
        "%s fstat flags=%#x", tag, st.st_flags);
  CHECK(st.st_size == logical_sz, "%s fstat size=%lld want=%lld", tag, (long long)st.st_size, (long long)logical_sz);

  int64_t gsz = -1;
  uint32_t gfl = 0;
  get_attr_size_flags(ph_path, &gsz, &gfl);
  CHECK((gfl & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "%s getattrlist flags=%#x", tag, gfl);
  CHECK(gsz == logical_sz, "%s getattrlist size=%lld want=%lld", tag, (long long)gsz, (long long)logical_sz);

  char buf[64];
  struct iovec iov = { buf, sizeof buf };
  errno = 0;
  CHECK(read(ro_fd, buf, sizeof buf) < 0 && errno == EAGAIN, "%s read EAGAIN", tag);
  errno = 0;
  CHECK(pread(ro_fd, buf, sizeof buf, 0) < 0 && errno == EAGAIN, "%s pread EAGAIN", tag);
  errno = 0;
  CHECK(readv(ro_fd, &iov, 1) < 0 && errno == EAGAIN, "%s readv EAGAIN", tag);
  errno = 0;
  CHECK(preadv(ro_fd, &iov, 1, 0) < 0 && errno == EAGAIN, "%s preadv EAGAIN", tag);
  errno = 0;
  CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, ro_fd, 0) == MAP_FAILED && errno == EAGAIN, "%s mmap EAGAIN", tag);
  CHECK(lseek(ro_fd, 0, SEEK_END) == (off_t)logical_sz, "%s lseek SEEK_END", tag);
  CHECK(lseek(ro_fd, 0, SEEK_SET) == 0, "%s lseek SEEK_SET", tag);
#ifdef SEEK_DATA
  errno = 0;
  CHECK(lseek(ro_fd, 0, SEEK_DATA) < 0 && errno == EAGAIN, "%s lseek SEEK_DATA EAGAIN", tag);
#endif
  const char* cldst = "/private/var/tmp/fpdir-dl/clone_out";
  unlink(cldst);
  errno = 0;
  CHECK(clonefile(ph_path, cldst, 0) < 0 && errno == EAGAIN, "%s clonefile EAGAIN", tag);
  errno = 0;
  CHECK(fclonefileat(ro_fd, AT_FDCWD, cldst, 0) < 0 && errno == EAGAIN, "%s fclonefileat EAGAIN", tag);
  errno = 0;
  CHECK(open(ph_path, O_WRONLY | O_TRUNC) < 0 && errno == EBUSY, "%s open O_WRONLY|O_TRUNC EBUSY", tag);
  errno = 0;
  CHECK(open(ph_path, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "%s open O_RDONLY|O_TRUNC EBUSY", tag);
}

static void cleanup_dl_dir(void) {
  unlink("/private/var/tmp/fpdir-dl/ph");
  unlink("/private/var/tmp/fpdir-dl/ph_zero");
  unlink("/private/var/tmp/fpdir-dl/src_half");
  unlink("/private/var/tmp/fpdir-dl/src_full");
  unlink("/private/var/tmp/fpdir-dl/ready");
  unlink("/private/var/tmp/fpdir-dl/big_a");
  unlink("/private/var/tmp/fpdir-dl/big_b");
  unlink("/private/var/tmp/fpdir-dl/clone_out");
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-dl/dclear", AT_REMOVEDIR_DATALESS);
  rmdir("/private/var/tmp/fpdir-dl/dclear");
  rmdir("/private/var/tmp/fpdir-dl");
}

static pid_t spawn_prov(const char* mode, const char* file, const char* from) {
  char* argv[5] = { (char*)g_prov_bin, (char*)mode, (char*)file, (char*)from, NULL };
  pid_t pid = -1;
  CHECK(posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0, "spawn %s", mode);
  return pid;
}

// Every byte is `pat` and there are `len` of them.
static void check_whole(const char* path, size_t len, uint8_t pat, const char* what) {
  static uint8_t buf[1 << 20];
  struct stat st;
  CHECK(stat(path, &st) == 0 && (size_t)st.st_size == len, "%s size %lld", what, (long long)st.st_size);
  int fd = open(path, O_RDONLY);
  CHECK(fd >= 0, "%s open", what);
  size_t seen = 0;
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) != 0; seen += (size_t)n) {
    CHECK(n > 0, "%s read errno %d", what, errno);
    check_pattern_buf(buf, (size_t)n, pat, what);
  }
  CHECK(seen == len, "%s read %zu of %zu", what, seen, len);
  close(fd);
}

static void test_download_materialize(const char* sub) {
  cleanup_dl_dir();
  CHECK(mkdir("/private/var/tmp/fpdir-dl", 0755) == 0, "mkdir fpdir-dl");
  const char* ph = "/private/var/tmp/fpdir-dl/ph";
  const char* src_half = "/private/var/tmp/fpdir-dl/src_half";
  const char* src_full = "/private/var/tmp/fpdir-dl/src_full";
  const char* ready = "/private/var/tmp/fpdir-dl/ready";
  make_pattern_file(src_half, 4096, 0x33);
  make_pattern_file(src_full, 8192, 0x5a);

  // Helper macro to create fresh placeholder
#define MAKE_DL_PH(path_, sz_, tag_) do { \
    unlink(path_); \
    int _f = open(path_, O_CREAT | O_RDWR | O_EXCL, 0644); \
    CHECK(_f >= 0 && set_decmpfs_hdr(_f, (sz_), (tag_)) == 0, "create dl placeholder %s", path_); \
    close(_f); \
  } while (0)

  // Remove Download, and the download after it
  if (!sub || strcmp(sub, "dl_evict") == 0) {
    const char* link2 = "/private/var/tmp/fpdir-dl/ready";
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
    unlink(link2);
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
    unlink(ph);
    printf("LAB dl_evict ok\n");
  }

  // Concurrent close/dup2 reuse during F_MOVEDATAEXTENTS must never touch unrelated files.
  if (!sub || strcmp(sub, "dl_reuse") == 0) {
    const char* big_src = "/private/var/tmp/fpdir-dl/big_a";
    make_pattern_file(big_src, 256 * 1024, 0x41);
    CHECK(run_helper(g_prov_bin, "--prov-dl-reuse", ph, big_src) == 0, "dl_reuse");
    unlink(big_src);
    printf("LAB dl_reuse ok\n");
  }

  // Purgeable flags & ATTR_CMNEXT_EXT_FLAGS (EF_IS_PURGEABLE)
  if (!sub || strcmp(sub, "dl_purgeable") == 0) {
    make_pattern_file(ph, 8192, 0x5a);
    // Unprivileged callers cannot set fault-purgeable.
    int ufd = open(ph, O_RDWR);
    CHECK(ufd >= 0, "unpriv open ph");
    uint64_t uargs[3] = { 0x10904ull, 0, 0 };
    errno = 0;
    CHECK(syscall(SYS_ffsctl, ufd, APFS_SET_EVICTABLE_CTL, uargs, 0) < 0 && errno == EPERM,
          "unpriv 0xc0184a4f expected EPERM");
    uint64_t uflag = 0x10104ull;
    errno = 0;
    CHECK(syscall(SYS_ffsctl, ufd, APFS_MARK_PURGEABLE_CTL, &uflag, 0) < 0 && errno == EPERM,
          "unpriv 0xc0084a44 fault expected EPERM");
    close(ufd);

    CHECK(run_helper(g_prov_bin, "--prov-dl-purgeable", ph, src_full) == 0, "dl_purgeable prov");

    // Provider left `ph` marked fault-purgeable: unprivileged clear must fail with EPERM.
    ufd = open(ph, O_RDONLY);
    CHECK(ufd >= 0, "unpriv reopen ph");
    CHECK((get_ext_flags(ufd, NULL, NULL) & EF_IS_PURGEABLE) != 0, "unpriv sees EF_IS_PURGEABLE");
    uint64_t clr = 0;
    errno = 0;
    CHECK(syscall(SYS_ffsctl, ufd, APFS_MARK_PURGEABLE_CTL, &clr, 0) < 0 && errno == EPERM,
          "unpriv clear fault-purgeable expected EPERM");
    close(ufd);
    unlink(ph);
    // FSE_DOCID_CREATED (11) & FSE_DOCID_CHANGED (12): revisiond follows a document to its new file with these.
    {
      int fdev = open("/dev/fsevents", O_RDONLY);
      CHECK(fdev >= 0, "open /dev/fsevents for document IDs");
      int8_t elist[15];
      memset(elist, 0, sizeof elist);
      elist[11] = elist[12] = 1;
      int32_t wfd = -1;
      struct { int8_t* list; int32_t count, depth; int32_t* fd; } cargs = { elist, 15, 64, &wfd };
      CHECK(ioctl(fdev, _IOW('s', 1, cargs), &cargs) == 0 && wfd >= 0, "FSEVENTS_CLONE document IDs");
      close(fdev);
      const char* doc = "/private/var/tmp/fpdir-dl/doc_ev";
      const char* tmp = "/private/var/tmp/fpdir-dl/doc_ev.tmp";
      struct stat a, b;
      uint64_t id = 0, id2 = 0;
      unlink(doc);
      unlink(tmp);
      int f = open(doc, O_CREAT | O_RDWR | O_EXCL, 0644);
      CHECK(f >= 0 && fstat(f, &a) == 0, "create doc_ev");
      CHECK(fchflags(f, UF_TRACKED) == 0, "track doc_ev");
      CHECK(next_docid_event(wfd, 11, a.st_dev, 0, a.st_ino, &id) && id, "FSE_DOCID_CREATED for a tracked file");
      CHECK(fchflags(f, UF_TRACKED) == 0, "track doc_ev again");
      close(f);
      // A safe save: the ID goes on to the file that takes the name.
      f = open(tmp, O_CREAT | O_RDWR | O_EXCL, 0644);
      CHECK(f >= 0 && fstat(f, &b) == 0, "create doc_ev.tmp");
      close(f);
      CHECK(rename(tmp, doc) == 0, "save over doc_ev");
      CHECK(next_docid_event(wfd, 12, a.st_dev, a.st_ino, b.st_ino, &id2) && id2 == id,
            "FSE_DOCID_CHANGED after a save: id=%llu want=%llu", id2, id);
      // An ordinary move keeps it on the same file.
      CHECK(rename(doc, tmp) == 0, "move doc_ev");
      struct pollfd pf = { wfd, POLLIN, 0 };
      CHECK(poll(&pf, 1, 100) == 0, "a move or a repeated flag must not emit document ID events");
      unlink(tmp);
      close(wfd);
    }

    // Which file has a document ID, as GenerationalStorage asks the volume.
    {
      struct { uint32_t id, version; uint64_t ino; } q = { 0, 1, 0 };
      ProvTestDir ptd;
      CHECK(prov_test_dir_create(&ptd, "docid") == 0, "create CloudStorage test dir");
      char sub[320], one[360], two[360];
      snprintf(sub, sizeof sub, "%s/docs", ptd.dir);
      snprintf(one, sizeof one, "%s/docs/one", ptd.dir);
      snprintf(two, sizeof two, "%s/docs/two", ptd.dir);
      const unsigned long ask = 0xc0104a5dul;
      CHECK(mkdir(sub, 0755) == 0, "mkdir docs");
      int f = open(one, O_CREAT | O_RDWR | O_EXCL, 0644);
      struct stat a, b;
      CHECK(f >= 0 && fstat(f, &a) == 0 && fchflags(f, UF_TRACKED) == 0, "track docs/one");
      close(f);
      struct attrlist al = { .bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_DOCUMENT_ID };
      struct __attribute__((packed)) { uint32_t len, id; } got;
      CHECK(getattrlist(one, &al, &got, sizeof got, 0) == 0 && got.id, "document ID of docs/one");
      q.id = got.id;
      CHECK(fsctl("/private/var", ask, &q, 1) == 0 && q.ino == a.st_ino, "file by document ID: ino=%llu", q.ino);
      // After a move, and after a safe save gave the ID to another file.
      CHECK(rename(one, two) == 0, "move docs/one");
      q.ino = 0;
      CHECK(fsctl("/private/var", ask, &q, 1) == 0 && q.ino == a.st_ino, "file by document ID after a move");
      f = open(one, O_CREAT | O_RDWR | O_EXCL, 0644);
      CHECK(f >= 0 && fstat(f, &b) == 0, "create docs/one");
      close(f);
      CHECK(rename(one, two) == 0, "save over docs/two");
      q.ino = 0;
      CHECK(fsctl("/private/var", ask, &q, 1) == 0 && q.ino == b.st_ino && b.st_ino != a.st_ino,
            "file by document ID after a save: ino=%llu want=%llu", q.ino, (uint64_t)b.st_ino);
      errno = 0;
      CHECK(fsctl("/", ask, &q, 1) < 0 && errno == ENOTSUP, "document ID on another volume");
      unlink(two);
      errno = 0;
      CHECK(fsctl("/private/var", ask, &q, 1) < 0 && errno == ENOTSUP, "document ID of a removed file");
      rmdir(sub);
      prov_test_dir_cleanup(&ptd);
    }

    // FSE_XATTR_MODIFIED (9) & FSE_XATTR_REMOVED (10) in a file provider folder (e.g. Keep Downloaded pinned#PX).
    {
      int fdev = open("/dev/fsevents", O_RDONLY);
      CHECK(fdev >= 0, "open /dev/fsevents");
      int8_t elist[15];
      memset(elist, 0, sizeof elist);
      elist[9] = 1;   // FSE_XATTR_MODIFIED
      elist[10] = 1;  // FSE_XATTR_REMOVED
      int32_t wfd = -1;
      struct { int8_t* list; int32_t count, depth; int32_t* fd; } cargs = { elist, 15, 64, &wfd };
      CHECK(ioctl(fdev, _IOW('s', 1, cargs), &cargs) == 0 && wfd >= 0, "FSEVENTS_CLONE xattr");
      close(fdev);

      ProvTestDir ptd;
      CHECK(prov_test_dir_create(&ptd, "xev") == 0, "create CloudStorage xev dir");
      char pfile[320], psub[320], dfile[320];
      snprintf(pfile, sizeof pfile, "%s/xev_pin", ptd.dir);
      snprintf(psub, sizeof psub, "%s/xev_dir", ptd.dir);
      snprintf(dfile, sizeof dfile, "%s/xev_dl", ptd.dir);
      unlink(pfile);
      int pfd = open(pfile, O_CREAT | O_RDWR | O_EXCL, 0644);
      CHECK(pfd >= 0, "create xev_pin");

      // Helper to read one fsevents record and check its type and path suffix.
      uint8_t ebuf[4096];
      struct pollfd pf = { wfd, POLLIN, 0 };
      const char* pin_key = "com.apple.fileprovider.pinned#PX";
      CHECK(fsetxattr(pfd, pin_key, "1", 1, 0, 0) == 0, "fsetxattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected FSE_XATTR_MODIFIED after fsetxattr");
      ssize_t en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read FSE_XATTR_MODIFIED");
      int32_t etype = 0;
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 9 && memmem(ebuf, (size_t)en, "xev_pin", 7) != NULL,
            "fsetxattr event type=%d (want 9)", etype);

      CHECK(fremovexattr(pfd, pin_key, 0) == 0, "fremovexattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected FSE_XATTR_REMOVED after fremovexattr");
      en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read FSE_XATTR_REMOVED");
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 10 && memmem(ebuf, (size_t)en, "xev_pin", 7) != NULL,
            "fremovexattr event type=%d (want 10)", etype);
      close(pfd);

      // Path-based setxattr / removexattr also emit 9 / 10.
      CHECK(setxattr(pfile, pin_key, "1", 1, 0, 0) == 0, "setxattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected FSE_XATTR_MODIFIED after setxattr");
      en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read path FSE_XATTR_MODIFIED");
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 9 && memmem(ebuf, (size_t)en, "xev_pin", 7) != NULL,
            "setxattr event type=%d (want 9)", etype);

      CHECK(removexattr(pfile, pin_key, 0) == 0, "removexattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected FSE_XATTR_REMOVED after removexattr");
      en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read path FSE_XATTR_REMOVED");
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 10 && memmem(ebuf, (size_t)en, "xev_pin", 7) != NULL,
            "removexattr event type=%d (want 10)", etype);

      // Directory inside provided folder also emits 9 / 10 (e.g. Keep Downloaded on a folder).
      rmdir(psub);
      CHECK(mkdir(psub, 0755) == 0, "mkdir xev_dir");
      int dfd2 = open(psub, O_RDONLY | O_DIRECTORY);
      CHECK(dfd2 >= 0, "open xev_dir");
      CHECK(fsetxattr(dfd2, pin_key, "1", 1, 0, 0) == 0, "dir fsetxattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected dir FSE_XATTR_MODIFIED");
      en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read dir FSE_XATTR_MODIFIED");
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 9 && memmem(ebuf, (size_t)en, "xev_dir", 7) != NULL,
            "dir fsetxattr event type=%d (want 9)", etype);
      CHECK(fremovexattr(dfd2, pin_key, 0) == 0, "dir fremovexattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected dir FSE_XATTR_REMOVED");
      en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read dir FSE_XATTR_REMOVED");
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 10 && memmem(ebuf, (size_t)en, "xev_dir", 7) != NULL,
            "dir fremovexattr event type=%d (want 10)", etype);
      close(dfd2);
      rmdir(psub);

      // Dataless file inside provided folder emits FSE_XATTR_MODIFIED without materializing.
      unlink(dfile);
      int df = open(dfile, O_CREAT | O_RDWR | O_EXCL, 0644);
      CHECK(df >= 0 && set_decmpfs_hdr(df, 4096, 0x55) == 0, "create dataless xev_dl");
      CHECK(fsetxattr(df, pin_key, "1", 1, 0, 0) == 0, "dataless fsetxattr pinned#PX");
      CHECK(poll(&pf, 1, 1000) == 1, "expected dataless FSE_XATTR_MODIFIED");
      en = read(wfd, ebuf, sizeof ebuf);
      CHECK(en >= 10, "read dataless FSE_XATTR_MODIFIED");
      memcpy(&etype, ebuf, 4);
      CHECK(etype == 9 && memmem(ebuf, (size_t)en, "xev_dl", 6) != NULL,
            "dataless fsetxattr event type=%d (want 9)", etype);
      struct stat dst;
      CHECK(fstat(df, &dst) == 0 && (dst.st_flags & SF_DATALESS) != 0, "dataless xev_dl stayed dataless");
      close(df);
      unlink(dfile);

      // Outside provided folders: must not emit xattr events.
      const char* ofile = "/private/var/tmp/fpdir-dl/outside_xev";
      unlink(ofile);
      int ofd = open(ofile, O_CREAT | O_RDWR | O_EXCL, 0644);
      CHECK(ofd >= 0, "create outside_xev");
      CHECK(fsetxattr(ofd, pin_key, "1", 1, 0, 0) == 0, "outside fsetxattr");
      CHECK(fremovexattr(ofd, pin_key, 0) == 0, "outside fremovexattr");
      close(ofd);
      unlink(ofile);
      CHECK(poll(&pf, 1, 100) == 0, "unexpected xattr event outside provided folder");

      unlink(pfile);
      prov_test_dir_cleanup(&ptd);
      close(wfd);
    }
    printf("LAB dl_purgeable ok\n");
  }

  // Case 1: dl_open — entitled vs unentitled write-open, O_TRUNC, direct writes, premature clear
  if (!sub || strcmp(sub, "dl_open") == 0) {
    MAKE_DL_PH(ph, 8192, 0x11);
    errno = 0;
    CHECK(open(ph, O_WRONLY) < 0 && errno == EBUSY, "unpriv open O_WRONLY EBUSY");
    errno = 0;
    CHECK(open(ph, O_RDWR) < 0 && errno == EBUSY, "unpriv open O_RDWR EBUSY");
    errno = 0;
    CHECK(open(ph, O_WRONLY | O_TRUNC) < 0 && errno == EBUSY, "unpriv open O_WRONLY|O_TRUNC EBUSY");
    errno = 0;
    CHECK(open(ph, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "unpriv open O_RDONLY|O_TRUNC EBUSY");
    errno = 0;
    CHECK(open_by_id_flags(ph, O_WRONLY) < 0 && errno == EBUSY, "unpriv openbyid_np O_WRONLY EBUSY");
    errno = 0;
    CHECK(open_by_id_flags(ph, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "unpriv openbyid_np O_RDONLY|O_TRUNC EBUSY");
    int ro = open(ph, O_RDONLY);
    CHECK(ro >= 0, "unpriv open RO");
    errno = 0;
    CHECK(unset_dataless(ro) < 0 && errno == EPERM, "unpriv 0x80044a7a EPERM");
    int sfd = open(src_full, O_RDONLY);
    CHECK(sfd >= 0, "open src_full");
    errno = 0;
    CHECK(fcntl(sfd, F_MOVEDATAEXTENTS, ro) < 0 && errno == EPERM, "unpriv F_MOVEDATAEXTENTS EPERM");
    close(sfd);
    close(ro);
    CHECK(run_helper(g_prov_bin, "--prov-inplace", ph, "") == 0, "dl_open prov checks");
    printf("LAB dl_open ok\n");
  }

  // Case 2: dl_partial — half-written (4096/8192) isolated from unpriv read/stat/mmap/clone/O_TRUNC
  if (!sub || strcmp(sub, "dl_partial") == 0) {
    MAKE_DL_PH(ph, 8192, 0x12);
    int ro_before = open(ph, O_RDONLY);
    CHECK(ro_before >= 0, "dl_partial open ro_before");
    CHECK(run_helper(g_prov_bin, "--prov-dl-partial", ph, src_half) == 0,
          "dl_partial prov writes half");
    int ro_after = open(ph, O_RDONLY);
    CHECK(ro_after >= 0, "dl_partial open ro_after");
    verify_unpriv_sees_dataless(ph, ro_before, 8192, "dl_partial(old_fd)");
    verify_unpriv_sees_dataless(ph, ro_after, 8192, "dl_partial(fresh_fd)");
    close(ro_after);
    close(ro_before);
    printf("LAB dl_partial ok\n");
  }

  // Case 3: dl_kill — provider SIGKILLed mid-download leaves placeholder protected
  if (!sub || strcmp(sub, "dl_kill") == 0) {
    MAKE_DL_PH(ph, 8192, 0x13);
    unlink(ready);
    char* argv[6] = {
      (char*)g_prov_bin, (char*)"--prov-dl-partial-sleep",
      (char*)ph, (char*)src_half, (char*)ready, NULL
    };
    pid_t pid = -1;
    CHECK(posix_spawn(&pid, g_prov_bin, NULL, NULL, argv, environ) == 0, "spawn prov sleep");
    struct stat rst;
    int waited = 0;
    while (stat(ready, &rst) != 0 && waited < 500) {
      usleep(10000);
      ++waited;
    }
    CHECK(stat(ready, &rst) == 0, "prov-dl-partial-sleep did not reach ready state");
    CHECK(kill(pid, SIGKILL) == 0, "SIGKILL prov");
    int wst = 0;
    CHECK(waitpid(pid, &wst, 0) == pid && WIFSIGNALED(wst) && WTERMSIG(wst) == SIGKILL,
          "prov exited via SIGKILL (status=%#x)", wst);
    int ro = open(ph, O_RDONLY);
    CHECK(ro >= 0, "dl_kill open ro after kill");
    verify_unpriv_sees_dataless(ph, ro, 8192, "dl_kill(after SIGKILL)");
    close(ro);
    unlink(ready);
    printf("LAB dl_kill ok\n");
  }

  // Case 4: dl_full — full _fpfs_materialize sequence + old fd in parent & forked child + 0-byte + dir
  if (!sub || strcmp(sub, "dl_full") == 0) {
    MAKE_DL_PH(ph, 8192, 0x14);
    int old_ro = open(ph, O_RDONLY);
    CHECK(old_ro >= 0, "dl_full open old_ro");
    // Prime old_ro fd cache with EAGAIN before download!
    char probe[8];
    errno = 0;
    CHECK(read(old_ro, probe, sizeof probe) < 0 && errno == EAGAIN, "dl_full prime old_ro cache EAGAIN");

    // Also open a second process holding old_ro across fork before download!
    int p2c[2], c2p[2];
    CHECK(pipe(p2c) == 0 && pipe(c2p) == 0, "dl_full pipes");
    pid_t child = fork();
    CHECK(child >= 0, "dl_full fork reader");
    if (child == 0) {
      close(p2c[1]);
      close(c2p[0]);
      // Prime child's own per-process fd cache BEFORE download
      errno = 0;
      CHECK(read(old_ro, probe, sizeof probe) < 0 && errno == EAGAIN, "child pre-dl read EAGAIN");
      CHECK(write(c2p[1], "R", 1) == 1, "child ready");
      char go = 0;
      CHECK(read(p2c[0], &go, 1) == 1, "child wait go");
      struct stat cst;
      CHECK(fstat(old_ro, &cst) == 0 && cst.st_size == 8192 &&
            (cst.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0, "child post-dl fstat");
      uint8_t cbuf[8192];
      CHECK(pread(old_ro, cbuf, sizeof cbuf, 0) == 8192, "child post-dl pread old_ro");
      check_pattern_buf(cbuf, sizeof cbuf, 0x5a, "child post-dl bytes");
      void* cm = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, old_ro, 0);
      CHECK(cm != MAP_FAILED, "child post-dl mmap old_ro");
      check_pattern_buf((const uint8_t*)cm, 8192, 0x5a, "child post-dl mmap bytes");
      munmap(cm, 8192);
      _exit(0);
    }
    close(p2c[0]);
    close(c2p[1]);
    char cr = 0;
    CHECK(read(c2p[0], &cr, 1) == 1 && cr == 'R', "wait child ready");

    // Run full download sequence (including partial attempt -> recovery -> complete!)
    CHECK(run_helper(g_prov_bin, "--prov-dl-partial", ph, src_half) == 0, "dl_full partial first");
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "dl_full complete");

    // Parent checks its own old_ro fd immediately after 0x80044a7a
    struct stat pst;
    CHECK(fstat(old_ro, &pst) == 0 && pst.st_size == 8192 &&
          (pst.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0, "parent post-dl fstat old_ro");
    uint8_t pbuf[8192];
    CHECK(pread(old_ro, pbuf, sizeof pbuf, 0) == 8192, "parent post-dl pread old_ro");
    check_pattern_buf(pbuf, sizeof pbuf, 0x5a, "parent post-dl bytes");
    void* pm = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, old_ro, 0);
    CHECK(pm != MAP_FAILED, "parent post-dl mmap old_ro");
    check_pattern_buf((const uint8_t*)pm, 8192, 0x5a, "parent post-dl mmap bytes");
    munmap(pm, 8192);

    // Wake forked child to verify cross-process epoch invalidation on its old_ro fd
    CHECK(write(p2c[1], "G", 1) == 1, "wake child");
    int wst = 0;
    CHECK(waitpid(child, &wst, 0) == child && WIFEXITED(wst) && WEXITSTATUS(wst) == 0,
          "dl_full child failed (status=%#x)", wst);
    close(p2c[1]);
    close(c2p[0]);
    close(old_ro);

    // 0-byte placeholder full materialization
    const char* ph0 = "/private/var/tmp/fpdir-dl/ph_zero";
    MAKE_DL_PH(ph0, 0, 0x15);
    int zro = open(ph0, O_RDONLY);
    CHECK(zro >= 0, "open ph_zero RO");
    errno = 0;
    CHECK(read(zro, probe, sizeof probe) < 0 && errno == EAGAIN, "ph_zero pre-dl EAGAIN");
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph0, "") == 0, "ph_zero complete");
    CHECK(read(zro, probe, sizeof probe) == 0, "ph_zero post-dl EOF=0");
    CHECK(fstat(zro, &pst) == 0 && pst.st_size == 0 && (pst.st_flags & SF_DATALESS) == 0, "ph_zero post-dl fstat");
    close(zro);

    // Dataless directory clear via 0x80044a7a
    const char* dclear = "/private/var/tmp/fpdir-dl/dclear";
    CHECK(mkdir(dclear, 0755) == 0, "mkdir dclear");
    int dfd = open(dclear, O_RDONLY | O_DIRECTORY);
    CHECK(dfd >= 0 && set_decmpfs_hdr(dfd, 0xfffd, 0x16) == 0, "mark dclear");
    errno = 0;
    CHECK(getdents_once(dfd) < 0 && errno == EAGAIN, "dclear pre-clear EAGAIN");
    CHECK(run_helper(g_prov_bin, "--prov-dl-dir-clear", dclear, "") == 0, "dclear 0x80044a7a");
    CHECK(getdents_once(dfd) >= 0, "dclear post-clear getdents ok");
    close(dfd);
    CHECK(rmdir(dclear) == 0, "rmdir dclear");
    printf("LAB dl_full ok\n");
  }

  // Case 5: dl_pass — SCM_RIGHTS & fork+exec of provider's writable fd to unprivileged process
  if (!sub || strcmp(sub, "dl_pass") == 0) {
    MAKE_DL_PH(ph, 8192, 0x17);

    // 5a. SCM_RIGHTS from fpdir-prov to unprivileged parent
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "dl_pass socketpair");
    int fl = fcntl(sv[1], F_GETFD);
    CHECK(fl >= 0 && fcntl(sv[1], F_SETFD, fl & ~FD_CLOEXEC) == 0, "dl_pass clear cloexec");
    char sock_str[32];
    snprintf(sock_str, sizeof sock_str, "%d", sv[1]);
    char* argv[5] = { (char*)g_prov_bin, (char*)"--prov-dl-send-fd", (char*)ph, sock_str, NULL };
    pid_t pid = -1;
    CHECK(posix_spawn(&pid, g_prov_bin, NULL, NULL, argv, environ) == 0, "spawn prov-dl-send-fd");
    close(sv[1]);
    char rbyte = 0;
    struct iovec riov = { &rbyte, 1 };
    union {
      struct cmsghdr hdr;
      char buf[CMSG_SPACE(sizeof(int))];
    } rctrl;
    memset(&rctrl, 0, sizeof rctrl);
    struct msghdr rmsg;
    memset(&rmsg, 0, sizeof rmsg);
    rmsg.msg_iov = &riov;
    rmsg.msg_iovlen = 1;
    rmsg.msg_control = rctrl.buf;
    rmsg.msg_controllen = sizeof rctrl.buf;
    CHECK(recvmsg(sv[0], &rmsg, 0) == 1, "recvmsg SCM_RIGHTS from prov");
    struct cmsghdr* rcmsg = CMSG_FIRSTHDR(&rmsg);
    CHECK(rcmsg && rcmsg->cmsg_level == SOL_SOCKET && rcmsg->cmsg_type == SCM_RIGHTS, "SCM_RIGHTS cmsg");
    int passed_fd = -1;
    memcpy(&passed_fd, CMSG_DATA(rcmsg), sizeof(int));
    CHECK(passed_fd >= 0, "received valid passed_fd");
    close(sv[0]);
    int wst = 0;
    CHECK(waitpid(pid, &wst, 0) == pid && WIFEXITED(wst) && WEXITSTATUS(wst) == 0, "prov-dl-send-fd exited 0");

    // Unprivileged parent MUST NOT be able to write/ftruncate/move/clear via passed_fd!
    check_direct_writes_blocked(passed_fd, 1);
    errno = 0;
    CHECK(ftruncate(passed_fd, 0) < 0 && errno == EBUSY, "unpriv SCM_RIGHTS ftruncate(0) EBUSY");
    errno = 0;
    CHECK(unset_dataless(passed_fd) < 0 && errno == EPERM, "unpriv SCM_RIGHTS 0x80044a7a EPERM");
    errno = 0;
    CHECK(fremovexattr(passed_fd, "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
          "unpriv SCM_RIGHTS fremovexattr EBUSY");
    int sfd = open(src_full, O_RDONLY);
    CHECK(sfd >= 0, "open src_full");
    errno = 0;
    CHECK(fcntl(sfd, F_MOVEDATAEXTENTS, passed_fd) < 0 && errno == EPERM,
          "unpriv SCM_RIGHTS F_MOVEDATAEXTENTS EPERM");
    close(sfd);
    close(passed_fd);

    // 5b. fork + exec from entitled provider to unprivileged fpdir inheriting writable fd
    CHECK(run_helper(g_prov_bin, "--prov-dl-fork-exec", ph, src_full) == 0,
          "dl_pass fork+exec unpriv check");

    // 5c. SCM_RIGHTS of O_RDONLY fd across download completion
    int ro_src = open(ph, O_RDONLY);
    CHECK(ro_src >= 0, "dl_pass open ro_src");
    int ro_recv = send_recv_fd(ro_src);
    CHECK(ro_recv >= 0, "dl_pass ro_recv");
    char probe[8];
    errno = 0;
    CHECK(read(ro_recv, probe, sizeof probe) < 0 && errno == EAGAIN, "dl_pass ro_recv pre-dl EAGAIN");
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "dl_pass complete");
    uint8_t rbuf[8192];
    CHECK(pread(ro_recv, rbuf, sizeof rbuf, 0) == 8192, "dl_pass ro_recv post-dl pread 8192");
    check_pattern_buf(rbuf, sizeof rbuf, 0x5a, "dl_pass ro_recv post-dl bytes");
    close(ro_recv);
    close(ro_src);
    printf("LAB dl_pass ok\n");
  }

  // Case 6: dl_size — the version that came is not the one the record was made for
  if (!sub || strcmp(sub, "dl_size") == 0) {
    MAKE_DL_PH(ph, 100, 0x16);
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "dl_size longer");
    check_whole(ph, 8192, 0x5a, "dl_size longer");
    MAKE_DL_PH(ph, 8192, 0x17);
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_half) == 0, "dl_size shorter");
    check_whole(ph, 4096, 0x33, "dl_size shorter");
    MAKE_DL_PH(ph, 8192, 0x18);
    CHECK(run_helper(g_prov_bin, "--prov-dl-replace", ph, src_half) == 0, "dl_size new record");
    int ro = open(ph, O_RDONLY);
    CHECK(ro >= 0, "dl_size open after new record");
    verify_unpriv_sees_dataless(ph, ro, 4096, "dl_size(new record)");
    close(ro);
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "dl_size after new record");
    check_whole(ph, 8192, 0x5a, "dl_size after new record");
    printf("LAB dl_size ok\n");
  }

  // Case 7: dl_big — killed in the middle of the bytes, then two providers at once
  if (!sub || strcmp(sub, "dl_big") == 0) {
    const char* big_a = "/private/var/tmp/fpdir-dl/big_a";
    const char* big_b = "/private/var/tmp/fpdir-dl/big_b";
    const size_t len_a = 24u << 20, len_b = (20u << 20) + 123;
    make_pattern_file(big_a, len_a, 0x41);
    make_pattern_file(big_b, len_b, 0x42);
    int wst = 0;
    for (int i = 0; i < 6; ++i) {
      MAKE_DL_PH(ph, len_a, 0x19);
      pid_t pid = spawn_prov("--prov-dl-loop", ph, big_a);
      usleep(30000 + 7000 * i);
      struct stat st;
      for (int k = 0; k < 200; ++k)
        CHECK(stat(ph, &st) == 0 && (st.st_flags & SF_DATALESS) && (size_t)st.st_size == len_a, "dl_big stat");
      kill(pid, SIGKILL);
      CHECK(waitpid(pid, &wst, 0) == pid && WIFSIGNALED(wst), "dl_big killed (status=%#x)", wst);
      int ro = open(ph, O_RDONLY);
      CHECK(ro >= 0, "dl_big open after kill");
      verify_unpriv_sees_dataless(ph, ro, (int64_t)len_a, "dl_big(after SIGKILL)");
      close(ro);
      CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, big_b) == 0, "dl_big again");
      check_whole(ph, len_b, 0x42, "dl_big again");
    }
    int won = 0;
    for (int i = 0; i < 8; ++i) {
      MAKE_DL_PH(ph, len_a, 0x1a);
      pid_t a = spawn_prov("--prov-dl-once", ph, big_a), b = spawn_prov("--prov-dl-once", ph, big_b);
      struct stat st;
      do {  // a size without the marker is a final one
        CHECK(stat(ph, &st) == 0, "dl_big race stat");
        CHECK((size_t)st.st_size == len_a || (size_t)st.st_size == len_b, "dl_big race size %lld",
              (long long)st.st_size);
        CHECK((st.st_flags & SF_DATALESS) || st.st_size > 0, "dl_big race empty");
      } while ((st.st_flags & SF_DATALESS) && kill(a, 0) == 0 && kill(b, 0) == 0 && waitpid(-1, NULL, WNOHANG) == 0);
      int left = 0;
      while (waitpid(-1, &left, 0) > 0) {}
      CHECK(stat(ph, &st) == 0, "dl_big race end");
      if (st.st_flags & SF_DATALESS) continue;
      ++won;
      check_whole(ph, (size_t)st.st_size, (size_t)st.st_size == len_a ? 0x41 : 0x42, "dl_big race bytes");
    }
    CHECK(won > 0, "dl_big race: no fill ever finished");
    printf("LAB dl_big ok (%d of 8 races finished)\n", won);
  }

  cleanup_dl_dir();
}

#undef MAKE_DL_PH
static void run_on_tests(const char* only_case) {
  // Required entitled helpers must exist (never silently skip!)
  CHECK(access(g_prov_bin, X_OK) == 0, "fpdir-prov missing (%s)", g_prov_bin);
  CHECK(access(g_res_bin, X_OK) == 0, "fpdir-res missing (%s)", g_res_bin);

  if (only_case && strncmp(only_case, "dl", 2) == 0) {
    test_download_materialize(strcmp(only_case, "dl") == 0 ? NULL : only_case);
    printf("LAB case %s ok\n", only_case);
    return;
  }

  cleanup_tree();
  unlink("/private/var/tmp/fpdir-persist/pfile");
  unlink("/private/var/tmp/fpdir-persist/otherfile");
  rmdir("/private/var/tmp/fpdir-persist/otherdir");
  unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-persist/pdir", AT_REMOVEDIR_DATALESS);
  rmdir("/private/var/tmp/fpdir-persist");

  CHECK(mkdir("/private/var/tmp/fpdir-lab", 0755) == 0, "mkdir root");
  CHECK(mkdir("/private/var/tmp/fpdir-lab/wharf", 0755) == 0, "mkdir wharf");
  CHECK(mkdir("/private/var/tmp/fpdir-lab/live", 0755) == 0, "mkdir live");

  if (only_case && strcmp(only_case, "stale") == 0) {
    test_stale_fd_cache_and_recv();
    cleanup_tree();
    printf("LAB case stale ok\n");
    return;
  }
  if (only_case && strcmp(only_case, "ro444") == 0) {
    test_openbyid_ro_trunc_0444();
    cleanup_tree();
    printf("LAB case ro444 ok\n");
    return;
  }

  CHECK(mkdir("/private/var/tmp/fpdir-lab/wharf/d1", 0755) == 0, "mkdir d1");

  // 1. Mark empty directory with O_RDONLY | O_DIRECTORY
  int dfd = open("/private/var/tmp/fpdir-lab/wharf/d1", O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "open d1");
  CHECK(set_decmpfs_hdr(dfd, 0xfffd, 0xaa) == 0, "ffsctl 0x80104a39 on empty dir");
  CHECK(set_decmpfs_hdr(dfd, 0xfffd, 0xaa) == 0, "ffsctl idempotent");
  errno = 0;
  CHECK(set_decmpfs_hdr(dfd, 0xfffd, 0xbb) < 0 && errno == EBUSY, "ffsctl conflict EBUSY");

  // Also test a dataless directory with header size == 0 -> ATTR_DIR_ENTRYCOUNT must clamp to >= 1
  CHECK(mkdir("/private/var/tmp/fpdir-lab/wharf/d_zero", 0755) == 0, "mkdir d_zero");
  int zdfd = open("/private/var/tmp/fpdir-lab/wharf/d_zero", O_RDONLY | O_DIRECTORY);
  CHECK(zdfd >= 0 && set_decmpfs_hdr(zdfd, 0, 0x12) == 0, "mark d_zero");
  close(zdfd);

  // Negative: non-empty directory -> EINVAL
  CHECK(mkdir("/private/var/tmp/fpdir-lab/wharf/nonempty", 0755) == 0, "mkdir nonempty");
  int cf = open("/private/var/tmp/fpdir-lab/wharf/nonempty/child", O_CREAT | O_WRONLY, 0644);
  CHECK(cf >= 0, "create child");
  close(cf);
  int nefd = open("/private/var/tmp/fpdir-lab/wharf/nonempty", O_RDONLY | O_DIRECTORY);
  CHECK(nefd >= 0, "open nonempty");
  errno = 0;
  CHECK(set_decmpfs_hdr(nefd, 0xfffd, 0xcc) < 0 && errno == EINVAL, "ffsctl nonempty dir EINVAL");
  close(nefd);

  // 2. Attributes: stat, fstat, getattrlist, ATTR_DIR_ENTRYCOUNT, getattrlistbulk, chflags
  struct stat st;
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1", &st) == 0, "stat d1");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "stat flags=%#x", st.st_flags);
  CHECK(st.st_size != 0xfffd, "stat dir size must not be 0xfffd (got %lld)", (long long)st.st_size);
  struct stat fst;
  CHECK(fstat(dfd, &fst) == 0, "fstat d1");
  CHECK((fst.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "fstat flags=%#x", fst.st_flags);
  CHECK(fst.st_size != 0xfffd, "fstat dir size must not be 0xfffd");
  uint32_t ga = get_attr_flags("/private/var/tmp/fpdir-lab/wharf/d1");
  CHECK((ga & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "getattrlist flags=%#x", ga);

  uint32_t ec1 = get_dir_entrycount("/private/var/tmp/fpdir-lab/wharf/d1");
  CHECK(ec1 == 0xfffd, "ATTR_DIR_ENTRYCOUNT on dataless dir must be non-zero (0xfffd), got %u", ec1);
  uint32_t ec0 = get_dir_entrycount("/private/var/tmp/fpdir-lab/wharf/d_zero");
  CHECK(ec0 == 1, "ATTR_DIR_ENTRYCOUNT on size=0 dataless dir must be 1, got %u", ec0);

  int pfd = open("/private/var/tmp/fpdir-lab/wharf", O_RDONLY | O_DIRECTORY);
  CHECK(pfd >= 0, "open wharf");
  uint32_t bflags = 0, bec = 0;
  CHECK(bulk_list_ex(pfd, &bflags, &bec, "d1") > 0, "getattrlistbulk wharf");
  CHECK((bflags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "bulk child flags=%#x", bflags);
  CHECK(bec == 0xfffd, "bulk child ATTR_DIR_ENTRYCOUNT must be 0xfffd, got %u", bec);
  close(pfd);
  if (only_case && strcmp(only_case, "entrycount") == 0) {
    close(dfd);
    cleanup_tree();
    printf("LAB case entrycount ok\n");
    return;
  }

  CHECK(chflags("/private/var/tmp/fpdir-lab/wharf/d1", UF_HIDDEN) == 0, "chflags UF_HIDDEN");
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1", &st) == 0, "stat after chflags");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED | UF_HIDDEN)) == (SF_DATALESS | UF_COMPRESSED | UF_HIDDEN),
        "flags after chflags=%#x", st.st_flags);

  // 3. Enumeration & path lookup inside dataless directory
  errno = 0;
  CHECK(getdents_once(dfd) < 0 && errno == EAGAIN, "getdirentries64 default EAGAIN");
  errno = 0;
  CHECK(bulk_list(dfd, NULL, NULL) < 0 && errno == EAGAIN, "getattrlistbulk default EAGAIN");
  errno = 0;
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1/missing", &st) < 0 && errno == EAGAIN,
        "lookup child default EAGAIN (not ENOENT)");
  errno = 0;
  CHECK(open("/private/var/tmp/fpdir-lab/wharf/d1/newfile", O_CREAT | O_WRONLY, 0644) < 0 && errno == EAGAIN,
        "create child default EAGAIN");
  errno = 0;
  CHECK(fstatat(dfd, "missing", &st, 0) < 0 && errno == EAGAIN, "fstatat child default EAGAIN");
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1/", &st) == 0, "stat d1/ ok");
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1/.", &st) == 0, "stat d1/. ok");
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1/..", &st) == 0, "stat d1/.. ok");

  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_OFF) == 0, "setiopolicy OFF");
  errno = 0;
  CHECK(getdents_once(dfd) < 0 && errno == EDEADLK, "getdirentries64 iopol OFF EDEADLK");
  errno = 0;
  CHECK(bulk_list(dfd, NULL, NULL) < 0 && errno == EDEADLK, "getattrlistbulk iopol OFF EDEADLK");
  errno = 0;
  CHECK(stat("/private/var/tmp/fpdir-lab/wharf/d1/missing", &st) < 0 && errno == EDEADLK,
        "lookup child iopol OFF EDEADLK");
  errno = 0;
  CHECK(fstatat(dfd, "missing", &st, 0) < 0 && errno == EDEADLK, "fstatat child iopol OFF EDEADLK");
  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT) == 0, "reset iopolicy");
  close(dfd);

  // 4. Rename from wharf into live preserves marker; rename overwriting dataless dir -> ENOTEMPTY
  CHECK(syscall(SYS_renameatx_np, AT_FDCWD, "/private/var/tmp/fpdir-lab/wharf/d1",
                AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d1", 0) == 0, "renameatx_np wharf->live");
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1", &st) == 0, "stat live/d1");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "live/d1 flags=%#x", st.st_flags);

  CHECK(mkdir("/private/var/tmp/fpdir-lab/live/otherdir", 0755) == 0, "mkdir otherdir");
  errno = 0;
  CHECK(rename("/private/var/tmp/fpdir-lab/live/otherdir", "/private/var/tmp/fpdir-lab/live/d1") < 0 &&
        errno == ENOTEMPTY, "rename over dataless dir must fail ENOTEMPTY");
  CHECK(mkdir("/private/var/tmp/fpdir-lab/live/d_swap_a", 0755) == 0, "mkdir d_swap_a");
  CHECK(mkdir("/private/var/tmp/fpdir-lab/live/d_swap_b", 0755) == 0, "mkdir d_swap_b");
  int sfd = open("/private/var/tmp/fpdir-lab/live/d_swap_a", O_RDONLY | O_DIRECTORY);
  CHECK(sfd >= 0 && set_decmpfs_hdr(sfd, 0xfffd, 0x33) == 0, "mark d_swap_a");
  close(sfd);
  CHECK(syscall(SYS_renameatx_np, AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d_swap_a",
                AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d_swap_b", RENAME_SWAP) == 0, "rename swap");
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d_swap_b", &st) == 0 &&
        (st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "swap preserved marker");

  // Regular file atomic rename over dataless regular file (ON mode)
  int rph = open("/private/var/tmp/fpdir-lab/live/reg_ph", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(rph >= 0 && set_decmpfs_hdr(rph, 1234, 0x44) == 0, "mark reg_ph");
  close(rph);
  int old_ro = open("/private/var/tmp/fpdir-lab/live/reg_ph", O_RDONLY);
  CHECK(old_ro >= 0, "open old_ro");
  int rnew = open("/private/var/tmp/fpdir-lab/live/reg_new", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(rnew >= 0 && write(rnew, "hello", 5) == 5, "write reg_new");
  close(rnew);
  CHECK(rename("/private/var/tmp/fpdir-lab/live/reg_new", "/private/var/tmp/fpdir-lab/live/reg_ph") == 0,
        "rename reg over dataless reg (ON mode)");
  char tmpb[16];
  errno = 0;
  CHECK(read(old_ro, tmpb, sizeof tmpb) < 0 && errno == EAGAIN, "old fd still protected EAGAIN");
  close(old_ro);
  CHECK(stat("/private/var/tmp/fpdir-lab/live/reg_ph", &st) == 0 &&
        (st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0 && st.st_size == 5, "new reg_ph materialized");

  // Stale fd cache + SCM_RIGHTS + fileport + in-place EBUSY + openbyid 0444 checks
  test_stale_fd_cache_and_recv();
  test_openbyid_ro_trunc_0444();

  // 5. openbyid_np flag combinations
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1", &st) == 0, "stat live/d1 for ino");
  struct statfs sfs;
  CHECK(statfs("/private/var/tmp/fpdir-lab/live/d1", &sfs) == 0, "statfs");
  uint64_t ino = st.st_ino;
  int combos[] = {
    O_RDONLY | O_DIRECTORY | O_EVTONLY,
    O_RDONLY | O_SYMLINK | O_EVTONLY,
    O_RDONLY | O_SYMLINK | O_NOFOLLOW | O_EVTONLY,
    O_RDONLY | O_DIRECTORY | O_SYMLINK | O_EVTONLY,
    O_SEARCH,
    O_RDONLY | O_CLOEXEC,
  };
  for (size_t i = 0; i < sizeof(combos)/sizeof(combos[0]); ++i) {
    int h = (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &ino, combos[i]);
    CHECK(h >= 0, "openbyid_np dir combo[%zu]=%#x", i, combos[i]);
    close(h);
  }
  errno = 0;
  int htrunc = (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &ino, O_RDONLY | O_TRUNC);
  CHECK(htrunc < 0 && errno == EISDIR, "openbyid_np dir O_TRUNC must be EISDIR not EINVAL");

  CHECK(mkdir("/private/var/tmp/fpdir-lab/live/normdir", 0755) == 0, "mkdir normdir");
  struct stat nfst;
  CHECK(stat("/private/var/tmp/fpdir-lab/live/normfile", &nfst) == 0, "stat normfile");
  uint64_t nfino = nfst.st_ino;
  CHECK(symlink("/private/var/tmp/fpdir-lab/live/normfile", "/private/var/tmp/fpdir-lab/live/normlink") == 0, "symlink");
  struct stat lst;
  CHECK(lstat("/private/var/tmp/fpdir-lab/live/normlink", &lst) == 0, "lstat normlink");
  int lfd = open("/private/var/tmp/fpdir-lab/live", O_RDONLY | O_DIRECTORY);
  CHECK(lfd >= 0, "open live");
  getdents_once(lfd);
  close(lfd);
  int hrf = (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &nfino, O_RDONLY | O_TRUNC);
  CHECK(hrf >= 0, "openbyid_np reg O_RDONLY|O_TRUNC on writable 0644 file");
  close(hrf);
  CHECK(stat("/private/var/tmp/fpdir-lab/live/normfile", &nfst) == 0 && nfst.st_size == 0, "reg truncated to 0");
  uint64_t lino = lst.st_ino;
  int hsym = (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &lino, O_RDONLY | O_SYMLINK | O_EVTONLY);
  CHECK(hsym >= 0, "openbyid_np symlink O_SYMLINK|O_EVTONLY");
  close(hsym);

  // 6. rmdir vs unlinkat(AT_REMOVEDIR_DATALESS)
  errno = 0;
  CHECK(rmdir("/private/var/tmp/fpdir-lab/live/d1") < 0 && errno == ENOTEMPTY, "rmdir dataless ENOTEMPTY");
  errno = 0;
  CHECK(unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d1", AT_REMOVEDIR) < 0 && errno == ENOTEMPTY,
        "unlinkat AT_REMOVEDIR dataless ENOTEMPTY");
  CHECK(mkdir("/private/var/tmp/fpdir-lab/live/d_rm", 0755) == 0, "mkdir d_rm");
  int rmfd = open("/private/var/tmp/fpdir-lab/live/d_rm", O_RDONLY | O_DIRECTORY);
  CHECK(rmfd >= 0 && set_decmpfs_hdr(rmfd, 0xfffd, 0x55) == 0, "mark d_rm");
  close(rmfd);
  CHECK(unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-lab/live/d_rm", AT_REMOVEDIR_DATALESS) == 0,
        "unlinkat AT_REMOVEDIR_DATALESS");

  // 7. Entitled provider populates subdir (st_nlink -> 3); resolver-only helper can also traverse (Item 10)
  CHECK(run_helper(g_prov_bin, "--prov-sub", "/private/var/tmp/fpdir-lab/live/d1", "sub") == 0,
        "fpdir-prov populate sub inside dataless dir");
  CHECK(run_helper(g_res_bin, "--prov-check", "/private/var/tmp/fpdir-lab/live/d1", "sub") == 0,
        "fpdir-res (dataless-resolver entitlement) MUST traverse dataless dir");
  if (only_case && strcmp(only_case, "resolver") == 0) {
    cleanup_tree();
    printf("LAB case resolver ok\n");
    return;
  }

  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1", &st) == 0, "stat d1 nlink==3");
  CHECK(st.st_nlink == 3, "expected nlink==3 got %u", (unsigned)st.st_nlink);
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED),
        "nlink==3 MUST still report SF_DATALESS|UF_COMPRESSED (got %#x)", st.st_flags);
  dfd = open("/private/var/tmp/fpdir-lab/live/d1", O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "open live/d1 nlink==3");
  errno = 0;
  CHECK(getdents_once(dfd) < 0 && errno == EAGAIN, "nlink==3 getdirentries64 EAGAIN");
  errno = 0;
  CHECK(bulk_list(dfd, NULL, NULL) < 0 && errno == EAGAIN, "nlink==3 getattrlistbulk EAGAIN");
  errno = 0;
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1/sub", &st) < 0 && errno == EAGAIN,
        "nlink==3 lookup existing child MUST still fail EAGAIN");

  // 8. Unentitled process MUST NOT strip dataless directory marker (EPERM)!
  errno = 0;
  CHECK(fremovexattr(dfd, "com.apple.decmpfs", 0) < 0 && errno == EPERM,
        "unentitled fremovexattr on dataless dir MUST fail EPERM");
  errno = 0;
  CHECK(removexattr("/private/var/tmp/fpdir-lab/live/d1", "com.apple.decmpfs", 0) < 0 && errno == EPERM,
        "unentitled removexattr on dataless dir MUST fail EPERM");
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1", &st) == 0 &&
        (st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED),
        "dataless dir still marked after refused unentitled clear");

  // Entitled fpdir-prov clears the marker -> normal enumeration & lookup resume!
  CHECK(run_helper(g_prov_bin, "--prov-clear", "/private/var/tmp/fpdir-lab/live/d1", "") == 0,
        "fpdir-prov clear com.apple.decmpfs");
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1", &st) == 0, "stat after materialize");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0, "flags cleared=%#x", st.st_flags);
  CHECK(getdents_once(dfd) >= 0, "getdirentries64 after materialize");
  CHECK(bulk_list(dfd, NULL, NULL) >= 0, "getattrlistbulk after materialize");
  close(dfd);
  CHECK(stat("/private/var/tmp/fpdir-lab/live/d1/sub", &st) == 0 && S_ISDIR(st.st_mode),
        "lookup existing child succeeds after materialize");
  CHECK(rmdir("/private/var/tmp/fpdir-lab/live/d1/sub") == 0, "rmdir sub");
  CHECK(rmdir("/private/var/tmp/fpdir-lab/live/d1") == 0, "rmdir after materialize");

  cleanup_tree();

  test_download_materialize(NULL);

  // 9. Persistent fixtures for OFF-mode protection test (Requirement 5)
  CHECK(mkdir("/private/var/tmp/fpdir-persist", 0755) == 0, "mkdir persist");
  int pf = open("/private/var/tmp/fpdir-persist/pfile", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(pf >= 0 && set_decmpfs_hdr(pf, 4096, 0x11) == 0, "mark pfile");
  close(pf);
  CHECK(mkdir("/private/var/tmp/fpdir-persist/pdir", 0755) == 0, "mkdir pdir");
  int pd = open("/private/var/tmp/fpdir-persist/pdir", O_RDONLY | O_DIRECTORY);
  CHECK(pd >= 0 && set_decmpfs_hdr(pd, 0xfffd, 0x22) == 0, "mark pdir");
  close(pd);

  // 10. Ordinary write-only (0200) files must not be misclassified as placeholders.
  {
    const char* wo = "/private/var/tmp/fpdir-wo-on";
    unlink(wo);
    mode_t prev = umask(0444);
    int wfd = open(wo, O_CREAT | O_WRONLY, 0600);
    CHECK(wfd >= 0 && write(wfd, "ok", 2) == 2 && close(wfd) == 0, "wo on create+write errno %d", errno);
    wfd = open(wo, O_WRONLY | O_EXLOCK);
    CHECK(wfd >= 0 && write(wfd, "2", 1) == 1 && close(wfd) == 0, "wo on O_WRONLY|O_EXLOCK errno %d", errno);
    wfd = open(wo, O_WRONLY);
    CHECK(wfd >= 0 && close(wfd) == 0, "wo on O_WRONLY reopen errno %d", errno);
    umask(prev);
    unlink(wo);
  }

  printf("LAB fpdir on ok\n");
  printf("done\n");
}

static void run_off_tests(void) {
  // 1. When fpfs is OFF, 0x80104a39 must NOT install any placeholder marker.
  rmdir("/private/var/tmp/fpdir-offnew");
  CHECK(mkdir("/private/var/tmp/fpdir-offnew", 0755) == 0, "mkdir offnew");
  int nfd = open("/private/var/tmp/fpdir-offnew", O_RDONLY | O_DIRECTORY);
  CHECK(nfd >= 0, "open offnew");
  (void)set_decmpfs_hdr(nfd, 0xfffd, 0x99);
  struct stat offst;
  CHECK(stat("/private/var/tmp/fpdir-offnew", &offst) == 0, "stat offnew");
  CHECK((offst.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0,
        "ffsctl off must not mark dir dataless (flags=%#x)", offst.st_flags);
  CHECK(getdents_once(nfd) >= 0, "normal empty dir enum off");
  close(nfd);
  CHECK(rmdir("/private/var/tmp/fpdir-offnew") == 0, "normal empty dir rmdir off");

  unlink("/private/var/tmp/fpdir-offzero");
  int zf = open("/private/var/tmp/fpdir-offzero", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(zf >= 0, "create offzero");
  char zbuf[16];
  CHECK(read(zf, zbuf, sizeof zbuf) == 0, "normal 0-byte read EOF");
  CHECK(write(zf, "hi", 2) == 2, "normal 0-byte write");
  close(zf);
  unlink("/private/var/tmp/fpdir-offzero");

  // 1b. Ordinary write-only (0200) files must still work in OFF mode (even with .dataless_ever active).
  {
    const char* wo = "/private/var/tmp/fpdir-wo-off";
    unlink(wo);
    mode_t prev = umask(0444);
    int wfd = open(wo, O_CREAT | O_WRONLY, 0600);
    CHECK(wfd >= 0 && write(wfd, "ok", 2) == 2 && close(wfd) == 0, "wo off create+write errno %d", errno);
    wfd = open(wo, O_WRONLY | O_EXLOCK);
    CHECK(wfd >= 0 && write(wfd, "2", 1) == 1 && close(wfd) == 0, "wo off O_WRONLY|O_EXLOCK errno %d", errno);
    wfd = open(wo, O_WRONLY);
    CHECK(wfd >= 0 && close(wfd) == 0, "wo off O_WRONLY reopen errno %d", errno);
    umask(prev);
    unlink(wo);
  }

  // 2. Existing placeholders created while ON MUST STILL be protected when OFF
  //    (when running standalone without a prior ON run, fpdir-persist is absent).
  struct stat st;
  if (stat("/private/var/tmp/fpdir-persist", &st) == 0) {
  CHECK(stat("/private/var/tmp/fpdir-persist/pfile", &st) == 0, "stat pfile off");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "pfile flags off=%#x", st.st_flags);
  CHECK(st.st_size == 4096, "pfile size off=%lld", (long long)st.st_size);

  int rfd = open("/private/var/tmp/fpdir-persist/pfile", O_RDONLY);
  CHECK(rfd >= 0, "open pfile RO off");
  char rbuf[16];
  errno = 0;
  CHECK(read(rfd, rbuf, sizeof rbuf) < 0 && errno == EAGAIN, "read pfile off EAGAIN");
  errno = 0;
  CHECK(pread(rfd, rbuf, sizeof rbuf, 0) < 0 && errno == EAGAIN, "pread pfile off EAGAIN");
  errno = 0;
  CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, rfd, 0) == MAP_FAILED && errno == EAGAIN, "mmap pfile off EAGAIN");
  close(rfd);

  errno = 0;
  CHECK(open("/private/var/tmp/fpdir-persist/pfile", O_WRONLY) < 0 && errno == EBUSY, "open pfile WRONLY off EBUSY");
  errno = 0;
  CHECK(truncate("/private/var/tmp/fpdir-persist/pfile", 0) < 0 && errno == EBUSY, "truncate pfile off EBUSY");
  errno = 0;
  CHECK(removexattr("/private/var/tmp/fpdir-persist/pfile", "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "removexattr pfile off EBUSY");
  int of = open("/private/var/tmp/fpdir-persist/otherfile", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(of >= 0 && write(of, "x", 1) == 1, "create otherfile");
  close(of);
  errno = 0;
  CHECK(rename("/private/var/tmp/fpdir-persist/otherfile", "/private/var/tmp/fpdir-persist/pfile") < 0 &&
        errno == EBUSY, "rename over pfile off EBUSY");
  unlink("/private/var/tmp/fpdir-persist/otherfile");

  // Existing dataless dir protected when OFF
  CHECK(stat("/private/var/tmp/fpdir-persist/pdir", &st) == 0, "stat pdir off");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "pdir flags off=%#x", st.st_flags);
  CHECK(st.st_size != 0xfffd, "pdir size off != 0xfffd");
  CHECK(get_dir_entrycount("/private/var/tmp/fpdir-persist/pdir") == 0xfffd, "pdir ENTRYCOUNT off == 0xfffd");
  errno = 0;
  CHECK(removexattr("/private/var/tmp/fpdir-persist/pdir", "com.apple.decmpfs", 0) < 0 && errno == EPERM,
        "unentitled removexattr pdir off EPERM");
  int pdfd = open("/private/var/tmp/fpdir-persist/pdir", O_RDONLY | O_DIRECTORY);
  CHECK(pdfd >= 0, "open pdir off");
  errno = 0;
  CHECK(getdents_once(pdfd) < 0 && errno == EAGAIN, "getdirentries64 pdir off EAGAIN");
  errno = 0;
  CHECK(bulk_list(pdfd, NULL, NULL) < 0 && errno == EAGAIN, "getattrlistbulk pdir off EAGAIN");
  errno = 0;
  CHECK(stat("/private/var/tmp/fpdir-persist/pdir/missing", &st) < 0 && errno == EAGAIN, "lookup pdir/missing off EAGAIN");
  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_OFF) == 0, "setiopolicy off-mode");
  errno = 0;
  CHECK(getdents_once(pdfd) < 0 && errno == EDEADLK, "getdirentries64 pdir off iopol EDEADLK");
  errno = 0;
  CHECK(stat("/private/var/tmp/fpdir-persist/pdir/missing", &st) < 0 && errno == EDEADLK, "lookup pdir/missing off EDEADLK");
  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT) == 0, "reset iopolicy off-mode");
  close(pdfd);
  errno = 0;
  CHECK(rmdir("/private/var/tmp/fpdir-persist/pdir") < 0 && errno == ENOTEMPTY, "rmdir pdir off ENOTEMPTY");
  CHECK(mkdir("/private/var/tmp/fpdir-persist/otherdir", 0755) == 0, "mkdir otherdir off");
  errno = 0;
  CHECK(rename("/private/var/tmp/fpdir-persist/otherdir", "/private/var/tmp/fpdir-persist/pdir") < 0 &&
        errno == ENOTEMPTY, "rename over pdir off ENOTEMPTY");
  rmdir("/private/var/tmp/fpdir-persist/otherdir");

  // In OFF mode, even entitled provider MUST NOT write-open or clear lingering placeholder.
  CHECK(run_helper(g_prov_bin, "--prov-dl-off", "/private/var/tmp/fpdir-persist/pfile", "") == 0,
        "prov off-mode placeholder protection");

  // Cleanup persist fixtures
  CHECK(unlink("/private/var/tmp/fpdir-persist/pfile") == 0, "unlink pfile");
  CHECK(unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-persist/pdir", AT_REMOVEDIR_DATALESS) == 0, "unlinkat pdir");
  CHECK(rmdir("/private/var/tmp/fpdir-persist") == 0, "rmdir persist");
  } else {
    printf("LAB fpdir off: persistence fixtures absent (run ON phase first to verify persistence)\n");
  }

  // OFF mode: /dev/fsevents must not emit xattr or document ID events even inside CloudStorage.
  {
    int fdev = open("/dev/fsevents", O_RDONLY);
    CHECK(fdev >= 0, "off-mode open /dev/fsevents");
    int8_t elist[15];
    memset(elist, 0, sizeof elist);
    elist[9] = 1;
    elist[10] = 1;
    elist[11] = elist[12] = 1;
    int32_t wfd = -1;
    struct { int8_t* list; int32_t count, depth; int32_t* fd; } cargs = { elist, 15, 64, &wfd };
    CHECK(ioctl(fdev, _IOW('s', 1, cargs), &cargs) == 0 && wfd >= 0, "off-mode FSEVENTS_CLONE");
    close(fdev);
    ProvTestDir ptd;
    CHECK(prov_test_dir_create(&ptd, "xevoff") == 0, "off-mode create CloudStorage test dir");
    char pfile[320];
    snprintf(pfile, sizeof pfile, "%s/xev_off", ptd.dir);
    unlink(pfile);
    int pfd = open(pfile, O_CREAT | O_RDWR | O_EXCL, 0644);
    CHECK(pfd >= 0, "off-mode create xev_off");
    CHECK(fsetxattr(pfd, "com.apple.fileprovider.pinned#PX", "1", 1, 0, 0) == 0, "off-mode fsetxattr");
    CHECK(fremovexattr(pfd, "com.apple.fileprovider.pinned#PX", 0) == 0, "off-mode fremovexattr");
    CHECK(fchflags(pfd, UF_TRACKED) == 0, "off-mode track");
    close(pfd);
    unlink(pfile);
    prov_test_dir_cleanup(&ptd);
    struct pollfd pf = { wfd, POLLIN, 0 };
    CHECK(poll(&pf, 1, 100) == 0, "off-mode must not emit events");
    close(wfd);
  }
  printf("LAB fpdir off ok\n");
  printf("done\n");
}

// /.vol/FSID/OBJID, alone or with a name after it, while the object trades names with another:
// what is opened, or emptied, is the object's, or nothing.
struct SwapArgs {
  const char *a, *b;
  _Atomic int stop;
};

static void* swap_names(void* arg) {
  struct SwapArgs* s = (struct SwapArgs*)arg;
  while (!atomic_load(&s->stop)) renamex_np(s->a, s->b, RENAME_SWAP);
  return NULL;
}

static int volfs_race_mode(void) {
  char dir[] = "/private/var/tmp/fpdir-volfs.XXXXXX";
  CHECK(mkdtemp(dir) != NULL, "volfs-race mkdtemp");
  char name[2][128], sub[2][128], in[2][160], id[96];
  int keep[2];
  struct stat file[2], inner[2], folder;
  for (int i = 0; i < 2; ++i) {
    snprintf(name[i], sizeof name[i], "%s/file%d", dir, i);
    snprintf(sub[i], sizeof sub[i], "%s/dir%d", dir, i);
    snprintf(in[i], sizeof in[i], "%s/in", sub[i]);
    keep[i] = open(name[i], O_CREAT | O_RDWR, 0644);
    CHECK(keep[i] >= 0 && write(keep[i], "x", 1) == 1 && fstat(keep[i], &file[i]) == 0, "volfs-race file");
    CHECK(mkdir(sub[i], 0755) == 0, "volfs-race dir");
    int fd = open(in[i], O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && fstat(fd, &inner[i]) == 0, "volfs-race inner");
    close(fd);
  }
  CHECK(stat(sub[0], &folder) == 0, "volfs-race stat dir");
  static const char* const kRest[] = {"", "/in", "//./in", "/new"};
  for (int form = 0; form < 4; ++form) {
    const int inside = form != 0, creates = form == 3;
    struct SwapArgs sa = {inside ? sub[0] : name[0], inside ? sub[1] : name[1], 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, swap_names, &sa) == 0, "volfs-race thread");
    const struct stat* named = inside ? &folder : &file[0];
    snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)named->st_dev, (unsigned long long)named->st_ino, kRest[form]);
    int opened = 0, wrong = 0, odd = 0;
    for (int i = 0; i < 500; ++i) {
      int fd = open(id, O_RDWR | (creates ? O_CREAT : O_TRUNC), 0644);
      struct stat st;
      if (fd < 0) { odd += errno != ENOENT; continue; }
      ++opened;
      wrong += fstat(fd, &st) != 0 || (!creates && st.st_ino != (inside ? inner[0].st_ino : file[0].st_ino));
      close(fd);
    }
    atomic_store(&sa.stop, 1);
    pthread_join(th, NULL);
    printf("LAB volfs-race form=%d opened=%d wrong=%d odd=%d\n", form, opened, wrong, odd);
    CHECK(opened > 0 && !wrong && !odd, "volfs-race form=%d", form);
  }
  // The same while a link to the other file or folder has the name now and then.
  for (int form = 0; form < 4; ++form) {
    const int inside = form != 0, creates = form == 3;
    char link[128];
    snprintf(link, sizeof link, "%s/link", dir);
    struct stat at;
    const int now = stat(sub[0], &at) == 0 && at.st_ino == folder.st_ino ? 0 : 1;  // the folder's name
    const int fnow = stat(name[0], &at) == 0 && at.st_ino == file[0].st_ino ? 0 : 1;
    CHECK(symlink(inside ? sub[1 - now] : name[1 - fnow], link) == 0, "volfs-race symlink");
    struct SwapArgs sa = {inside ? sub[now] : name[fnow], link, 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, swap_names, &sa) == 0, "volfs-race thread");
    const struct stat* named = inside ? &folder : &file[0];
    snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)named->st_dev, (unsigned long long)named->st_ino, kRest[form]);
    int opened = 0, wrong = 0, odd = 0;
    for (int i = 0; i < 500; ++i) {
      int fd = open(id, O_RDWR | (creates ? O_CREAT : O_TRUNC), 0644);
      struct stat st;
      if (fd < 0) { odd += errno != ENOENT; continue; }
      ++opened;
      wrong += fstat(fd, &st) != 0 || (!creates && st.st_ino != (inside ? inner[0].st_ino : file[0].st_ino));
      close(fd);
    }
    atomic_store(&sa.stop, 1);
    pthread_join(th, NULL);
    printf("LAB volfs-race link form=%d opened=%d wrong=%d odd=%d\n", form, opened, wrong, odd);
    CHECK(opened > 0 && !wrong && !odd, "volfs-race link form=%d", form);
    if (lstat(link, &at) == 0 && !S_ISLNK(at.st_mode))
      CHECK(renamex_np(link, inside ? sub[now] : name[fnow], RENAME_SWAP) == 0, "volfs-race swap back");
    unlink(link);
  }
  // Only what the ids name was changed.
  for (int i = 0; i < 2; ++i) {
    struct stat st, at;
    char made[160];
    CHECK(stat(sub[i], &at) == 0 && stat(in[i], &st) == 0, "volfs-race stat after");
    const int is_named = at.st_ino == folder.st_ino;
    CHECK(st.st_size == !is_named, "volfs-race: a file of the %s folder has %lld bytes",
          is_named ? "named" : "other", (long long)st.st_size);
    snprintf(made, sizeof made, "%s/new", sub[i]);
    CHECK((unlink(made) == 0) == is_named, "volfs-race: the %s folder's new file", is_named ? "named" : "other");
  }
  // Links and ".." after an id lead where they do in any path; a link's own id is the link.
  {
    char link[128], text[160], buf[160];
    struct stat st, lst;
    snprintf(link, sizeof link, "%s/dir0/out", dir);
    CHECK(stat(sub[0], &folder) == 0 && stat(in[1], &inner[1]) == 0 && symlink("../dir1/in", link) == 0 && lstat(link, &lst) == 0,
          "volfs links");
    static const char* const kWays[] = {"/out", "/../dir1/in", "/./../dir0/out"};
    for (int i = 0; i < 3; ++i) {
      snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)folder.st_dev, (unsigned long long)folder.st_ino, kWays[i]);
      int fd = open(id, O_RDONLY);
      CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == inner[1].st_ino, "volfs %s", kWays[i]);
      close(fd);
    }
    snprintf(id, sizeof id, "/.vol/%d/%llu/out", (int)folder.st_dev, (unsigned long long)folder.st_ino);
    CHECK(open(id, O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP, "volfs link below, O_NOFOLLOW");
    snprintf(id, sizeof id, "/.vol/%d/%llu", (int)lst.st_dev, (unsigned long long)lst.st_ino);
    int fd = open(id, O_RDONLY);
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == inner[1].st_ino, "volfs of a link follows it");
    close(fd);
    CHECK(open(id, O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP, "volfs of a link, O_NOFOLLOW");
    fd = open(id, O_RDONLY | O_SYMLINK);
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == lst.st_ino && S_ISLNK(st.st_mode), "volfs of a link, O_SYMLINK");
    snprintf(text, sizeof text, "../dir1/in");
    ssize_t n = freadlink(fd, buf, sizeof buf);
    CHECK(n == (ssize_t)strlen(text) && !memcmp(buf, text, n), "volfs of a link, its target");
    close(fd);
    static const struct { const char* way; int err; } kNot[] = {{"/none/../in", ENOENT}, {"/in/../in", ENOTDIR}, {"/in/.", ENOTDIR}, {"/new/.", ENOENT}};
    for (int i = 0; i < 4; ++i) {
      snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)folder.st_dev, (unsigned long long)folder.st_ino, kNot[i].way);
      CHECK(open(id, i == 3 ? O_RDWR | O_CREAT : O_RDONLY, 0644) < 0 && errno == kNot[i].err, "volfs %s errno=%d", kNot[i].way, errno);
    }
    CHECK(unlink(link) == 0, "volfs unlink link");
  }
  struct stat other;
  CHECK(fstat(keep[1], &other) == 0 && other.st_size == 1, "volfs-race: the other file was emptied");
  for (int i = 0; i < 2; ++i) {
    close(keep[i]);
    unlink(name[i]);
    unlink(in[i]);
    rmdir(sub[i]);
  }
  rmdir(dir);
  printf("LAB volfs-race ok\ndone\n");
  return 0;
}

int main(int argc, char** argv) {
  init_helper_paths(argc > 0 ? argv[0] : NULL);
  if (argc == 4 && strcmp(argv[1], "--prov-sub") == 0) return prov_sub_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-check") == 0) return prov_check_mode(argv[2], argv[3]);
  if (argc >= 3 && strcmp(argv[1], "--prov-clear") == 0) return prov_clear_mode(argv[2]);
  if (argc == 4 && strcmp(argv[1], "--prov-replace") == 0) return prov_replace_mode(argv[2], argv[3]);
  if (argc >= 3 && strcmp(argv[1], "--prov-inplace") == 0) return prov_inplace_mode(argv[2]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-partial") == 0) return prov_dl_partial_mode(argv[2], argv[3], NULL);
  if (argc == 5 && strcmp(argv[1], "--prov-dl-partial-sleep") == 0) return prov_dl_partial_mode(argv[2], argv[3], argv[4]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-replace") == 0) return prov_dl_replace_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-evict") == 0) return prov_dl_evict_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-reuse") == 0) return prov_dl_reuse_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-time-race") == 0) return prov_dl_time_race_mode(argv[2]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-pin-race") == 0) return prov_dl_pin_race_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-evict-map") == 0) return prov_dl_evict_map_mode(argv[2]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-purgeable") == 0) return prov_dl_purgeable_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-loop") == 0) return prov_dl_loop_mode(argv[2], argv[3], 0);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-once") == 0) return prov_dl_loop_mode(argv[2], argv[3], 1);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-complete") == 0) return prov_dl_complete_mode(argv[2], argv[3]);
  if (argc >= 3 && strcmp(argv[1], "--prov-dl-dir-clear") == 0) return prov_dl_dir_clear_mode(argv[2]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-send-fd") == 0) return prov_dl_send_fd_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-dl-fork-exec") == 0) return prov_dl_fork_exec_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--unpriv-fd") == 0) return unpriv_fd_mode(argv[2], argv[3]);
  if (argc >= 3 && strcmp(argv[1], "--prov-dl-off") == 0) return prov_dl_off_mode(argv[2]);
  const char* only = (argc == 3 && strcmp(argv[1], "--case") == 0) ? argv[2] : NULL;
  if (!only || strcmp(only, "volfs-race") == 0) {
    if (volfs_race_mode()) return 1;
    if (only) return 0;
  }
  struct stat st;
  if (stat("/private/var/idroid/fpfs", &st) == 0) {
    run_on_tests(only);
  } else {
    run_off_tests();
  }
  return 0;
}
