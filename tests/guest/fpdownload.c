// SPDX-License-Identifier: GPL-3.0-or-later
// Download into a marked inode without exposing partial data.
// Use a disposable, offline Data volume. Run --cold, then --on, then --off.
// Install the same binary as fpdownload-prov with the dataless-manipulation entitlement.

#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/mount.h>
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
#ifndef SYS_openbyid_np
#define SYS_openbyid_np 479
#endif
#ifndef SYS_getdirentries64
#define SYS_getdirentries64 344
#endif
#ifndef F_MOVEDATAEXTENTS
#define F_MOVEDATAEXTENTS 69
#endif
#define FPFS_UNSET_DATALESS 0x80044a7aul

#define CHECK(cond, fmt, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: " fmt " (errno=%d %s)\n", __LINE__, ##__VA_ARGS__, errno, strerror(errno)); \
    exit(1); \
  } \
} while (0)

extern char** environ;

#define LAB "/private/var/tmp/fpdownload-lab"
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
  snprintf(g_self_bin, sizeof g_self_bin, "%s/fpdownload", dir);
  snprintf(g_prov_bin, sizeof g_prov_bin, "%s/fpdownload-prov", dir);
}

// Create a fresh private directory. Only a later phase can reopen our fixture.
static void lab(int create) {
  if (create) CHECK(mkdir(LAB, 0700) == 0, "fresh " LAB);
  struct stat st;
  CHECK(lstat(LAB, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 077) &&
        st.st_uid == geteuid(), "private lab directory");
  int fd = open(LAB "/owner", O_NOFOLLOW | (create ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY), 0600);
  CHECK(fd >= 0, "lab owner");
  const char cookie[] = "fpdownload:1";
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
    int rf = open(ready_file, O_CREAT | O_WRONLY | O_EXCL, 0644);
    CHECK(rf >= 0, "create ready file");
    CHECK(write(rf, "1", 1) == 1, "write ready file");
    close(rf);
    for (int i = 0; i < 1000; ++i) usleep(10000);
    CHECK(0, "provider wait timeout");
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
  CHECK(fstat(dst, &dst_st) == 0, "prov-dl-complete fstat after clear");
  CHECK((dst_st.st_flags & (SF_DATALESS | UF_COMPRESSED)) == 0,
        "prov-dl-complete flags must stay clear (got %#x)", dst_st.st_flags);
  CHECK((uint64_t)dst_st.st_size == expected_size, "prov-dl-complete size %lld != %llu",
        (long long)dst_st.st_size, (unsigned long long)expected_size);
  close(dst);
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
  const char* victim_path = LAB "/reuse_victim";
  const size_t victim_len = 65536;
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
    int rc = fcntl(sfd, F_MOVEDATAEXTENTS, dfd);
    CHECK(rc == 0 || errno == EBADF || errno == ENOTSUP || errno == EBUSY, "unexpected reuse error");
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
  int attempts = 0;
  do {
    CHECK(++attempts < 5000, "provider loop timeout");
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
  struct stat passed, expected;
  CHECK(fd > 2 && fstat(fd, &passed) == 0 && lstat(LAB "/ph", &expected) == 0 &&
        S_ISREG(expected.st_mode) && passed.st_dev == expected.st_dev &&
        passed.st_ino == expected.st_ino && (expected.st_flags & SF_DATALESS), "passed descriptor");
  errno = 0;
  CHECK(write(fd, "x", 1) < 0 && errno == EBUSY, "unprivileged write via provider fd");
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

static void check_hidden(const char* path, int fd, int64_t len, const char* tag) {
  struct stat st, fst;
  CHECK(stat(path, &st) == 0 && fstat(fd, &fst) == 0 && st.st_dev == fst.st_dev &&
        st.st_ino == fst.st_ino && st.st_size == len && fst.st_size == len &&
        (st.st_flags & fst.st_flags & SF_DATALESS), "%s inode, flags and size", tag);
  char bytes[64];
  struct iovec vec = {bytes, sizeof bytes};
  CHECK(read(fd, bytes, sizeof bytes) < 0 && errno == EAGAIN, "%s read", tag);
  CHECK(pread(fd, bytes, sizeof bytes, 0) < 0 && errno == EAGAIN, "%s pread", tag);
  CHECK(readv(fd, &vec, 1) < 0 && errno == EAGAIN, "%s readv", tag);
  CHECK(preadv(fd, &vec, 1, 0) < 0 && errno == EAGAIN, "%s preadv", tag);
  CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EAGAIN, "%s mmap", tag);
  CHECK(clonefile(path, LAB "/clone", 0) < 0 && errno == EAGAIN, "%s clone", tag);
  CHECK(fclonefileat(fd, AT_FDCWD, LAB "/clone", 0) < 0 && errno == EAGAIN, "%s fclone", tag);
  CHECK(open(path, O_RDONLY | O_TRUNC) < 0 && errno == EBUSY, "%s truncate", tag);
}

static int check_disabled(const char* file, const char* src_full) {
  struct stat st;
  CHECK(lstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1, "disabled file");
  int marked = (st.st_flags & SF_DATALESS) != 0;
  int src = open(src_full, O_RDONLY | O_NOFOLLOW);
  int dst = open(file, (marked ? O_RDONLY : O_RDWR) | O_NOFOLLOW);
  CHECK(src >= 0 && dst >= 0, "disabled open");
  CHECK(fcntl(src, F_MOVEDATAEXTENTS, dst) < 0 && errno == EPERM, "disabled move");
  CHECK(unset_dataless(dst) < 0 && errno == ENOTSUP, "disabled clear");
  if (marked) CHECK(open(file, O_WRONLY) < 0 && errno == EBUSY, "disabled write");
  close(dst);
  close(src);
  return 0;
}

static int check_inputs(const char* file, const char* src_full) {
  int dst = open(file, O_RDWR);
  int ro = open(file, O_RDONLY);
  int src = open(src_full, O_RDONLY);
  int wo = open(src_full, O_WRONLY);
  int ordinary = open(LAB "/src_half", O_RDWR);
  int pending = open(LAB "/ph_zero", O_RDONLY);
  int dir = open(LAB, O_RDONLY | O_DIRECTORY);
  int alias = dup(dst);
  CHECK(dst >= 0 && ro >= 0 && src >= 0 && wo >= 0 && ordinary >= 0 && pending >= 0 &&
        dir >= 0 && alias >= 0, "invalid move fixtures");
  uint32_t bad = 1;
  CHECK(syscall(SYS_ffsctl, ordinary, FPFS_UNSET_DATALESS, &bad, 0) < 0 && errno == EINVAL, "invalid clear flags");
  CHECK(fsetxattr(dst, "idroid.fill", &bad, sizeof bad, 0, 0) < 0 && errno == EPERM, "private fill write");
  CHECK(removexattr(file, "idroid.fill", 0) < 0 && errno == EPERM, "private fill removal");
  CHECK(fcntl(wo, F_MOVEDATAEXTENTS, dst) < 0 && errno == EBADF, "write only source");
  CHECK(fgetxattr(dst, "idroid.fill", NULL, 0, 0, 0) < 0 && errno == ENOATTR, "refusal leaves no fill token");
  CHECK(fcntl(src, F_MOVEDATAEXTENTS, ro) < 0 && errno == EBADF, "read only destination");
  CHECK(fgetxattr(dst, "idroid.fill", NULL, 0, 0, 0) < 0 && errno == ENOATTR, "refusal leaves no fill token");
  CHECK(fcntl(dst, F_MOVEDATAEXTENTS, dst) < 0 && errno == EINVAL, "same descriptor");
  CHECK(fcntl(dst, F_MOVEDATAEXTENTS, alias) < 0 && errno == EINVAL, "same inode");
  CHECK(fcntl(dir, F_MOVEDATAEXTENTS, dst) < 0 && errno == EINVAL, "directory source");
  CHECK(fcntl(pending, F_MOVEDATAEXTENTS, dst) < 0 && errno == EAGAIN, "pending source");
  CHECK(fcntl(src, F_MOVEDATAEXTENTS, ordinary) < 0 && errno == ENOTSUP, "ordinary destination");
  CHECK(unset_dataless(dst) < 0 && errno == EINVAL, "premature clear");
  close(alias);
  close(dir);
  close(pending);
  close(ordinary);
  close(wo);
  close(src);
  close(ro);
  close(dst);
  return 0;
}

static int wait_fill(pid_t pid) {
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "fill process");
  int rc = WEXITSTATUS(status);
  CHECK(rc == 0 || rc == 3, "unexpected fill exit %d", rc);
  return rc == 0;
}

static pid_t spawn_prov(const char* mode, const char* file, const char* from) {
  char* argv[5] = { (char*)g_prov_bin, (char*)mode, (char*)file, (char*)from, NULL };
  pid_t pid = -1;
  CHECK(posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0, "spawn %s", mode);
  return pid;
}

static void make_placeholder(const char* path, uint64_t size, uint8_t tag) {
  CHECK(unlink(path) == 0 || errno == ENOENT, "remove previous placeholder");
  int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(fd >= 0 && set_decmpfs_hdr(fd, size, tag) == 0, "create placeholder %s", path);
  close(fd);
}

static void run_on(const char* ph, const char* src_full) {
  const char* ready = LAB "/ready";
  const char* src_half = LAB "/src_half";
  make_pattern_file(src_half, 4096, 0x33);
  make_placeholder(ph, 8192, 0x11);
  make_placeholder(LAB "/ph_zero", 0, 0x22);
  CHECK(run_helper(g_prov_bin, "--prov-inputs", ph, src_full) == 0, "invalid inputs");
  check_whole(src_full, 8192, 0x5a, "source after refusal");
  check_whole(src_half, 4096, 0x33, "destination after refusal");
  {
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
  }

  // Concurrent close/dup2 reuse during F_MOVEDATAEXTENTS must never touch unrelated files.
  {
    const char* big_src = LAB "/big_a";
    make_pattern_file(big_src, 256 * 1024, 0x41);
    CHECK(run_helper(g_prov_bin, "--prov-dl-reuse", ph, big_src) == 0, "dl_reuse");
    unlink(big_src);
    printf("LAB dl_reuse ok\n");
  }

  // half-written (4096/8192) isolated from unpriv read/stat/mmap/clone/O_TRUNC
  {
    make_placeholder(ph, 8192, 0x12);
    int ro_before = open(ph, O_RDONLY);
    CHECK(ro_before >= 0, "dl_partial open ro_before");
    CHECK(run_helper(g_prov_bin, "--prov-dl-partial", ph, src_half) == 0,
          "dl_partial prov writes half");
    int ro_after = open(ph, O_RDONLY);
    CHECK(ro_after >= 0, "dl_partial open ro_after");
    check_hidden(ph, ro_before, 8192, "dl_partial(old_fd)");
    check_hidden(ph, ro_after, 8192, "dl_partial(fresh_fd)");
    close(ro_after);
    close(ro_before);
    printf("LAB dl_partial ok\n");
  }

  // provider SIGKILLed mid-download leaves placeholder protected
  {
    make_placeholder(ph, 8192, 0x13);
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
    if (stat(ready, &rst) != 0) {
      kill(pid, SIGKILL);
      waitpid(pid, NULL, 0);
      CHECK(0, "provider never reached ready state");
    }
    CHECK(kill(pid, SIGKILL) == 0, "SIGKILL prov");
    int wst = 0;
    CHECK(waitpid(pid, &wst, 0) == pid && WIFSIGNALED(wst) && WTERMSIG(wst) == SIGKILL,
          "prov exited via SIGKILL (status=%#x)", wst);
    int ro = open(ph, O_RDONLY);
    CHECK(ro >= 0, "dl_kill open ro after kill");
    check_hidden(ph, ro, 8192, "dl_kill(after SIGKILL)");
    close(ro);
    unlink(ready);
    printf("LAB dl_kill ok\n");
  }

  // full _fpfs_materialize sequence + old fd in parent & forked child + 0-byte + dir
  {
    make_placeholder(ph, 8192, 0x14);
    int old_ro = open(ph, O_RDONLY);
    CHECK(old_ro >= 0, "dl_full open old_ro");
    struct stat original;
    CHECK(fstat(old_ro, &original) == 0, "original inode");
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
    struct stat current;
    CHECK(stat(ph, &current) == 0 && current.st_ino == original.st_ino &&
          current.st_dev == original.st_dev && pst.st_ino == original.st_ino,
          "in-place download must keep the original inode");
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
    const char* ph0 = LAB "/ph_zero";
    make_placeholder(ph0, 0, 0x15);
    int zro = open(ph0, O_RDONLY);
    CHECK(zro >= 0, "open ph_zero RO");
    errno = 0;
    CHECK(read(zro, probe, sizeof probe) < 0 && errno == EAGAIN, "ph_zero pre-dl EAGAIN");
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph0, "") == 0, "ph_zero complete");
    CHECK(read(zro, probe, sizeof probe) == 0, "ph_zero post-dl EOF=0");
    CHECK(fstat(zro, &pst) == 0 && pst.st_size == 0 && (pst.st_flags & SF_DATALESS) == 0, "ph_zero post-dl fstat");
    close(zro);

    // Dataless directory clear via 0x80044a7a
    const char* dclear = LAB "/dclear";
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

  // SCM_RIGHTS & fork+exec of provider's writable fd to unprivileged process
  {
    make_placeholder(ph, 8192, 0x17);

    // 5a. SCM_RIGHTS from fpdownload-prov to unprivileged parent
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

    char fd_str[32];
    snprintf(fd_str, sizeof fd_str, "%d", passed_fd);
    CHECK(unpriv_fd_mode(fd_str, src_full) == 0, "unprivileged SCM_RIGHTS");
    // 5b. fork + exec from entitled provider to unprivileged test inheriting writable fd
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

  // the version that came is not the one the record was made for
  {
    make_placeholder(ph, 100, 0x16);
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "dl_size longer");
    check_whole(ph, 8192, 0x5a, "dl_size longer");
    make_placeholder(ph, 8192, 0x17);
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_half) == 0, "dl_size shorter");
    check_whole(ph, 4096, 0x33, "dl_size shorter");
    make_placeholder(ph, 8192, 0x18);
    CHECK(run_helper(g_prov_bin, "--prov-dl-replace", ph, src_half) == 0, "dl_size new record");
    int ro = open(ph, O_RDONLY);
    CHECK(ro >= 0, "dl_size open after new record");
    check_hidden(ph, ro, 4096, "dl_size(new record)");
    close(ro);
    CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, src_full) == 0, "dl_size after new record");
    check_whole(ph, 8192, 0x5a, "dl_size after new record");
    printf("LAB dl_size ok\n");
  }

  // killed in the middle of the bytes, then two providers at once
  {
    const char* big_a = LAB "/big_a";
    const char* big_b = LAB "/big_b";
    const size_t len_a = 24u << 20, len_b = (20u << 20) + 123;
    make_pattern_file(big_a, len_a, 0x41);
    make_pattern_file(big_b, len_b, 0x42);
    int wst = 0;
    for (int i = 0; i < 6; ++i) {
      make_placeholder(ph, len_a, 0x19);
      pid_t pid = spawn_prov("--prov-dl-loop", ph, big_a);
      usleep(30000 + 7000 * i);
      struct stat st;
      for (int k = 0; k < 200; ++k)
        CHECK(stat(ph, &st) == 0 && (st.st_flags & SF_DATALESS) && (size_t)st.st_size == len_a, "dl_big stat");
      CHECK(kill(pid, SIGKILL) == 0, "stop provider");
      CHECK(waitpid(pid, &wst, 0) == pid && WIFSIGNALED(wst) && WTERMSIG(wst) == SIGKILL, "dl_big killed (status=%#x)", wst);
      int ro = open(ph, O_RDONLY);
      CHECK(ro >= 0, "dl_big open after kill");
      check_hidden(ph, ro, (int64_t)len_a, "dl_big(after SIGKILL)");
      close(ro);
      CHECK(run_helper(g_prov_bin, "--prov-dl-complete", ph, big_b) == 0, "dl_big again");
      check_whole(ph, len_b, 0x42, "dl_big again");
    }
    int won = 0;
    for (int i = 0; i < 8; ++i) {
      make_placeholder(ph, len_a, 0x1a);
      pid_t a = spawn_prov("--prov-dl-once", ph, big_a), b = spawn_prov("--prov-dl-once", ph, big_b);
      struct stat st;
      for (int probe = 0; probe < 200; ++probe) {
        CHECK(stat(ph, &st) == 0, "dl_big race stat");
        CHECK((size_t)st.st_size == len_a || (size_t)st.st_size == len_b, "dl_big race size %lld",
              (long long)st.st_size);
        CHECK((st.st_flags & SF_DATALESS) || st.st_size > 0, "dl_big race empty");
        if (!(st.st_flags & SF_DATALESS)) break;
      }
      int first = wait_fill(a);
      int second = wait_fill(b);
      CHECK(stat(ph, &st) == 0, "final race stat");
      if (st.st_flags & SF_DATALESS) {
        CHECK(!first && !second, "successful provider left a marker");
        continue;
      }
      CHECK((first || second) && ((size_t)st.st_size == len_a || (size_t)st.st_size == len_b),
            "race must produce a complete version");
      ++won;
      check_whole(ph, (size_t)st.st_size, (size_t)st.st_size == len_a ? 0x41 : 0x42, "dl_big race bytes");
    }
    CHECK(won > 0, "dl_big race: no fill ever finished");
    printf("LAB dl_big ok (%d of 8 races finished)\n", won);
    CHECK(unlink(big_a) == 0 && unlink(big_b) == 0, "remove large staging files");
  }
  CHECK(unlink(src_half) == 0 && unlink(LAB "/ph_zero") == 0, "remove small fixtures");
  check_whole(src_full, 8192, 0x5a, "staged data intact");
  make_placeholder(ph, 8192, 0x42);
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
    CHECK(!strcmp(argv[2], ph) || !strcmp(argv[2], LAB "/ph_zero") ||
          !strcmp(argv[2], LAB "/dclear") || !strcmp(argv[1], "--unpriv-fd"), "helper path");
    if (argc == 5 && !strcmp(argv[1], "--prov-dl-partial-sleep"))
      return prov_dl_partial_mode(ph, LAB "/src_half", LAB "/ready");
    CHECK(argc == 4, "provider arguments");
    if (!strcmp(argv[1], "--prov-inputs")) return check_inputs(ph, src_full);
    if (!strcmp(argv[1], "--prov-dl-partial")) return prov_dl_partial_mode(ph, LAB "/src_half", NULL);
    if (!strcmp(argv[1], "--prov-dl-replace")) return prov_dl_replace_mode(ph, LAB "/src_half");
    if (!strcmp(argv[1], "--prov-dl-reuse")) return prov_dl_reuse_mode(ph, LAB "/big_a");
    if (!strcmp(argv[1], "--prov-dl-dir-clear")) return prov_dl_dir_clear_mode(LAB "/dclear");
    if (!strcmp(argv[1], "--prov-dl-send-fd")) return prov_dl_send_fd_mode(ph, argv[3]);
    if (!strcmp(argv[1], "--prov-dl-fork-exec")) return prov_dl_fork_exec_mode(ph, src_full);
    if (!strcmp(argv[1], "--unpriv-fd")) return unpriv_fd_mode(argv[2], src_full);
    CHECK(!strcmp(argv[3], src_full) || !strcmp(argv[3], LAB "/src_half") ||
          !strcmp(argv[3], LAB "/big_a") || !strcmp(argv[3], LAB "/big_b") || !*argv[3], "staging path");
    if (!strcmp(argv[1], "--prov-dl-complete")) return prov_dl_complete_mode(argv[2], argv[3]);
    if (!strcmp(argv[1], "--prov-dl-loop")) return prov_dl_loop_mode(ph, argv[3], 0);
    if (!strcmp(argv[1], "--prov-dl-once")) return prov_dl_loop_mode(ph, argv[3], 1);
  }
  if (argc != 2 || (strcmp(argv[1], "--cold") && strcmp(argv[1], "--on") && strcmp(argv[1], "--off"))) {
    fprintf(stderr, "usage: fpdownload --cold | --on | --off\n");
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
      int fd = open(ph, O_RDONLY | O_NOFOLLOW);
      CHECK(fd >= 0, "reopen persistent placeholder");
      check_hidden(ph, fd, 8192, "disabled");
      close(fd);
    } else {
      check_whole(ph, 4096, 0x33, "disabled ordinary file");
    }
    check_whole(src_full, 8192, 0x5a, "staging data intact");
    CHECK(unlink(ph) == 0 && unlink(src_full) == 0, "remove fixtures");
    finish_lab();
  }
  printf("LAB fpdownload %s ok\n", argv[1]);
  puts("done");
  return 0;
}
