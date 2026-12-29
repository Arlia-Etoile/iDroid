// SPDX-License-Identifier: GPL-3.0-or-later

#include "start_order.h"

#include "log.h"
#include "signals.h"
#include "threads.h"

namespace idroid::start_order {
namespace {

std::atomic<Part> g_part{Part::kUsual};
std::atomic<pid_t> g_waiter{0};  // the process that end_main runs in

void end() {
  const Part was = g_part.exchange(Part::kUsual, std::memory_order_acq_rel);
  if (was == Part::kLater) release_all(cpu_topo::info());
  if (was == Part::kFirst) threads::qos_nice_apply_again();
}

void* end_main(void*) {
  pthread_setname_np(pthread_self(), "start-order");
  release_thread(cpu_topo::info(), 0);
  while (const int64_t left = left_ms()) {
    const struct timespec ts = {left / 1000, left % 1000 * 1000000};
    nanosleep(&ts, nullptr);
  }
  g_waiter.store(0, std::memory_order_release);
  const bool later = g_part.load(std::memory_order_acquire) == Part::kLater;
  end();
  if (later) {  // a thread that was being created during the release may only be there now
    sleep(1);
    release_all(cpu_topo::info());
  }
  return nullptr;
}

bool start_waiter() {
  const pid_t me = getpid();
  if (g_waiter.exchange(me, std::memory_order_acq_rel) == me) return true;
  pthread_t th;
  if (create_host_thread(&th, nullptr, end_main, nullptr)) {
    g_waiter.store(0, std::memory_order_release);
    return false;
  }
  pthread_detach(th);
  return true;
}

}  // namespace

bool goes_first() { return g_part.load(std::memory_order_acquire) == Part::kFirst; }

void after_fork() {
  if (g_part.exchange(Part::kUsual, std::memory_order_acq_rel) == Part::kLater)
    release_thread(cpu_topo::info(), 0);
}

void begin(const char* path) {
  end();  // what this process ran before, where it is an exec in place
  const Part part = part_of(path);
  if (part == Part::kUsual || !left_ms()) return;
  if (part == Part::kLater && !confine(cpu_topo::info())) return;
  g_part.store(part, std::memory_order_release);
  if (part == Part::kFirst) threads::qos_nice_apply_again();
  // Without the thread that ends it, it must not begin. One that was about to end as this began
  // has seen no part, or ends this one: at worst it is over early.
  if (!start_waiter() || !left_ms()) end();
}

}  // namespace idroid::start_order
