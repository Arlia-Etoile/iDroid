// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

namespace idroid::trap {

// Both ends are private descriptors, tracked alongside pending opens so a
// guest fork drops them before the child can run or wait on the parent.
struct VideoFence {
  int reader = -1, writer = -1;
  VideoFence();
  ~VideoFence();
  VideoFence(const VideoFence&) = delete;
  VideoFence& operator=(const VideoFence&) = delete;
  void drop_reader();
};

}  // namespace idroid::trap

namespace idroid::avc {

// A shutdown of the command socket cannot revoke an already mapped RAM
// range. Give the writer and the cancelling thread a single byte to race
// for. Whichever reads it owns the range. A late reader gets EAGAIN or EOF.
// If Android claimed it first, the last read end closes after the final
// plane write (also on exception or process death), independently of the
// socket. The guest keeps its pixel buffer locked until this function exits.
enum class Transfer { Fallback, Complete, Failed };

inline Transfer write_surface(int socket, int ram, uint32_t start, uint32_t uv) {
  trap::VideoFence fence;
  uint8_t mode = 1;
  if (fence.writer < 0) return Transfer::Fallback;
  ssize_t tok;
  do {
    tok = write(fence.writer, &mode, 1);
  } while (tok < 0 && errno == EINTR);
  if (tok != 1) return Transfer::Fallback;

  uint32_t offsets[] = {__builtin_bswap32(start), __builtin_bswap32(uv)};
  iovec io[] = {{&mode, 1}, {offsets, sizeof offsets}};
  int rights[] = {fence.reader, ram};
  alignas(cmsghdr) char data[CMSG_SPACE(sizeof rights)]{};
  msghdr message{};
  message.msg_iov = io;
  message.msg_iovlen = 2;
  message.msg_control = data;
  message.msg_controllen = sizeof data;
  cmsghdr* hdr = CMSG_FIRSTHDR(&message);
  hdr->cmsg_level = SOL_SOCKET;
  hdr->cmsg_type = SCM_RIGHTS;
  hdr->cmsg_len = CMSG_LEN(sizeof rights);
  memcpy(CMSG_DATA(hdr), rights, sizeof rights);
  auto monotonic_ns = []() -> int64_t {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1;
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
  };
  auto deadline_from_opt = [&](int opt, bool* has_deadline, int64_t* deadline_ns,
                               timeval* orig_tv) -> bool {
    *has_deadline = false;
    *deadline_ns = 0;
    socklen_t tv_len = sizeof(*orig_tv);
    if (getsockopt(socket, SOL_SOCKET, opt, orig_tv, &tv_len) != 0 ||
        tv_len != sizeof(*orig_tv) || orig_tv->tv_sec < 0 || orig_tv->tv_usec < 0 ||
        (orig_tv->tv_sec == 0 && orig_tv->tv_usec == 0)) {
      return true;
    }
    *has_deadline = true;
    const int64_t now = monotonic_ns();
    if (now < 0) return false;
    const int64_t sec_ns =
        orig_tv->tv_sec > INT64_MAX / 1'000'000'000LL
            ? INT64_MAX
            : static_cast<int64_t>(orig_tv->tv_sec) * 1'000'000'000LL;
    const int64_t usec_ns = static_cast<int64_t>(orig_tv->tv_usec) * 1'000LL;
    const int64_t budget_ns = sec_ns > INT64_MAX - usec_ns ? INT64_MAX : sec_ns + usec_ns;
    *deadline_ns = now > INT64_MAX - budget_ns ? INT64_MAX : now + budget_ns;
    return true;
  };
  auto wait_writable = [&](int64_t deadline_ns) -> bool {
    const int64_t now = monotonic_ns();
    if (now < 0 || now >= deadline_ns) {
      errno = EAGAIN;
      return false;
    }
    const int64_t rem_ns = deadline_ns - now;
    const int64_t wait_ms64 =
        rem_ns > INT64_MAX - 999'999LL ? INT_MAX : (rem_ns + 999'999LL) / 1'000'000LL;
    const int wait_ms = wait_ms64 > INT_MAX ? INT_MAX : static_cast<int>(wait_ms64);
    pollfd p{socket, POLLOUT, 0};
    const int pr = poll(&p, 1, wait_ms);
    if (pr < 0) return errno == EINTR;
    if (pr == 0) {
      errno = EAGAIN;
      return false;
    }
    return true;
  };

  timeval orig_snd_tv{};
  bool has_snd_deadline = false;
  int64_t snd_deadline_ns = 0;
  const bool snd_clock_ok =
      deadline_from_opt(SO_SNDTIMEO, &has_snd_deadline, &snd_deadline_ns, &orig_snd_tv);
  if (has_snd_deadline && !snd_clock_ok) return Transfer::Fallback;
  const int sock_flags = fcntl(socket, F_GETFL, 0);
  const bool nonblock = sock_flags >= 0 && (sock_flags & O_NONBLOCK) != 0;
  const bool wait_snd = has_snd_deadline && !nonblock;
  auto deadline_expired = [&](int64_t deadline_ns) -> bool {
    const int64_t now = monotonic_ns();
    if (now < 0 || now >= deadline_ns) {
      errno = EAGAIN;
      return true;
    }
    return false;
  };

  ssize_t sent;
  while (true) {
    if (wait_snd && deadline_expired(snd_deadline_ns)) {
      sent = -1;
      break;
    }
    const int flags = wait_snd ? (MSG_NOSIGNAL | MSG_DONTWAIT) : MSG_NOSIGNAL;
    sent = sendmsg(socket, &message, flags);
    if (sent >= 0) break;
    if (wait_snd) {
      if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) break;
      if (!wait_writable(snd_deadline_ns)) break;
      continue;
    }
    if (errno != EINTR) break;
  }
  if (sent <= 0) return Transfer::Fallback;
  // On AF_UNIX SOCK_STREAM, complete any partial payload write without re-sending SCM_RIGHTS.
  uint8_t wire[1 + sizeof offsets];
  memcpy(wire, &mode, 1);
  memcpy(wire + 1, offsets, sizeof offsets);
  size_t total_sent = static_cast<size_t>(sent);
  while (total_sent < sizeof wire) {
    if (wait_snd && deadline_expired(snd_deadline_ns)) break;
    const int flags = wait_snd ? (MSG_NOSIGNAL | MSG_DONTWAIT) : MSG_NOSIGNAL;
    ssize_t more = send(socket, wire + total_sent, sizeof wire - total_sent, flags);
    if (more > 0) {
      total_sent += static_cast<size_t>(more);
      continue;
    }
    if (more == 0) break;
    if (wait_snd) {
      if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) break;
      if (!wait_writable(snd_deadline_ns)) break;
      continue;
    }
    if (errno != EINTR) break;
  }
  uint32_t ack = 0;
  size_t got = 0;
  if (total_sent == sizeof wire) {
    timeval orig_tv{};
    bool has_deadline = false;
    bool tv_modified = false;
    int64_t deadline_ns = 0;
    const bool rcv_clock_ok =
        deadline_from_opt(SO_RCVTIMEO, &has_deadline, &deadline_ns, &orig_tv);
    auto update_timeout = [&]() -> bool {
      if (!has_deadline) return true;
      const int64_t now = monotonic_ns();
      if (now < 0 || now >= deadline_ns) {
        errno = EAGAIN;
        return false;
      }
      int64_t rem_ns = deadline_ns - now;
      timeval rem_tv{
          static_cast<time_t>(rem_ns / 1'000'000'000LL),
          static_cast<suseconds_t>((rem_ns % 1'000'000'000LL + 999LL) / 1'000LL),
      };
      if (rem_tv.tv_usec >= 1'000'000) {
        rem_tv.tv_sec += 1;
        rem_tv.tv_usec -= 1'000'000;
      }
      if (setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &rem_tv, sizeof rem_tv) != 0) return false;
      tv_modified = true;
      return true;
    };
    if (!has_deadline || rcv_clock_ok) {
      uint8_t* ack_bytes = reinterpret_cast<uint8_t*>(&ack);
      while (got < sizeof ack) {
        ssize_t r = recv(socket, ack_bytes + got, sizeof ack - got, 0);
        if (r < 0 && errno == EINTR) {
          if (!update_timeout()) break;
          continue;
        }
        if (r <= 0) break;
        got += static_cast<size_t>(r);
        if (got < sizeof ack && !update_timeout()) break;
      }
    }
    if (tv_modified) {
      const int saved = errno;
      setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &orig_tv, sizeof orig_tv);
      errno = saved;
    }
  }
  bool done = total_sent == sizeof wire && got == sizeof ack && ack == __builtin_bswap32(1u);
  if (!done) {
    uint8_t token;
    ssize_t n;
    do {
      n = read(fence.reader, &token, 1);
    } while (n < 0 && errno == EINTR);
    if (n != 1) {
      // The worker has started copying. A socket timeout or an interrupted
      // poll is not evidence that its independent memory writes stopped.
      fence.drop_reader();
      pollfd writer{fence.writer, 0, 0};
      while (poll(&writer, 1, -1) < 0 && errno == EINTR) {}
    }
  }
  return done ? Transfer::Complete : Transfer::Failed;
}

}  // namespace idroid::avc
