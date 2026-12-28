// SPDX-License-Identifier: GPL-3.0-or-later

// sigwait takes a signal of its set that is pending, or sleeps until one comes, and
// answers its number: the signal is no longer pending afterwards, its handler has not run
// and its default action is not taken. The lowest number goes first. A signal outside the
// set is left alone and, if the thread has it open, is held until the wait is over. A
// signal the process ignores is never taken. __sigwait_nocancel is the same call.
//
// Every signal that is sent here to the own process has a handler. The handlers only count,
// and must not run for a signal that sigwait takes.
//
// No wait can hang the test: each one also waits for SIGALRM with an alarm set, and says so
// if that is what ended it; and a child ends the whole test if it is still there after a
// minute.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Origin of these numbers: the BSD system call numbers in kernel/gen/trap_names.inc
// (B___sigwait, B___sigwait_nocancel), which tools/gen_trap_names.py generates from XNU's
// system call table. The SDK's <sys/syscall.h> has them as well.
#ifndef SYS___sigwait
#define SYS___sigwait 330
#endif
#ifndef SYS___sigwait_nocancel
#define SYS___sigwait_nocancel 422
#endif

// The calls themselves, without libc's sigwait() around them, which answers the error
// instead of -1 and turns EINTR into 0. syscall(2) is deprecated on Darwin.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int raw_sigwait(int number, const sigset_t* set, int* sig) { return syscall(number, set, sig); }
#pragma clang diagnostic pop

static atomic_int handled[32];
static int failures;

static void on_signal(int sig) { atomic_fetch_add(&handled[sig], 1); }

static void fail(const char* what, long got) {
  printf("FAIL %s (%ld)\n", what, got);
  ++failures;
}

static void catch(int sig) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sigaction(sig, &sa, NULL);
}

static const int kSignals[] = {SIGHUP, SIGALRM, SIGTERM, SIGUSR1, SIGUSR2};
enum { kNumSignals = sizeof kSignals / sizeof kSignals[0] };

static sigset_t set_of(int a, int b, int c) {
  sigset_t set;
  sigemptyset(&set);
  if (a) sigaddset(&set, a);
  if (b) sigaddset(&set, b);
  if (c) sigaddset(&set, c);
  return set;
}

static int is_pending(int sig) {
  sigset_t pending;
  sigemptyset(&pending);
  sigpending(&pending);
  return sigismember(&pending, sig);
}

static sigset_t mask_now(void) {
  sigset_t now;
  sigemptyset(&now);
  pthread_sigmask(SIG_SETMASK, NULL, &now);
  return now;
}

static int handled_total(void) {
  int n = 0;
  for (int i = 0; i < 32; ++i) n += atomic_load(&handled[i]);
  return n;
}

// Each case begins with nothing pending and no handler counted, whatever the one before
// left behind: an action of ignoring forgets what is pending of a signal.
static void fresh(void) {
  for (int i = 0; i < kNumSignals; ++i) {
    signal(kSignals[i], SIG_IGN);
    catch(kSignals[i]);
  }
  for (int i = 0; i < 32; ++i) atomic_store(&handled[i], 0);
}

static long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// sigwait for `set`, and for SIGALRM five seconds from now. The signal's number, 0 if
// SIGALRM ended the wait (said as a failure), or minus the error.
static int wait_for(sigset_t set, const char* what) {
  int sig = -1;
  sigaddset(&set, SIGALRM);
  alarm(5);
  int err = sigwait(&set, &sig);
  alarm(0);
  if (err) {
    fail(what, err);
    return -err;
  }
  if (sig == SIGALRM) {
    fail(what, -1);  // nothing came in five seconds
    return 0;
  }
  return sig;
}

// Sends `first` to the process `pid` after `delay_ms`, then `second` (if any) after
// another `gap_ms`. As a thread of this process, or as the body of a forked child.
struct Send {
  pid_t pid;
  int delay_ms, first, gap_ms, second;
  atomic_int go;
};

static void* send_thread(void* arg) {
  struct Send* s = arg;
  for (int i = 0; i < 5000 && !atomic_load(&s->go); ++i) usleep(1000);
  usleep(s->delay_ms * 1000);
  kill(s->pid, s->first);
  if (s->second) {
    usleep(s->gap_ms * 1000);
    kill(s->pid, s->second);
  }
  return NULL;
}

static pthread_t send_from_thread(struct Send* s) {
  pthread_t t;
  s->pid = getpid();
  atomic_store(&s->go, 0);
  if (pthread_create(&t, NULL, send_thread, s)) {
    fail("pthread_create", errno);
    exit(1);
  }
  return t;
}

static pid_t send_from_child(struct Send* s) {
  s->pid = getpid();
  atomic_store(&s->go, 1);
  pid_t child = fork();
  if (child < 0) {
    fail("fork", errno);
    exit(1);
  }
  if (child == 0) {
    send_thread(s);
    _exit(0);
  }
  return child;
}

static void reap(pid_t child, const char* what) {
  int status = 0;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    fail(what, status);
}

struct Waiter {
  atomic_int ready;
  int got;
};

static void* wait_thread(void* arg) {
  struct Waiter* w = arg;
  atomic_store(&w->ready, 1);
  w->got = wait_for(set_of(SIGUSR1, SIGUSR2, 0), "a thread's sigwait returns");
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);

  // The last resort: ends the test if it is still running after a minute.
  const pid_t self = getpid();
  pid_t watchdog = fork();
  if (watchdog < 0) {
    fail("fork for the watchdog", errno);
    return 1;
  }
  if (watchdog == 0) {
    for (int i = 0; i < 600; ++i) {
      usleep(100 * 1000);
      if (getppid() != self) _exit(0);
    }
    kill(self, SIGKILL);
    _exit(0);
  }

  // Blocked before any thread is made, so that every thread blocks them.
  sigset_t all;
  sigemptyset(&all);
  for (int i = 0; i < kNumSignals; ++i) sigaddset(&all, kSignals[i]);
  pthread_sigmask(SIG_BLOCK, &all, NULL);
  const sigset_t blocked = mask_now();

  // Errors, by libc's sigwait() (which answers the error) and by the calls themselves.
  fresh();
  {
    int sig = -1;
    sigset_t none = set_of(0, 0, 0), cant = set_of(SIGKILL, SIGSTOP, 0), one = set_of(SIGUSR1, 0, 0);
    int err = sigwait(&none, &sig);
    if (err != EINVAL || sig != -1) fail("sigwait, empty set: EINVAL", err);
    err = sigwait(&cant, &sig);
    if (err != EINVAL || sig != -1) fail("sigwait, SIGKILL and SIGSTOP alone: EINVAL", err);
    errno = 0;
    if (raw_sigwait(SYS___sigwait, &none, &sig) != -1 || errno != EINVAL) fail("__sigwait, empty set: -1, EINVAL", errno);
    errno = 0;
    if (raw_sigwait(SYS___sigwait, NULL, &sig) != -1 || errno != EINVAL) fail("__sigwait, no set: -1, EINVAL", errno);
    errno = 0;
    if (raw_sigwait(SYS___sigwait, (const sigset_t*)8, &sig) != -1 || errno != EFAULT)
      fail("__sigwait, a set that cannot be read: -1, EFAULT", errno);
    errno = 0;
    if (raw_sigwait(SYS___sigwait_nocancel, &none, &sig) != -1 || errno != EINVAL)
      fail("__sigwait_nocancel, empty set: -1, EINVAL", errno);
    errno = 0;
    if (raw_sigwait(SYS___sigwait_nocancel, NULL, &sig) != -1 || errno != EINVAL)
      fail("__sigwait_nocancel, no set: -1, EINVAL", errno);
    if (sig != -1) fail("a refused call writes no number", sig);

    // A number that cannot be written: EFAULT, and the signal is taken all the same.
    kill(getpid(), SIGUSR1);
    if (!is_pending(SIGUSR1)) fail("a blocked signal sent to the own process is pending", 0);
    errno = 0;
    if (raw_sigwait(SYS___sigwait, &one, (int*)8) != -1 || errno != EFAULT)
      fail("__sigwait, a number that cannot be written: -1, EFAULT", errno);
    if (is_pending(SIGUSR1)) fail("the signal is taken before the number is written", 0);
    // No place for the number at all: taken, and nothing written.
    kill(getpid(), SIGUSR1);
    if (raw_sigwait(SYS___sigwait, &one, NULL) != 0) fail("__sigwait, no place for the number: 0", errno);
    if (is_pending(SIGUSR1)) fail("the signal is taken without a place for its number", 0);
    if (handled_total()) fail("no handler ran for a signal that was taken", handled_total());
  }

  // Already pending: taken at once, its handler does not run, it is no longer pending.
  fresh();
  {
    kill(getpid(), SIGUSR1);
    if (!is_pending(SIGUSR1)) fail("sent while blocked: pending", 0);
    long t0 = now_ms();
    int sig = wait_for(set_of(SIGUSR1, 0, 0), "pending signal: sigwait returns");
    if (sig != SIGUSR1) fail("pending signal: sigwait answers it", sig);
    if (now_ms() - t0 > 1000) fail("pending signal: taken without waiting", now_ms() - t0);
    if (is_pending(SIGUSR1)) fail("pending signal: no longer pending", 0);
    if (handled_total()) fail("pending signal: its handler did not run", handled_total());
    sigset_t now = mask_now();
    if (memcmp(&now, &blocked, sizeof now)) fail("the thread's mask is as it was", 0);

    // The same by __sigwait_nocancel.
    kill(getpid(), SIGUSR2);
    sigset_t set = set_of(SIGUSR2, SIGALRM, 0);
    sig = -1;
    alarm(5);
    int r = raw_sigwait(SYS___sigwait_nocancel, &set, &sig);
    alarm(0);
    if (r != 0 || sig != SIGUSR2) fail("__sigwait_nocancel takes a pending signal", r ? errno : sig);
    if (is_pending(SIGUSR2)) fail("__sigwait_nocancel: no longer pending", 0);
    if (handled_total()) fail("__sigwait_nocancel: its handler did not run", handled_total());
  }

  // Several pending: the lowest number first. (On a Linux host SIGUSR1 is 10 and SIGTERM
  // 15; here SIGTERM is 15 and SIGUSR1 30.)
  fresh();
  {
    kill(getpid(), SIGUSR2);
    kill(getpid(), SIGUSR1);
    kill(getpid(), SIGTERM);
    kill(getpid(), SIGHUP);
    const int want[] = {SIGHUP, SIGTERM, SIGUSR1, SIGUSR2};
    sigset_t set = set_of(SIGUSR1, SIGUSR2, SIGTERM);
    sigaddset(&set, SIGHUP);
    for (int i = 0; i < 4; ++i) {
      int sig = wait_for(set, "several pending: sigwait returns");
      if (sig != want[i]) fail("several pending: the lowest number first", sig);
      for (int j = i + 1; j < 4; ++j)
        if (!is_pending(want[j])) fail("several pending: the others stay pending", want[j]);
    }
    if (handled_total()) fail("several pending: no handler ran", handled_total());
  }

  // A pending signal outside the set is passed over and stays pending.
  fresh();
  {
    kill(getpid(), SIGHUP);
    kill(getpid(), SIGUSR2);
    int sig = wait_for(set_of(SIGUSR2, 0, 0), "outside the set: sigwait returns");
    if (sig != SIGUSR2) fail("outside the set: the one of the set is taken", sig);
    if (!is_pending(SIGHUP)) fail("outside the set: the other is still pending", 0);
    if (handled_total()) fail("outside the set: no handler ran", handled_total());
    sig = wait_for(set_of(SIGHUP, 0, 0), "outside the set: a wait for the other returns");
    if (sig != SIGHUP || is_pending(SIGHUP)) fail("outside the set: a wait for the other takes it", sig);
  }

  // Nothing pending: the wait sleeps until another thread sends the signal.
  fresh();
  {
    struct Send s = {.delay_ms = 300, .first = SIGUSR1};
    pthread_t t = send_from_thread(&s);
    long t0 = now_ms();
    atomic_store(&s.go, 1);
    int sig = wait_for(set_of(SIGUSR1, SIGUSR2, 0), "sent by a thread: sigwait returns");
    long ms = now_ms() - t0;
    pthread_join(t, NULL);
    if (sig != SIGUSR1) fail("sent by a thread: sigwait answers it", sig);
    if (ms < 250) fail("sent by a thread: the wait slept until it came", ms);
    if (is_pending(SIGUSR1) || handled_total()) fail("sent by a thread: taken, no handler", handled_total());
  }

  // The same from another process, a forked child.
  fresh();
  {
    struct Send s = {.delay_ms = 300, .first = SIGUSR2};
    long t0 = now_ms();
    pid_t child = send_from_child(&s);
    int sig = wait_for(set_of(SIGUSR1, SIGUSR2, 0), "sent by a child: sigwait returns");
    long ms = now_ms() - t0;
    reap(child, "the sending child ends well");
    if (sig != SIGUSR2) fail("sent by a child: sigwait answers it", sig);
    if (ms < 250) fail("sent by a child: the wait slept until it came", ms);
    if (is_pending(SIGUSR2) || handled_total()) fail("sent by a child: taken, no handler", handled_total());
  }

  // A signal nobody catches, whose default is to end the process: a thread that waits for
  // it takes it, and the process goes on.
  fresh();
  {
    signal(SIGTERM, SIG_DFL);
    struct Send s = {.delay_ms = 300, .first = SIGTERM};
    pid_t child = send_from_child(&s);
    int sig = wait_for(set_of(SIGTERM, 0, 0), "uncaught SIGTERM: sigwait returns");
    reap(child, "the child that sent SIGTERM ends well");
    if (sig != SIGTERM || is_pending(SIGTERM)) fail("uncaught SIGTERM: taken by the wait", sig);
  }

  // A thread that is not the main thread waits; the main thread sends.
  fresh();
  {
    struct Waiter w = {.got = -1};
    pthread_t t;
    if (pthread_create(&t, NULL, wait_thread, &w)) {
      fail("pthread_create", errno);
      exit(1);
    }
    for (int i = 0; i < 5000 && !atomic_load(&w.ready); ++i) usleep(1000);
    usleep(200 * 1000);
    kill(getpid(), SIGUSR2);
    pthread_join(t, NULL);
    if (w.got != SIGUSR2) fail("a waiting thread takes the signal the main thread sends", w.got);
    if (is_pending(SIGUSR2) || handled_total()) fail("a waiting thread: taken, no handler", handled_total());
  }

  // A signal of the set that the thread has open, with a handler: the wait takes it and
  // the handler does not run. The thread's mask is its own again afterwards.
  fresh();
  {
    struct Send s = {.delay_ms = 300, .first = SIGUSR1};
    pthread_t t = send_from_thread(&s);  // (made while SIGUSR1 is blocked: only this thread opens it)
    sigset_t usr1 = set_of(SIGUSR1, 0, 0);
    pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
    const sigset_t open = mask_now();
    atomic_store(&s.go, 1);
    int sig = wait_for(usr1, "open signal of the set: sigwait returns");
    int ran = atomic_load(&handled[SIGUSR1]);
    sigset_t now = mask_now();
    pthread_sigmask(SIG_BLOCK, &usr1, NULL);
    pthread_join(t, NULL);
    if (sig != SIGUSR1) fail("open signal of the set: sigwait answers it", sig);
    if (ran) fail("open signal of the set: its handler does not run", ran);
    if (memcmp(&now, &open, sizeof now) || sigismember(&now, SIGUSR1))
      fail("open signal of the set: the mask is the thread's own again", 0);
  }

  // A signal outside the set that the thread has open: held while the thread waits, and
  // delivered to its handler once the wait is over.
  fresh();
  {
    struct Send s = {.delay_ms = 150, .first = SIGUSR2, .gap_ms = 300, .second = SIGUSR1};
    pthread_t t = send_from_thread(&s);
    sigset_t usr2 = set_of(SIGUSR2, 0, 0);
    pthread_sigmask(SIG_UNBLOCK, &usr2, NULL);
    long t0 = now_ms();
    atomic_store(&s.go, 1);
    int sig = wait_for(set_of(SIGUSR1, 0, 0), "open signal outside the set: sigwait returns");
    long ms = now_ms() - t0;
    for (int i = 0; i < 2000 && !atomic_load(&handled[SIGUSR2]); ++i) usleep(1000);
    pthread_sigmask(SIG_BLOCK, &usr2, NULL);
    pthread_join(t, NULL);
    if (sig != SIGUSR1) fail("open signal outside the set: the wait goes on to its own signal", sig);
    if (ms < 400) fail("open signal outside the set: it does not end the wait", ms);
    if (atomic_load(&handled[SIGUSR2]) != 1) fail("open signal outside the set: delivered once after the wait", atomic_load(&handled[SIGUSR2]));
    if (atomic_load(&handled[SIGUSR1])) fail("open signal outside the set: the waited one has no handler run", 0);
  }

  // A signal the process ignores is forgotten as it is sent, wait or no wait: the wait
  // goes on to the next one, and the ignored one is not pending afterwards.
  fresh();
  {
    signal(SIGUSR2, SIG_IGN);
    struct Send s = {.delay_ms = 150, .first = SIGUSR2, .gap_ms = 300, .second = SIGUSR1};
    long t0 = now_ms();
    pid_t child = send_from_child(&s);
    int sig = wait_for(set_of(SIGUSR1, SIGUSR2, 0), "ignored signal: sigwait returns");
    long ms = now_ms() - t0;
    reap(child, "the child that sent an ignored signal ends well");
    if (sig != SIGUSR1) fail("ignored signal: not taken, the wait goes on", sig);
    if (ms < 400) fail("ignored signal: it does not end the wait", ms);
    if (is_pending(SIGUSR2)) fail("ignored signal: not pending afterwards", 0);
  }

  // Forgotten as it is sent, not when a wait comes upon it: a signal sent while the process
  // ignored it is not there for a wait once the action has changed, and no handler runs
  // for it.
  fresh();
  {
    signal(SIGUSR1, SIG_IGN);
    struct Send early = {.first = SIGUSR1};
    reap(send_from_child(&early), "the child that sent a signal while it was ignored ends well");
    catch(SIGUSR1);
    if (is_pending(SIGUSR1)) fail("ignored, then caught: the earlier signal is not pending", 0);
    struct Send s = {.delay_ms = 300, .first = SIGUSR2};
    long t0 = now_ms();
    pid_t child = send_from_child(&s);
    int sig = wait_for(set_of(SIGUSR1, SIGUSR2, 0), "ignored, then caught: sigwait returns");
    long ms = now_ms() - t0;
    reap(child, "the child that sent the later signal ends well");
    if (sig != SIGUSR2) fail("ignored, then caught: the wait takes the later signal", sig);
    if (ms < 250) fail("ignored, then caught: the wait slept until the later one came", ms);
    if (atomic_load(&handled[SIGUSR1])) fail("ignored, then caught: no handler ran for the earlier one", 0);
  }

  fresh();
  kill(watchdog, SIGKILL);
  waitpid(watchdog, NULL, 0);
  if (failures) {
    printf("%d failed\n", failures);
    return 1;
  }
  puts("done");
  return 0;
}
