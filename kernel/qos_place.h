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
// The kernel shows a thread's affinity only as far as its cpuset lets it through, and all of the
// cpuset where the two have no CPU in common. Since Linux 6.2 the affinity waits behind that; a
// move between cpusets drops it before. A mask that is not the placement may thus still be it, and
// asking the thread for more to find out would undo somebody's affinity. So the cpuset is looked
// up apart from the thread (Sys::cpuset_of_caller): the placement is ours to change while the mask
// is what the cpuset leaves of it. Where the look fails, the thread and its State stay as they are.
//
// What this cannot tell: an affinity set by somebody else that shows as the very CPUs the
// placement would in that cpuset. It counts as the placement, and what it hides is lost.
//
// Nothing here asks for a CPU the thread was not seen to have without us. A thread placed while
// its process is in a small cpuset does not get the CPUs of a wider one later. One that is not
// placed gets them from the kernel, and has them from then on, also beyond those of the start.
#pragma once

#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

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
  bool pinned;       // `placed` was asked for, and not seen to be given up since
  cpu_set_t placed;
  cpu_set_t own;     // while pinned: what the thread had before
};

// Runs fn on a short-lived thread, for what would change the calling thread's own affinity. False:
// fn said so, or there is no such thread. It has the caller's TLS and signal stack, so the caller
// waits for it, as in vfork, and every signal is blocked meanwhile, also those libc keeps back.
inline bool run_apart(bool (*fn)(void*), void* arg) {
  struct Call {
    bool (*fn)(void*);
    void* arg;
    bool ok;
  } call{fn, arg, false};
  const auto run = +[](void* p) -> int {
    auto& c = *static_cast<Call*>(p);
    c.ok = c.fn(c.arg);
    return 0;
  };
  alignas(16) char stack[8192];
  const uint64_t all = ~uint64_t{0};
  uint64_t old;
  if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all, &old, sizeof all) != 0) return false;
  const int tid = clone(run, stack + sizeof stack, CLONE_VM | CLONE_VFORK | CLONE_FS | CLONE_FILES |
                        CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM, &call);
  syscall(SYS_rt_sigprocmask, SIG_SETMASK, &old, nullptr, sizeof old);
  return tid >= 0 && call.ok;
}

struct Sys {
  bool get(pid_t tid, cpu_set_t* out) { return sched_getaffinity(tid, sizeof *out, out) == 0; }
  bool set(pid_t tid, const cpu_set_t& mask) { return sched_setaffinity(tid, sizeof mask, &mask) == 0; }

  // The CPUs of the calling thread's cpuset, which an app may not be able to read from /proc or
  // /dev/cpuset. A thread made for it starts in that cpuset, asks for every CPU and sees what it
  // gets.
  bool cpuset_of_caller(cpu_set_t* out) {
    cpu_set_t mask;
    memset(&mask, 0xff, sizeof mask);
    const auto look = +[](void* arg) {
      auto* m = static_cast<cpu_set_t*>(arg);
      return sched_setaffinity(0, sizeof *m, m) == 0 && sched_getaffinity(0, sizeof *m, m) == 0;
    };
    if (!run_apart(look, &mask)) return false;
    *out = mask;
    return true;
  }
};

// Runs on this CPU for a moment, so that it leaves its idle state. False: the cpuset is without it.
// Not on the calling thread: it could only be given back the CPUs it is seen to have, which loses
// those a cpuset hides, and with them the sign that its placement is ours.
inline bool visit_cpu(int cpu) {
  if (cpu < 0 || cpu >= CPU_SETSIZE) return false;
  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(cpu, &one);
  const auto visit = +[](void* arg) {
    if (sched_setaffinity(0, sizeof(cpu_set_t), static_cast<cpu_set_t*>(arg)) != 0) return false;
    sched_yield();
    return true;
  };
  return run_apart(visit, &one);
}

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
      if (want != Want::kAnywhere && CPU_EQUAL(&live, &st.placed)) {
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
  // Refused where the cpuset has none of its CPUs: the thread is then without one until its class
  // changes.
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
    if (st.pinned) {
      if (CPU_EQUAL(live, &st.placed)) return true;
      // Did a cpuset do that? Not to be told if the thread changed during the look, or is in
      // another cpuset than the caller.
      cpu_set_t cpuset, now, shown;
      if (!host.cpuset_of_caller(&cpuset) || !host.get(tid, &now) || !CPU_EQUAL(&now, live) || !within(*live, cpuset))
        return false;
      CPU_AND(&shown, &st.placed, &cpuset);
      if (CPU_EQUAL(live, CPU_COUNT(&shown) ? &shown : &cpuset)) return true;
      // Somebody else's. Inside the cluster it may be for a moment, with the placement put back
      // after it. With others the placement is gone, dropped by a move between cpusets or replaced.
      if (within(*live, st.placed)) return false;
      st.pinned = false;
    }
    if (!within(allowed_, *live)) return false;
    st.own = *live;
    return true;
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
