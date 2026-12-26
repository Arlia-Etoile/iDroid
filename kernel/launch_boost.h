// SPDX-License-Identifier: GPL-3.0-or-later

// Cold-launch fast-core placement for an iOS app's main thread.
//
// During cold launch (dyld image loading, static initializers, UIKit setup,
// and first-frame encoding), an app's main thread is single-threaded and
// CPU-bound before ADPF has accumulated frame history. On heterogeneous
// big.LITTLE / Prime+big SoCs, placing only the launching main thread on the
// fast-core cluster for a short bounded window avoids scheduling cold-launch
// work on slower cores while keeping child threads and forked processes free
// to use the full allowed CPU mask.
#pragma once

#include <fcntl.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "cpu_topo.h"
#include "home_cores.h"
#include "log.h"

namespace idroid::launch_boost {

constexpr int64_t kLimitMs = 1500;
constexpr int64_t kLimitNs = kLimitMs * 1000000LL;

struct Seams {
  int64_t (*now_ns)() = nullptr;
  int (*getaffinity)(pid_t pid, size_t size, cpu_set_t* mask) = nullptr;
  int (*setaffinity)(pid_t pid, size_t size, const cpu_set_t* mask) = nullptr;
  bool (*read_online)(cpu_set_t* mask) = nullptr;
};

inline int64_t monotonic_ns() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

inline int sys_getaffinity(pid_t pid, size_t size, cpu_set_t* mask) {
  return sched_getaffinity(pid, size, mask);
}

inline int sys_setaffinity(pid_t pid, size_t size, const cpu_set_t* mask) {
  return sched_setaffinity(pid, size, mask);
}

inline bool sys_read_online(cpu_set_t* mask) {
  const int fd = open("/sys/devices/system/cpu/online", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[256];
  size_t len = 0;
  while (len < sizeof buf - 1) {
    const ssize_t n = read(fd, buf + len, sizeof buf - 1 - len);
    if (n > 0) {
      len += static_cast<size_t>(n);
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      close(fd);
      return false;
    }
  }
  close(fd);
  if (len == 0) return false;
  buf[len] = '\0';
  CPU_ZERO(mask);
  int count = 0;
  cpu_topo::parse_cpu_list(buf, mask, &count);
  return count > 0;
}

inline Seams& seams() {
  static Seams s{&monotonic_ns, &sys_getaffinity, &sys_setaffinity, &sys_read_online};
  return s;
}

// True for user-facing foreground .app bundles spawned as iOS apps, excluding
// extensions (.appex), framework helpers, background UI/widget services, and
// persistent system UI shells.
inline bool should_boost(const char* path, bool app) {
  if (!app || !path || !*path) return false;
  const std::string_view gp(path);
  if (gp.find(".app/") == std::string_view::npos || gp.find(".appex/") != std::string_view::npos)
    return false;
  if (gp.starts_with("/System/Library/CoreServices/") ||
      gp.starts_with("/System/Library/PrivateFrameworks/") ||
      gp.starts_with("/System/Library/Frameworks/"))
    return false;
  const size_t slash = gp.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? gp : gp.substr(slash + 1);
  if (base.starts_with("WidgetRenderer_") || base.ends_with("UIService") ||
      base.ends_with("ViewService"))
    return false;
  static constexpr std::string_view kExcluded[] = {
      "SpringBoard",          "PosterBoard", "InputUI",   "Spotlight",
      "Carousel",             "PineBoard",   "SystemVoiceAssistant",
  };
  for (std::string_view name : kExcluded)
    if (base == name) return false;
  return true;
}

struct State {
  cpu_set_t saved{};
  cpu_set_t fast{};
  int64_t deadline_ns = 0;
  bool active = false;
  bool placed = false;  // false while temporarily suspended across clone/fork
};

inline thread_local State tls_state;

inline bool active() { return tls_state.active; }

inline bool is_subset(const cpu_set_t& sub, const cpu_set_t& sup) {
  cpu_set_t both{};
  CPU_AND(&both, &sub, &sup);
  return CPU_EQUAL(&both, &sub);
}

enum class Ownership { kOwned, kExternal, kUnknown };

inline Ownership check_ownership(const cpu_set_t& current, const cpu_set_t& expected_mask,
                                 const Seams& s) {
  if (CPU_EQUAL(&current, &expected_mask)) return Ownership::kOwned;
  if (!s.read_online) return Ownership::kUnknown;
  cpu_set_t online{};
  if (!s.read_online(&online)) return Ownership::kUnknown;
  cpu_set_t expected{};
  CPU_AND(&expected, &expected_mask, &online);
  return (CPU_COUNT(&expected) > 0 && CPU_EQUAL(&current, &expected)) ? Ownership::kOwned
                                                                      : Ownership::kExternal;
}

// True when `current` still reflects `expected_mask`, either unchanged (fast
// path, no sysfs I/O) or narrowed solely by Linux CPU hotplug offlining.
// Unrelated external cpuset/affinity changes (or all CPUs in `expected_mask`
// going offline so the kernel already fell back) return false.
inline bool still_our_placement(const cpu_set_t& current, const cpu_set_t& expected_mask,
                                const Seams& s) {
  return check_ownership(current, expected_mask, s) == Ownership::kOwned;
}

// Apply `requested` (a subset of topo.p_mask with >= 2 CPUs) and re-read
// sched_getaffinity() to verify the effective placement still keeps at least 2
// online P-cores. If hotplug shrinks the effective set during placement,
// tighten to the remaining >= 2 P-cores or restore `saved` and abort. If an
// unrelated external affinity change intervened (including narrowing to a
// subset while the other CPUs remain online), leave it untouched and abort.
inline bool apply_placement(cpu_set_t requested, const cpu_set_t& saved, const Seams& s,
                            cpu_set_t* applied) {
  cpu_set_t installed{};
  bool has_installed = false;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (s.setaffinity(0, sizeof requested, &requested) != 0) {
      if (has_installed) {
        cpu_set_t cur{};
        const bool have_cur = s.getaffinity(0, sizeof cur, &cur) == 0;
        if (!have_cur || (is_subset(cur, installed) &&
                          check_ownership(cur, installed, s) != Ownership::kExternal)) {
          s.setaffinity(0, sizeof saved, &saved);
        }
      }
      return false;
    }
    installed = requested;
    has_installed = true;
    cpu_set_t effective{};
    if (s.getaffinity(0, sizeof effective, &effective) != 0) {
      s.setaffinity(0, sizeof saved, &saved);
      return false;
    }
    if (!is_subset(effective, requested)) return false;
    if (check_ownership(effective, requested, s) == Ownership::kExternal) return false;
    if (CPU_COUNT(&effective) < 2) {
      s.setaffinity(0, sizeof saved, &saved);
      return false;
    }
    if (CPU_EQUAL(&effective, &requested)) {
      *applied = effective;
      return true;
    }
    requested = effective;
  }
  s.setaffinity(0, sizeof saved, &saved);
  return false;
}

inline void restore_mask(State& st, bool log_error) {
  if (!st.placed) return;
  const Seams& s = seams();
  cpu_set_t current{};
  // Respect an intervening cpuset or affinity change from Android/cgroups,
  // while still restoring if our mask only shrank due to CPU hotplug offlining.
  if (s.getaffinity(0, sizeof current, &current) != 0 ||
      still_our_placement(current, st.fast, s)) {
    if (s.setaffinity(0, sizeof st.saved, &st.saved) != 0 && log_error)
      logf("launch-boost: cannot restore affinity (errno %d)", errno);
  }
  st.placed = false;
}

inline bool begin_with(const cpu_topo::Info& topo, int64_t limit_ns = kLimitNs) {
  State& st = tls_state;
  if (st.active) {
    restore_mask(st, false);
    st.active = false;
    st.deadline_ns = 0;
  }
  const Seams& s = seams();
  cpu_set_t allowed{};
  if (s.getaffinity(0, sizeof allowed, &allowed) != 0) return false;
  cpu_set_t fast{};
  if (!home_cores::choose(topo, allowed, &fast)) return false;
  cpu_set_t applied{};
  if (!apply_placement(fast, allowed, s, &applied)) return false;
  st.saved = allowed;
  st.fast = applied;
  st.deadline_ns = s.now_ns() + limit_ns;
  st.active = true;
  st.placed = true;
  return true;
}

inline bool begin(const char* path, bool app) {
  if (!should_boost(path, app)) return false;
  return begin_with(cpu_topo::info());
}

inline void end() {
  State& st = tls_state;
  if (!st.active) return;
  restore_mask(st, true);
  st.active = false;
  st.deadline_ns = 0;
}

inline void tick() {
  State& st = tls_state;
  if (!st.active) return;
  if (seams().now_ns() >= st.deadline_ns) end();
}

// Children inherit the creator's CPU affinity. Temporarily restore the saved
// mask around pthread_create()/fork() so worker threads and spawned children
// keep the full CPU set, then re-apply on the launching parent thread if its
// window is still open. In a fork() child, call after_fork(true) before the
// guard goes out of scope so the child stays unboosted.
class CloneGuard {
 public:
  CloneGuard() {
    State& st = tls_state;
    if (!st.active || !st.placed) return;
    const Seams& s = seams();
    cpu_set_t current{};
    const bool have_current = s.getaffinity(0, sizeof current, &current) == 0;
    if (have_current && !still_our_placement(current, st.fast, s)) {
      // External cpuset change superseded our placement: end cleanly without touching affinity.
      st.placed = false;
      st.active = false;
      st.deadline_ns = 0;
      return;
    }
    if (s.setaffinity(0, sizeof st.saved, &st.saved) == 0) {
      st.placed = false;
      if (!have_current || CPU_COUNT(&current) >= 2) {
        reapply_ = true;
      } else {
        // Hotplug already dropped us below 2 online P-cores; stay restored.
        st.active = false;
        st.deadline_ns = 0;
      }
    }
  }

  CloneGuard(const CloneGuard&) = delete;
  CloneGuard& operator=(const CloneGuard&) = delete;

  void after_fork(bool is_child) {
    if (!is_child) return;
    reapply_ = false;
    tls_state.active = false;
    tls_state.placed = false;
    tls_state.deadline_ns = 0;
  }

  ~CloneGuard() {
    if (!reapply_) return;
    State& st = tls_state;
    if (!st.active) return;
    const Seams& s = seams();
    if (s.now_ns() >= st.deadline_ns) {
      st.active = false;
      st.deadline_ns = 0;
      return;
    }
    cpu_set_t current{};
    if (s.getaffinity(0, sizeof current, &current) == 0 &&
        !still_our_placement(current, st.saved, s)) {
      st.active = false;
      st.deadline_ns = 0;
      return;
    }
    cpu_set_t applied{};
    if (apply_placement(st.fast, st.saved, s, &applied)) {
      st.fast = applied;
      st.placed = true;
    } else {
      st.active = false;
      st.deadline_ns = 0;
    }
  }

 private:
  bool reapply_ = false;
};

}  // namespace idroid::launch_boost
