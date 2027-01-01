// SPDX-License-Identifier: GPL-3.0-or-later
// Protect files and directories before the provider supplies their contents.
// Use a disposable, offline Data volume. Run --cold, then --on, then --off.
// Install the same binary as fpguard-prov with the dataless-manipulation entitlement.
// Install fpguard-res with the dataless-resolver entitlement.

#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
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
#ifndef REfpguard_SWAP
#define REfpguard_SWAP 0x00000002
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
#ifndef F_PUNCHHOLE
#define F_PUNCHHOLE 99
#endif
#ifndef F_PREALLOCATE
#define F_PREALLOCATE 42
#endif

#define CHECK(cond, fmt, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: " fmt " (errno=%d %s)\n", __LINE__, ##__VA_ARGS__, errno, strerror(errno)); \
    exit(1); \
  } \
} while (0)

extern char** environ;

#define LAB "/private/var/tmp/fpguard-lab"
static char g_self_bin[1024], g_prov_bin[1024], g_res_bin[1024];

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
  snprintf(g_self_bin, sizeof g_self_bin, "%s/fpguard", dir);
  snprintf(g_prov_bin, sizeof g_prov_bin, "%s/fpguard-prov", dir);
  snprintf(g_res_bin, sizeof g_res_bin, "%s/fpguard-res", dir);
}

// Create a fresh private directory. Only a later phase can reopen our fixture.
static void lab(int create) {
  if (create) CHECK(mkdir(LAB, 0700) == 0, "fresh " LAB);
  struct stat st;
  CHECK(lstat(LAB, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 077) &&
        st.st_uid == geteuid(), "private lab directory");
  int fd = open(LAB "/owner", O_NOFOLLOW | (create ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY), 0600);
  CHECK(fd >= 0, "lab owner");
  const char cookie[] = "fpguard:1";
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
static int open_by_id_flags(const char* path, int oflags) {
  struct stat st;
  CHECK(stat(path, &st) == 0, "stat for openbyid %s", path);
  struct statfs sfs;
  CHECK(statfs(path, &sfs) == 0, "statfs for openbyid %s", path);
  uint64_t objid = st.st_ino;
  return (int)syscall(SYS_openbyid_np, &sfs.f_fsid, &objid, oflags);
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
    for (int i = 0; i < 5000 && aio_error(&cb) == EINPROGRESS; ++i) usleep(1000);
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
  // The resolver has no manipulation entitlement.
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

// The provider rewrites the record of a placeholder; nothing else may be turned into one this way.
static int prov_replace_mode(const char* file, const char* ordinary) {
  // A folder that waits for its listing: the provider's own request (fsetxattr, options 0).
  const char* folder = LAB "/live/replaced";
  CHECK(mkdir(folder, 0755) == 0, "mkdir folder");
  int dir = open(folder, O_RDONLY | O_DIRECTORY);
  CHECK(dir >= 0, "open folder");
  struct stat plain;
  errno = 0;
  int rc = replace_record(NULL, dir, FAULT_MAGIC, 3, 0x75, 0);
  CHECK(rc == 0 || (rc < 0 && errno == ENOTSUP), "folder without a record");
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
  CHECK(read(fd, b, sizeof b) < 0 && errno == EAGAIN, "a replaced record must not read as an empty file");
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 23456, 0x73, 0) == 0, "prov fsetxattr record, options 0");
  errno = 0;
  CHECK(replace_record(NULL, fd, FAULT_MAGIC, 1, 0x73, XATTR_SHOWCOMPRESSION | XATTR_CREATE) < 0 && errno == ENOTSUP,
        "XATTR_CREATE");
  errno = 0;
  CHECK(replace_record(NULL, fd, 0x12345678u, 1, 0x73, XATTR_SHOWCOMPRESSION) < 0 && errno == ENOTSUP, "bad record");
  CHECK(stat(file, &st) == 0 && st.st_size == 23456, "refusals leave the record");
  close(fd);
  // Empty and with contents: neither has a record to replace.
  int of = open(ordinary, O_CREAT | O_RDWR | O_EXCL, 0644);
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
  int nf = open(LAB "/live/normfile", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(nf >= 0 && write(nf, "abcdef", 6) == 6, "create normfile");
  errno = 0;
  CHECK(set_decmpfs_hdr(nf, 6, 0x66) < 0 && errno == EINVAL, "reject a nonempty file");
  char kept[6];
  CHECK(pread(nf, kept, sizeof kept, 0) == 6 && !memcmp(kept, "abcdef", 6), "preserve ordinary contents");
  close(nf);
  int nz = open(LAB "/live/normzero", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(nz >= 0, "create normzero");
  CHECK(link(LAB "/live/normzero", LAB "/live/alias") == 0, "link ordinary empty file");
  errno = 0;
  CHECK(set_decmpfs_hdr(nz, 6, 0x66) < 0 && errno == EINVAL, "reject a second name");
  CHECK(unlink(LAB "/live/alias") == 0, "remove second name");
  close(nz);
  int ro = open(LAB "/live/normzero", O_RDONLY);
  CHECK(ro >= 0, "read-only empty file");
  errno = 0;
  CHECK(set_decmpfs_hdr(ro, 6, 0x66) < 0 && errno == EBADF, "reject a read-only fd");
  close(ro);
  int ph = open(LAB "/live/reg_ph2", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(ph >= 0 && set_decmpfs_hdr(ph, 8192, 0x66) == 0, "mark reg_ph2");
  check_direct_writes_blocked(ph, 1);
  errno = 0;
  CHECK(ftruncate(ph, 0) < 0 && errno == EBUSY, "unprivileged truncate on original fd");
  int avail;
  errno = 0;
  CHECK(ioctl(ph, FIONREAD, &avail) < 0 && errno == EAGAIN, "FIONREAD on placeholder");
  errno = 0;
  CHECK(open_by_id_flags(LAB "/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
        "unprivileged write by id");
  errno = 0;
  CHECK(open_by_id_flags(LAB "/live/reg_ph2", O_RDONLY | O_TRUNC) < 0 && errno == EBUSY,
        "unprivileged truncate by id");
  close(ph);

  // 1A. Ordinary truncate -> immediately placeholder truncate / removexattr / open(O_RDWR)
  //     Must NOT reuse a stale 'clean' fd slot from raw-closed private fd!
  CHECK(truncate(LAB "/live/normfile", 4) == 0, "truncate normfile");
  errno = 0;
  CHECK(truncate(LAB "/live/reg_ph2", 10) < 0 && errno == EBUSY,
        "truncate placeholder right after norm truncate MUST fail EBUSY");
  CHECK(truncate(LAB "/live/normfile", 3) == 0, "truncate normfile #2");
  errno = 0;
  CHECK(removexattr(LAB "/live/reg_ph2", "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "removexattr placeholder right after norm truncate MUST fail EBUSY");
  CHECK(truncate(LAB "/live/normfile", 2) == 0, "truncate normfile #3");
  errno = 0;
  CHECK(open(LAB "/live/reg_ph2", O_RDWR) < 0 && errno == EBUSY,
        "open O_RDWR placeholder right after norm truncate MUST fail EBUSY");

  // 1B. Ordinary clonefile -> immediately placeholder clonefile (MUST fail EAGAIN!)
  CHECK(clonefile(LAB "/live/normfile", LAB "/live/normfile2", 0) == 0,
        "clonefile normfile");
  errno = 0;
  CHECK(clonefile(LAB "/live/reg_ph2", LAB "/live/reg_ph2_clone", 0) < 0 &&
        errno == EAGAIN, "clonefile placeholder right after norm clonefile MUST fail EAGAIN");

  // 1C. Refused open(placeholder, O_WRONLY) -> immediately pipe() write/read,
  //     ordinary truncate, and ordinary 0-byte open(O_RDWR)
  errno = 0;
  CHECK(open(LAB "/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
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
  CHECK(open(LAB "/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
        "refused open placeholder O_WRONLY #2");
  CHECK(truncate(LAB "/live/normfile", 1) == 0,
        "truncate ordinary file after refused placeholder open must NOT fail EBUSY");

  errno = 0;
  CHECK(open(LAB "/live/reg_ph2", O_WRONLY) < 0 && errno == EBUSY,
        "refused open placeholder O_WRONLY #3");
  int oz = open(LAB "/live/normzero", O_RDWR);
  CHECK(oz >= 0, "open ordinary 0-byte file O_RDWR after refused placeholder open must NOT fail EBUSY");
  close(oz);

  // SCM_RIGHTS & fileport_makefd receive of a placeholder fd
  int ro_ph = open(LAB "/live/reg_ph2", O_RDONLY);
  CHECK(ro_ph >= 0, "open reg_ph2 RO");
  // Touch an ordinary file via truncate right before receiving to maximize slot reuse pressure
  CHECK(truncate(LAB "/live/normfile", 1) == 0, "truncate norm before SCM_RIGHTS");
  int rfd = send_recv_fd(ro_ph);
  CHECK(rfd >= 0, "received SCM_RIGHTS fd");
  char rbuf[8];
  errno = 0;
  CHECK(read(rfd, rbuf, sizeof rbuf) < 0 && errno == EAGAIN, "SCM_RIGHTS placeholder fd read MUST fail EAGAIN");
  close(rfd);

  uint32_t fport = 0;
  CHECK(syscall(SYS_fileport_makeport, ro_ph, &fport) == 0 && fport != 0, "fileport_makeport");
  CHECK(truncate(LAB "/live/normfile", 1) == 0, "truncate norm before fileport_makefd");
  int fpfd = (int)syscall(SYS_fileport_makefd, fport);
  CHECK(fpfd >= 0, "fileport_makefd");
  errno = 0;
  CHECK(read(fpfd, rbuf, sizeof rbuf) < 0 && errno == EAGAIN, "fileport_makefd placeholder fd read MUST fail EAGAIN");
  close(fpfd);
  close(ro_ph);

  errno = 0;
  CHECK(replace_record(LAB "/live/reg_ph2", -1, FAULT_MAGIC, 1, 0x70, XATTR_SHOWCOMPRESSION) < 0 &&
        errno == ENOTSUP, "record replaced without the entitlement");
  CHECK(run_helper(g_prov_bin, "--prov-replace", LAB "/live/reg_ph2",
                   LAB "/live/ordinary") == 0, "fpguard-prov replaces the record");

  // Even a provider cannot directly overwrite a placeholder.
  CHECK(run_helper(g_prov_bin, "--prov-inplace", LAB "/live/reg_ph2", "") == 0,
        "fpguard-prov in-place fill still EBUSY");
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
  const char* cldst = LAB "/clone_out";
  errno = 0;
  CHECK(clonefile(ph_path, cldst, 0) < 0 && errno == EAGAIN, "%s clonefile EAGAIN", tag);
  errno = 0;
  CHECK(fclonefileat(ro_fd, AT_FDCWD, cldst, 0) < 0 && errno == EAGAIN, "%s fclonefileat EAGAIN", tag);
  errno = 0;
  CHECK(open(ph_path, O_WRONLY | O_TRUNC) < 0 && errno == EBUSY, "%s open O_WRONLY|O_TRUNC EBUSY", tag);
  errno = 0;
  CHECK(open(ph_path, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "%s open O_RDONLY|O_TRUNC EBUSY", tag);
}

static void check_write_only(void) {
  const char* wo = LAB "/write_only";
  mode_t prev = umask(0444);
  int fd = open(wo, O_CREAT | O_EXCL | O_WRONLY, 0600);
  CHECK(fd >= 0 && write(fd, "ok", 2) == 2 && close(fd) == 0, "write only create");
  umask(prev);
  struct stat st;
  CHECK(stat(wo, &st) == 0 && (st.st_mode & 0777) == 0200, "write only mode");
  fd = open(wo, O_WRONLY | O_EXLOCK);
  CHECK(fd >= 0 && write(fd, "2", 1) == 1 && close(fd) == 0, "write only reopen with lock");
  fd = open(wo, O_WRONLY);
  CHECK(fd >= 0 && close(fd) == 0 && unlink(wo) == 0, "write only reopen");
}

static void run_on(void) {
  CHECK(access(g_prov_bin, X_OK) == 0, "fpguard-prov missing (%s)", g_prov_bin);
  CHECK(access(g_res_bin, X_OK) == 0, "fpguard-res missing (%s)", g_res_bin);
  CHECK(mkdir(LAB "/wharf", 0755) == 0, "mkdir wharf");
  CHECK(mkdir(LAB "/live", 0755) == 0, "mkdir live");
  CHECK(mkdir(LAB "/wharf/d1", 0755) == 0, "mkdir d1");

  // Mark empty directory with O_RDONLY | O_DIRECTORY
  int dfd = open(LAB "/wharf/d1", O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "open d1");
  CHECK(set_decmpfs_hdr(dfd, 0xfffd, 0xaa) == 0, "ffsctl 0x80104a39 on empty dir");
  CHECK(set_decmpfs_hdr(dfd, 0xfffd, 0xaa) == 0, "ffsctl idempotent");
  errno = 0;
  CHECK(set_decmpfs_hdr(dfd, 0xfffd, 0xbb) < 0 && errno == EBUSY, "ffsctl conflict EBUSY");

  // Also test a dataless directory with header size == 0 -> ATTR_DIR_ENTRYCOUNT must clamp to >= 1
  CHECK(mkdir(LAB "/wharf/d_zero", 0755) == 0, "mkdir d_zero");
  int zdfd = open(LAB "/wharf/d_zero", O_RDONLY | O_DIRECTORY);
  CHECK(zdfd >= 0 && set_decmpfs_hdr(zdfd, 0, 0x12) == 0, "mark d_zero");
  close(zdfd);

  // Negative: non-empty directory -> EINVAL
  CHECK(mkdir(LAB "/wharf/nonempty", 0755) == 0, "mkdir nonempty");
  int cf = open(LAB "/wharf/nonempty/child", O_CREAT | O_WRONLY, 0644);
  CHECK(cf >= 0, "create child");
  close(cf);
  int nefd = open(LAB "/wharf/nonempty", O_RDONLY | O_DIRECTORY);
  CHECK(nefd >= 0, "open nonempty");
  errno = 0;
  CHECK(set_decmpfs_hdr(nefd, 0xfffd, 0xcc) < 0 && errno == EINVAL, "ffsctl nonempty dir EINVAL");
  close(nefd);

  // Attributes: stat, fstat, getattrlist, ATTR_DIR_ENTRYCOUNT, getattrlistbulk, chflags
  struct stat st;
  CHECK(stat(LAB "/wharf/d1", &st) == 0, "stat d1");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "stat flags=%#x", st.st_flags);
  CHECK(st.st_size != 0xfffd, "stat dir size must not be 0xfffd (got %lld)", (long long)st.st_size);
  struct stat fst;
  CHECK(fstat(dfd, &fst) == 0, "fstat d1");
  CHECK((fst.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "fstat flags=%#x", fst.st_flags);
  CHECK(fst.st_size != 0xfffd, "fstat dir size must not be 0xfffd");
  uint32_t ga = get_attr_flags(LAB "/wharf/d1");
  CHECK((ga & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "getattrlist flags=%#x", ga);

  uint32_t ec1 = get_dir_entrycount(LAB "/wharf/d1");
  CHECK(ec1 == 0xfffd, "ATTR_DIR_ENTRYCOUNT on dataless dir must be non-zero (0xfffd), got %u", ec1);
  uint32_t ec0 = get_dir_entrycount(LAB "/wharf/d_zero");
  CHECK(ec0 == 1, "ATTR_DIR_ENTRYCOUNT on size=0 dataless dir must be 1, got %u", ec0);

  int pfd = open(LAB "/wharf", O_RDONLY | O_DIRECTORY);
  CHECK(pfd >= 0, "open wharf");
  uint32_t bflags = 0, bec = 0;
  CHECK(bulk_list_ex(pfd, &bflags, &bec, "d1") > 0, "getattrlistbulk wharf");
  CHECK((bflags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "bulk child flags=%#x", bflags);
  CHECK(bec == 0xfffd, "bulk child ATTR_DIR_ENTRYCOUNT must be 0xfffd, got %u", bec);
  close(pfd);

  CHECK(chflags(LAB "/wharf/d1", UF_HIDDEN) == 0, "chflags UF_HIDDEN");
  CHECK(stat(LAB "/wharf/d1", &st) == 0, "stat after chflags");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED | UF_HIDDEN)) == (SF_DATALESS | UF_COMPRESSED | UF_HIDDEN),
        "flags after chflags=%#x", st.st_flags);

  // Enumeration & path lookup inside dataless directory
  errno = 0;
  CHECK(getdents_once(dfd) < 0 && errno == EAGAIN, "getdirentries64 default EAGAIN");
  errno = 0;
  CHECK(bulk_list(dfd, NULL, NULL) < 0 && errno == EAGAIN, "getattrlistbulk default EAGAIN");
  errno = 0;
  CHECK(stat(LAB "/wharf/d1/missing", &st) < 0 && errno == EAGAIN,
        "lookup child default EAGAIN (not ENOENT)");
  errno = 0;
  CHECK(open(LAB "/wharf/d1/newfile", O_CREAT | O_WRONLY, 0644) < 0 && errno == EAGAIN,
        "create child default EAGAIN");
  errno = 0;
  CHECK(fstatat(dfd, "missing", &st, 0) < 0 && errno == EAGAIN, "fstatat child default EAGAIN");
  CHECK(stat(LAB "/wharf/d1/", &st) == 0, "stat d1/ ok");
  CHECK(stat(LAB "/wharf/d1/.", &st) == 0, "stat d1/. ok");
  CHECK(stat(LAB "/wharf/d1/..", &st) == 0, "stat d1/.. ok");

  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_OFF) == 0, "setiopolicy OFF");
  errno = 0;
  CHECK(getdents_once(dfd) < 0 && errno == EDEADLK, "getdirentries64 iopol OFF EDEADLK");
  errno = 0;
  CHECK(bulk_list(dfd, NULL, NULL) < 0 && errno == EDEADLK, "getattrlistbulk iopol OFF EDEADLK");
  errno = 0;
  CHECK(stat(LAB "/wharf/d1/missing", &st) < 0 && errno == EDEADLK,
        "lookup child iopol OFF EDEADLK");
  errno = 0;
  CHECK(fstatat(dfd, "missing", &st, 0) < 0 && errno == EDEADLK, "fstatat child iopol OFF EDEADLK");
  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT) == 0, "reset iopolicy");
  close(dfd);

  // Rename from wharf into live preserves marker; rename overwriting dataless dir -> ENOTEMPTY
  CHECK(syscall(SYS_renameatx_np, AT_FDCWD, LAB "/wharf/d1",
                AT_FDCWD, LAB "/live/d1", 0) == 0, "renameatx_np wharf->live");
  CHECK(stat(LAB "/live/d1", &st) == 0, "stat live/d1");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "live/d1 flags=%#x", st.st_flags);

  CHECK(mkdir(LAB "/live/otherdir", 0755) == 0, "mkdir otherdir");
  errno = 0;
  CHECK(rename(LAB "/live/otherdir", LAB "/live/d1") < 0 &&
        errno == ENOTEMPTY, "rename over dataless dir must fail ENOTEMPTY");
  CHECK(mkdir(LAB "/live/d_swap_a", 0755) == 0, "mkdir d_swap_a");
  CHECK(mkdir(LAB "/live/d_swap_b", 0755) == 0, "mkdir d_swap_b");
  int sfd = open(LAB "/live/d_swap_a", O_RDONLY | O_DIRECTORY);
  CHECK(sfd >= 0 && set_decmpfs_hdr(sfd, 0xfffd, 0x33) == 0, "mark d_swap_a");
  close(sfd);
  CHECK(syscall(SYS_renameatx_np, AT_FDCWD, LAB "/live/d_swap_a",
                AT_FDCWD, LAB "/live/d_swap_b", RENAME_SWAP) == 0, "rename swap");
  CHECK(stat(LAB "/live/d_swap_b", &st) == 0 &&
        (st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "swap preserved marker");

  // Regular file atomic rename over dataless regular file (ON mode)
  int rph = open(LAB "/live/reg_ph", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(rph >= 0 && set_decmpfs_hdr(rph, 1234, 0x44) == 0, "mark reg_ph");
  close(rph);
  int old_ro = open(LAB "/live/reg_ph", O_RDONLY);
  CHECK(old_ro >= 0, "open old_ro");
  int rnew = open(LAB "/live/reg_new", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(rnew >= 0 && write(rnew, "hello", 5) == 5, "write reg_new");
  close(rnew);
  CHECK(rename(LAB "/live/reg_new", LAB "/live/reg_ph") == 0,
        "rename reg over dataless reg (ON mode)");
  char tmpb[16];
  errno = 0;
  CHECK(read(old_ro, tmpb, sizeof tmpb) < 0 && errno == EAGAIN, "old fd still protected EAGAIN");
  close(old_ro);
  CHECK(stat(LAB "/live/reg_ph", &st) == 0 &&
        (st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0 && st.st_size == 5, "new reg_ph materialized");

  test_stale_fd_cache_and_recv();

  // openbyid_np flag combinations
  CHECK(stat(LAB "/live/d1", &st) == 0, "stat live/d1 for ino");
  struct statfs sfs;
  CHECK(statfs(LAB "/live/d1", &sfs) == 0, "statfs");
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

  // rmdir vs unlinkat(AT_REMOVEDIR_DATALESS)
  errno = 0;
  CHECK(rmdir(LAB "/live/d1") < 0 && errno == ENOTEMPTY, "rmdir dataless ENOTEMPTY");
  errno = 0;
  CHECK(unlinkat(AT_FDCWD, LAB "/live/d1", AT_REMOVEDIR) < 0 && errno == ENOTEMPTY,
        "unlinkat AT_REMOVEDIR dataless ENOTEMPTY");
  CHECK(mkdir(LAB "/live/d_rm", 0755) == 0, "mkdir d_rm");
  int rmfd = open(LAB "/live/d_rm", O_RDONLY | O_DIRECTORY);
  CHECK(rmfd >= 0 && set_decmpfs_hdr(rmfd, 0xfffd, 0x55) == 0, "mark d_rm");
  close(rmfd);
  CHECK(unlinkat(AT_FDCWD, LAB "/live/d_rm", AT_REMOVEDIR_DATALESS) == 0,
        "unlinkat AT_REMOVEDIR_DATALESS");

  // The resolver can still traverse the populated directory.
  CHECK(run_helper(g_prov_bin, "--prov-sub", LAB "/live/d1", "sub") == 0,
        "fpguard-prov populate sub inside dataless dir");
  CHECK(run_helper(g_res_bin, "--prov-check", LAB "/live/d1", "sub") == 0,
        "fpguard-res (dataless-resolver entitlement) MUST traverse dataless dir");

  CHECK(stat(LAB "/live/d1", &st) == 0, "stat d1 nlink==3");
  CHECK(st.st_nlink == 3, "expected nlink==3 got %u", (unsigned)st.st_nlink);
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED),
        "nlink==3 MUST still report SF_DATALESS|UF_COMPRESSED (got %#x)", st.st_flags);
  dfd = open(LAB "/live/d1", O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "open live/d1 nlink==3");
  errno = 0;
  CHECK(getdents_once(dfd) < 0 && errno == EAGAIN, "nlink==3 getdirentries64 EAGAIN");
  errno = 0;
  CHECK(bulk_list(dfd, NULL, NULL) < 0 && errno == EAGAIN, "nlink==3 getattrlistbulk EAGAIN");
  errno = 0;
  CHECK(stat(LAB "/live/d1/sub", &st) < 0 && errno == EAGAIN,
        "nlink==3 lookup existing child MUST still fail EAGAIN");

  // Unentitled process MUST NOT strip dataless directory marker (EPERM)!
  errno = 0;
  CHECK(fremovexattr(dfd, "com.apple.decmpfs", 0) < 0 && errno == EPERM,
        "unentitled fremovexattr on dataless dir MUST fail EPERM");
  errno = 0;
  CHECK(removexattr(LAB "/live/d1", "com.apple.decmpfs", 0) < 0 && errno == EPERM,
        "unentitled removexattr on dataless dir MUST fail EPERM");
  CHECK(stat(LAB "/live/d1", &st) == 0 &&
        (st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED),
        "dataless dir still marked after refused unentitled clear");

  // Entitled fpguard-prov clears the marker -> normal enumeration & lookup resume!
  CHECK(run_helper(g_prov_bin, "--prov-clear", LAB "/live/d1", "") == 0,
        "fpguard-prov clear com.apple.decmpfs");
  CHECK(stat(LAB "/live/d1", &st) == 0, "stat after materialize");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0, "flags cleared=%#x", st.st_flags);
  CHECK(getdents_once(dfd) >= 0, "getdirentries64 after materialize");
  CHECK(bulk_list(dfd, NULL, NULL) >= 0, "getattrlistbulk after materialize");
  close(dfd);
  CHECK(stat(LAB "/live/d1/sub", &st) == 0 && S_ISDIR(st.st_mode),
        "lookup existing child succeeds after materialize");
  CHECK(rmdir(LAB "/live/d1/sub") == 0, "rmdir sub");
  CHECK(rmdir(LAB "/live/d1") == 0, "rmdir after materialize");

  CHECK(unlink(LAB "/wharf/nonempty/child") == 0 && rmdir(LAB "/wharf/nonempty") == 0, "nonempty cleanup");
  CHECK(unlinkat(AT_FDCWD, LAB "/wharf/d_zero", AT_REMOVEDIR_DATALESS) == 0, "d_zero cleanup");
  CHECK(rmdir(LAB "/live/d_swap_a") == 0, "swap source cleanup");
  CHECK(unlinkat(AT_FDCWD, LAB "/live/d_swap_b", AT_REMOVEDIR_DATALESS) == 0, "swap target cleanup");
  CHECK(rmdir(LAB "/live/otherdir") == 0, "otherdir cleanup");
  CHECK(unlink(LAB "/live/normfile") == 0 && unlink(LAB "/live/normfile2") == 0, "normal cleanup");
  CHECK(unlink(LAB "/live/normzero") == 0 && unlink(LAB "/live/reg_ph") == 0, "file cleanup");
  CHECK(unlink(LAB "/live/reg_ph2") == 0, "placeholder cleanup");
  CHECK(rmdir(LAB "/wharf") == 0 && rmdir(LAB "/live") == 0, "cleanup");

  // Keep the file and directory for the second disabled run.
  int pf = open(LAB "/pfile", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(pf >= 0 && set_decmpfs_hdr(pf, 4096, 0x11) == 0, "mark pfile");
  verify_unpriv_sees_dataless(LAB "/pfile", pf, 4096, "marked");
  CHECK(fchmod(pf, 0200) == 0, "write only placeholder");
  errno = 0;
  CHECK(open(LAB "/pfile", O_WRONLY | O_TRUNC) < 0 && errno == EBUSY, "write only marker");
  CHECK(fchmod(pf, 0600) == 0, "restore placeholder mode");
  close(pf);
  CHECK(mkdir(LAB "/pdir", 0755) == 0, "mkdir pdir");
  int pd = open(LAB "/pdir", O_RDONLY | O_DIRECTORY);
  CHECK(pd >= 0 && set_decmpfs_hdr(pd, 0xfffd, 0x22) == 0, "mark pdir");
  close(pd);
}

static void check_disabled(void) {
  CHECK(mkdir(LAB "/offnew", 0755) == 0, "mkdir offnew");
  int nfd = open(LAB "/offnew", O_RDONLY | O_DIRECTORY);
  CHECK(nfd >= 0, "open offnew");
  (void)set_decmpfs_hdr(nfd, 0xfffd, 0x99);
  struct stat offst;
  CHECK(stat(LAB "/offnew", &offst) == 0, "stat offnew");
  CHECK((offst.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0,
        "ffsctl off must not mark dir dataless (flags=%#x)", offst.st_flags);
  CHECK(getdents_once(nfd) >= 0, "normal empty dir enum off");
  close(nfd);
  CHECK(rmdir(LAB "/offnew") == 0, "normal empty dir rmdir off");

  int zf = open(LAB "/offzero", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(zf >= 0, "create offzero");
  char zbuf[16];
  CHECK(read(zf, zbuf, sizeof zbuf) == 0, "normal 0-byte read EOF");
  CHECK(write(zf, "hi", 2) == 2, "normal 0-byte write");
  close(zf);
  CHECK(unlink(LAB "/offzero") == 0, "offzero cleanup");

}

static void run_off(void) {
  struct stat st;
  CHECK(stat(LAB "/pfile", &st) == 0, "stat pfile off");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "pfile flags off=%#x", st.st_flags);
  CHECK(st.st_size == 4096, "pfile size off=%lld", (long long)st.st_size);

  int rfd = open(LAB "/pfile", O_RDONLY);
  CHECK(rfd >= 0, "open pfile RO off");
  verify_unpriv_sees_dataless(LAB "/pfile", rfd, 4096, "disabled");
  close(rfd);

  errno = 0;
  CHECK(open(LAB "/pfile", O_WRONLY) < 0 && errno == EBUSY, "open pfile WRONLY off EBUSY");
  errno = 0;
  CHECK(truncate(LAB "/pfile", 0) < 0 && errno == EBUSY, "truncate pfile off EBUSY");
  errno = 0;
  CHECK(removexattr(LAB "/pfile", "com.apple.decmpfs", 0) < 0 && errno == EBUSY,
        "removexattr pfile off EBUSY");
  int of = open(LAB "/otherfile", O_CREAT | O_RDWR | O_EXCL, 0644);
  CHECK(of >= 0 && write(of, "x", 1) == 1, "create otherfile");
  close(of);
  errno = 0;
  CHECK(rename(LAB "/otherfile", LAB "/pfile") < 0 &&
        errno == EBUSY, "rename over pfile off EBUSY");
  // Existing dataless dir protected when OFF
  CHECK(stat(LAB "/pdir", &st) == 0, "stat pdir off");
  CHECK((st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == (SF_DATALESS | UF_COMPRESSED), "pdir flags off=%#x", st.st_flags);
  CHECK(st.st_size != 0xfffd, "pdir size off != 0xfffd");
  CHECK(get_dir_entrycount(LAB "/pdir") == 0xfffd, "pdir ENTRYCOUNT off == 0xfffd");
  errno = 0;
  CHECK(removexattr(LAB "/pdir", "com.apple.decmpfs", 0) < 0 && errno == EPERM,
        "unentitled removexattr pdir off EPERM");
  int pdfd = open(LAB "/pdir", O_RDONLY | O_DIRECTORY);
  CHECK(pdfd >= 0, "open pdir off");
  errno = 0;
  CHECK(getdents_once(pdfd) < 0 && errno == EAGAIN, "getdirentries64 pdir off EAGAIN");
  errno = 0;
  CHECK(bulk_list(pdfd, NULL, NULL) < 0 && errno == EAGAIN, "getattrlistbulk pdir off EAGAIN");
  errno = 0;
  CHECK(stat(LAB "/pdir/missing", &st) < 0 && errno == EAGAIN, "lookup pdir/missing off EAGAIN");
  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_OFF) == 0, "setiopolicy off-mode");
  errno = 0;
  CHECK(getdents_once(pdfd) < 0 && errno == EDEADLK, "getdirentries64 pdir off iopol EDEADLK");
  errno = 0;
  CHECK(stat(LAB "/pdir/missing", &st) < 0 && errno == EDEADLK, "lookup pdir/missing off EDEADLK");
  CHECK(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT) == 0, "reset iopolicy off-mode");
  close(pdfd);
  errno = 0;
  CHECK(rmdir(LAB "/pdir") < 0 && errno == ENOTEMPTY, "rmdir pdir off ENOTEMPTY");
  CHECK(mkdir(LAB "/otherdir", 0755) == 0, "mkdir otherdir off");
  errno = 0;
  CHECK(rename(LAB "/otherdir", LAB "/pdir") < 0 &&
        errno == ENOTEMPTY, "rename over pdir off ENOTEMPTY");
  CHECK(unlink(LAB "/otherfile") == 0 && rmdir(LAB "/otherdir") == 0, "off cleanup");
  CHECK(run_helper(g_prov_bin, "--prov-off", LAB "/pfile", "") == 0, "provider disabled");
  CHECK(unlink(LAB "/pfile") == 0, "unlink pfile");
  CHECK(unlinkat(AT_FDCWD, LAB "/pdir", AT_REMOVEDIR_DATALESS) == 0, "unlinkat pdir");
}

int main(int argc, char** argv) {
  init_helpers(argv[0]);
  if (argc == 4) {
    lab(0);
    const char* dir = LAB "/live/d1";
    const char* file = LAB "/live/reg_ph2";
    if (!strcmp(argv[1], "--prov-off")) {
      check_switch(0);
      CHECK(!strcmp(argv[2], LAB "/pfile"), "provider disabled path");
      errno = 0;
      CHECK(open(LAB "/pfile", O_WRONLY | O_NONBLOCK | O_NOFOLLOW) < 0 && errno == EBUSY,
            "provider write while disabled");
      return 0;
    }
    check_switch(1);
    if (!strcmp(argv[1], "--prov-sub")) return prov_sub_mode(dir, "sub");
    if (!strcmp(argv[1], "--prov-check")) return prov_check_mode(dir, "sub");
    if (!strcmp(argv[1], "--prov-clear")) return prov_clear_mode(dir);
    if (!strcmp(argv[1], "--prov-inplace")) return prov_inplace_mode(file);
    if (!strcmp(argv[1], "--prov-replace")) return prov_replace_mode(file, LAB "/live/ordinary");
  }
  if (argc != 2 || (strcmp(argv[1], "--on") && strcmp(argv[1], "--off") && strcmp(argv[1], "--cold"))) {
    fprintf(stderr, "usage: fpguard --cold | --on | --off\n");
    return 2;
  }
  int on = !strcmp(argv[1], "--on");
  int off = !strcmp(argv[1], "--off");
  check_switch(on);
  lab(!off);
  check_write_only();
  if (on) {
    run_on();
  } else {
    check_disabled();
    if (off) run_off();
    finish_lab();
  }
  printf("LAB fpguard %s ok\n", argv[1]);
  puts("done");
  return 0;
}
