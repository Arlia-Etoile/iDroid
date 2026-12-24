// SPDX-License-Identifier: GPL-3.0-or-later

// Hold a fork/spawn reservation between publishing its guest and host PIDs.
// Include proc.cpp to set up that state without racing a real fork.
#include "../../kernel/proc.cpp"

#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <new>

namespace idroid {
bool guest_signal_is_caught(int) { return false; }
}

namespace p = idroid::proc;
static int calls;
static pid_t target;
static int signo;

// Link with --wrap=kill so even a regression cannot signal the host group.
extern "C" int __wrap_kill(pid_t pid, int sig) {
  ++calls;
  target = pid;
  signo = sig;
  return 0;
}

int main() {
  // Fail safely if this test was built without the linker wrapper.
  if (::kill(getpid(), 0) != 0 || calls != 1) return 1;
  calls = 0;
  static p::Table table{};
  p::g = &table;
  p::self().pid = 1;
  auto& child = table.procs[1];
  child.used = true;
  child.pid = 2;
  child.suspend_count = 1;

  auto send = [&](int sig) {
    idroid::trap::Ctx ctx{};
    uint64_t args[] = {static_cast<uint64_t>(child.pid), static_cast<uint64_t>(sig), 0};
    return p::kill(ctx, args).err;
  };
  constexpr int kContinue = 19;  // Darwin SIGCONT
  int probe = send(0);
  int cont = send(kContinue);
  int killed = send(9);  // Darwin SIGKILL
  if (probe || cont != idroid::darwin::ESRCH_ || killed != idroid::darwin::ESRCH_ ||
      calls || child.suspend_count != 1 || child.suspend_seq.load()) {
    fprintf(stderr, "reservation: probe=%d cont=%d kill=%d calls=%d target=%d suspended=%d\n",
            probe, cont, killed, calls, target, child.suspend_count);
    return 1;
  }

  child.host_pid = getpid();
  if (send(kContinue) || calls != 1 || target != child.host_pid || signo != SIGCONT ||
      child.suspend_count || !child.suspend_seq.load()) {
    fprintf(stderr, "published child did not resume\n");
    return 1;
  }

  // Numbers outside 0..31 are refused with EINVAL, before the pid is looked at, and nothing
  // reaches the host: a real-time number and the kernel's own suspend number included.
  calls = 0;
  const int einval = idroid::darwin::EINVAL_;
  for (int bad : {32, 33, 63, 64, 99, -1, -32, 0x7fffffff}) {
    if (send(bad) != einval) {
      fprintf(stderr, "signal %d to a live process: not EINVAL\n", bad);
      return 1;
    }
    idroid::trap::Ctx ctx{};
    uint64_t gone[] = {static_cast<uint64_t>(99999), static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    if (p::kill(ctx, gone).err != einval) {
      fprintf(stderr, "signal %d to a missing pid: not EINVAL\n", bad);
      return 1;
    }
    // Group forms too.
    uint64_t group[] = {static_cast<uint64_t>(static_cast<int64_t>(-1)),
                        static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    uint64_t own[] = {0, static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    if (p::kill(ctx, group).err != einval || p::kill(ctx, own).err != einval) {
      fprintf(stderr, "signal %d to a group: not EINVAL\n", bad);
      return 1;
    }
  }
  if (calls) {
    fprintf(stderr, "a refused signal reached the host (%d calls)\n", calls);
    return 1;
  }
  // Number 0 only probes, and the last valid number is accepted; a missing pid is still ESRCH.
  idroid::trap::Ctx ctx{};
  uint64_t gone0[] = {99999, 0, 0};
  uint64_t gone31[] = {99999, 31, 0};
  if (send(0) || p::kill(ctx, gone0).err != idroid::darwin::ESRCH_ ||
      p::kill(ctx, gone31).err != idroid::darwin::ESRCH_) {
    fprintf(stderr, "valid numbers regressed\n");
    return 1;
  }
  puts("ok reserved and published child signals");

  // proc_info(PROC_INFO_CALL_DIRTYCONTROL): who may say what of whom. The state itself is
  // locktest's.
  {
    using D = p::DirtyState;
    namespace d = idroid::darwin;
    const uint32_t kDaemon = D::kTracked | D::kIdleExit | D::kDefer;
    bool ok = true;
    auto expect = [&](const char* what, idroid::trap::Sys got, int err, uint64_t value = 0) {
      if (got.err == err && got.v0 == value) return;
      fprintf(stderr, "dirty_control %s: error %d value %llu, expected %d and %llu\n", what, got.err,
              static_cast<unsigned long long>(got.v0), err, static_cast<unsigned long long>(value));
      ok = false;
    };
    const auto cred_before = p::self().cred;
    const auto child_before = child.cred;
    p::self().cred = {};
    p::self().cred.euid = p::self().cred.ruid = p::self().cred.svuid = 501;
    child.cred = {};  // root's: this process may not signal it
    child.ppid = 1;
    auto& other = table.procs[3];
    other.used = true;
    other.pid = 3;
    other.ppid = 2;
    other.cred = p::self().cred;
    expect("no such process", p::dirty_control(99999, D::kGet, 0), d::ESRCH_);
    expect("track a child", p::dirty_control(2, D::kTrack, kDaemon), 0);
    expect("track another's child", p::dirty_control(3, D::kTrack, kDaemon), d::EPERM_);
    expect("set root's", p::dirty_control(2, D::kSet, 1), d::EPERM_);
    expect("clear root's", p::dirty_control(2, D::kClear, D::kDefer), d::EPERM_);
    expect("get root's", p::dirty_control(2, D::kGet, 0), 0, D::kTracked | D::kIdleExit);
    expect("set an untracked one", p::dirty_control(3, D::kSet, 1), d::EINVAL_);
    expect("track itself", p::dirty_control(1, D::kTrack, D::kTracked), 0);
    expect("set itself", p::dirty_control(1, D::kSet, 1), 0);
    expect("get itself", p::dirty_control(1, D::kGet, 0), 0, D::kTracked | D::kIsDirty);
    child.cred = p::self().cred;
    expect("set its own user's", p::dirty_control(2, D::kSet, 1), 0);
    expect("get, set by another", p::dirty_control(2, D::kGet, 0), 0, D::kTracked | D::kIdleExit);
    expect("unknown flavor", p::dirty_control(2, 9, 0), 0);
    ok &= child.dirty.by_other && !child.dirty.by_self && p::self().dirty.by_self;
    child.exited = true;
    expect("get after its exit", p::dirty_control(2, D::kGet, 0), 0, D::kTracked | D::kIdleExit);
    expect("set after its exit", p::dirty_control(2, D::kSet, 0), d::ESRCH_);
    child.exited = false;
    p::self().cred.euid = 0;
    expect("root tracks any", p::dirty_control(3, D::kTrack, kDaemon), 0);
    child.cred = child_before;
    p::self().cred = cred_before;
    other.used = false;
    if (!ok || table.lock.s_.load()) {
      fprintf(stderr, "dirty_control wrong or lock held\n");
      return 1;
    }
    puts("ok dirty tracking permissions and errors");
  }

  // Jetsam picks its victims in one look at the table and kills them after it. A daemon that
  // takes a request in between is left alone.
  {
    using D = p::DirtyState;
    constexpr int64_t kNow = 100000000000LL;  // long after the daemon below went clean
    const p::ShedLevels levels = p::shed_levels(7594836);  // 8 GB: severe 9%, critical 4%
    const auto dirty_before = child.dirty;
    const pid_t host = child.host_pid;
    snprintf(child.path, sizeof child.path, "/usr/libexec/adid");
    child.dirty = {};
    child.dirty.track(D::kTracked | D::kIdleExit, 0);
    calls = 0;
    bool ok = p::shed_tier(child.path, 5, levels, child.dirty.busy(kNow)) == 1;  // picked as idle
    child.dirty.set(true, true, kNow);
    ok &= !p::shed_picked(2, host, 1, 5, levels, kNow) && !p::shed_picked(2, host, 1, 3, levels, kNow);
    ok &= calls == 0 && child.killed_by == 0;
    ok &= p::shed_picked(2, host, 2, 3, levels, kNow) && calls == 1 && target == host && signo == SIGKILL;
    child.dirty.set(true, false, 0);
    child.killed_by = 0;
    ok &= !p::shed_picked(2, host + 1, 1, 5, levels, kNow) && !p::shed_picked(99999, host, 1, 5, levels, kNow);
    child.exited = true;
    ok &= !p::shed_picked(2, host, 1, 5, levels, kNow) && calls == 1;
    child.exited = false;
    ok &= p::shed_picked(2, host, 1, 5, levels, kNow) && calls == 2 && child.killed_by == p::kKilledByJetsam;
    child.dirty = dirty_before;
    child.killed_by = 0;
    child.path[0] = 0;
    calls = 0;
    if (!ok || table.lock.s_.load()) {
      fprintf(stderr, "jetsam killed a daemon at work, missed an idle one or left the lock held\n");
      return 1;
    }
    puts("ok jetsam leaves a daemon that went to work after it was picked");
  }

  // pid_suspend holds a running process once (XNU refuses a second), and pid_resume ends the
  // hold; a child held by POSIX_SPAWN_START_SUSPENDED is still let go by pid_resume.
  {
    using idroid::darwin::EPERM_;
    using idroid::darwin::ESRCH_;
    const uint32_t seq0 = child.hold.seq.load();
    const int first = p::pid_suspend_resume(child.pid, true).err;
    const int held = child.hold.held;
    const int second = p::pid_suspend_resume(child.pid, true).err;
    const int resumed = p::pid_suspend_resume(child.pid, false).err;
    const bool let_go = !child.hold.held && child.hold.seq.load() != seq0;
    child.suspend_count = 1;
    const uint32_t start0 = child.suspend_seq.load();
    const int started = p::pid_suspend_resume(child.pid, false).err;
    if (first || held != 1 || second != EPERM_ || resumed || !let_go || started ||
        child.suspend_count || child.suspend_seq.load() == start0 ||
        p::pid_suspend_resume(0, true).err != EPERM_ ||
        p::pid_suspend_resume(99999, true).err != ESRCH_ || table.lock.s_.load()) {
      fprintf(stderr, "pid_suspend: first=%d held=%d second=%d resumed=%d let_go=%d started=%d\n", first,
              held, second, resumed, let_go, started);
      return 1;
    }
  }
  puts("ok pid_suspend holds once and pid_resume lets go");

  // A kevent watcher reads its EVFILT_PROC targets in one batch (one lock hold per process
  // event, not one a knote): the batch must agree with event_state for each pid, including
  // an exited child and a pid that is gone (its status then from the knote's exit watch),
  // and leave the lock free.
  child.execs = 3;
  child.forks = 5;
  auto& dead = table.procs[2];
  dead.used = true;
  dead.pid = 7;
  dead.exited = true;
  dead.status = 0x0100;
  dead.forks = 1;
  p::ExitWatch gone_watch{nullptr, 1, 99, 0x0900};
  const int32_t pids[] = {2, 99, 7, 1, 2};
  p::EventState st[5];
  for (int i = 0; i < 5; ++i) st[i] = {pids[i], &gone_watch, 0xdead, 0xdead, -1, true, true};
  p::event_states(st, 5);
  for (int i = 0; i < 5; ++i) {
    uint32_t execs = 0, forks = 0;
    bool exited = false;
    int32_t status = -1;
    p::ExitWatch* w = &gone_watch;
    bool found = p::event_state(pids[i], &execs, &forks, &exited, &status, &w);
    if (st[i].found != found || st[i].status != status || st[i].watch != w ||
        (found && (st[i].execs != execs || st[i].forks != forks || st[i].exited != exited))) {
      fprintf(stderr, "event_states[%d] pid %d disagrees with event_state\n", i, pids[i]);
      return 1;
    }
  }
  if (st[1].found || st[1].status != 0x0900 || !st[2].exited || st[2].status != 0x0100 ||
      st[0].execs != 3 || st[4].forks != 5 || table.lock.s_.load()) {
    fprintf(stderr, "event_states batch wrong or lock held\n");
    return 1;
  }
  p::event_states(nullptr, 0);  // no EVFILT_PROC knotes: nothing read

  // EVFILT_SIGNAL: every count of a process in one read, matching signal_posts.
  dead.sig_posted[9] = 4;
  dead.sig_posted[31] = 2;
  uint32_t posts[32];
  for (auto& n : posts) n = 0xdead;
  p::signal_posts_all(7, posts);
  for (int s = 0; s < 32; ++s)
    if (posts[s] != (s ? p::signal_posts(7, s) : 0u)) {
      fprintf(stderr, "signal_posts_all[%d] = %u\n", s, posts[s]);
      return 1;
    }
  p::signal_posts_all(99, posts);
  for (uint32_t n : posts)
    if (n || table.lock.s_.load()) {
      fprintf(stderr, "signal_posts_all of a gone pid not zero\n");
      return 1;
    }
  puts("ok batched process event reads");

  // Targeted watcher wakeups: pid 1 sleeps on the table's word, any other process on its own.
  if (p::events_word() != &table.events) {
    fprintf(stderr, "pid 1 does not watch the table's word\n");
    return 1;
  }
  p::g_self = 1;
  const bool own_word = p::events_word() == &child.wake_seq;
  p::g_self = 0;
  // An EVFILT_PROC registration reads the target and subscribes this process (slot 0) in one
  // hold; a missing pid subscribes nothing.
  uint32_t execs = 0, forks = 0;
  bool exited = false;
  int32_t status = 0;
  p::ExitWatch dead_watch{nullptr, 1, 7, 0};
  p::ExitWatch* dw = &dead_watch;
  const bool watched = p::watch_proc(7, &execs, &forks, &exited, &status, &dw) && exited &&
                       status == 0x0100 && forks == 1;
  const bool missing = p::watch_proc(99, &execs, &forks, &exited, &status, &dw);
  if (!own_word || !watched || missing ||
      dead.watchers[0] != 1 || child.watchers[0] || table.lock.s_.load()) {
    fprintf(stderr, "watch_proc: own=%d watched=%d missing=%d bits=%llx\n", own_word, watched, missing,
            static_cast<unsigned long long>(dead.watchers[0]));
    return 1;
  }
  // A signal posted to a watched process wakes it alone (and pid 1, as every event).
  child.sig_watched = true;
  const uint32_t ev0 = table.events.load(), self0 = table.procs[0].wake_seq.load(),
                 child0 = child.wake_seq.load(), dead0 = dead.wake_seq.load();
  p::post_signal(2, 15);
  if (child.wake_seq.load() != child0 + 1 || table.events.load() != ev0 + 1 ||
      table.procs[0].wake_seq.load() != self0 || dead.wake_seq.load() != dead0) {
    fprintf(stderr, "post_signal woke the wrong watchers\n");
    return 1;
  }
  // A process event wakes the subscribers of the process it happens to, once each.
  {
    p::Wakes w;
    {
      idroid::shm::Hold h(table.lock);
      w.add_watchers(dead);
      w.add_watchers(dead);
      w.bump();
    }
    w.send();
  }
  if (table.procs[0].wake_seq.load() != self0 + 1 || child.wake_seq.load() != child0 + 1 ||
      dead.wake_seq.load() != dead0 || table.events.load() != ev0 + 2) {
    fprintf(stderr, "subscribers not woken once\n");
    return 1;
  }
  // Unsubscribing, and a slot taken by a new process, drop what its old occupant followed.
  p::unwatch_proc(7);
  const bool unwatched = dead.watchers[0] == 0;
  p::watch_proc(7, &execs, &forks, &exited, &status, &dw);
  child.watchers[0] = 1;
  p::reset_watch_slot(0);
  if (!unwatched || dead.watchers[0] || child.watchers[0] || table.lock.s_.load()) {
    fprintf(stderr, "subscriptions outlive unwatch or slot reuse\n");
    return 1;
  }
  puts("ok targeted process watcher wakeups");

  // SIGKILL through a process group: the victim never reports its exit, so its parent's
  // observer is woken now and treats it as exiting until it is found gone.
  child.pgid = 2;
  child.ppid = 1;
  child.parent_slot = 0;
  const uint32_t observer0 = table.procs[0].child_events.load();
  calls = 0;
  idroid::trap::Ctx kctx{};
  uint64_t group_kill[] = {static_cast<uint64_t>(static_cast<int64_t>(-2)), 9, 0};
  if (p::kill(kctx, group_kill).err || calls != 1 || target != child.host_pid || signo != SIGKILL ||
      !child.killed || table.procs[0].child_events.load() == observer0 || table.lock.s_.load()) {
    fprintf(stderr, "group SIGKILL: calls=%d killed=%d\n", calls, child.killed);
    return 1;
  }
  puts("ok group kill wakes the parent's observer");

  // Signal permission: a uid-501 process (pid 50) and a root-owned one (pid 60).
  static p::Table perm{};
  p::g = &perm;
  auto& sender = perm.procs[0];
  sender.used = true;
  sender.pid = sender.pgid = sender.sid = 50;
  sender.host_pid = 1000050;
  sender.cred = {501, 501, 501, 501, 501, 501};
  auto& other = perm.procs[1];
  other.used = true;
  other.pid = other.pgid = other.sid = 60;
  other.host_pid = 1000060;
  other.suspend_count = 1;
  other.sig_watched = true;
  int bad = 0;
  auto expect = [&](const char* what, int pid, int sig, int posix, int err, int host_calls) {
    calls = 0;
    idroid::trap::Ctx c{};
    uint64_t args[] = {static_cast<uint64_t>(static_cast<int64_t>(pid)), static_cast<uint64_t>(sig),
                       static_cast<uint64_t>(posix)};
    const int got = p::kill(c, args).err;
    if (got != err || calls != host_calls) {
      fprintf(stderr, "permission: %s: err %d (want %d), %d host calls (want %d)\n", what, got, err,
              calls, host_calls);
      bad = 1;
    }
  };
  auto require = [&](const char* what, bool ok) {
    if (!ok) {
      fprintf(stderr, "permission: %s\n", what);
      bad = 1;
    }
  };
  const int eperm = idroid::darwin::EPERM_, esrch = idroid::darwin::ESRCH_;

  expect("probe of a root process", 60, 0, 1, eperm, 0);
  expect("SIGKILL of a root process", 60, 9, 1, eperm, 0);
  expect("SIGCONT from another session", 60, kContinue, 1, eperm, 0);
  require("a refused signal was posted or resumed the target",
          !other.sig_posted[9] && !other.sig_posted[kContinue] && other.suspend_count == 1 &&
              !other.suspend_seq.load() && !other.killed);
  expect("group of refused members, POSIX", -60, 9, 1, eperm, 0);
  expect("group of refused members", -60, 9, 0, esrch, 0);
  expect("group SIGCONT from another session", -60, kContinue, 1, eperm, 0);
  require("a refused group signal touched a member",
          !other.sig_posted[9] && other.suspend_count == 1 && !other.killed);

  other.sid = sender.sid;
  expect("SIGTERM within a session", 60, 15, 1, eperm, 0);
  expect("SIGCONT within a session", 60, kContinue, 1, 0, 1);
  require("SIGCONT did not resume", !other.suspend_count);
  other.sid = 60;

  other.cred = {0, 501, 0, 0, 0, 0};
  expect("only the target's effective uid matches", 60, 9, 1, eperm, 0);
  other.cred = {0, 0, 501, 0, 0, 0};
  expect("saved uid matches", 60, 0, 1, 0, 0);
  other.cred = {501, 0, 0, 0, 0, 0};
  expect("real uid matches", 60, 15, 1, 0, 1);
  sender.cred = {501, 502, 502, 501, 501, 501};
  expect("sender's real uid matches", 60, 15, 1, 0, 1);
  sender.cred = {502, 501, 502, 501, 501, 501};
  expect("sender's effective uid matches", 60, 15, 1, 0, 1);
  sender.cred = {501, 501, 501, 501, 501, 501};
  other.cred = {0, 0, 0, 0, 0, 0};

  other.exited = true;
  expect("unreaped exited process", 60, 0, 1, 0, 0);
  // No signal of any number reaches it, from a sender refused while it ran or from root.
  const uint32_t term_posts = other.sig_posted[15], kill_posts = other.sig_posted[9];
  const uint32_t cont_posts = other.sig_posted[kContinue];
  other.suspend_count = 1;
  expect("SIGTERM to an exited process", 60, 15, 1, 0, 0);
  expect("SIGKILL to an exited process", 60, 9, 1, 0, 0);
  expect("SIGCONT to an exited process", 60, kContinue, 1, 0, 0);
  sender.cred = {0, 0, 0, 0, 0, 0};
  expect("root SIGKILL to an exited process", 60, 9, 1, 0, 0);
  sender.cred = {501, 501, 501, 501, 501, 501};
  require("an exited process was posted to, resumed or marked",
          other.sig_posted[15] == term_posts && other.sig_posted[9] == kill_posts &&
              other.sig_posted[kContinue] == cont_posts && other.suspend_count == 1 && !other.killed);
  other.suspend_count = 0;
  other.exited = false;

  // A group with a member the sender may signal: only that one is signalled.
  auto& peer = perm.procs[2];
  peer.used = true;
  peer.pid = 61;
  peer.pgid = 60;
  peer.sid = 61;
  peer.host_pid = 1000061;
  peer.cred = sender.cred;
  other.sig_posted[9] = 0;
  expect("mixed group", -60, 9, 0, 0, 1);
  require("mixed group signalled the wrong member",
          target == peer.host_pid && peer.killed && !other.killed && !other.sig_posted[9]);
  peer.killed = false;
  expect("mixed group, POSIX", -60, 9, 1, 0, 1);
  // The sender alone is allowed, and has no handler: still success.
  sender.pgid = 60;
  peer.used = false;
  expect("own group with only itself allowed", 0, 15, 1, 0, 0);
  sender.pgid = 50;

  // Pid 1 is signalled by itself only, and a group signal leaves it out.
  auto& init = perm.procs[3];
  init.used = true;
  init.pid = init.pgid = init.sid = 1;
  init.host_pid = 1000001;
  init.cred = sender.cred;
  expect("pid 1 from its own uid", 1, 0, 1, eperm, 0);
  sender.cred = {0, 0, 0, 0, 0, 0};
  expect("pid 1 from root", 1, 0, 1, eperm, 0);
  expect("pid 1 from root, SIGKILL", 1, 9, 1, eperm, 0);
  init.sid = sender.sid;
  expect("pid 1 SIGCONT within a session", 1, kContinue, 1, eperm, 0);
  init.pgid = 60;
  expect("root's group signal with pid 1 in the group", -60, 15, 1, 0, 1);
  require("group signal reached pid 1", target == other.host_pid);
  other.used = false;
  expect("group of pid 1 alone, POSIX", -60, 9, 1, eperm, 0);
  init.pgid = 1;

  // A group exists while an exited member is unreaped; a reservation is not yet a member.
  other.used = other.exited = true;
  expect("group of zombies, POSIX", -60, 9, 1, eperm, 0);
  expect("group of zombies", -60, 9, 0, esrch, 0);
  other.used = other.exited = false;  // reaped
  expect("group whose members were reaped", -60, 9, 1, esrch, 0);
  other.used = true;
  other.host_pid = 0;
  expect("group of one reservation", -60, 9, 1, esrch, 0);
  other.host_pid = 1000060;
  expect("missing group", -4000, 0, 1, esrch, 0);

  // An identity the thread assumed counts for one process, not for a group.
  sender.cred = {501, 501, 501, 501, 501, 501};
  p::t_assumed_by = sender.pid;
  p::t_cred = {0, 0, 0, 0, 0, 0};
  expect("thread assumed root, one process", 60, 9, 1, 0, 1);
  expect("thread assumed root, group", -60, 9, 1, eperm, 0);
  require("may_signal and the thread's identity", p::may_signal(60, 9));
  sender.cred = {0, 0, 0, 0, 0, 0};
  p::t_cred = {501, 501, 501, 501, 501, 501};
  expect("thread assumed uid 501, one process", 60, 9, 1, eperm, 0);
  expect("thread assumed uid 501, group", -60, 9, 1, 0, 1);
  require("may_signal and the thread's identity", !p::may_signal(60, 9));
  p::t_assumed_by = 0;
  p::g_self = 3;
  expect("pid 1 signals itself", 1, 0, 1, 0, 0);
  p::g_self = 0;
  if (bad || perm.lock.s_.load()) return 1;
  puts("ok signal permission");

  // A deferred wake survives another thread beginning the poster's exit. The poster bumps a
  // sleeping watcher's word under the lock (as post_signal does) while a sibling thread
  // quiesces the process to exit: the unlock must not park it before it sends the wake.
  void* mem = mmap(nullptr, sizeof(p::Table), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) {
    fprintf(stderr, "shared table: %s\n", strerror(errno));
    return 1;
  }
  p::g = new (mem) p::Table{};
  auto& watched_proc = p::g->procs[3];
  watched_proc.used = true;
  watched_proc.pid = 30;
  watched_proc.sig_watched = true;
  const uint32_t seq = watched_proc.wake_seq.load();
  fflush(nullptr);
  pid_t poster = fork();
  if (poster < 0) return 1;
  if (poster == 0) {
    idroid::shm::reset_after_fork();
    static std::atomic<bool> bumped{false};
    pthread_t th;
    auto post = [](void*) -> void* {
      usleep(100 * 1000);  // the watcher (this test's parent) is asleep by now
      p::Wakes w;
      {
        idroid::shm::Hold h(p::g->lock);
        p::Proc& t = *p::by_pid(30);
        t.sig_posted[15]++;
        w.add(t);
        w.bump();
        bumped.store(true);
        usleep(20 * 1000);  // the main thread begins this process's exit meanwhile
      }
      w.send();
      return nullptr;
    };
    if (pthread_create(&th, nullptr, post, nullptr)) _exit(2);
    while (!bumped.load()) usleep(100);
    idroid::shm::quiesce_others();
    _exit(0);
  }
  const bool woken = idroid::shm::wait_raw(&watched_proc.wake_seq, seq, 2000LL * 1000 * 1000);
  int poster_status = -1;
  waitpid(poster, &poster_status, 0);
  if (!woken || watched_proc.wake_seq.load() != seq + 1 || watched_proc.sig_posted[15] != 1 ||
      !WIFEXITED(poster_status) || WEXITSTATUS(poster_status)) {
    fprintf(stderr, "deferred wake across a sibling's exit: woken=%d status=%#x\n", woken, poster_status);
    return 1;
  }
  puts("ok a deferred watcher wake survives a sibling thread's exit");
  return 0;
}
