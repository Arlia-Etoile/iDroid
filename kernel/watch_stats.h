// SPDX-License-Identifier: GPL-3.0-or-later

// --log waits: what came of the watches before a wait (shm::spin_for_change), counted per process
// and site and logged about once a second: what a shorter --rcv-spin would still find.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace idroid::shm {

class WatchStats {
 public:
  enum Outcome : uint32_t { kNotWatched = 0, kFound, kMissed, kSignal, kOutcomes };
  // Found within so many microseconds; the last bucket is for later ones.
  static constexpr uint32_t kWithinUs[] = {2, 5, 10, 20, 30, 50, 100, 150};
  static constexpr int kBuckets = sizeof kWithinUs / sizeof *kWithinUs + 1;

  void note(Outcome o, uint64_t us) {
    n_[o].fetch_add(1, std::memory_order_relaxed);
    if (o == kFound) found_[bucket(us)].fetch_add(1, std::memory_order_relaxed);
    if (o != kNotWatched) spent_us_.fetch_add(us, std::memory_order_relaxed);
  }

  // Whether the caller is the one to log: a second has passed since the last one did. `now` in
  // ticks of `rate` a second.
  bool due(uint64_t now, uint64_t rate) {
    uint64_t last = last_.load(std::memory_order_relaxed);
    if (!last) {
      last_.compare_exchange_strong(last, now, std::memory_order_relaxed);
      return false;
    }
    return now > last && now - last >= rate && last_.compare_exchange_strong(last, now, std::memory_order_relaxed);
  }

  // The counts as a line, and back to zero. A note made meanwhile may be split over two lines.
  void take(char* line, size_t size) {
    uint32_t n[kOutcomes];
    for (uint32_t i = 0; i < kOutcomes; ++i) n[i] = n_[i].exchange(0, std::memory_order_relaxed);
    const unsigned long long us = spent_us_.exchange(0, std::memory_order_relaxed);
    int len = snprintf(line, size, "%u found, %u missed, %u signals, %u not watched, %llu us of watching; found within us:",
                       n[kFound], n[kMissed], n[kSignal], n[kNotWatched], us);
    for (int i = 0; i < kBuckets; ++i) {
      const uint32_t c = found_[i].exchange(0, std::memory_order_relaxed);
      if (len < 0 || static_cast<size_t>(len) >= size) continue;
      len += i < kBuckets - 1 ? snprintf(line + len, size - len, " %u:%u", kWithinUs[i], c)
                              : snprintf(line + len, size - len, " more:%u", c);
    }
  }

  // In a forked child. Never used, it stays unwritten: no copy of its page.
  void reset() {
    if (!last_.load(std::memory_order_relaxed)) return;
    for (auto& c : n_) c.store(0, std::memory_order_relaxed);
    for (auto& c : found_) c.store(0, std::memory_order_relaxed);
    spent_us_.store(0, std::memory_order_relaxed);
    last_.store(0, std::memory_order_relaxed);
  }

  static constexpr int bucket(uint64_t us) {
    int i = 0;
    while (i < kBuckets - 1 && us >= kWithinUs[i]) ++i;
    return i;
  }

 private:
  std::atomic<uint32_t> n_[kOutcomes]{}, found_[kBuckets]{};
  std::atomic<uint64_t> spent_us_{0}, last_{0};
};

}  // namespace idroid::shm
