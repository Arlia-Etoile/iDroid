// SPDX-License-Identifier: GPL-3.0-or-later

// Which of the host's CPU clusters a guest thread's QoS class runs on: background and maintenance
// on the efficiency cores, real-time and the two user classes on the performance cores, default
// and utility wherever the process may run.
//
// A cluster is only ever a part of what the process may use without us (allowed), and only while
// enough of it is there. The affinity of a thread can also be the host's: Android moves the
// process between cpusets, and somebody may use taskset. So before each change a thread's mask is
// compared with what was asked for here, and a mask that came from elsewhere stays as it is.
#pragma once

#include <sched.h>
#include <sys/types.h>

#include <cstdint>

#include "cpu_topo.h"
#include "qos_nice.h"

namespace idroid::qos_place {

enum class Want : uint8_t { kAnywhere = 0, kEfficiency, kPerformance, kPerformanceWide };

// Of the class, not of the niceness it came to: a base niceness can clamp two classes to one.
constexpr Want want_for(uint32_t qos_state) {
  switch (qos_nice::effective_nice_delta(qos_state)) {
    case qos_nice::kNiceBackground: return Want::kEfficiency;
    case qos_nice::kNiceRealtime:
    case qos_nice::kNiceHighPriority:
    case qos_nice::kNiceUserInteractive: return Want::kPerformance;
    case qos_nice::kNiceUserInitiated: return Want::kPerformanceWide;
    default: return Want::kAnywhere;
  }
}

// The fewest CPUs worth confining a thread to. User-initiated work often comes as a pool of
// threads, so it takes a wider cluster than the few threads of the display's path.
constexpr int least_cpus(Want want) {
  return want == Want::kEfficiency ? 2 : want == Want::kPerformance ? 3 : 4;
}

// Two classes of one cluster share its mask, so a change between them asks nothing of the host.
// Only every so many of them does it look at the thread's mask, for what others made of it since.
constexpr uint8_t kLookEvery = 16;

// A thread's placement. All zero: its affinity was never touched here.
struct State {
  Want want;
  bool pinned;       // `placed` was asked for
  uint8_t kept;      // changes since then that the same mask served without a look
  cpu_set_t placed;
};

struct Sys {
  bool get(pid_t tid, cpu_set_t* out) { return sched_getaffinity(tid, sizeof *out, out) == 0; }
  bool set(pid_t tid, const cpu_set_t& mask) { return sched_setaffinity(tid, sizeof mask, &mask) == 0; }
};

template <typename Host>
class Placer {
 public:
  Host host;
  // Off in a program --p-cores or --e-cores names: that choice is the user's.
  bool enabled = true;

  // Learns what the process may use. The calling thread stands for it: nothing is placed yet.
  void init(const cpu_topo::Info& topo) {
    usable_ = false;
    if (!topo.heterogeneous) return;
    cpu_set_t was, wide;
    if (!host.get(0, &was)) return;
    p_ = topo.p_mask;
    e_ = topo.e_mask;
    allowed_ = was;
    // Asking for every CPU tells an affinity somebody set from CPUs the kernel withholds by
    // itself (a cpuset, a CPU that is off). The kernel goes on doing that, and may give those
    // CPUs back later; an affinity is kept.
    if (host.set(0, topo.all_mask)) {
      if (host.get(0, &wide) && CPU_EQUAL(&wide, &was)) allowed_ = topo.all_mask;
      else host.set(0, was);
    }
    usable_ = true;
  }

  bool usable() const { return usable_; }
  const cpu_set_t& allowed() const { return allowed_; }

  // The thread is of this class now. Of the same one as before, or of one with the same CPUs: no
  // system call.
  void apply(State& st, pid_t tid, Want want) {
    if (!usable_ || !enabled || want == st.want) return;
    st.want = want;
    if (want == Want::kAnywhere && !st.pinned) return;
    if (in_effect(st, tid, want)) return;
    cpu_set_t live;
    if (!ours(st, tid, &live)) return;
    if (st.pinned) {
      if (!host.set(tid, allowed_)) return;
      st.pinned = false;
      if (!host.get(tid, &live)) return;
    }
    if (want == Want::kAnywhere) return;
    cpu_set_t part;
    CPU_AND(&part, &cluster(want), &allowed_);
    CPU_AND(&part, &part, &live);
    if (CPU_COUNT(&part) < least_cpus(want) || CPU_EQUAL(&part, &live) || !host.set(tid, part)) return;
    st.placed = part;
    st.pinned = true;
    st.kept = 0;
  }

  // A new program, or a forked child: back to no placement, also where it is off by now.
  void release(State& st, pid_t tid) {
    st.want = Want::kAnywhere;
    if (lift(st, tid)) st.pinned = false;
  }

  // Takes the placement off the thread for a moment, so that what it creates does not inherit
  // it. False: there is none of ours to take off.
  bool lift(State& st, pid_t tid) {
    cpu_set_t live;
    return st.pinned && ours(st, tid, &live) && st.pinned && host.set(tid, allowed_);
  }
  void put_back(State& st, pid_t tid) {
    if (!host.set(tid, st.placed)) st.pinned = false;
  }

 private:
  const cpu_set_t& cluster(Want want) const { return want == Want::kEfficiency ? e_ : p_; }

  // Whether the thread is already on all this class would get. A placement that a cpuset made
  // smaller than its cluster does not count: there may be more by now.
  bool in_effect(State& st, pid_t tid, Want want) {
    if (!st.pinned || want == Want::kAnywhere) return false;
    cpu_set_t part;
    CPU_AND(&part, &cluster(want), &allowed_);
    if (!CPU_EQUAL(&part, &st.placed) || CPU_COUNT(&part) < least_cpus(want)) return false;
    if (++st.kept < kLookEvery) return true;
    st.kept = 0;
    cpu_set_t live;
    return host.get(tid, &live) && CPU_EQUAL(&live, &st.placed);
  }

  static bool within(const cpu_set_t& a, const cpu_set_t& b) {
    cpu_set_t both;
    CPU_AND(&both, &a, &b);
    return CPU_EQUAL(&both, &a);
  }

  // Whether the thread's affinity is the one asked for here (without a placement, the process's
  // own). *live: the CPUs it has.
  bool ours(State& st, pid_t tid, cpu_set_t* live) {
    if (!host.get(tid, live)) return false;
    // CPUs outside the placement: a move between cpusets (which drops a thread's affinity
    // before Linux 6.2), or taskset.
    if (st.pinned && !within(*live, st.placed)) st.pinned = false;
    const cpu_set_t& asked = st.pinned ? st.placed : allowed_;
    if (CPU_EQUAL(live, &asked)) return true;
    if (!within(*live, asked)) return false;
    // Fewer than asked for. If asking again changes nothing, the kernel withholds the rest.
    cpu_set_t again;
    if (!host.set(tid, asked) || !host.get(tid, &again)) return false;
    if (CPU_EQUAL(&again, live)) return true;
    host.set(tid, *live);
    return false;
  }

  bool usable_ = false;
  cpu_set_t allowed_{}, p_{}, e_{};
};

inline Placer<Sys> g_placer;

// Held by a thread around its creation of a thread or a process, with the lock its placement
// changes under (another thread may set its policy). What it creates starts where the process
// may run, whoever creates it: fork's child leaves here with its creator's state and mask again.
template <typename Host>
class CloneHold {
 public:
  CloneHold(Placer<Host>& placer, State* st, int32_t* lock) : placer_(placer), st_(st), lock_(lock) {
    if (!st_) return;
    while (__atomic_exchange_n(lock_, 1, __ATOMIC_ACQUIRE) != 0) sched_yield();
    lifted_ = placer_.lift(*st_, 0);
  }
  ~CloneHold() {
    if (!st_) return;
    if (lifted_) placer_.put_back(*st_, 0);
    __atomic_store_n(lock_, 0, __ATOMIC_RELEASE);
  }
  CloneHold(const CloneHold&) = delete;
  CloneHold& operator=(const CloneHold&) = delete;

 private:
  Placer<Host>& placer_;
  State* const st_;
  int32_t* const lock_;
  bool lifted_ = false;
};

}  // namespace idroid::qos_place
