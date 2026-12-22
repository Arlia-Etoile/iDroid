// SPDX-License-Identifier: GPL-3.0-or-later

// Which of the host's CPU clusters a guest thread's QoS class runs on: background and maintenance
// on the efficiency cores, real-time and the two user classes on the performance cores, default
// and utility wherever the process may run.
//
// A cluster is only ever a part of what the thread may use without us (State::own), and only while
// enough of it is there. The affinity of a thread can also be the host's: Android moves the
// process between cpusets, and somebody may use taskset. So before each change a thread's mask is
// compared with what was asked for here, and a mask that came from elsewhere stays as it is.
//
// The kernel shows a thread's affinity only as far as its cpuset lets it through. A mask that lacks
// CPUs may be either's doing, and asking for more to find out would undo an affinity. So nothing
// here asks for a CPU the thread was not seen to have without us. A process that starts in a small
// cpuset pays for that: a thread placed there does not get the CPUs of a wider one later. One that
// was never placed gets them from the kernel, and has them from then on.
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

// The class itself, for telling a change of it: several want the same cluster, but not all of them
// as many CPUs of it. Never 0.
constexpr uint8_t class_of(uint32_t qos_state) {
  const uint32_t deciding = qos_state & qos_nice::kStateBackgroundBit ? qos_nice::kStateBackgroundBit
                            : qos_state & qos_nice::kStateRealtimeBit ? qos_nice::kStateRealtimeBit
                                                                      : qos_state & qos_nice::kStateQosMask;
  // Without a class it is the importance's band.
  return static_cast<uint8_t>(deciding ? deciding : 0x80 + qos_nice::effective_nice_delta(qos_state));
}

// The fewest CPUs worth confining a thread to. User-initiated work often comes as a pool of
// threads, so it takes a wider cluster than the few threads of the display's path.
constexpr int least_cpus(Want want) {
  return want == Want::kEfficiency ? 2 : want == Want::kPerformance ? 3 : 4;
}

// A thread's placement. All zero: its affinity was never touched here.
struct State {
  uint8_t cls;       // class_of the last change, 0: none yet
  bool pinned;       // `placed` was asked for
  cpu_set_t placed;
  cpu_set_t own;     // while pinned: what the thread had before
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
    usable_ = topo.heterogeneous && host.get(0, &allowed_);
    p_ = topo.p_mask;
    e_ = topo.e_mask;
  }

  bool usable() const { return usable_; }
  const cpu_set_t& allowed() const { return allowed_; }

  // The thread's policy state (qos_nice.h) is this now. Of the same class as before: no system call.
  void apply(State& st, pid_t tid, uint32_t qos_state) {
    const uint8_t cls = class_of(qos_state);
    if (!usable_ || !enabled || cls == st.cls) return;
    st.cls = cls;
    const Want want = want_for(qos_state);
    if (want == Want::kAnywhere && !st.pinned) return;
    cpu_set_t live, part;
    if (!ours(st, tid, &live)) return;
    if (st.pinned) {
      // Another class of the same cluster, and the thread has all of it: that look was enough.
      if (want != Want::kAnywhere) {
        CPU_AND(&part, &cluster(want), &st.own);
        if (CPU_EQUAL(&part, &live) && CPU_COUNT(&part) >= least_cpus(want)) return;
      }
      if (!host.set(tid, st.own)) return;
      st.pinned = false;
      if (!host.get(tid, &live)) return;
    }
    if (want == Want::kAnywhere) return;
    CPU_AND(&part, &cluster(want), &live);
    if (CPU_COUNT(&part) < least_cpus(want) || CPU_EQUAL(&part, &live) || !host.set(tid, part)) return;
    st.placed = part;
    st.pinned = true;
  }

  // A new program, or a forked child: back to no placement, also where it is off by now.
  void release(State& st, pid_t tid) {
    st.cls = 0;
    if (lift(st, tid)) st.pinned = false;
  }

  // Takes the placement off the thread for a moment, so that what it creates does not inherit
  // it. False: there is none of ours to take off.
  bool lift(State& st, pid_t tid) {
    cpu_set_t live;
    return st.pinned && ours(st, tid, &live) && st.pinned && host.set(tid, st.own);
  }
  void put_back(State& st, pid_t tid) {
    if (!host.set(tid, st.placed)) st.pinned = false;
  }

 private:
  const cpu_set_t& cluster(Want want) const { return want == Want::kEfficiency ? e_ : p_; }

  static bool within(const cpu_set_t& a, const cpu_set_t& b) {
    cpu_set_t both;
    CPU_AND(&both, &a, &b);
    return CPU_EQUAL(&both, &a);
  }

  // Whether the thread's affinity is the one asked for here or, without a placement, has all the
  // process may use: then it becomes the thread's own. *live: the CPUs it has.
  bool ours(State& st, pid_t tid, cpu_set_t* live) {
    if (!host.get(tid, live)) return false;
    // CPUs outside the placement: a move between cpusets (which drops a thread's affinity
    // before Linux 6.2), or taskset.
    if (st.pinned && !within(*live, st.placed)) st.pinned = false;
    if (!st.pinned) {
      if (!within(allowed_, *live)) return false;
      st.own = *live;
      return true;
    }
    if (CPU_EQUAL(live, &st.placed)) return true;
    // Fewer than the placement. If asking for it again changes nothing, a cpuset withholds the
    // rest. (Also from a taskset to just these CPUs, which nothing tells from the placement.)
    cpu_set_t again;
    if (!host.set(tid, st.placed) || !host.get(tid, &again)) return false;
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
