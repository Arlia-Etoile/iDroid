// SPDX-License-Identifier: GPL-3.0-or-later

#include "start_order.h"

#include "log.h"
#include "signals.h"
#include "threads.h"

namespace idroid::start_order {
namespace {

std::atomic<Part> g_part{Part::kUsual};
std::atomic<pid_t> g_waiter{0};  // the process that end_main runs in
cpu_set_t g_few;                 // what this process is confined to; set before g_confined
// Whether a thread may still be confined. It outlives g_part until every thread was released: a
// fork during the release takes the confinement along.
std::atomic<bool> g_confined{false};

// Held while threads get their usual place back: what reads a thread's CPUs or class before end()
// returns must not write them after it, over those of the program that comes next.
std::atomic<bool> g_ending{false};

struct Ending {
  Ending() {
    while (g_ending.exchange(true, std::memory_order_acquire)) {
      const struct timespec ts = {0, 100000};
      nanosleep(&ts, nullptr);
    }
  }
  ~Ending() { g_ending.store(false, std::memory_order_release); }
};

// `last`: no thread is confined after it.
void end_part(bool last) {
  Ending hold;
  if (g_part.exchange(Part::kUsual, std::memory_order_acq_rel) == Part::kFirst) threads::qos_nice_apply_again();
  if (g_confined.load(std::memory_order_acquire)) release_all(cpu_topo::info(), g_few);
  if (last) g_confined.store(false, std::memory_order_release);
}

void* end_main(void*) {
  pthread_setname_np(pthread_self(), "start-order");
  {
    Ending hold;
    if (g_confined.load(std::memory_order_acquire)) release_thread(cpu_topo::info(), g_few, 0);
  }
  while (const int64_t left = left_ms()) {
    const struct timespec ts = {left / 1000, left % 1000 * 1000000};
    nanosleep(&ts, nullptr);
  }
  g_waiter.store(0, std::memory_order_release);
  end_part(false);
  if (g_confined.load(std::memory_order_acquire)) {
    sleep(1);  // a thread that was being created during the release may only be there now
    end_part(true);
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

void end() { end_part(true); }

void after_fork() {
  g_part.store(Part::kUsual, std::memory_order_release);
  g_ending.store(false, std::memory_order_release);  // its holder is a thread of the parent
  if (g_confined.exchange(false, std::memory_order_acq_rel)) release_thread(cpu_topo::info(), g_few, 0);
}

void begin(const char* path) {
  const Part part = part_of(path);
  if (part == Part::kUsual || !left_ms()) return;
  if (part == Part::kLater) {
    Ending hold;
    if (!confine(cpu_topo::info(), &g_few)) return;
    g_confined.store(true, std::memory_order_release);
  }
  g_part.store(part, std::memory_order_release);
  if (part == Part::kFirst) threads::qos_nice_apply_again();
  // Without the thread that ends it, it must not begin. One that was about to end as this began
  // has seen no part, or ends this one: at worst it is over early.
  if (!start_waiter() || !left_ms()) end();
}

}  // namespace idroid::start_order
