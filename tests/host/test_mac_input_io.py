#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for guest/panel/mac_input_io.h clipboard receive loop."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HEADER_DIR = ROOT / "guest/panel"

TEST_C = r"""
// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "mac_input_io.h"

static volatile sig_atomic_t g_alarms;

static void on_alarm(int sig) {
  (void)sig;
  g_alarms++;
}

static void install_alarm_handler(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_alarm;
  // Intentionally omit SA_RESTART so recv() returns EINTR.
  assert(sigaction(SIGALRM, &sa, NULL) == 0);
}

static void set_alarm_every_ms(int ms) {
  struct itimerval it;
  memset(&it, 0, sizeof(it));
  it.it_value.tv_usec = ms * 1000;
  it.it_interval.tv_usec = ms * 1000;
  assert(setitimer(ITIMER_REAL, &it, NULL) == 0);
}

static void stop_alarm(void) {
  struct itimerval it;
  memset(&it, 0, sizeof(it));
  assert(setitimer(ITIMER_REAL, &it, NULL) == 0);
}

struct SenderArgs {
  int fd;
  const uint8_t *buf;
  size_t len;
};

static void *fragmented_sender(void *arg) {
  struct SenderArgs *s = (struct SenderArgs *)arg;
  size_t off = 0;
  while (off < s->len) {
    usleep(25000);
    ssize_t w = send(s->fd, s->buf + off, 1, 0);
    assert(w == 1);
    off += 1;
  }
  return NULL;
}

static void *trickle_then_stall_sender(void *arg) {
  struct SenderArgs *s = (struct SenderArgs *)arg;
  usleep(140000);
  ssize_t w = send(s->fd, s->buf, s->len, 0);
  assert(w == (ssize_t)s->len);
  return NULL;
}

int main(void) {
  install_alarm_handler();

  // 1. Fragmented header + payload survives repeated EINTR signals.
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  const uint8_t frame[] = {0x00, 0x05, 'h', 'e', 'l', 'l', 'o'};
  struct SenderArgs sa = {sv[1], frame, sizeof(frame)};
  pthread_t th;
  assert(pthread_create(&th, NULL, fragmented_sender, &sa) == 0);

  g_alarms = 0;
  set_alarm_every_ms(10);
  int64_t deadline = mac_input_deadline_us(1500);
  assert(deadline >= 0);
  uint8_t got[7];
  memset(got, 0, sizeof(got));
  assert(mac_input_recv_all(sv[0], got, 2, deadline));
  unsigned len = ((unsigned)got[0] << 8) | got[1];
  assert(len == 5);
  assert(mac_input_recv_all(sv[0], got + 2, len, deadline));
  stop_alarm();
  assert(pthread_join(th, NULL) == 0);
  assert(memcmp(got, frame, sizeof(frame)) == 0);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 2. Repeated EINTR does not reset the shared deadline on a silent peer.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  g_alarms = 0;
  int64_t t0 = mac_input_monotonic_us();
  set_alarm_every_ms(10);
  uint8_t b[2];
  errno = 0;
  bool ok = mac_input_recv_all(sv[0], b, sizeof(b), mac_input_deadline_us(200));
  stop_alarm();
  int64_t elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(elapsed_ms >= 150 && elapsed_ms < 1000);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 3. Expired deadline fails immediately without installing a zero (infinite) timeout.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  errno = 0;
  assert(!mac_input_recv_all(sv[0], b, sizeof(b), mac_input_monotonic_us() - 1000));
  assert(errno == ETIMEDOUT);
  close(sv[0]);
  close(sv[1]);

  // 4. EOF returns false cleanly.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  close(sv[1]);
  assert(!mac_input_recv_all(sv[0], b, sizeof(b), mac_input_deadline_us(500)));
  close(sv[0]);

  // 5. Successful short reads recompute remaining timeout instead of extending the deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  const uint8_t one_byte[] = {0x42};
  struct SenderArgs trickle = {sv[1], one_byte, sizeof(one_byte)};
  t0 = mac_input_monotonic_us();
  assert(pthread_create(&th, NULL, trickle_then_stall_sender, &trickle) == 0);
  errno = 0;
  ok = mac_input_recv_all(sv[0], b, sizeof(b), mac_input_deadline_us(260));
  elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(pthread_join(th, NULL) == 0);
  assert(!ok);
  assert(b[0] == 0x42);
  assert(elapsed_ms >= 220 && elapsed_ms < 350);
  close(sv[0]);
  close(sv[1]);

  puts("mac_input_io: ok");
  return 0;
}
"""


class MacInputIOTest(unittest.TestCase):
    def test_recv_all_eintr_and_deadline(self) -> None:
        cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc")
        self.assertIsNotNone(cc, "C compiler required")
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test.c"
            exe = Path(td) / "test"
            src.write_text(TEST_C, encoding="utf-8")
            comp = subprocess.run(
                [cc, "-Wall", "-Wextra", "-Werror", "-pthread", f"-I{HEADER_DIR}", str(src), "-o", str(exe)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("mac_input_io: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
