// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace idroid::hostlink_io {

constexpr int64_t kControlSendTimeoutUs = 2'000'000LL;

inline int64_t monotonic_us() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1;
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000LL + ts.tv_nsec / 1'000LL;
}

inline int64_t deadline_after(int64_t timeout_us) {
  const int64_t now = monotonic_us();
  if (now < 0) return 0;
  if (timeout_us <= 0) return now;
  if (now > INT64_MAX - timeout_us) return INT64_MAX;
  return now + timeout_us;
}

inline int remaining_ms(int64_t deadline_us) {
  const int64_t now = monotonic_us();
  if (now < 0 || now >= deadline_us) return 0;
  const int64_t left_us = deadline_us - now;
  const int64_t ms = (left_us > INT64_MAX - 999) ? (INT64_MAX / 1000) : (left_us + 999) / 1000;
  return ms > INT_MAX ? INT_MAX : static_cast<int>(ms);
}

// Writes all n bytes over a stream socket within one shared CLOCK_MONOTONIC
// timeout. Uses MSG_DONTWAIT + poll(POLLOUT) so EINTR, short writes, and slow
// readers never reset or extend the budget, without mutating SO_SNDTIMEO.
inline bool write_all_deadline(int fd, const void* p, size_t n, int64_t timeout_us) {
  if (n == 0) return true;
  const int64_t deadline_us = deadline_after(timeout_us);
  if (deadline_us == 0) {
    errno = EAGAIN;
    return false;
  }
  const int send_flags =
#ifdef MSG_NOSIGNAL
      MSG_NOSIGNAL | MSG_DONTWAIT;
#else
      MSG_DONTWAIT;
#endif
  const uint8_t* b = static_cast<const uint8_t*>(p);
  while (n > 0) {
    if (remaining_ms(deadline_us) <= 0) {
      errno = EAGAIN;
      return false;
    }
    const ssize_t w = send(fd, b, n, send_flags);
    if (w > 0) {
      b += w;
      n -= static_cast<size_t>(w);
      continue;
    }
    if (w == 0) return false;
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return false;
    const int wait_ms = remaining_ms(deadline_us);
    if (wait_ms <= 0) {
      errno = EAGAIN;
      return false;
    }
    pollfd pf{fd, POLLOUT, 0};
    const int pr = poll(&pf, 1, wait_ms);
    if (pr < 0 && errno != EINTR) return false;
    if (pr == 0) {
      errno = EAGAIN;
      return false;
    }
  }
  return true;
}

}  // namespace idroid::hostlink_io
