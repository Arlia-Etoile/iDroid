// SPDX-License-Identifier: GPL-3.0-or-later

// Persistent handoff state for AppleMobileFileIntegrity security boot modes across
// a guest restart. The state file lives beside the guest root (never inside it) and
// is consumed once when launchd boots, matching the one-shot restart contract.
#pragma once

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "shm.h"

namespace idroid::amfi {

constexpr const char* kBootModeFileName = "amfi-boot-mode";

struct State {
  shm::Lock update_lock;
  std::atomic<uint32_t> active_mode{0};
  std::atomic<uint32_t> armed_mode{0};
  std::atomic<uint32_t> complete{0};
};

enum class Result {
  kOk,
  kInvalid,
  kIoError,
  kPublishedUnsynced,  // visible in this session, durability across host power loss uncertain
};

inline State* g_state = nullptr;
inline std::string g_state_path;

namespace detail {

inline std::string clean_dir(const char* path) {
  if (!path || !*path) return {};
  char resolved[PATH_MAX];
  std::string d = (realpath(path, resolved) != nullptr) ? std::string(resolved) : std::string(path);
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  return d;
}

inline std::string parent_dir_of(const char* path) {
  std::string d = clean_dir(path);
  if (d.empty()) return {};
  const size_t slash = d.find_last_of('/');
  if (slash == std::string::npos) return ".";
  if (slash == 0) return "/";
  d.resize(slash);
  return d;
}

inline bool fsync_dir(const std::string& dir) {
  int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) return false;
  int rc = fsync(dfd);
  int err = rc == 0 ? 0 : errno;
  if (close(dfd) != 0 && rc == 0) {
    rc = -1;
    err = errno;
  }
  if (rc != 0) errno = err;
  return rc == 0;
}

inline bool parse_boot_mode(const char* buf, size_t len, uint32_t* out) {
  if (!buf || len == 0 || !out) return false;
  while (len > 0 && buf[len - 1] == '\n') {
    --len;
    if (len > 0 && buf[len - 1] == '\r') --len;
    break;
  }
  if (len == 0 || len > 10) return false;
  uint64_t val = 0;
  for (size_t i = 0; i < len; ++i) {
    const unsigned char ch = static_cast<unsigned char>(buf[i]);
    if (ch < '0' || ch > '9') return false;
    val = val * 10u + static_cast<uint64_t>(ch - '0');
    if (val > UINT32_MAX) return false;
  }
  if (val == 0) return false;
  *out = static_cast<uint32_t>(val);
  return true;
}

enum class ReadStatus { kOk, kNotFound, kMalformed, kIoError };

inline ReadStatus read_boot_mode_file(const std::string& path, uint32_t* out) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? ReadStatus::kNotFound : ReadStatus::kIoError;
  char buf[32];
  size_t total = 0;
  for (;;) {
    const ssize_t n = read(fd, buf + total, sizeof buf - total);
    if (n > 0) {
      total += static_cast<size_t>(n);
      if (total == sizeof buf) {
        close(fd);
        return ReadStatus::kMalformed;
      }
      continue;
    }
    if (n == 0) break;
    if (errno == EINTR) continue;
    const int err = errno;
    close(fd);
    errno = err;
    return ReadStatus::kIoError;
  }
  close(fd);
  return parse_boot_mode(buf, total, out) ? ReadStatus::kOk : ReadStatus::kMalformed;
}

inline bool write_boot_mode_atomic(const std::string& dst, uint32_t mode) {
  char payload[16];
  const int plen = snprintf(payload, sizeof payload, "%u\n", mode);
  if (plen <= 0 || static_cast<size_t>(plen) >= sizeof payload) {
    errno = EINVAL;
    return false;
  }
  std::string tmpl = dst + ".tmp.XXXXXX";
  std::vector<char> tmp(tmpl.begin(), tmpl.end());
  tmp.push_back('\0');
  int fd = mkstemp(tmp.data());
  if (fd < 0) return false;
  (void)fchmod(fd, 0600);
  size_t off = 0;
  const size_t total = static_cast<size_t>(plen);
  while (off < total) {
    const ssize_t w = write(fd, payload + off, total - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      const int err = errno;
      close(fd);
      unlink(tmp.data());
      errno = err;
      return false;
    }
    off += static_cast<size_t>(w);
  }
  const bool synced = (fsync(fd) == 0);
  const int sync_err = synced ? 0 : errno;
  const bool closed = (close(fd) == 0);
  const int close_err = closed ? 0 : errno;
  if (!synced || !closed) {
    unlink(tmp.data());
    errno = !synced ? sync_err : close_err;
    return false;
  }
  if (rename(tmp.data(), dst.c_str()) != 0) {
    const int err = errno;
    unlink(tmp.data());
    errno = err;
    return false;
  }
  return true;
}

}  // namespace detail

// Returns the host path for the persisted boot mode file. Scratch runs are kept
// isolated inside `scratch`; normal boots store it beside `root` (next to aks.key).
inline std::string state_path_for(const char* root, const char* scratch = nullptr) {
  if (scratch && *scratch) {
    const std::string dir = detail::clean_dir(scratch);
    if (dir.empty() || dir == "/") return {};
    return dir + "/" + kBootModeFileName;
  }
  const std::string home = detail::parent_dir_of(root);
  if (home.empty() || home == "/") return {};
  return home + "/" + kBootModeFileName;
}

// Binds shared state and state file path before the first fork. When `consume_for_boot`
// is true, reads any pending mode once into active_mode and unlinks the file so a
// subsequent reboot cannot loop.
inline bool init_state(State* state, const char* state_path, bool consume_for_boot) {
  g_state = state;
  g_state_path = (state_path && *state_path) ? state_path : "";
  if (g_state) {
    g_state->active_mode.store(0, std::memory_order_release);
    g_state->armed_mode.store(0, std::memory_order_release);
    g_state->complete.store(0, std::memory_order_release);
  }
  if (!consume_for_boot || g_state_path.empty()) return true;

  uint32_t mode = 0;
  const auto st = detail::read_boot_mode_file(g_state_path, &mode);
  if (st == detail::ReadStatus::kNotFound) return true;
  if (st == detail::ReadStatus::kIoError) return false;

  // Only the boot that consumed the request may expose it to the guest.
  if (unlink(g_state_path.c_str()) != 0) return errno == ENOENT;
  const std::string dir = detail::parent_dir_of(g_state_path.c_str());
  if (!dir.empty()) (void)detail::fsync_dir(dir);
  if (st == detail::ReadStatus::kOk && g_state)
    g_state->active_mode.store(mode, std::memory_order_release);
  return true;
}

inline Result arm_security_boot_mode(uint64_t raw_mode,
                                     bool (*sync_dir)(const std::string&) = detail::fsync_dir) {
  if (raw_mode > UINT32_MAX) return Result::kInvalid;
  if (!g_state || g_state_path.empty()) {
    errno = EINVAL;
    return Result::kIoError;
  }
  // Serialize writers across guest processes. Otherwise a disarm can land
  // between another writer's rename and its publication of the options value.
  shm::Hold hold(g_state->update_lock);
  const uint32_t mode = static_cast<uint32_t>(raw_mode);
  if (mode == 0) {
    if (unlink(g_state_path.c_str()) != 0 && errno != ENOENT) return Result::kIoError;
  } else if (!detail::write_boot_mode_atomic(g_state_path, mode)) {
    return Result::kIoError;
  }

  // Rename/unlink commits the change for the next guest boot, even if the
  // host cannot subsequently make the directory entry durable. Never report
  // the old request (or a failed arm) when the new one is already visible.
  g_state->armed_mode.store(mode, std::memory_order_release);
  const std::string dir = detail::parent_dir_of(g_state_path.c_str());
  return !dir.empty() && sync_dir(dir) ? Result::kOk : Result::kPublishedUnsynced;
}

inline Result complete_security_boot_mode(uint64_t raw_mode) {
  // Completion is for the current boot, never for a request armed for the next one.
  if (!g_state || raw_mode == 0 || raw_mode != g_state->active_mode.load(std::memory_order_acquire))
    return Result::kInvalid;
  g_state->complete.store(1, std::memory_order_release);
  return Result::kOk;
}

inline uint32_t active_boot_mode() {
  return g_state ? g_state->active_mode.load(std::memory_order_acquire) : 0;
}

// XNU bsd/sys/code_signing.h and bsd/kern/kern_codesigning.c describe
// the two read-only 32-bit monitor sysctls. LocalAuthentication uses this
// pair to select a transport for its security-boot requests. Model only
// the iOS profile handoff above, not a hardware monitor or attestation.
// Keep the transport stable through completion until the next guest boot.
struct BootMonitor {
  uint32_t type;
  uint32_t config;
};

inline BootMonitor boot_monitor(bool ios) {
  constexpr uint32_t kTxm = 2;
  constexpr uint32_t kMonitorEnabled = 1u << 31;
  if (!ios || active_boot_mode() != 3) return {};
  return {kTxm, kMonitorEnabled};
}

inline uint32_t armed_boot_mode() {
  return g_state ? g_state->armed_mode.load(std::memory_order_acquire) : 0;
}

inline bool boot_mode_complete() {
  return g_state && g_state->complete.load(std::memory_order_acquire) != 0;
}

}  // namespace idroid::amfi
