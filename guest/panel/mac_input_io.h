// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static inline int64_t mac_input_monotonic_us(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return (int64_t)now.tv_sec * 1000000LL + now.tv_nsec / 1000LL;
}

static inline int64_t mac_input_deadline_us(int64_t budget_ms) {
  int64_t now = mac_input_monotonic_us();
  if (now < 0 || budget_ms <= 0) {
    errno = ETIMEDOUT;
    return -1;
  }
  if (budget_ms > (INT64_MAX - now) / 1000LL) return INT64_MAX;
  return now + budget_ms * 1000LL;
}

static inline int mac_input_remaining_ms(int64_t deadline_us) {
  int64_t now = mac_input_monotonic_us();
  if (now < 0 || now >= deadline_us) return 0;
  int64_t left_us = deadline_us - now;
  int64_t wait64 = (left_us > INT64_MAX - 999LL) ? (INT64_MAX / 1000LL) : (left_us + 999LL) / 1000LL;
  return wait64 > INT_MAX ? INT_MAX : (int)wait64;
}

static inline ssize_t mac_input_send_once(int fd, const void *buf, size_t len, int flags) {
#ifdef MSG_NOSIGNAL
  return send(fd, buf, len, flags | MSG_NOSIGNAL);
#else
  return send(fd, buf, len, flags);
#endif
}

// Transfer exactly len bytes within one shared CLOCK_MONOTONIC deadline using
// non-blocking I/O and poll(), avoiding EINTR resets, SO_RCVTIMEO/SO_SNDTIMEO
// option mutations, immediate EAGAIN failures on non-blocking sockets, and
// Linux SO_SNDTIMEO resets inside a single large send().
static inline bool mac_input_transfer_all(int fd, void *buf, size_t len, bool sending,
                                          int64_t deadline_us) {
  if (len == 0) return true;
  if (deadline_us < 0) {
    errno = ETIMEDOUT;
    return false;
  }
#ifdef __linux__
  const bool restore_flags = false;
  const int old_flags = 0;
  const int io_flags = MSG_DONTWAIT;
#else
  // XNU can ignore MSG_DONTWAIT on full AF_UNIX stream sockets, so ensure O_NONBLOCK.
  const int old_flags = fcntl(fd, F_GETFL, 0);
  if (old_flags < 0) return false;
  const bool restore_flags = (old_flags & O_NONBLOCK) == 0;
  if (restore_flags && fcntl(fd, F_SETFL, old_flags | O_NONBLOCK) != 0) return false;
  const int io_flags = 0;
#endif
  bool ok = false;
  int saved_errno = 0;
  uint8_t *p = (uint8_t *)buf;
  size_t done = 0;
  while (done < len) {
    int64_t now = mac_input_monotonic_us();
    if (now < 0 || now >= deadline_us) {
      saved_errno = ETIMEDOUT;
      break;
    }
    ssize_t n = sending ? mac_input_send_once(fd, p + done, len - done, io_flags)
                        : recv(fd, p + done, len - done, io_flags);
    if (n > 0) {
      done += (size_t)n;
      continue;
    }
    if (n == 0) {
      saved_errno = sending ? EPIPE : 0;
      break;
    }
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
      saved_errno = errno;
      break;
    }
    int wait_ms = mac_input_remaining_ms(deadline_us);
    if (wait_ms <= 0) {
      saved_errno = ETIMEDOUT;
      break;
    }
    struct pollfd pfd = {fd, sending ? POLLOUT : POLLIN, 0};
    int pr = poll(&pfd, 1, wait_ms);
    if (pr < 0 && errno != EINTR) {
      saved_errno = errno;
      break;
    }
    if (pr == 0) {
      saved_errno = ETIMEDOUT;
      break;
    }
  }
  if (done == len) ok = true;
  if (restore_flags) (void)fcntl(fd, F_SETFL, old_flags);
  if (!ok) errno = saved_errno;
  return ok;
}

static inline bool mac_input_recv_all(int fd, uint8_t *buf, size_t len, int64_t deadline_us) {
  return mac_input_transfer_all(fd, buf, len, false, deadline_us);
}

static inline bool mac_input_send_all(int fd, const uint8_t *buf, size_t len, int64_t deadline_us) {
  return mac_input_transfer_all(fd, (void *)buf, len, true, deadline_us);
}
