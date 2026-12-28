// SPDX-License-Identifier: GPL-3.0-or-later

// Asynchronous GPU disk-cache and swapped-memory warmer for gpu-host.
//
// Two stalls show up on cold boot and after returning from Android background:
// 1. metal2vulkan-runtime stores thousands of small render/translation cache files under
//    XDG_CACHE_HOME/reims-vgpu-rt/g<N>/{renders,translations} plus the driver's VkPipelineCache
//    blob (pipelines-*). When cold or evicted from Linux page cache, synchronous pipeline creation
//    blocks iOS app main threads on hundreds of small random reads (rt-cache-lookup).
// 2. While backgrounded, Android/OEM memory reclaimers (e.g. HyperOS mimd) swap out gpu-host's
//    private anonymous heap and private CoW library data into zram, causing major page-fault
//    storms on the first interaction after returning to foreground.
//
// MemWarm runs a single low-priority worker thread (`gpu-warm`, nice +2) that:
// - on cold start: queues async POSIX_FADV_WILLNEED readahead on the GPU cache files in priority
//   order (pipeline answers -> VkPipelineCache blob -> youngest g<N> renders -> translations);
// - on foreground resume (after being hidden for >= kMinHiddenMs): cancels immediately if hidden
//   again, otherwise warms gpu-host's private swapped-out pages (exact PM_SWAP runs via
//   swap_warm.h), swapped pages of live IOSurface blocks inside /memfd:idroid-surfaces (via
//   SEEK_DATA/SEEK_HOLE + mincore so sparse holes are never zero-filled), and re-warms the GPU
//   disk cache files.
#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/swap_warm.h"

class MemWarm {
 public:
  enum class Reason { kStart, kResume };

  struct CacheStats {
    uint64_t files = 0;
    uint64_t bytes = 0;
    bool cancelled = false;
  };

  struct Policy {
    int64_t min_hidden_ms = 3000;      // ignore brief surface flickers (rotation, permission dialogs)
    int64_t resume_cooldown_ms = 10000;  // avoid back-to-back resume passes
    uint64_t max_cache_files = 8192;
    uint64_t max_cache_bytes = 128ULL << 20;
    uint64_t max_single_file_bytes = 64ULL << 20;
    uint64_t max_surface_warm_bytes = 64ULL << 20;
  };

  using Clock = std::chrono::steady_clock;

  // Snapshot + per-surface lifetime pin callbacks supplied by Host so surface retirement
  // (and ikernel hole punching) cannot race between SEEK_DATA/mincore and MADV_POPULATE_READ.
  struct SurfaceProvider {
    bool (*snapshot)(void* ctx, int* fd, uint64_t* base, uint64_t* size,
                     std::vector<idroid::swap_warm::MemfdRange>* out) = nullptr;
    bool (*pin)(const idroid::swap_warm::MemfdRange& range, void* ctx) = nullptr;
    void (*unpin)(const idroid::swap_warm::MemfdRange& range, void* ctx) = nullptr;
    void* ctx = nullptr;
  };

  // Optional test hooks; null members fall back to production implementations.
  struct Hooks {
    idroid::swap_warm::Stats (*warm_swap)(const std::atomic<bool>* cancel, void* ctx) = nullptr;
    idroid::swap_warm::Stats (*warm_surfaces)(const std::atomic<bool>* cancel, void* ctx) = nullptr;
    CacheStats (*warm_cache)(const std::string& cache_dir, const Policy& policy,
                             const std::atomic<bool>* cancel, void* ctx) = nullptr;
    Clock::time_point (*now_fn)(void* ctx) = nullptr;
    void (*on_pass_done)(Reason reason, bool cancelled, void* ctx) = nullptr;
    void* ctx = nullptr;
  };

  explicit MemWarm(void (*say)(const char* fmt, ...)) : say_(say) {}
  MemWarm(void (*say)(const char* fmt, ...), Policy policy) : say_(say), policy_(policy) {}
  MemWarm(void (*say)(const char* fmt, ...), Policy policy, Hooks hooks)
      : say_(say), policy_(policy), hooks_(hooks) {}

  void set_surface_provider(SurfaceProvider provider) {
    std::lock_guard<std::mutex> hold(lock_);
    surface_provider_ = provider;
  }

  ~MemWarm() { stop(); }

  void start(std::string cache_dir = {}) {
    std::lock_guard<std::mutex> hold(lock_);
    if (started_) return;
    if (cache_dir.empty()) {
      const char* env = getenv("XDG_CACHE_HOME");
      if (env && *env) cache_dir = env;
    }
    cache_dir_ = std::move(cache_dir);
    stop_ = false;
    started_ = true;
    worker_ = std::thread([this] { run_loop(); });
  }

  void stop() {
    std::thread join_me;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (!started_) return;
      stop_ = true;
      pending_ = false;
      cancel_.store(true, std::memory_order_relaxed);
      started_ = false;
      join_me = std::move(worker_);
    }
    cv_.notify_all();
    if (join_me.joinable()) join_me.join();
  }

  // Trigger initial cold-start disk cache warm-up.
  void trigger_start() {
    std::lock_guard<std::mutex> hold(lock_);
    if (!started_ || stop_) return;
    pending_ = true;
    pending_reason_ = Reason::kStart;
    cv_.notify_one();
  }

  // Called when the app's display surface transitions between shown and hidden.
  // Returns true if this transition scheduled a resume warm pass.
  bool on_visibility(bool showing, Clock::time_point now = Clock::now()) {
    std::lock_guard<std::mutex> hold(lock_);
    if (!showing) {
      if (!hidden_) {
        hidden_ = true;
        hidden_since_ = now;
      }
      // Cancel any in-flight warm pass immediately when the app leaves the screen.
      cancel_.store(true, std::memory_order_relaxed);
      pending_ = false;
      return false;
    }
    const bool was_hidden = hidden_;
    const auto hidden_for = was_hidden ? now - hidden_since_ : Clock::duration::zero();
    hidden_ = false;
    if (!was_hidden) return false;
    if (std::chrono::duration_cast<std::chrono::milliseconds>(hidden_for).count() <
        policy_.min_hidden_ms) {
      return false;
    }
    if (has_last_resume_ &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_resume_).count() <
            policy_.resume_cooldown_ms) {
      return false;
    }
    if (!started_ || stop_) {
      last_resume_ = now;
      has_last_resume_ = true;
      return true;
    }
    pending_ = true;
    pending_reason_ = Reason::kResume;
    cv_.notify_one();
    return true;
  }

  // Finds the highest numeric generation directory name ("g<N>") under `rt_dir`.
  static std::string youngest_generation(const std::string& rt_dir) {
    DIR* d = opendir(rt_dir.c_str());
    if (!d) return {};
    uint64_t best_num = 0;
    bool found = false;
    std::string best_name;
    while (dirent* e = readdir(d)) {
      const char* name = e->d_name;
      if (name[0] != 'g' || name[1] < '0' || name[1] > '9') continue;
      char* end = nullptr;
      errno = 0;
      const unsigned long long n = strtoull(name + 1, &end, 10);
      if (errno != 0 || !end || *end != '\0') continue;
      if (!found || n > best_num) {
        found = true;
        best_num = static_cast<uint64_t>(n);
        best_name = name;
      }
    }
    closedir(d);
    return best_name;
  }

  // Issues POSIX_FADV_WILLNEED across the GPU cache tree in priority order:
  // 1. reims-vgpu-pipeline-answers/*
  // 2. reims-vgpu-rt/pipelines-*
  // 3. reims-vgpu-rt/g<young>/renders/*
  // 4. reims-vgpu-rt/g<young>/translations/*
  static CacheStats warm_cache_dir(const std::string& cache_dir, const Policy& policy,
                                   const std::atomic<bool>* cancel) {
    CacheStats stats{};
    if (cache_dir.empty()) return stats;

    auto warm_file = [&](const std::string& path) -> bool {
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        stats.cancelled = true;
        return false;
      }
      if (stats.files >= policy.max_cache_files || stats.bytes >= policy.max_cache_bytes)
        return false;
      const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
      if (fd < 0) return true;
      struct stat st {};
      if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        const uint64_t sz = static_cast<uint64_t>(st.st_size);
        if (sz <= policy.max_single_file_bytes) {
          const uint64_t take = std::min(sz, policy.max_cache_bytes - stats.bytes);
          if (take > 0) {
            // Linux caps a single POSIX_FADV_WILLNEED call to bdi->io_pages (typically 1 MiB on
            // Android UFS), so step in 1 MiB chunks to warm multi-MiB blobs completely and check
            // cancellation between chunks.
            constexpr uint64_t kFadviseChunk = 1ULL << 20;
            uint64_t done = 0;
            while (done < take) {
              if (cancel && cancel->load(std::memory_order_relaxed)) {
                stats.cancelled = true;
                break;
              }
              const uint64_t chunk = std::min(kFadviseChunk, take - done);
              (void)posix_fadvise(fd, static_cast<off_t>(done), static_cast<off_t>(chunk),
                                  POSIX_FADV_WILLNEED);
              done += chunk;
            }
            stats.bytes += done;
            if (done > 0) ++stats.files;
          }
        }
      }
      close(fd);
      return stats.files < policy.max_cache_files && stats.bytes < policy.max_cache_bytes;
    };

    auto warm_dir = [&](const std::string& dir, const char* prefix) {
      if (stats.cancelled || stats.files >= policy.max_cache_files ||
          stats.bytes >= policy.max_cache_bytes) {
        return;
      }
      DIR* d = opendir(dir.c_str());
      if (!d) return;
      const size_t plen = prefix ? strlen(prefix) : 0;
      std::string path;
      path.reserve(dir.size() + 80);
      while (dirent* e = readdir(d)) {
        const char* name = e->d_name;
        if (name[0] == '.') continue;
        if (plen && strncmp(name, prefix, plen) != 0) continue;
        // Skip in-progress temporary files written by the cache reaper.
        const size_t nlen = strlen(name);
        if (nlen >= 4 && memcmp(name + nlen - 4, ".tmp", 4) == 0) continue;
        path.assign(dir);
        path.push_back('/');
        path.append(name, nlen);
        if (!warm_file(path)) break;
      }
      closedir(d);
    };

    warm_dir(cache_dir + "/reims-vgpu-pipeline-answers", nullptr);
    const std::string rt_dir = cache_dir + "/reims-vgpu-rt";
    warm_dir(rt_dir, "pipelines-");
    const std::string gen = youngest_generation(rt_dir);
    if (!gen.empty()) {
      const std::string gen_dir = rt_dir + "/" + gen;
      warm_dir(gen_dir + "/renders", nullptr);
      warm_dir(gen_dir + "/translations", nullptr);
    }
    return stats;
  }

 private:
  Clock::time_point now_time() const {
    return hooks_.now_fn ? hooks_.now_fn(hooks_.ctx) : Clock::now();
  }

  void run_loop() {
    pthread_setname_np(pthread_self(), "gpu-warm");
    (void)setpriority(PRIO_PROCESS, 0, 2);
    for (;;) {
      Reason reason = Reason::kStart;
      std::string cache_dir;
      {
        std::unique_lock<std::mutex> hold(lock_);
        cv_.wait(hold, [&] { return stop_ || pending_; });
        if (stop_) return;
        // Queuing another pass must not undo a hide while the old one is still running.
        cancel_.store(false, std::memory_order_relaxed);
        pending_ = false;
        reason = pending_reason_;
        cache_dir = cache_dir_;
      }

      const auto t0 = now_time();
      idroid::swap_warm::Stats swap_stats{};
      idroid::swap_warm::Stats surface_stats{};
      if (reason == Reason::kResume) {
        // Pull back gpu-host's own private swapped pages first so Vulkan/reims-vgpu hot
        // structures are resident before the user opens an app.
        swap_stats = hooks_.warm_swap ? hooks_.warm_swap(&cancel_, hooks_.ctx)
                                      : idroid::swap_warm::warm_swapped_pages({}, &cancel_);
        if (!cancel_.load(std::memory_order_relaxed)) {
          if (hooks_.warm_surfaces) {
            surface_stats = hooks_.warm_surfaces(&cancel_, hooks_.ctx);
          } else {
            SurfaceProvider provider{};
            {
              std::lock_guard<std::mutex> hold(lock_);
              provider = surface_provider_;
            }
            if (provider.snapshot) {
              int sfd = -1;
              uint64_t sbase = 0, ssize = 0;
              std::vector<idroid::swap_warm::MemfdRange> ranges;
              if (provider.snapshot(provider.ctx, &sfd, &sbase, &ssize, &ranges) && !ranges.empty()) {
                idroid::swap_warm::Config scfg;
                scfg.max_warm_bytes = policy_.max_surface_warm_bytes;
                surface_stats = idroid::swap_warm::warm_memfd_ranges(
                    sfd, sbase, ssize, ranges, scfg, &cancel_,
                    provider.pin, provider.unpin, provider.ctx);
              }
            }
          }
        }
      }
      CacheStats cache_stats{};
      if (!cancel_.load(std::memory_order_relaxed)) {
        cache_stats = hooks_.warm_cache ? hooks_.warm_cache(cache_dir, policy_, &cancel_, hooks_.ctx)
                                        : warm_cache_dir(cache_dir, policy_, &cancel_);
      }
      const auto t1 = now_time();
      const auto elapsed_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
      const bool was_cancelled = swap_stats.cancelled || surface_stats.cancelled ||
                                 cache_stats.cancelled || cancel_.load(std::memory_order_relaxed);
      if (reason == Reason::kResume && !was_cancelled) {
        std::lock_guard<std::mutex> hold(lock_);
        last_resume_ = t1;
        has_last_resume_ = true;
      }

      if (say_ && (cache_stats.files > 0 || swap_stats.bytes_advised > 0 ||
                   surface_stats.bytes_advised > 0)) {
        say_("warm (%s%s): %llu cache files (%.1f MiB readahead), %.1f MiB swap + %.1f MiB surfaces populated in %lld ms",
             reason == Reason::kStart ? "start" : "resume",
             was_cancelled ? ", cancelled" : "",
             static_cast<unsigned long long>(cache_stats.files),
             static_cast<double>(cache_stats.bytes) / (1024.0 * 1024.0),
             static_cast<double>(swap_stats.bytes_advised) / (1024.0 * 1024.0),
             static_cast<double>(surface_stats.bytes_advised) / (1024.0 * 1024.0),
             static_cast<long long>(elapsed_ms));
      }
      if (hooks_.on_pass_done) {
        hooks_.on_pass_done(reason, was_cancelled, hooks_.ctx);
      }
    }
  }

  void (*say_)(const char* fmt, ...) = nullptr;
  Policy policy_;
  Hooks hooks_{};
  SurfaceProvider surface_provider_{};
  std::string cache_dir_;
  std::mutex lock_;
  std::condition_variable cv_;
  std::thread worker_;
  std::atomic<bool> cancel_{false};
  bool started_ = false;
  bool stop_ = false;
  bool pending_ = false;
  Reason pending_reason_ = Reason::kStart;
  bool hidden_ = false;
  Clock::time_point hidden_since_{};
  bool has_last_resume_ = false;
  Clock::time_point last_resume_{};
};
