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

#include <dirent.h>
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
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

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
  // Review Item 9: entitled process must still get EBUSY on in-place fill (log only, not exempt)
  errno = 0;
  CHECK(open(file, O_RDWR) < 0 && errno == EBUSY, "prov open O_RDWR placeholder EBUSY");
  errno = 0;
  CHECK(truncate(file, 0) < 0 && errno == EBUSY, "prov truncate placeholder EBUSY");
  errno = 0;
  CHECK(removexattr(file, "com.apple.decmpfs", 0) < 0 && errno == EBUSY, "prov removexattr placeholder EBUSY");
  return 0;
}

// The provider rewrites the record of a placeholder; nothing else may be turned into one this way.
static int prov_replace_mode(const char* file, const char* ordinary) {
  // A folder that waits for its listing: the provider's own request (fsetxattr, options 0).
  const char* folder = "/private/var/tmp/fpdir-lab/live/replaced";
  CHECK(mkdir(folder, 0755) == 0, "mkdir folder");
  int dir = open(folder, O_RDONLY | O_DIRECTORY);
  CHECK(dir >= 0, "open folder");
  errno = 0;
  CHECK(replace_record(NULL, dir, FAULT_MAGIC, 3, 0x75, 0) < 0 && errno == ENOTSUP, "folder without a record");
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
  CHECK(run_helper("/usr/lib/fpdir-prov", "--prov-replace", "/private/var/tmp/fpdir-lab/live/reg_ph2",
                   "/private/var/tmp/fpdir-lab/live/ordinary") == 0, "fpdir-prov replaces the record");

  // Entitled provider in-place fill still returns EBUSY
  CHECK(run_helper("/usr/lib/fpdir-prov", "--prov-inplace", "/private/var/tmp/fpdir-lab/live/reg_ph2", "") == 0,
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

static void run_on_tests(const char* only_case) {
  // Required entitled helpers must exist (never silently skip!)
  CHECK(access("/usr/lib/fpdir-prov", X_OK) == 0, "/usr/lib/fpdir-prov missing");
  CHECK(access("/usr/lib/fpdir-res", X_OK) == 0, "/usr/lib/fpdir-res missing");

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
  CHECK(run_helper("/usr/lib/fpdir-prov", "--prov-sub", "/private/var/tmp/fpdir-lab/live/d1", "sub") == 0,
        "fpdir-prov populate sub inside dataless dir");
  CHECK(run_helper("/usr/lib/fpdir-res", "--prov-check", "/private/var/tmp/fpdir-lab/live/d1", "sub") == 0,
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
  CHECK(run_helper("/usr/lib/fpdir-prov", "--prov-clear", "/private/var/tmp/fpdir-lab/live/d1", "") == 0,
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

  // 9. Persistent fixtures for OFF-mode protection test (Requirement 5)
  CHECK(mkdir("/private/var/tmp/fpdir-persist", 0755) == 0, "mkdir persist");
  int pf = open("/private/var/tmp/fpdir-persist/pfile", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(pf >= 0 && set_decmpfs_hdr(pf, 4096, 0x11) == 0, "mark pfile");
  close(pf);
  CHECK(mkdir("/private/var/tmp/fpdir-persist/pdir", 0755) == 0, "mkdir pdir");
  int pd = open("/private/var/tmp/fpdir-persist/pdir", O_RDONLY | O_DIRECTORY);
  CHECK(pd >= 0 && set_decmpfs_hdr(pd, 0xfffd, 0x22) == 0, "mark pdir");
  close(pd);

  printf("LAB fpdir on ok\n");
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

  // 2. Existing placeholders created while ON MUST STILL be protected when OFF
  struct stat st;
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

  // Cleanup persist fixtures
  CHECK(unlink("/private/var/tmp/fpdir-persist/pfile") == 0, "unlink pfile");
  CHECK(unlinkat(AT_FDCWD, "/private/var/tmp/fpdir-persist/pdir", AT_REMOVEDIR_DATALESS) == 0, "unlinkat pdir");
  CHECK(rmdir("/private/var/tmp/fpdir-persist") == 0, "rmdir persist");

  printf("LAB fpdir off ok\n");
}

int main(int argc, char** argv) {
  if (argc == 4 && strcmp(argv[1], "--prov-sub") == 0) return prov_sub_mode(argv[2], argv[3]);
  if (argc == 4 && strcmp(argv[1], "--prov-check") == 0) return prov_check_mode(argv[2], argv[3]);
  if (argc >= 3 && strcmp(argv[1], "--prov-clear") == 0) return prov_clear_mode(argv[2]);
  if (argc == 4 && strcmp(argv[1], "--prov-replace") == 0) return prov_replace_mode(argv[2], argv[3]);
  if (argc >= 3 && strcmp(argv[1], "--prov-inplace") == 0) return prov_inplace_mode(argv[2]);
  const char* only = (argc == 3 && strcmp(argv[1], "--case") == 0) ? argv[2] : NULL;
  struct stat st;
  if (stat("/private/var/idroid/fpfs", &st) == 0) {
    run_on_tests(only);
  } else {
    run_off_tests();
  }
  return 0;
}
