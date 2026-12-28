# SPDX-License-Identifier: GPL-3.0-or-later
"""A CPU lock goes on once the write it waits for is complete, with no interrupt of the device's.

The device raises a completion ring's interrupt only where the guest armed the ring. Of a
completion that comes while the guest is awake the host hears by the guest's retire, or by the
completed_seqno in the ring. A buffer that fails at once finishes ahead of earlier ones of its
queue, and says nothing of them.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / 'gpu/host/gpu-host.cpp').read_text()


def block(signature):
    start = SOURCE.index(signature)
    depth, end = 1, SOURCE.index('{', start) + 1
    while depth:
        depth += (SOURCE[end] == '{') - (SOURCE[end] == '}')
        end += 1
    return SOURCE[start:end]


PREAMBLE = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>
#include "gpu/host/queue_waiters.hpp"
#include "gpu/host/surface_writes.hpp"
using idroid::QueueWaiters;
using idroid::SurfaceWrites;
constexpr int32_t kIOReturnSuccess = 0, kIOReturnAborted = 1, kIOReturnBadArgument = 2,
                  kIOReturnUnsupported = 3;
constexpr unsigned RGFX_CONTEXT_OBJ_ID_SHIFT = 40, RGFX_CMD_SURFACE_DOWNLOAD = 1, RGFX_EVT_COMPLETE = 2,
                   RGFX_STATUS_OK = 0, RGFX_STATUS_REFUSED = 1, kRgfxAccelMethodSurfaceRetire = 3,
                   RGFX_CMD_SURFACE_PAGES = 4, RGFX_SURFACE_PAGES_CACHED = 1u << 0,
                   RGFX_SURFACE_PAGES_ATTACH = 1u << 2;
constexpr uint64_t kSurfaceGenAt = 0, kCompletedSeqno = 0, kSurfaceTotal = 65536, kSurfaceRunsFrom = 64;
struct RgfxSurfaceDownload { struct { uint32_t type; } header; uint64_t block_offset; };
struct RgfxSurfacePages {
  struct { uint32_t type; } header;
  uint32_t context, run_count;
  uint64_t block_offset, block_size, runs_offset, length;
};
struct RgfxSurfacePagesCache { uint32_t flags, reserved; };
constexpr size_t RGFX_SURFACE_PAGES_CACHE_OFFSET = sizeof(RgfxSurfacePages);
constexpr size_t RGFX_SURFACE_PAGES_LAYOUT_OFFSET =
    sizeof(RgfxSurfacePages) + sizeof(RgfxSurfacePagesCache);
template <class T> const T& bytes_of(const T& t) { return t; }
uint32_t status_of(const std::vector<uint8_t>& r) { return r.empty() ? RGFX_STATUS_OK : r[0]; }
void store64(volatile uint8_t* at, uint64_t v) { __atomic_store_n(reinterpret_cast<volatile uint64_t*>(at), v, __ATOMIC_RELEASE); }
uint64_t load64(volatile uint8_t* at) { return __atomic_load_n(reinterpret_cast<volatile uint64_t*>(at), __ATOMIC_ACQUIRE); }
void say(const char* line, ...) { fputs(line, stderr); fputc(10, stderr); }
static std::atomic<int> g_gone_fd{-100};
bool peer_gone(int fd) { return fd >= 0 && fd == g_gone_fd.load(std::memory_order_acquire); }
constexpr bool g_trace = false, g_verbose = false;
constexpr uint32_t RGFX_RING_HEADER_SIZE = 64, RGFX_EVT_CB_COMPLETE = 5, RGFX_EVT_CB_SUBMITTED = 6,
                   RGFX_EVT_CB_SCHEDULED = 7, RGFX_CB_OK = 0;
struct RgfxMsgHeader { uint32_t type, size; uint64_t seqno; };
struct RgfxCbComplete { RgfxMsgHeader header; uint32_t status, error_code; uint64_t gpu_start_ns, gpu_end_ns; };
template <class... A> std::string format_log(const char*, A...) { return {}; }
double trace_now_ms() { return 0; }
struct Queue {
  struct { uint64_t obj_id = 0, complete_offset = 0, complete_data_size = 0; } create;
  uint64_t last_producer = 0, completed = 0;
  std::set<uint64_t> ahead;
};
struct Client { uint64_t context = 1; std::string name; std::vector<Queue> queues; };
struct SurfaceBlock {
  uint64_t offset = 0, serial = 1, cpu_gen = 0, length = 4096;
  uint32_t last_context = 1;
  bool making = false, releasing = false, syncing = false, written = false, deferred = false;
  SurfaceWrites::List writes;
};
struct Host {
  std::mutex surface_lock_, lock_;
  std::condition_variable surface_changed_;
  std::map<uint32_t, SurfaceBlock> surfaces_;
  std::unordered_set<uint32_t> cpu_written_surfaces_;
  bool cpu_written_overflow_ = false;
  std::map<uint64_t, std::unique_ptr<Client>> clients_;
  QueueWaiters queue_waiters_;
  SurfaceWrites surface_writes_;
  uint64_t region_words[8] = {};
  volatile uint8_t* region_ = reinterpret_cast<volatile uint8_t*>(region_words);
  uint64_t surface_locks_ = 0, surface_downloads_ = 0, surface_deferred_attached_ = 0;
  std::mutex trace_lock_;
  uint64_t trace_base_ns_ = 0;
  std::map<std::pair<uint64_t, uint64_t>, std::string> posted_text_;
  template <class... A> void note_delivery(A&&...) {}
  template <class... A> void note_gpu_time(A&&...) {}
  uint32_t surfaces_refused_ = 0, surface_waits_out_ = 0, surface_downloads_refused_ = 0, surface_retire_waiters_ = 0;
  std::mutex post_lock_;
  std::vector<uint32_t> posted_types_;
  std::atomic<uint32_t> attach_status_{RGFX_STATUS_OK};
  std::atomic<int> kill_fd_during_attach_{-100};
  template <class M, class Gone>
  int32_t post(const M& msg, unsigned, std::vector<uint8_t>* reply, void*, Gone gone) {
    uint32_t type = 0;
    memcpy(&type, &msg, sizeof type);
    {
      std::lock_guard<std::mutex> g(post_lock_);
      posted_types_.push_back(type);
    }
    if (type == RGFX_CMD_SURFACE_PAGES) {
      // Simulate the requesting peer dying while ATTACH is in flight; ATTACH must NOT cancel.
      int kill_fd = kill_fd_during_attach_.exchange(-100, std::memory_order_acq_rel);
      if (kill_fd >= 0) g_gone_fd.store(kill_fd, std::memory_order_release);
      assert(!gone() && "ATTACH must not be interruptible once submitted");
      if (reply) reply->assign(1, static_cast<uint8_t>(attach_status_.load(std::memory_order_acquire)));
      return kIOReturnSuccess;
    }
    if (reply) reply->assign(1, RGFX_STATUS_OK);
    return kIOReturnSuccess;
  }
"""
TESTS = r"""
};
int main() {
  constexpr uint64_t kQueue = (uint64_t{1} << RGFX_CONTEXT_OBJ_ID_SHIFT) | 9, kOther = kQueue + 1;
  Host h;
  auto& c = *(h.clients_[1] = std::make_unique<Client>());
  c.queues.resize(2);
  c.queues[0].create.obj_id = kQueue, c.queues[0].completed = 4;
  c.queues[0].create.complete_offset = 16, c.queues[1].create.complete_offset = 24;
  c.queues[1].create.obj_id = kOther;
  SurfaceBlock& b = h.surfaces_[7];
  b.written = true;
  h.surface_writes_.add(b.writes, kQueue, 6);
  std::atomic<bool> done{false};
  std::thread cpu([&] { assert(h.surface_lock(-1, 7, true) == kIOReturnSuccess); done = true; });
  for (bool syncing = false; !syncing;) {
    std::lock_guard<std::mutex> hold(h.surface_lock_);
    syncing = b.syncing;
  }
  auto within = [&](int ms) {
    for (; ms > 0 && !done; ms -= 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return done.load();
  };
  // An earlier buffer's retire, and another queue's, are not its write's.
  assert(h.retire(c, kQueue, 5) == kIOReturnSuccess && h.retire(c, kOther, 6) == kIOReturnSuccess);
  assert(!within(200) && "the lock waits for its own write");
  assert(h.retire(c, kQueue, 6) == kIOReturnSuccess);
  const bool in_time = within(1500);
  cpu.join();
  assert(in_time && "a CPU lock slept on after the write it waits for had retired");
  // A late retire takes nothing back.
  c.queues[0].completed = 9;
  assert(h.retire(c, kQueue, 8) == kIOReturnSuccess && c.queues[0].completed == 9);
  // The process retires nothing: the lock sees the completion in the ring by itself, one that
  // comes while it waits and one that is there before it.
  h.surface_writes_.add(b.writes, kQueue, 10);
  b.written = true, done = false;
  std::thread silent([&] { assert(h.surface_lock(-1, 7, true) == kIOReturnSuccess); done = true; });
  assert(!within(200) && "the lock waits for its own write");
  store64(h.region_ + 16, 10);
  const bool went_on = within(1500);
  silent.join();
  assert(went_on && "a CPU lock waited out its time with the completion in the ring");
  h.surface_writes_.add(b.writes, kQueue, 11);
  store64(h.region_ + 16, 11);
  const auto from = std::chrono::steady_clock::now();
  assert(h.surface_lock(-1, 7, true) == kIOReturnSuccess);
  assert(std::chrono::steady_clock::now() - from < std::chrono::milliseconds(80));

  // Buffer `next` fails at once while `next - 1` runs. Its completion is no word of the earlier
  // one's, whether the retire tells of it or, where the guest sleeps, the ring's record.
  uint64_t next = 13;
  auto fails = [&](bool by_record) {
    if (!by_record) return (void)h.retire(c, kQueue, next);
    alignas(8) static uint8_t ring[RGFX_RING_HEADER_SIZE + 64];
    const RgfxCbComplete record{{RGFX_EVT_CB_COMPLETE, sizeof record, next}, 1, 0, 0, 0};
    memcpy(ring + RGFX_RING_HEADER_SIZE, &record, sizeof record);
    std::lock_guard<std::mutex> hold(h.lock_);
    Queue& q = c.queues[0];
    q.create.complete_data_size = 64, q.last_producer = 0;
    h.queue_waiters_.completed(kQueue, h.note_completed(c, q, ring, sizeof record, nullptr));
  };
  enum Case { kEarlierAlone, kBoth, kBefore };
  for (bool by_record : {false, true})
    for (Case which : {kEarlierAlone, kBoth, kBefore}) {
      // The lock waits for the earlier buffer alone, or for both; or comes after the failure.
      h.surface_writes_.add(b.writes, kQueue, next - 1);
      if (which != kEarlierAlone) h.surface_writes_.add(b.writes, kQueue, next);
      if (which == kBefore) fails(by_record);
      b.written = true, done = false;
      std::thread reader([&] { assert(h.surface_lock(-1, 7, true) == kIOReturnSuccess); done = true; });
      if (which != kBefore) {
        assert(!within(50));
        fails(by_record);
      }
      const bool early = within(250);
      store64(h.region_ + 16, next - 1);
      assert(h.retire(c, kQueue, next - 1) == kIOReturnSuccess);
      const bool then = within(1500);
      reader.join();
      assert(!early && "a buffer that failed ahead ended the wait for an earlier one that still runs");
      assert(then && "a CPU lock slept on after both had finished");
      h.surface_writes_.forget(b.writes);
      next += 3;
    }
  // The failed buffer's own write is waited for no longer.
  h.surface_writes_.add(b.writes, kQueue, next);
  b.written = true, done = false;
  std::thread failed([&] { assert(h.surface_lock(-1, 7, true) == kIOReturnSuccess); done = true; });
  assert(!within(50));
  fails(false);
  const bool let_go = within(1500);
  failed.join();
  assert(let_go && "a CPU lock slept on after the write it waits for had failed");
  // What the queue completes later takes the failures along.
  c.queues[0].ahead.insert(next + 1);
  store64(h.region_ + 16, next + 2);
  assert(h.retire(c, kQueue, next + 2) == kIOReturnSuccess && c.queues[0].ahead.empty());

  // --- Deferred surface lock / attach coherence regressions ---
  // 1. Pre-registration CPU write lock records surface id; read-only lock does not.
  assert(h.surface_lock(-1, 88, true) == kIOReturnSuccess && !h.cpu_written_surfaces_.count(88));
  assert(h.surface_lock(-1, 88, false) == kIOReturnSuccess && h.cpu_written_surfaces_.count(88) == 1);

  // 2. Unwritten deferred surface: read-only lock skips ATTACH and does not mark CPU-written;
  //    write lock records CPU-written on the existing block, attaches, and bumps gen.
  {
    SurfaceBlock& d = h.surfaces_[90];
    d.serial = 90;
    d.offset = 0;
    d.deferred = true;
    d.written = false;
    h.posted_types_.clear();
    assert(h.surface_lock(-1, 90, true) == kIOReturnSuccess);
    assert(d.deferred && h.posted_types_.empty() && !h.cpu_written_surfaces_.count(90));
    assert(h.surface_lock(-1, 90, false) == kIOReturnSuccess);
    assert(!d.deferred && d.cpu_gen == 1 && load64(h.region_) == 1 && h.cpu_written_surfaces_.count(90) == 1);
    assert(h.posted_types_.size() == 1 && h.posted_types_[0] == RGFX_CMD_SURFACE_PAGES);
  }

  // 3. GPU-written deferred surface: read-only lock attaches BEFORE downloading.
  {
    SurfaceBlock& d = h.surfaces_[91];
    d.serial = 91;
    d.deferred = true;
    d.written = true;
    h.posted_types_.clear();
    assert(h.surface_lock(-1, 91, true) == kIOReturnSuccess);
    assert(!d.deferred && !d.written);
    assert(h.posted_types_.size() == 2 &&
           h.posted_types_[0] == RGFX_CMD_SURFACE_PAGES &&
           h.posted_types_[1] == RGFX_CMD_SURFACE_DOWNLOAD);
  }

  // 4. Peer exits while ATTACH is in flight: ATTACH still completes, clears d.deferred so a
  //    surviving holder never retries ATTACH, while the dead caller gets kIOReturnAborted.
  {
    SurfaceBlock& d = h.surfaces_[92];
    d.serial = 92;
    d.deferred = true;
    d.written = true;
    h.posted_types_.clear();
    const uint64_t attached_before = h.surface_deferred_attached_;
    h.kill_fd_during_attach_.store(42, std::memory_order_release);
    assert(h.surface_lock(42, 92, false) == kIOReturnAborted);
    g_gone_fd.store(-100, std::memory_order_release);
    assert(!d.deferred && d.written && h.surface_deferred_attached_ == attached_before + 1);
    assert(h.posted_types_.size() == 1 && h.posted_types_[0] == RGFX_CMD_SURFACE_PAGES);
    // Surviving holder downloads without re-sending ATTACH.
    h.posted_types_.clear();
    assert(h.surface_lock(43, 92, true) == kIOReturnSuccess);
    assert(h.posted_types_.size() == 1 && h.posted_types_[0] == RGFX_CMD_SURFACE_DOWNLOAD);
  }

  // 5. Concurrent ATTACH refusals on distinct surfaces update surfaces_refused_ race-free (TSan).
  {
    h.surfaces_[93].serial = 93, h.surfaces_[93].deferred = true;
    h.surfaces_[94].serial = 94, h.surfaces_[94].deferred = true;
    h.attach_status_.store(RGFX_STATUS_REFUSED, std::memory_order_release);
    const uint32_t refused_before = h.surfaces_refused_;
    std::thread t1([&] { assert(h.surface_lock(-1, 93, false) == kIOReturnUnsupported); });
    std::thread t2([&] { assert(h.surface_lock(-1, 94, false) == kIOReturnUnsupported); });
    t1.join();
    t2.join();
    h.attach_status_.store(RGFX_STATUS_OK, std::memory_order_release);
    assert(h.surfaces_refused_ == refused_before + 2);
    assert(h.surfaces_[93].deferred && h.surfaces_[94].deferred);
  }
}
"""


class SurfaceRetire(unittest.TestCase):
    def test_retire_lets_the_waiting_cpu_lock_go_on(self):
        retire = block('      case kRgfxAccelMethodSurfaceRetire: {')
        helpers = ''.join(block(s) for s in ('  bool still_runs(', '  bool finished_alone(',
                                            '  uint64_t completed_through(', '  const Queue* queue_of(',
                                            '  static bool finished(', '  uint64_t note_completed(',
                                            '  void note_cpu_written_locked(',
                                            '  std::pair<int32_t, uint32_t> attach_surface_pages('))
        code = (PREAMBLE + '  static constexpr size_t kAheadMost = 1024;\n' + helpers
                + block('  int32_t surface_lock(int fd,')
                + '\n  int32_t retire(Client& c, uint64_t queue, uint64_t seqno) {\n'
                  '    const uint64_t in[2] = {queue, seqno};\n    const uint32_t n_in = 2;\n'
                  '    switch (kRgfxAccelMethodSurfaceRetire) {\n' + retire + '\n    }\n    return -1;\n  }\n' + TESTS)
        with tempfile.TemporaryDirectory() as temporary:
            binary = str(Path(temporary) / 'surface-retire')
            subprocess.run([os.environ.get('CXX', 'c++'), '-x', 'c++', '-std=c++20', '-O1', '-g', '-UNDEBUG',
                            '-pthread', '-fsanitize=thread', '-I', str(ROOT), '-', '-o', binary],
                           input=code, text=True, check=True, timeout=90)
            result = subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout)


if __name__ == '__main__':
    unittest.main()
