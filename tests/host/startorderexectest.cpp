// SPDX-License-Identifier: GPL-3.0-or-later

// Start a confined image and replace it in place, through both syscall paths. Then stop
// the expiry thread between reading the old affinity and writing it back, across fork and exec.
//   scripts/test-host.sh
#include <sys/wait.h>

#include "../../kernel/diskimage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/signals.h"
#include "../../kernel/start_order.h"
#include "syscalls.h"

static pid_t caller;
static std::atomic<int64_t> began;
static std::atomic<bool> waiting, expire, paused, resume, restored;
static uint64_t program;
static int image;

// A six-CPU host, independent of the test machine's topology and cpuset. Track the
// exec thread and the IPC watcher. The other threads have all six CPUs.
enum : unsigned { kFew = 3, kEfficiency = 15, kFast = 48, kAll = 63 };
static std::atomic<unsigned> mask{kAll};
static bool ran_on_efficiency;

static std::atomic<pid_t> watcher;
static std::atomic<unsigned> watcher_mask{kAll}, worker_mask;
static std::atomic<bool> watch_paused, watch_resume, watch_done;
static bool creating_watch;
static unsigned inherited;
static void* (*watch_start)(void*);

// Model Linux affinity inheritance at pthread_create, before the parent
// returns from IPC. Run the real watcher and deliver a ready event to it.
extern "C" int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
extern "C" int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                                     void* (*entry)(void*), void* arg) {
  if (gettid() == caller && creating_watch) {
    inherited = mask.load();
    watcher_mask = inherited;
    watch_start = entry;
    entry = [](void* data) -> void* {
      watcher = gettid();
      return watch_start(data);
    };
  } else if (gettid() == watcher) {
    worker_mask = watcher_mask.load();
  }
  return __real_pthread_create(thread, attr, entry, arg);
}

extern "C" int __real_nanosleep(const timespec*, timespec*);
static void await(const std::atomic<bool>& flag) {
  const timespec delay{0, 100000};
  while (!flag) __real_nanosleep(&delay, nullptr);  // alarm bounds every wait
}

extern "C" int __wrap_sched_getaffinity(pid_t tid, size_t, cpu_set_t* out) {
  if (!tid) tid = gettid();
  const unsigned bits = tid == caller ? mask.load() : tid == watcher ? watcher_mask.load() : kAll;
  CPU_ZERO(out);
  for (int c = 0; c < 6; ++c)
    if (bits & (1u << c)) CPU_SET(c, out);
  if (tid == watcher && gettid() == watcher && bits == kEfficiency && worker_mask) {
    watch_paused = true;  // inside leave_ipc, between the read and write
    await(watch_resume);
  }
  if (tid == caller && gettid() != caller && bits == kFew && expire) {
    paused = true;
    await(resume);
  }
  return 0;
}

extern "C" int __wrap_sched_setaffinity(pid_t tid, size_t, const cpu_set_t* set) {
  if (!tid) tid = gettid();
  if (tid != caller && tid != watcher) return 0;
  unsigned bits = 0;
  for (int c = 0; c < 6; ++c)
    if (CPU_ISSET(c, set)) bits |= 1u << c;
  if (tid == watcher) {
    watcher_mask = bits;
    return 0;
  }
  if (gettid() == caller && bits == kEfficiency) ran_on_efficiency = true;
  mask = bits;
  if (gettid() != caller && paused) restored = true;
  return 0;
}

// Let the waiter reach expiry on demand. Once it has read the mask, release it only
// when end() has to wait for it, or after the new image has chosen its CPUs below.
extern "C" int __wrap_nanosleep(const timespec* ts, timespec* left) {
  if (caller && gettid() != caller && ts->tv_sec > 1) {
    waiting = true;
    await(expire);
    return 0;
  }
  if (gettid() == caller && watch_paused) watch_resume = true;
  if (gettid() == caller && paused) resume = true;
  return __real_nanosleep(ts, left);
}

static void ready(uint64_t) {
  pthread_t worker;
  if (create_guest_thread(&worker, nullptr, [](void*) -> void* { return nullptr; }, nullptr)) _exit(2);
  pthread_join(worker, nullptr);
  // Exercise the restore race independently of the inherited mask above.
  watcher_mask = kFew;
  const auto timer = ipc::mk_timer_create();
  if (!timer || ipc::mk_timer_destroy(timer)) _exit(3);
  watch_done = true;
}

static void test_watch() {
  await(waiting);
  const uint32_t port = ipc::port_allocate(1);
  creating_watch = true;
  ipc::set_ready_hook(port, ready, 1);
  creating_watch = false;
  expect("watcher inherited the startup pair", inherited, kFew);
  uint32_t message[] = {20, 24, port, 0, 0, 71};
  expect("notify watcher", ipc::kernel_send(port, 20, reinterpret_cast<uint8_t*>(message), sizeof message), 0);
  await(watch_paused);
  expect("worker inherited the startup pair from the watcher", worker_mask, kFew);

  // end() has to wait for the pending write. If it did not, release the
  // stale writer only once the replacement's placement is in effect.
  start_order::end();
  start_order::begin("/usr/sbin/notifyd");
  watch_resume = true;
  await(watch_done);
  expect("old IPC restore did not confine the replacement's watcher", watcher_mask, kAll);
  ipc::clear_ready_hook(port, 1);
  start_order::end();
}

static void test_expiry() {
  await(waiting);  // or it could see the time go by before `expire`, and release without a pause
  began -= start_order::kStartMs;
  expire = true;
  await(paused);
  pid_t child = fork();
  if (!child) {
    alarm(5);
    caller = gettid();
    start_order::after_fork();
    if (mask != kAll) _exit(1);
    start_order::end();  // must not wait for a thread that exists only in the parent
    _exit(mask == kAll ? 0 : 1);
  }
  int status = -1;
  expect("fork during expiry", child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);

  start_order::end();
  expect("exec got every CPU back", mask, kAll);
  sched_setaffinity(0, sizeof(cpu_set_t), &cpu_topo::info().p_mask);
  resume = true;
  await(restored);
  expect("expiry kept the replacement's --p-cores selection", mask, kFast);
}

[[noreturn]] static void run_image() {
  start_order::begin("/usr/libexec/searchd");
  expect("the old image is confined", mask, kFew);
  ran_on_efficiency = false;
  const uint32_t timer = ipc::mk_timer_create();
  expect("timer created", timer != 0, 1);
  expect("IPC got the other efficiency CPUs", ran_on_efficiency, 1);
  expect("the caller got its two CPUs back", mask, kFew);
  expect("timer destroyed", ipc::mk_timer_destroy(timer), 0);
  if (image == 0) {
    test_watch();
    start_order::begin("/usr/libexec/searchd");
    expect("confined again before SETEXEC", mask, kFew);
  }
  if (image == 2) {
    test_expiry();
    exit(finish());
  }
  const auto r = image++ == 0 ? call(B_posix_spawn, 0, program, program + 1024) : call(B_execve, program);
  printf("FAIL exec returned %d\n", r.err);
  exit(1);
}

// Like mutexslottest, stand in for the new image at the first step of exec_image_impl.
// Waiting until just before exec_affinity would leave image preparation confined.
extern "C" bool __wrap__ZN6idroid9diskimage9plan_execEPKcPKS2_RNS0_11ExecRequestE(const char*, const char* const*,
                                                                                  diskimage::ExecRequest&) {
  expect(image == 1 ? "SETEXEC released the old image" : "execve released the old image", mask, kAll);
  trap::end_open_exec();
  run_image();
}

int main() {
  alarm(30);
  start("startorder");
  ipc::init(getpid());
  install_signal_handlers();
  thread_prepare();
  program = guest_pages(16384);
  put_text(program, "/program");
  char host[path::kMax];
  if (path::resolve("/program", true, host) || close(open(host, O_CREAT | O_WRONLY, 0755))) {
    puts("FAIL creating /program");
    return 1;
  }
  *reinterpret_cast<uint16_t*>(program + 512) = 0x40;  // POSIX_SPAWN_SETEXEC
  auto* desc = reinterpret_cast<uint64_t*>(program + 1024);
  desc[0] = 256;
  desc[1] = program + 512;

  caller = gettid();
  auto& t = cpu_topo::g_info;
  t = {};
  t.total = 6;
  t.e_cpus = 4;
  t.p_cpus = 2;
  t.heterogeneous = true;
  for (int c = 0; c < 6; ++c) {
    CPU_SET(c, &t.all_mask);
    CPU_SET(c, c < 4 ? &t.e_mask : &t.p_mask);
  }
  cpu_topo::g_initialized = true;
  began = start_order::coarse_ms();
  start_order::began = &began;
  run_image();
}
