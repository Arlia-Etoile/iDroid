// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "path.h"

namespace idroid::dataless {
// Header layout and size bound from FileProvider ffsctl requests on 24B156.
// Flag values follow Darwin sys/stat.h: both dataless regular files and dataless
// directories carry SF_DATALESS | UF_COMPRESSED (XNU bsd/kern/decmpfs.c).
constexpr char key[] = "user.com.apple.decmpfs";
constexpr uint32_t flags = 0x40000020u;  // SF_DATALESS | UF_COMPRESSED
struct Header { uint32_t magic, type; uint64_t size; };
static_assert(sizeof(Header) == 16);

// Shared across all guest processes via shm::make<Shared>() before fork:
// - active: 0 unless /private/var/idroid/fpfs is on or a placeholder was ever
//   recorded on /private/var (/private/var/idroid/.dataless_ever). When 0,
//   all dataless checks short-circuit with zero host syscalls.
// - epoch: monotonically increasing (>= 1), incremented on every placeholder
//   install (0x80104a39) and every com.apple.decmpfs removal.
struct Shared {
  std::atomic<uint32_t> active{0};
  std::atomic<uint64_t> epoch{1};
};

inline Shared g_fallback_shared{};
inline Shared* g_shared = &g_fallback_shared;
inline char g_stamp_path[path::kMax]{};
inline std::atomic<uint32_t> g_stamp_written{0};

constexpr size_t kFdCacheSize = 4096;
constexpr uint64_t kFdUnknown = 0;
constexpr uint64_t kFdClean = 1;
constexpr uint64_t kFdPendingReg = 2;
constexpr uint64_t kFdPendingDir = 3;
inline std::atomic<uint64_t> g_fd_cache[kFdCacheSize]{};

inline bool (*g_manipulator_fn)() = nullptr;
inline int (*g_dir_enum_error_fn)() = nullptr;

inline void init(Shared* shared, bool initial_active, const char* stamp_host_path,
                 bool (*manipulator_fn)() = nullptr, int (*dir_enum_error_fn)() = nullptr) {
  g_shared = shared ? shared : &g_fallback_shared;
  g_shared->active.store(initial_active ? 1u : 0u, std::memory_order_relaxed);
  g_shared->epoch.store(1, std::memory_order_relaxed);
  g_stamp_written.store(0, std::memory_order_relaxed);
  if (stamp_host_path && stamp_host_path[0]) {
    snprintf(g_stamp_path, sizeof g_stamp_path, "%s", stamp_host_path);
  } else {
    g_stamp_path[0] = 0;
  }
  g_manipulator_fn = manipulator_fn;
  g_dir_enum_error_fn = dir_enum_error_fn;
  for (auto& slot : g_fd_cache) slot.store(0, std::memory_order_relaxed);
}

inline bool active() {
  return g_shared->active.load(std::memory_order_acquire) != 0;
}

inline uint64_t epoch() {
  return g_shared->epoch.load(std::memory_order_acquire);
}

inline void fd_invalidate(int fd) {
  if (fd >= 0 && static_cast<size_t>(fd) < kFdCacheSize)
    g_fd_cache[fd].store(0, std::memory_order_relaxed);
}

inline void fd_set_state(int fd, uint64_t ep, uint64_t st) {
  if (fd >= 0 && static_cast<size_t>(fd) < kFdCacheSize)
    g_fd_cache[fd].store((ep << 2) | (st & 3u), std::memory_order_relaxed);
}

inline void fd_duplicated(int from, int to) {
  if (to < 0 || static_cast<size_t>(to) >= kFdCacheSize) return;
  if (from >= 0 && static_cast<size_t>(from) < kFdCacheSize)
    g_fd_cache[to].store(g_fd_cache[from].load(std::memory_order_relaxed), std::memory_order_relaxed);
  else
    g_fd_cache[to].store(0, std::memory_order_relaxed);
}

// Create and durably fsync the persistent .dataless_ever stamp file and its
// parent directory. Returns true only when both file and parent dir sync.
inline bool ensure_stamp(const char* stamp_host_path) {
  if (!stamp_host_path || !stamp_host_path[0]) {
    errno = EINVAL;
    return false;
  }
  int sfd = open(stamp_host_path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
  if (sfd < 0) return false;
  int rc = fsync(sfd);
  int saved = errno;
  close(sfd);
  if (rc != 0) {
    errno = saved;
    return false;
  }
  const char* slash = strrchr(stamp_host_path, '/');
  if (slash && slash > stamp_host_path) {
    char dir[path::kMax];
    size_t dlen = static_cast<size_t>(slash - stamp_host_path);
    if (dlen < sizeof dir) {
      memcpy(dir, stamp_host_path, dlen);
      dir[dlen] = 0;
      int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (dfd < 0) return false;
      rc = fsync(dfd);
      saved = errno;
      close(dfd);
      if (rc != 0) {
        errno = saved;
        return false;
      }
    }
  }
  return true;
}

inline void note_marker_created(int fd = -1, bool is_dir = false) {
  if (g_stamp_path[0] && g_stamp_written.load(std::memory_order_acquire) == 0) {
    if (ensure_stamp(g_stamp_path))
      g_stamp_written.store(1, std::memory_order_release);
  }
  g_shared->active.store(1, std::memory_order_release);
  uint64_t ep = g_shared->epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (fd >= 0) fd_set_state(fd, ep, is_dir ? kFdPendingDir : kFdPendingReg);
}

// Called before the marker goes, once the contents are final, and again after it went: a size
// read since the first call is the final one, and what was cached before the second expires.
inline void note_marker_removed() {
  g_shared->epoch.fetch_add(1, std::memory_order_acq_rel);
}

inline bool caller_is_manipulator() {
  return g_manipulator_fn && g_manipulator_fn();
}

// Regular dataless placeholders may only be opened for writing by an entitled
// FileProvider manipulator while fpfs is enabled, and never with O_TRUNC.
inline bool write_open_allowed(bool fpfs_on, int linux_flags) {
  return fpfs_on && !(linux_flags & O_TRUNC) && caller_is_manipulator();
}

inline int dir_enum_error() {
  if (g_dir_enum_error_fn) return g_dir_enum_error_fn();
  return caller_is_manipulator() ? 0 : 35 /* Darwin EAGAIN */;
}

inline bool decode(const void* bytes, size_t length, int64_t& size) {
  Header h{};
  if (length < 20 || length > 3802) return false;
  memcpy(&h, bytes, sizeof h);
  if (h.magic != 0x636d7066 || h.type != 0x80000001 || h.size > INT64_MAX) return false;
  size = static_cast<int64_t>(h.size);
  return true;
}

// Return ENODATA only for a confirmed absent marker. Treat a malformed
// marker or a failed metadata read as an error, never a zero-byte version.
inline int inspect(const char* file, int fd, bool follow, int64_t& size) {
  char proc[64];
  if (fd >= 0) {
    path::format_proc_self_fd(proc, sizeof proc, fd);
    file = proc;
    follow = true;
  }
  if (!file) return EBADF;
  char bytes[3802];
  ssize_t len = follow ? getxattr(file, key, bytes, sizeof bytes) : lgetxattr(file, key, bytes, sizeof bytes);
  if (len < 0) return errno == ENOTSUP ? ENODATA : errno;
  return decode(bytes, len, size) ? 0 : EIO;
}

inline bool lookup(const char* file, int fd, bool follow, int64_t& size) {
  return inspect(file, fd, follow, size) == 0;
}

inline int describe(const char* file, int fd, bool follow, int64_t& size, uint32_t& attributes) {
  int rc = inspect(file, fd, follow, size);
  if (rc == ENODATA) return 0;
  if (!rc) attributes |= flags;
  return rc;
}

// Dataless directories carry SF_DATALESS | UF_COMPRESSED (XNU bsd/kern/decmpfs.c)
// without replacing st_size with the header's directory entry placeholder (0xfffd).
inline int describe_dir(const char* file, int fd, bool follow, uint32_t& attributes) {
  int64_t ignored = 0;
  int rc = inspect(file, fd, follow, ignored);
  if (rc == ENODATA) return 0;
  if (!rc) attributes |= flags;
  return rc;
}

// A file that a provider finished between the size and the marker lookup (do_stat).
template <class Stat>
inline void refresh(Stat& out, const struct stat& now) {
  out.size = now.st_size;
  out.blocks = now.st_blocks;
  out.mtime = {now.st_mtim.tv_sec, now.st_mtim.tv_nsec};
  out.ctime = {now.st_ctim.tv_sec, now.st_ctim.tv_nsec};
}

inline bool has_marker(const char* file, bool follow = true) {
  ssize_t n = follow ? getxattr(file, key, nullptr, 0) : lgetxattr(file, key, nullptr, 0);
  return n >= 0 || (errno != ENODATA && errno != ENOTSUP);
}

inline bool xattr_present_fd(int fd) {
  ssize_t n = fgetxattr(fd, key, nullptr, 0);
  if (n < 0 && errno == EBADF) {
    char proc[64];
    path::format_proc_self_fd(proc, sizeof proc, fd);
    n = getxattr(proc, key, nullptr, 0);
  }
  return n >= 0 || (errno != ENODATA && errno != ENOTSUP);
}

// Uncached checks for kernel-private or freshly opened descriptors that are
// closed with raw close() or live in a helper fd table. Never read/write g_fd_cache[].
// Never gate on st_size == 0: while a provider materializes extents in place before
// clearing the marker (0x80044a7a), st_size > 0 while the file is still dataless.
inline bool pending_uncached(int fd) {
  if (!active()) return false;
  struct stat st{};
  return !fstat(fd, &st) && S_ISREG(st.st_mode) && xattr_present_fd(fd);
}

inline bool pending_dir_uncached(int fd) {
  if (!active()) return false;
  struct stat st{};
  return !fstat(fd, &st) && S_ISDIR(st.st_mode) && xattr_present_fd(fd);
}

// Metadata opens must work while there is no data fork. An EOF from Linux
// is not proof of an empty document. A reader must reopen after the provider
// has published a complete replacement, even if it still holds the old fd.
// Use only for guest-owned descriptors (read/write/mmap/lseek/FIONREAD/ftruncate).
inline bool pending(int fd) {
  if (!active()) return false;
  const uint64_t ep = epoch();
  if (fd >= 0 && static_cast<size_t>(fd) < kFdCacheSize) {
    const uint64_t cached = g_fd_cache[fd].load(std::memory_order_relaxed);
    if ((cached >> 2) == ep) return (cached & 3u) == kFdPendingReg;
  }
  struct stat st{};
  if (fstat(fd, &st)) return false;
  if (!S_ISREG(st.st_mode)) {
    if (!S_ISDIR(st.st_mode)) fd_set_state(fd, ep, kFdClean);
    return false;
  }
  const bool mark = xattr_present_fd(fd);
  fd_set_state(fd, ep, mark ? kFdPendingReg : kFdClean);
  return mark;
}

// Never gate unmaterialized-directory checks on st_nlink == 2: while a provider
// populates subdirectories before clearing com.apple.decmpfs, st_nlink becomes >= 3
// while the directory is still dataless. Determine solely by marker presence.
inline bool pending_dir(int fd) {
  if (!active()) return false;
  const uint64_t ep = epoch();
  if (fd >= 0 && static_cast<size_t>(fd) < kFdCacheSize) {
    const uint64_t cached = g_fd_cache[fd].load(std::memory_order_relaxed);
    if ((cached >> 2) == ep) return (cached & 3u) == kFdPendingDir;
  }
  struct stat st{};
  if (fstat(fd, &st)) return false;
  if (!S_ISDIR(st.st_mode)) {
    if (!S_ISREG(st.st_mode)) fd_set_state(fd, ep, kFdClean);
    return false;
  }
  const bool mark = xattr_present_fd(fd);
  fd_set_state(fd, ep, mark ? kFdPendingDir : kFdClean);
  return mark;
}

inline bool pending_dir_path(const char* file) {
  if (!active()) return false;
  struct stat st{};
  if (lstat(file, &st) || !S_ISDIR(st.st_mode)) return false;
  return has_marker(file, false);
}

inline bool pending_reg_path(const char* file) {
  if (!active()) return false;
  struct stat st{};
  if (lstat(file, &st) || !S_ISREG(st.st_mode)) return false;
  return has_marker(file, false);
}

// Check whether a directory contains no entries other than "." and ".." without
// moving the caller's directory descriptor offset.
inline bool dir_is_empty(int dirfd) {
  int probe = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (probe < 0) return false;
  DIR* d = fdopendir(probe);
  if (!d) {
    close(probe);
    return false;
  }
  bool empty = true;
  while (dirent* de = readdir(d)) {
    if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
      empty = false;
      break;
    }
  }
  closedir(d);
  return empty;
}

inline bool missing_read(int fd, ssize_t result, size_t bytes) {
  return result == 0 && bytes && pending(fd);
}
inline bool has_bytes(const iovec* vec, int count) {
  for (int i = 0; i < count; ++i)
    if (vec[i].iov_len) return true;
  return false;
}
inline bool missing_read(int fd, ssize_t result, const iovec* vec, int count) {
  return result == 0 && active() && has_bytes(vec, count) && pending(fd);
}
}  // namespace idroid::dataless
