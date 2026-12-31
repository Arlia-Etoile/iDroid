// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>

static inline int64_t mac_input_monotonic_us(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static inline int64_t mac_input_deadline_us(int64_t budget_ms) {
  int64_t now = mac_input_monotonic_us();
  if (now < 0 || budget_ms <= 0) return -1;
  return now + budget_ms * 1000;
}

static inline bool mac_input_set_remaining_timeout(int fd, int opt, int64_t deadline_us) {
  int64_t now = mac_input_monotonic_us();
  if (now < 0 || now >= deadline_us) {
    errno = ETIMEDOUT;
    return false;
  }
  int64_t left = deadline_us - now;
  struct timeval tv = {.tv_sec = (time_t)(left / 1000000),
                       .tv_usec = (suseconds_t)(left % 1000000)};
  return setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof(tv)) == 0;
}

// Receive exactly len bytes within one shared CLOCK_MONOTONIC deadline,
// resuming after partial reads and EINTR without resetting SO_RCVTIMEO.
static inline bool mac_input_recv_all(int fd, uint8_t *buf, size_t len, int64_t deadline_us) {
  size_t got = 0;
  if (len > 0 && !mac_input_set_remaining_timeout(fd, SO_RCVTIMEO, deadline_us)) return false;
  while (got < len) {
    ssize_t r = recv(fd, buf + got, len - got, 0);
    if (r < 0 && errno == EINTR) {
      if (!mac_input_set_remaining_timeout(fd, SO_RCVTIMEO, deadline_us)) return false;
      continue;
    }
    if (r <= 0) return false;
    got += (size_t)r;
    if (got < len && !mac_input_set_remaining_timeout(fd, SO_RCVTIMEO, deadline_us)) return false;
  }
  return true;
}
