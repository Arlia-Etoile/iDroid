// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the CPU cluster a QoS class picks (qos_place.h): the placement's changes against a
// model of the kernel's affinity masks and cpusets, then its inheritance by real threads and
// processes of this machine.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <map>

#include "../../kernel/qos_place.h"

namespace idroid {
void logf(const char*, ...) {}
}  // namespace idroid

using namespace idroid;
using qos_place::State;
using qos_place::Want;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static cpu_set_t cpus(const char* list) {
  cpu_set_t s;
  CPU_ZERO(&s);
  int n = 0;
  cpu_topo::parse_cpu_list(list, &s, &n);
  return s;
}

static cpu_topo::Info topology(int n, const char* e, const char* p) {
  cpu_topo::Policy policies[2]{};
  policies[0].max_khz = 1800000, policies[0].mask = cpus(e);
  policies[1].max_khz = 2900000, policies[1].mask = cpus(p);
  return cpu_topo::classify(n, policies, 2);
}

// Linux's masks. A thread's affinity is what was asked for within its cpuset; a move between
// cpusets keeps the request since Linux 6.2 and forgets it before.
struct Model {
  struct Thread {
    cpu_set_t asked, mask;
  };
  std::map<pid_t, Thread> threads;
  cpu_set_t cpuset{};
  bool keeps_request = true;
  int calls = 0, self = 1;

  bool get(pid_t tid, cpu_set_t* out) {
    ++calls;
    auto t = threads.find(tid ? tid : self);
    if (t == threads.end()) return false;
    *out = t->second.mask;
    return true;
  }
  bool set(pid_t tid, const cpu_set_t& asked) {
    ++calls;
    auto t = threads.find(tid ? tid : self);
    cpu_set_t mask;
    CPU_AND(&mask, &asked, &cpuset);
    if (t == threads.end() || !CPU_COUNT(&mask)) return false;
    t->second = {asked, mask};
    return true;
  }
  void move(const char* list) {
    cpuset = cpus(list);
    for (auto& [tid, t] : threads) {
      if (!keeps_request) t.asked = cpuset;
      CPU_AND(&t.mask, &t.asked, &cpuset);
      if (!CPU_COUNT(&t.mask)) t.mask = cpuset;
    }
  }
  void clone(pid_t child) { threads[child] = threads[self]; }
};

// A policy state that wants this.
static uint32_t state_of(Want want) {
  using namespace qos_nice;
  return pack_state(want == Want::kEfficiency        ? kQosBackground
                    : want == Want::kPerformance     ? kQosUserInteractive
                    : want == Want::kPerformanceWide ? kQosUserInitiated
                                                     : kQosDefault,
                    false, false);
}

// A process of one thread, 1, on a machine of these clusters.
struct Process {
  qos_place::Placer<Model> placer;
  State st{};
  Process(const cpu_topo::Info& topo, const char* cpuset, const char* affinity = nullptr, bool keeps_request = true) {
    Model& m = placer.host;
    m.keeps_request = keeps_request;
    m.cpuset = cpus(cpuset);
    m.threads[1] = {topo.all_mask, m.cpuset};
    if (affinity) m.set(1, cpus(affinity));
    placer.init(topo);
  }
  void to_state(uint32_t qos_state) { placer.apply(st, 1, qos_state); }
  void to(Want want) { to_state(state_of(want)); }
  bool on(const char* list, pid_t tid = 1) {
    const cpu_set_t want = cpus(list);
    return CPU_EQUAL(&placer.host.threads[tid].mask, &want);
  }
};

constexpr Want kAny = Want::kAnywhere, kE = Want::kEfficiency, kP = Want::kPerformance, kWide = Want::kPerformanceWide;

static void test_classes() {
  using namespace qos_nice;
  using qos_place::want_for;
  check(want_for(pack_state(kQosBackground, false, false)) == kE && want_for(pack_state(kQosMaintenance, false, false)) == kE &&
            want_for(pack_state(kQosUserInteractive, false, true)) == kE,
        "background, maintenance and darwin background want the efficiency cores");
  check(want_for(pack_state(kQosUserInteractive, false, false)) == kP && want_for(pack_state(0, true, false)) == kP &&
            want_for(pack_state(0, false, false, 32)) == kP && want_for(pack_state(0, false, false, 6)) == kWide &&
            want_for(pack_state(kQosUserInitiated, false, false)) == kWide,
        "real-time and the user classes want the performance cores");
  check(want_for(0) == kAny && want_for(pack_state(kQosDefault, false, false)) == kAny &&
            want_for(pack_state(kQosUtility, false, false)) == kAny,
        "default, utility and no class want none");
}

static void test_transitions() {
  const auto topo = topology(8, "0-3", "4-7");
  Process p(topo, "0-7");
  p.to(kE);
  check(p.on("0-3"), "background goes to the efficiency cores");
  p.to(kP);
  check(p.on("4-7"), "then user-interactive to the performance cores");
  p.to(kWide);
  check(p.on("4-7"), "user-initiated stays there");
  p.to(kAny);
  check(p.on("0-7") && !p.st.pinned, "default has every CPU again");
  int calls = p.placer.host.calls;
  p.to(kAny);
  check(p.placer.host.calls == calls, "the same class again makes no system call");
  Process fresh(topo, "0-7");
  calls = fresh.placer.host.calls;
  fresh.to(kAny);
  check(fresh.placer.host.calls == calls, "a thread that was never placed is not touched by default");

  Process same(topology(8, "", ""), "0-7");
  same.to(kE);
  check(same.on("0-7") && !same.st.pinned, "one cluster: no placement");
}

static void test_thresholds() {
  Process two(topology(8, "0-5", "6-7"), "0-7");
  two.to(kP);
  check(two.on("0-7"), "two performance cores: user-interactive is not confined to them");
  two.to(kE);
  check(two.on("0-5"), "but background is to the others");
  two.to(kP);
  check(two.on("0-7"), "and leaves them for user-interactive");
  Process three(topology(8, "0-4", "5-7"), "0-7");
  three.to(kP);
  check(three.on("5-7"), "three performance cores: user-interactive has them");
  three.to(kWide);
  check(three.on("0-7"), "user-initiated takes no cluster of three");
  Process few(topology(8, "0-3", "4-7"), "0,4-7");
  few.to(kE);
  check(few.on("0,4-7"), "one efficiency core allowed: background is not confined to it");
}

// A process somebody gave CPUs 0 to 6 never runs on CPU 7.
static void test_restricted_process() {
  for (bool keeps : {true, false}) {
    Process p(topology(8, "0-3", "4-7"), "0-7", "0-6", keeps);
    check(p.on("0-6"), "starting leaves an affinity as it was");
    bool never = true;
    for (Want w : {kP, kAny, kE, kP, kWide, kE, kWide, kAny}) {
      p.to(w);
      never = never && !CPU_ISSET(7, &p.placer.host.threads[1].mask);
      if (w == kP) check(p.on("4-6"), "the cluster is the allowed part of it");
      if (w == kAny) check(p.on("0-6"), "and the way back is to what was allowed, not to every CPU");
    }
    check(never, "no class brings a withheld CPU back");
    p.to(kE);
    p.placer.release(p.st, 1);
    check(p.on("0-6"), "nor does a new program");
  }
}

static void test_cpusets() {
  for (bool keeps : {true, false}) {
    // Started in the background, brought to the front: the CPUs come back.
    Process late(topology(8, "0-3", "4-7"), "0-3", nullptr, keeps);
    late.to(kP);
    check(late.on("0-3"), "no performance core in the cpuset: no placement");
    late.to(kAny);
    late.placer.host.move("0-7");
    late.to(kP);
    check(late.on("4-7"), "a wider cpuset: the next change finds them");
    late.to(kAny);
    check(late.on("0-7"), "and default has all of it");

    Process p(topology(8, "0-3", "4-7"), "0-7", nullptr, keeps);
    p.to(kP);
    p.placer.host.move("0-5");
    p.to(kAny);
    check(p.on("0-5"), "a narrower cpuset: default has what is left");
    p.to(kP);
    check(p.on("0-5"), "two performance cores left: too few");
    p.to(kE);
    p.placer.host.move("4-7");
    p.to(kP);
    check(p.on("4-7"), "a cpuset without the thread's cluster");
    p.placer.host.move("0-7");
    p.to(kAny);
    check(p.on("0-7"), "everything back");
  }
}

// An affinity the cpuset hides for now: CPU 7 stays out when a wider one shows the difference.
// (Before Linux 6.2 the move itself drops the affinity.)
static void test_hidden_affinity() {
  const auto topo = topology(8, "0-3", "4-7");
  for (Want first : {kE, kP, kAny}) {
    Process p(topo, "0-6", "0-6");
    p.to(first);
    p.placer.host.move("0-7");
    bool never = !CPU_ISSET(7, &p.placer.host.threads[1].mask);
    for (Want w : {kP, kAny, kE, kWide, kE, kAny, kP}) {
      p.to(w);
      never = never && !CPU_ISSET(7, &p.placer.host.threads[1].mask);
    }
    check(never && p.on("4-6"), "a process's affinity its first cpuset hid: placed within it");
    p.placer.release(p.st, 1);
    check(p.on("0-6"), "and released to it");
  }
  // The same of one thread, in a process that had every CPU.
  for (Want first : {kE, kP, kAny}) {
    Process p(topo, "0-7");
    p.to(first);
    p.placer.host.move("0-6");
    p.placer.host.set(1, cpus("0-6"));
    for (Want w : {kP, kE, kWide, kAny, kE}) p.to(w);
    p.placer.host.move("0-7");
    check(p.on("0-6"), "a thread's affinity the cpuset hid stays");
    for (Want w : {kP, kE, kAny}) p.to(w);
    p.placer.release(p.st, 1);
    check(p.on("0-6"), "also through later classes and a new program");
  }
}

// Classes of one cluster: a change between them looks at what is left of it.
static void test_same_cluster() {
  using namespace qos_nice;
  const auto topo = topology(8, "0-3", "4-7");
  const uint32_t realtime = pack_state(kQosUserInteractive, true, false), high = pack_state(0, false, false, 32);
  for (bool keeps : {true, false}) {
    for (uint32_t next : {realtime, high}) {
      Process p(topo, "0-7", nullptr, keeps);
      p.to(kP);
      p.placer.host.move("0-5");
      p.to_state(next);
      check(p.on("0-5") && !p.st.pinned, "two performance cores left: the next class of theirs leaves them");
      p.placer.host.move("0-7");
      p.to(kP);
      check(p.on("4-7"), "and has them again when they are back");
    }
    Process p(topo, "0-7", nullptr, keeps);
    p.to(kE);
    p.placer.host.move("3-7");
    p.to_state(pack_state(kQosMaintenance, false, false));
    check(p.on("3-7") && !p.st.pinned, "one efficiency core left: from background to maintenance too");
  }

  Process p(topo, "0-7");
  p.to(kP);
  int calls = p.placer.host.calls;
  p.to_state(realtime);
  check(p.on("4-7") && p.placer.host.calls == calls + 1, "nothing changed: one look at the mask");
  calls = p.placer.host.calls;
  p.to_state(realtime);
  p.to_state(pack_state(kQosBackground, true, false));
  check(p.placer.host.calls == calls, "real-time whatever its class: no system call");
  p.to_state(high);
  calls = p.placer.host.calls;
  p.to_state(pack_state(0, false, false, 20));
  check(p.placer.host.calls == calls, "nor for an importance of the same band");
}

static void test_foreign_affinity() {
  for (bool keeps : {true, false}) {
    Process p(topology(8, "0-3", "4-7"), "0-7", nullptr, keeps);
    p.placer.host.set(1, cpus("2-5"));
    for (Want w : {kE, kP, kAny}) p.to(w);
    check(p.on("2-5"), "taskset on a thread stays");
    Process q(topology(8, "0-3", "4-7"), "0-7", nullptr, keeps);
    q.to(kE);
    q.placer.host.set(1, cpus("6-7"));
    for (Want w : {kP, kE, kAny}) q.to(w);
    check(q.on("6-7"), "also on one that was placed");
    Process r(topology(8, "0-3", "4-7"), "0-7", nullptr, keeps);
    r.to(kE);
    r.placer.host.set(1, cpus("1"));  // host_processor_info's look at a CPU, for one
    r.to(kP);
    check(r.on("1"), "also inside the cluster");
    r.placer.host.set(1, cpus("0-3"));
    r.to(kAny);
    check(r.on("0-7"), "and the placement can still be undone after it");
  }
}

static void test_inheritance() {
  const auto topo = topology(8, "0-3", "4-7");
  Process p(topo, "0-7", "0-6");
  Model& m = p.placer.host;
  int32_t lock = 0;
  for (Want w : {kE, kP, kAny}) {
    p.to(w);
    {
      qos_place::CloneHold hold(p.placer, &p.st, &lock);
      check(lock == 1, "the placement is held while a thread is made");
      m.clone(2);
    }
    check(p.on("0-6", 2) && lock == 0, "a new thread starts on what the process may use");
    check(p.on(w == kE ? "0-3" : w == kP ? "4-6" : "0-6"), "and its creator is where it was");
    // The new thread has no state of its own yet: no class, or utility, must be enough.
    State fresh{};
    p.placer.apply(fresh, 2, state_of(kAny));
    check(p.on("0-6", 2), "which its own class then finds");
  }
  m.set(1, cpus("2-5"));
  p.to(kE);
  {
    qos_place::CloneHold hold(p.placer, &p.st, &lock);
    m.clone(3);
  }
  check(p.on("2-5", 3), "an affinity that is not ours is inherited as ever");
  { qos_place::CloneHold none(p.placer, nullptr, nullptr); }

  // fork: the child has the state and the mask, whatever its creator was doing.
  Process f(topo, "0-7", "0-6");
  f.to(kE);
  State child = f.st;
  f.placer.host.clone(4);
  f.placer.release(child, 4);
  check(f.on("0-6", 4) && !child.pinned && f.on("0-3"), "a forked child is off the cluster, its parent on it");
}

static void test_listed_program() {
  Process p(topology(8, "0-3", "4-7"), "0-7");
  p.to(kE);
  // exec of a --p-cores program: exec_affinity's order.
  p.placer.enabled = false;
  p.placer.release(p.st, 1);
  check(p.on("0-7"), "the mask --p-cores saves is the process's, not a class's");
  for (Want w : {kE, kP, kAny}) {
    p.to(w);
    check(p.on("0-7"), "no class places a program --p-cores names, were its cluster too small to take");
  }
  p.placer.host.set(1, cpus("4-7"));
  for (Want w : {kE, kP, kWide, kAny, kE}) p.to(w);
  check(p.on("4-7"), "no class moves a program --p-cores names");
  // It execs one that no option names.
  p.placer.enabled = true;
  p.placer.release(p.st, 1);
  p.placer.host.set(1, cpus("0-7"));
  p.to(kE);
  check(p.on("0-3"), "the next program's classes count again");
}

// Real threads and processes, on two halves of the CPUs this test may use.
static void test_real() {
  cpu_set_t mine;
  if (sched_getaffinity(0, sizeof mine, &mine) != 0 || CPU_COUNT(&mine) < 5) {
    printf("skip real threads: fewer than five CPUs\n");
    return;
  }
  cpu_topo::Info topo{};
  topo.heterogeneous = true;
  topo.all_mask = mine;
  const int half = CPU_COUNT(&mine) / 2;
  for (int c = 0, n = 0; c < CPU_SETSIZE; ++c)
    if (CPU_ISSET(c, &mine)) CPU_SET(c, n++ < half ? &topo.e_mask : &topo.p_mask);
  static qos_place::Placer<qos_place::Sys> placer;
  placer.init(topo);
  State st{};
  int32_t lock = 0;
  const auto mask_is = [](const cpu_set_t& want) {
    cpu_set_t now;
    return sched_getaffinity(0, sizeof now, &now) == 0 && CPU_EQUAL(&now, &want);
  };
  const auto read_mask = +[](void* out) -> void* {
    sched_getaffinity(0, sizeof(cpu_set_t), static_cast<cpu_set_t*>(out));
    return nullptr;
  };
  placer.apply(st, gettid(), state_of(kE));
  check(mask_is(topo.e_mask), "this thread is on the first half");
  cpu_set_t seen{};
  pthread_t t;
  {
    qos_place::CloneHold hold(placer, &st, &lock);
    pthread_create(&t, nullptr, read_mask, &seen);
  }
  pthread_join(t, nullptr);
  check(CPU_EQUAL(&seen, &mine), "a pthread it makes is on none");
  check(mask_is(topo.e_mask), "while it stays");

  pid_t child;
  {
    qos_place::CloneHold hold(placer, &st, &lock);
    child = fork();
  }
  if (child == 0) {
    const bool carried = mask_is(topo.e_mask) && lock == 0;
    placer.release(st, gettid());
    _exit(carried && mask_is(mine) ? 0 : 1);
  }
  int status = -1;
  waitpid(child, &status, 0);
  check(status == 0, "a forked child can undo what it carries over");

  // Another thread changes this one's class.
  struct Other {
    State* st;
    pid_t tid;
  } other{&st, gettid()};
  pthread_create(&t, nullptr, +[](void* arg) -> void* {
    auto* o = static_cast<Other*>(arg);
    placer.apply(*o->st, o->tid, state_of(kP));
    return nullptr;
  }, &other);
  pthread_join(t, nullptr);
  check(mask_is(topo.p_mask), "another thread's change of its class moves it");
  placer.apply(st, gettid(), state_of(kAny));
  check(mask_is(mine), "and default gives everything back");
}

int main() {
  test_classes();
  test_transitions();
  test_thresholds();
  test_restricted_process();
  test_cpusets();
  test_hidden_affinity();
  test_same_cluster();
  test_foreign_affinity();
  test_inheritance();
  test_listed_program();
  test_real();
  printf(failures ? "FAILED\n" : "done\n");
  return failures ? 1 : 0;
}
