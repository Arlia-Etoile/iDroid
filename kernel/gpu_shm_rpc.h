// SPDX-License-Identifier: GPL-3.0-or-later

// Shared-memory SPSC RPC channel between a guest process (ikernel's ordered client channel)
// and its dedicated worker thread in gpu-host. Plain C++20 with no ikernel headers, so both
// ikernel and gpu-host build it directly.
//
// Negotiated once per client via gpulink::kAttachShmRpc when kOpen advertises kOpenShmRpc.
// One-way (kMethodNoReply) and fast synchronous (kMethod) calls share one FIFO request ring
// so strict ordering is preserved without AF_UNIX sendmsg/recvmsg round-trips. Both sides
// spin briefly across active-frame bursts and sleep via cross-process FUTEX_WAIT when idle.
#pragma once

#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <vector>

#include "gpu_link.h"

namespace idroid::gpulink {

inline constexpr uint32_t kShmRpcMagic = 0x43505247;  // "GRPC" (internal shm layout magic)
inline constexpr uint32_t kShmRpcVersion = 1;         // v1: SPSC ring + reply (kAttachShmRpc)
inline constexpr uint32_t kShmRpcWatchVersion = 2;    // v2: ShmRpc + pool watch bitmaps (kAttachShmRpcWatch)
inline constexpr uint32_t kShmRpcRingBytes = 256 * 1024;
inline constexpr uint32_t kShmRpcRingMask = kShmRpcRingBytes - 1;
inline constexpr uint32_t kShmRpcClientSpinNs = 30 * 1000;   // 30 us active reply spin
inline constexpr uint32_t kShmRpcHostSpinNs = 20 * 1000;     // 20 us inter-call burst spin
// Shared pool write-protection watch bitmaps: 1 bit per 4 KiB page across up to 1 GiB of pool.
inline constexpr uint64_t kPoolWatchMaxBytes = 1024ull << 20;
inline constexpr uint32_t kPoolWatchPages = static_cast<uint32_t>(kPoolWatchMaxBytes >> 12);
inline constexpr uint32_t kPoolWatchWords = kPoolWatchPages / 64;

static_assert((kShmRpcRingBytes & kShmRpcRingMask) == 0, "ring size must be power of two");
static_assert(kShmRpcRingBytes >= 2 * (sizeof(Request) + kStructMax + 64),
              "ring must fit max request with wrap room");

struct ShmRpcRecordHead {
  uint32_t record_len;  // 0 = wrap pad to ring end; otherwise 8-byte aligned record bytes
  uint32_t seq;         // 0 = one-way (kMethodNoReply); nonzero = sync call sequence
};
static_assert(sizeof(ShmRpcRecordHead) == 8);

struct alignas(4096) ShmRpc {
  // Immutable header (cache line 0)
  uint32_t magic;
  uint32_t version;
  uint32_t ring_bytes;
  uint32_t reply_max;

  // Producer state (client -> host, cache line 1)
  alignas(64) std::atomic<uint32_t> req_prod;
  std::atomic<uint32_t> req_seq;
  std::atomic<uint32_t> closed;
  std::atomic<uint32_t> client_space_waiting;
  std::atomic<uint32_t> host_wake_gen;  // advances on every host wake, fallback, or close

  // Consumer state (host -> client, cache line 2)
  alignas(64) std::atomic<uint32_t> req_cons;
  std::atomic<uint32_t> host_sleeping;

  // Sync reply state (host -> client, cache line 3)
  alignas(64) std::atomic<uint32_t> reply_seq;
  std::atomic<uint32_t> client_sleeping;

  // Packed 8-byte aligned request ring.
  alignas(4096) uint8_t req_ring[kShmRpcRingBytes];

  // Single synchronous reply slot (client serializes ordered calls via g_ordered_lock).
  alignas(64) Reply reply;
  uint8_t reply_struct[kStructMax];
};

// v2 extension negotiated via kOpenShmRpcWatch / kAttachShmRpcWatch: embeds ShmRpc as its
// exact prefix and appends per-4KiB-page Shared pool write-protection watch bitmaps:
//   pool_prot[p] == 0: writable; host assumes CPU may have written page p.
//   pool_prot[p] == 1: ikernel called mprotect(PROT_READ) and confirmed no concurrent writer
//                      intervened, then set pool_dirty[p]=1 and pool_prot[p]=1 (seq_cst).
//   Before mprotect(PROT_READ|PROT_WRITE) on fault/prepare_write/destroy, ikernel clears
//   pool_prot[p]=0 and sets pool_dirty[p]=1 (seq_cst).
struct alignas(4096) ShmRpcWatch {
  ShmRpc base;
  alignas(64) std::atomic<uint64_t> pool_prot[kPoolWatchWords];
  alignas(64) std::atomic<uint64_t> pool_dirty[kPoolWatchWords];
};
static_assert(offsetof(ShmRpcWatch, base) == 0);

inline void shm_rpc_init(ShmRpc* rpc, uint32_t version = kShmRpcVersion) {
  memset(rpc, 0, offsetof(ShmRpc, req_ring));
  rpc->magic = kShmRpcMagic;
  rpc->version = version;
  rpc->ring_bytes = kShmRpcRingBytes;
  rpc->reply_max = sizeof(Reply) + kStructMax;
  rpc->req_prod.store(0, std::memory_order_relaxed);
  rpc->req_seq.store(0, std::memory_order_relaxed);
  rpc->closed.store(0, std::memory_order_relaxed);
  rpc->client_space_waiting.store(0, std::memory_order_relaxed);
  rpc->host_wake_gen.store(0, std::memory_order_relaxed);
  rpc->req_cons.store(0, std::memory_order_relaxed);
  rpc->host_sleeping.store(0, std::memory_order_relaxed);
  rpc->reply_seq.store(0, std::memory_order_relaxed);
  rpc->client_sleeping.store(0, std::memory_order_relaxed);
}

inline void shm_rpc_watch_init(ShmRpcWatch* watch) {
  shm_rpc_init(&watch->base, kShmRpcWatchVersion);
  for (uint32_t i = 0; i < kPoolWatchWords; ++i) {
    watch->pool_prot[i].store(0, std::memory_order_relaxed);
    watch->pool_dirty[i].store(0, std::memory_order_relaxed);
  }
}

inline uint64_t shm_rpc_now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

inline void shm_rpc_pause() {
#if defined(__aarch64__)
  __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
  __asm__ volatile("pause" ::: "memory");
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Cross-process futex helpers (shared MAP_SHARED mapping: never use FUTEX_*_PRIVATE).
inline void shm_rpc_futex_wake(std::atomic<uint32_t>* word, int count = 1) {
  (void)syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE, count, nullptr, nullptr, 0);
}

inline void shm_rpc_futex_wait(std::atomic<uint32_t>* word, uint32_t expected, int timeout_ms) {
  timespec ts{};
  timespec* pts = nullptr;
  if (timeout_ms >= 0) {
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1000000l;
    pts = &ts;
  }
  (void)syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT, expected, pts, nullptr, 0);
}

inline bool shm_rpc_peer_gone(int fd) {
  if (fd < 0) return false;
  pollfd p{fd, POLLRDHUP | POLLHUP | POLLERR | POLLIN, 0};
  const int r = poll(&p, 1, 0);
  if (r < 0) return errno != EINTR;
  if (r == 0) return false;
  if (p.revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)) return true;
  char b = 0;
  const ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
  if (n == 0) return true;
  if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return true;
  return false;
}

inline void shm_rpc_wake_host(ShmRpc* rpc) {
  if (!rpc) return;
  rpc->host_wake_gen.fetch_add(1, std::memory_order_seq_cst);
  shm_rpc_futex_wake(&rpc->host_wake_gen, INT32_MAX);
}

inline void shm_rpc_close(ShmRpc* rpc) {
  if (!rpc) return;
  rpc->closed.store(1, std::memory_order_seq_cst);
  rpc->host_wake_gen.fetch_add(1, std::memory_order_seq_cst);
  shm_rpc_futex_wake(&rpc->host_wake_gen, INT32_MAX);
  shm_rpc_futex_wake(&rpc->req_cons, INT32_MAX);
  shm_rpc_futex_wake(&rpc->reply_seq, INT32_MAX);
}

inline uint32_t shm_rpc_align8(uint32_t n) { return (n + 7u) & ~7u; }

// Enqueues one request into the SPSC ring (caller holds g_ordered_lock).
// If `out_seq` is non-null, assigns a nonzero sequence number for a synchronous reply.
// If `peer_fd >= 0`, checks the companion AF_UNIX socket for abrupt host crash while waiting.
template <typename Stopping>
bool shm_rpc_enqueue(ShmRpc* rpc, const Request& rq, const void* struct_in, uint32_t* out_seq,
                     Stopping stopping, int peer_fd = -1) {
  if (!rpc || rq.struct_in_size > kStructMax) return false;
  const uint32_t raw_len =
      static_cast<uint32_t>(sizeof(ShmRpcRecordHead) + sizeof(Request) + rq.struct_in_size);
  const uint32_t need = shm_rpc_align8(raw_len);
  const uint32_t prod = rpc->req_prod.load(std::memory_order_relaxed);
  const uint32_t pos = prod & kShmRpcRingMask;
  const uint32_t tail = kShmRpcRingBytes - pos;
  const uint32_t pad = tail < need ? tail : 0;
  const uint32_t total = pad + need;

  // Wait for space in the ring (rare: only under deep burst backpressure).
  for (;;) {
    if (rpc->closed.load(std::memory_order_acquire) || stopping()) return false;
    const uint32_t cons = rpc->req_cons.load(std::memory_order_acquire);
    if (kShmRpcRingBytes - (prod - cons) >= total) break;
    if (shm_rpc_peer_gone(peer_fd)) return false;
    if (rpc->host_sleeping.load(std::memory_order_seq_cst) != 0) shm_rpc_wake_host(rpc);
    rpc->client_space_waiting.store(1, std::memory_order_seq_cst);
    const uint32_t cons2 = rpc->req_cons.load(std::memory_order_seq_cst);
    if (kShmRpcRingBytes - (prod - cons2) < total &&
        !rpc->closed.load(std::memory_order_acquire) && !stopping()) {
      shm_rpc_futex_wait(&rpc->req_cons, cons2, 10);
    }
    rpc->client_space_waiting.store(0, std::memory_order_relaxed);
  }

  uint32_t write_at = pos;
  if (pad) {
    ShmRpcRecordHead pad_head{0, 0};
    memcpy(rpc->req_ring + pos, &pad_head, sizeof pad_head);
    write_at = 0;
  }
  uint32_t seq = 0;
  if (out_seq) {
    seq = rpc->req_seq.load(std::memory_order_relaxed) + 1;
    if (seq == 0) seq = 1;
    rpc->req_seq.store(seq, std::memory_order_relaxed);
    *out_seq = seq;
  }
  ShmRpcRecordHead head{need, seq};
  uint8_t* dst = rpc->req_ring + write_at;
  memcpy(dst, &head, sizeof head);
  memcpy(dst + sizeof head, &rq, sizeof rq);
  if (rq.struct_in_size && struct_in) memcpy(dst + sizeof head + sizeof rq, struct_in, rq.struct_in_size);

  // Publish producer with seq_cst so Dekker handshake with host_sleeping cannot miss a wake.
  rpc->req_prod.store(prod + total, std::memory_order_seq_cst);
  if (rpc->host_sleeping.load(std::memory_order_seq_cst) != 0) shm_rpc_wake_host(rpc);
  return true;
}

// Sends a synchronous request and waits for its reply (caller holds g_ordered_lock).
template <typename Stopping>
bool shm_rpc_exchange(ShmRpc* rpc, const Request& rq, const void* struct_in, Reply& rp,
                      std::vector<uint8_t>& struct_out, bool* submitted, Stopping stopping,
                      int peer_fd = -1, bool allow_spin = true) {
  uint32_t seq = 0;
  if (!shm_rpc_enqueue(rpc, rq, struct_in, &seq, stopping, peer_fd)) return false;
  if (submitted) *submitted = true;

  // Brief active spin to avoid kernel wakeup on fast ~15 us host calls while visible.
  // Skip spinning when the panel is hidden (allow_spin == false) or after repeated slow calls
  // that had to sleep in futex, probing periodically so fast bursts recover promptly.
  static thread_local uint8_t miss_streak = 0;
  static thread_local uint8_t skip_rem = 0;
  bool do_spin = allow_spin;
  if (do_spin && miss_streak >= 2) {
    if (skip_rem > 0) {
      --skip_rem;
      do_spin = false;
    } else {
      skip_rem = 15;
    }
  }
  if (do_spin) {
    uint64_t spin_start = 0;
    for (uint32_t i = 0;; ++i) {
      if (rpc->reply_seq.load(std::memory_order_acquire) == seq) {
        miss_streak = 0;
        skip_rem = 0;
        break;
      }
      if (rpc->closed.load(std::memory_order_acquire) || stopping()) return false;
      if ((i & 63u) == 63u) {
        const uint64_t now = shm_rpc_now_ns();
        if (!spin_start) spin_start = now;
        else if (now - spin_start >= kShmRpcClientSpinNs) {
          if (miss_streak < 255) ++miss_streak;
          break;
        }
      }
      shm_rpc_pause();
    }
  }

  // Fallback to cross-process FUTEX_WAIT for slower calls (e.g. SurfaceBlock),
  // rechecking the companion socket so an abrupt gpu-host crash never hangs.
  while (rpc->reply_seq.load(std::memory_order_acquire) != seq) {
    if (rpc->closed.load(std::memory_order_acquire) || stopping() || shm_rpc_peer_gone(peer_fd))
      return false;
    const uint32_t seen = rpc->reply_seq.load(std::memory_order_acquire);
    if (seen == seq) break;
    rpc->client_sleeping.store(1, std::memory_order_seq_cst);
    if (rpc->reply_seq.load(std::memory_order_seq_cst) != seq &&
        !rpc->closed.load(std::memory_order_acquire) && !stopping()) {
      shm_rpc_futex_wait(&rpc->reply_seq, seen, 50);
    }
    rpc->client_sleeping.store(0, std::memory_order_relaxed);
  }

  memcpy(&rp, &rpc->reply, sizeof rp);
  if (rp.scalars_out > kScalars || rp.struct_out_size > kStructMax) return false;
  if (rp.struct_out_size) {
    struct_out.assign(rpc->reply_struct, rpc->reply_struct + rp.struct_out_size);
  } else {
    struct_out.clear();
  }
  return true;
}

}  // namespace idroid::gpulink
