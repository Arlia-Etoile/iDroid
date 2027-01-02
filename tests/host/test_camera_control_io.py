# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify EINTR retries and remaining-deadline polling in guest/camera."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
PROVIDER = ROOT / "guest/camera/provider.m"
ZOOM = ROOT / "guest/camera/CameraZoom.m"


def extract_camera_io_source() -> str:
    provider = PROVIDER.read_text()
    zoom = ZOOM.read_text()

    torch_now = provider[provider.index("static uint64_t torch_now_ns(void)"):
                         provider.index("static bool torch_read_status")]
    fps_fn = provider[provider.index("static void send_target_fps_locked("):
                      provider.index("// One command per change")]
    zoom_now = zoom[zoom.index("static uint64_t zoomNowNs(void)"):
                    zoom.index("typedef enum {")]
    zoom_read = zoom[zoom.index("static BOOL readHandshakeFloat("):
                     zoom.index("static BOOL ensureZoomConnectionLocked(")]

    return r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef int BOOL;
#define YES 1
#define NO 0
#define CAMERA_CMD_TARGET_FPS 6u

struct StreamState {
  int control;
  int maxFrameRate;
  int requestedMinFps;
  int requestedMaxFps;
};

static volatile sig_atomic_t g_alarms = 0;
static void on_alarm(int sig) {
  (void)sig;
  g_alarms++;
}

static uint64_t real_now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool g_fake_clock = false;
static uint64_t g_fake_ns = 0;
static int g_hook_send_mode = 0;
static int g_shutdown_calls = 0;
static int g_poll_calls = 0;
static int g_poll_eintr_left = 0;
static int g_poll_timeouts[8];
static uint64_t g_poll_advance_ns = 0;
static bool g_fail_clock = false;

static int hook_clock_gettime(clockid_t id, struct timespec *ts) {
  if (g_fail_clock) {
    errno = EINVAL;
    return -1;
  }
  if (g_fake_clock) {
    ts->tv_sec = (time_t)(g_fake_ns / 1000000000ULL);
    ts->tv_nsec = (long)(g_fake_ns % 1000000000ULL);
    return 0;
  }
  return clock_gettime(id, ts);
}

static ssize_t hook_send(int fd, const void *buf, size_t len, int flags) {
  if (g_hook_send_mode == 1) {
    g_hook_send_mode = 2;
    return send(fd, buf, 1, flags);
  }
  if (g_hook_send_mode == 2) {
    g_hook_send_mode = 3;
    errno = EAGAIN;
    return -1;
  }
  return send(fd, buf, len, flags);
}

static int hook_shutdown(int fd, int how) {
  g_shutdown_calls++;
  return shutdown(fd, how);
}

static int hook_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  if (g_poll_calls < 8) g_poll_timeouts[g_poll_calls] = timeout;
  g_poll_calls++;
  if (g_poll_advance_ns) g_fake_ns += g_poll_advance_ns;
  if (g_poll_eintr_left > 0) {
    g_poll_eintr_left--;
    errno = EINTR;
    return -1;
  }
  return poll(fds, nfds, timeout);
}

static int make_nonblocking_pair(int sv[2]) {
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
  for (int i = 0; i < 2; i++) {
    int fl = fcntl(sv[i], F_GETFL, 0);
    if (fl < 0 || fcntl(sv[i], F_SETFL, fl | O_NONBLOCK) != 0) {
      close(sv[0]);
      close(sv[1]);
      return -1;
    }
  }
  return 0;
}

#define clock_gettime hook_clock_gettime
#define poll hook_poll
""" + torch_now + zoom_now + r"""
#undef clock_gettime
#define send hook_send
#define shutdown hook_shutdown
""" + fps_fn + zoom_read + r"""
#undef send
#undef shutdown
#undef poll

struct alarm_ctx {
  int stop_fd;
  pthread_t target;
};

static void *alarm_thread(void *arg) {
  const struct alarm_ctx *ctx = (const struct alarm_ctx *)arg;
  for (;;) {
    struct pollfd p = {ctx->stop_fd, POLLIN, 0};
    if (poll(&p, 1, 10) > 0) break;
    (void)pthread_kill(ctx->target, SIGALRM);
  }
  return NULL;
}

static void *fragmented_writer(void *arg) {
  int fd = *(int *)arg;
  float value = 3.5f;
  uint8_t bytes[4];
  memcpy(bytes, &value, sizeof(bytes));
  usleep(8000);
  assert(write(fd, bytes, 2) == 2);
  usleep(12000);
  assert(write(fd, bytes + 2, 2) == 2);
  return NULL;
}

int main(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_alarm;
  assert(sigaction(SIGALRM, &sa, NULL) == 0);

  // 1. Partial send + EAGAIN + EINTR on poll must retry and deliver all 3 bytes without SHUT_WR.
  {
    int sv[2];
    assert(make_nonblocking_pair(sv) == 0);
    struct StreamState st = {sv[0] + 1, 60, 24, 60};
    g_fake_clock = false;
    g_fail_clock = false;
    g_hook_send_mode = 1;
    g_shutdown_calls = 0;
    g_poll_calls = 0;
    g_poll_eintr_left = 1;
    g_poll_advance_ns = 0;
    send_target_fps_locked(&st);
    uint8_t got[8] = {0};
    ssize_t r = recv(sv[1], got, sizeof(got), MSG_DONTWAIT);
    assert(g_shutdown_calls == 0);
    assert(r == 3);
    assert(got[0] == CAMERA_CMD_TARGET_FPS && got[1] == 24 && got[2] == 60);
    assert(g_poll_calls == 2);
    printf("CASE1_FPS_EINTR: shutdown=%d recv_bytes=%zd cmd=%u,%u,%u poll_calls=%d\n",
           g_shutdown_calls, r, got[0], got[1], got[2], g_poll_calls);
    close(sv[0]);
    close(sv[1]);
  }

  // 2. Repeated EINTR must shrink timeout against the deadline instead of resetting 20 ms / 50 ms.
  {
    int sv[2];
    assert(make_nonblocking_pair(sv) == 0);
    g_fake_clock = true;
    g_fail_clock = false;
    g_fake_ns = 1000000000ULL;
    g_poll_calls = 0;
    g_poll_eintr_left = 10;
    g_poll_advance_ns = 7000000ULL;
    short revents = POLLIN;
    int pr = torch_poll_wait(sv[0], POLLIN, 20000000ULL, &revents);
    assert(pr == 0);
    assert(revents == 0);
    assert(g_poll_calls == 3);
    assert(g_poll_timeouts[0] == 20);
    assert(g_poll_timeouts[1] == 13);
    assert(g_poll_timeouts[2] == 6);
    printf("CASE2_SHRINK: pr=%d calls=%d timeouts=%d,%d,%d\n",
           pr, g_poll_calls, g_poll_timeouts[0], g_poll_timeouts[1], g_poll_timeouts[2]);

    // Clock failure executes a single bounded poll instead of looping.
    g_fail_clock = true;
    g_poll_calls = 0;
    g_poll_eintr_left = 1;
    g_poll_advance_ns = 0;
    revents = POLLIN;
    pr = torch_poll_wait(sv[0], POLLIN, 20000000ULL, &revents);
    assert(pr < 0 && errno == EINTR);
    assert(revents == 0);
    assert(g_poll_calls == 1);
    assert(g_poll_timeouts[0] == 20);
    g_fail_clock = false;
    g_fake_clock = false;
    g_poll_eintr_left = 0;
    close(sv[0]);
    close(sv[1]);
  }

  // 3. Real SIGALRM every 10 ms on silent peer: torch 20 ms wait and zoom 50 ms handshake expire on time.
  {
    int tv[2], zv[2], stop[2];
    assert(make_nonblocking_pair(tv) == 0);
    assert(make_nonblocking_pair(zv) == 0);
    assert(pipe(stop) == 0);
    g_alarms = 0;
    g_poll_eintr_left = 0;
    g_poll_advance_ns = 0;
    struct alarm_ctx actx = {stop[0], pthread_self()};
    pthread_t th;
    assert(pthread_create(&th, NULL, alarm_thread, &actx) == 0);

    uint64_t t0 = real_now_ns();
    int pr = torch_poll_wait(tv[0], POLLIN, 20000000ULL, NULL);
    uint64_t torch_ms = (real_now_ns() - t0) / 1000000ULL;
    assert(pr == 0);
    assert(torch_ms >= 15 && torch_ms < 150);

    // Backstop closer in case a regression hangs past 350 ms.
    int closer_fd = zv[1];
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      usleep(350000);
      close(closer_fd);
      _exit(0);
    }
    close(zv[1]);
    g_alarms = 0;
    uint64_t z0 = real_now_ns();
    float out = 0.0f;
    BOOL ok = readHandshakeFloat(zv[0], &out);
    uint64_t zoom_ms = (real_now_ns() - z0) / 1000000ULL;
    uint8_t done = 1;
    assert(write(stop[1], &done, 1) == 1);
    pthread_join(th, NULL);
    waitpid(pid, NULL, 0);
    assert(!ok);
    assert(zoom_ms >= 40 && zoom_ms < 200);
    assert(g_alarms >= 2);
    printf("CASE3_REAL_SIGALRM: torch_ms=%llu zoom_ms=%llu alarms=%d\n",
           (unsigned long long)torch_ms, (unsigned long long)zoom_ms, (int)g_alarms);
    close(tv[0]);
    close(tv[1]);
    close(zv[0]);
    close(stop[0]);
    close(stop[1]);
  }

  // 4. Fragmented 4-byte zoom handshake completes across repeated SIGALRM interruptions.
  {
    int zv[2], stop[2];
    assert(make_nonblocking_pair(zv) == 0);
    assert(pipe(stop) == 0);
    g_alarms = 0;
    struct alarm_ctx actx = {stop[0], pthread_self()};
    pthread_t ath, wth;
    assert(pthread_create(&ath, NULL, alarm_thread, &actx) == 0);
    assert(pthread_create(&wth, NULL, fragmented_writer, &zv[1]) == 0);
    float out = 0.0f;
    BOOL ok = readHandshakeFloat(zv[0], &out);
    uint8_t done = 1;
    assert(write(stop[1], &done, 1) == 1);
    pthread_join(wth, NULL);
    pthread_join(ath, NULL);
    assert(ok && out == 3.5f);
    printf("CASE4_ZOOM_FRAG: ok=%d val=%.1f alarms=%d\n", ok, out, (int)g_alarms);
    close(zv[0]);
    close(zv[1]);
    close(stop[0]);
    close(stop[1]);
  }

  puts("camera_control_io: ok");
  return 0;
}
"""


class CameraControlIoTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which(os.environ.get("CC", "cc")), "requires a C compiler")
    def test_eintr_retry_and_remaining_deadline(self):
        cc = os.environ.get("CC", "cc")
        source = extract_camera_io_source()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "camera_control_io.c"
            exe = Path(tmp) / "camera_control_io"
            src.write_text(source)
            subprocess.run(
                [cc, "-O2", "-Wall", "-Wextra", "-Werror", "-pthread", str(src), "-o", str(exe)],
                check=True,
            )
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=10)
            self.assertIn("camera_control_io: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
