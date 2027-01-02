# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify stop_worker() retries EINTR and keeps its 3 s grace window under signals."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PROXY_C = REPO / "guest/daemon/Native/vphoned_proxy.c"

HARNESS = r"""
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_alarms = 0;

static void on_alarm(int sig) {
    (void)sig;
    g_alarms++;
}

static volatile sig_atomic_t g_child_term = 0;
static void child_term(int sig) {
    (void)sig;
    g_child_term = 1;
}

// __STOP_WORKER__

static long elapsed_ms(struct timespec a, struct timespec b) {
    return (long)((b.tv_sec - a.tv_sec) * 1000L + (b.tv_nsec - a.tv_nsec) / 1000000L);
}

int run_case(int ignore_term) {
    struct sigaction sa;
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Deliberately omit SA_RESTART so waitpid/nanosleep receive EINTR.
    if (sigaction(SIGALRM, &sa, NULL) != 0) return 2;

    sigset_t term_mask, old_mask;
    sigemptyset(&term_mask);
    sigaddset(&term_mask, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &term_mask, &old_mask) != 0) return 2;

    int fds[2];
    int ready[2];
    int done[2];
    if (pipe(fds) != 0 || pipe(ready) != 0 || pipe(done) != 0) {
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        return 2;
    }

    pid_t pid = fork();
    if (pid < 0) {
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        return 2;
    }
    if (pid == 0) {
        close(fds[1]);
        close(ready[0]);
        close(done[0]);
        g_child_term = 0;
        struct sigaction csa;
        csa.sa_handler = ignore_term ? SIG_IGN : child_term;
        sigemptyset(&csa.sa_mask);
        csa.sa_flags = 0;
        if (sigaction(SIGTERM, &csa, NULL) != 0) _exit(2);
        char r = 'R';
        if (write(ready[1], &r, 1) != 1) _exit(3);
        close(ready[1]);
        if (ignore_term) {
            sigset_t wait_mask = old_mask;
            sigdelset(&wait_mask, SIGTERM);
            for (;;) sigsuspend(&wait_mask);
        }
        // Wait atomically with SIGTERM blocked until checked so it cannot be lost.
        sigset_t wait_mask = old_mask;
        sigdelset(&wait_mask, SIGTERM);
        while (!g_child_term) sigsuspend(&wait_mask);
        struct timespec rem = {.tv_sec = 1, .tv_nsec = 200000000};
        while (nanosleep(&rem, &rem) < 0 && errno == EINTR) {}
        char ok = 'K';
        (void)write(done[1], &ok, 1);
        close(done[1]);
        _exit(0);
    }
    sigprocmask(SIG_SETMASK, &old_mask, NULL);
    close(fds[0]);
    close(ready[1]);
    close(done[1]);

    char rb = 0;
    while (read(ready[0], &rb, 1) < 0 && errno == EINTR) {}
    close(ready[0]);
    if (rb != 'R') {
        fprintf(stderr, "FAIL: child did not signal ready\n");
        return 2;
    }

    g_alarms = 0;
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 20000; // 20 ms -> cuts 30 unretried 100 ms sleeps to ~0.6 s.
    it.it_value = it.it_interval;
    if (setitimer(ITIMER_REAL, &it, NULL) != 0) return 2;

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    stop_worker(pid, fds[1]);
    clock_gettime(CLOCK_MONOTONIC, &end);

    struct itimerval off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &off, NULL);

    long ms = elapsed_ms(start, end);
    char db = 0;
    ssize_t dn;
    do {
        dn = read(done[0], &db, 1);
    } while (dn < 0 && errno == EINTR);
    close(done[0]);

    if (waitpid(pid, NULL, WNOHANG) != -1 || errno != ECHILD) {
        fprintf(stderr, "FAIL: child %d was not reaped\n", (int)pid);
        return 1;
    }
    if (ignore_term) {
        if (dn == 1 && db == 'K') {
            fprintf(stderr, "FAIL: ignored child unexpectedly exited gracefully\n");
            return 1;
        }
        if (ms < 2800 || ms > 4500) {
            fprintf(stderr, "FAIL: unexpected escalation elapsed %ld ms (alarms=%d)\n",
                    ms, (int)g_alarms);
            return 1;
        }
        printf("stop_worker_escalate_ok ms=%ld alarms=%d\n", ms, (int)g_alarms);
        return 0;
    }
    if (dn != 1 || db != 'K') {
        fprintf(stderr, "FAIL: stop_worker killed child before graceful exit (%ld ms, alarms=%d)\n",
                ms, (int)g_alarms);
        return 1;
    }
    if (ms < 1000 || ms > 2800) {
        fprintf(stderr, "FAIL: unexpected grace elapsed %ld ms (alarms=%d)\n", ms, (int)g_alarms);
        return 1;
    }
    printf("stop_worker_grace_ok ms=%ld alarms=%d\n", ms, (int)g_alarms);
    return 0;
}

int main(void) {
    if (run_case(0) != 0) return 1;
    if (run_case(1) != 0) return 1;
    return 0;
}
"""


def extract_stop_worker(source: str) -> str:
    match = re.search(r"static void stop_worker\([^)]*\)\s*\{", source)
    if not match:
        raise AssertionError("Could not find stop_worker() in vphoned_proxy.c")
    brace = source.index("{", match.start())
    depth = 0
    for idx in range(brace, len(source)):
        if source[idx] == "{":
            depth += 1
        elif source[idx] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : idx + 1]
    raise AssertionError("Unbalanced braces in stop_worker()")


class VphonedProxyStopTest(unittest.TestCase):
    def test_stop_worker_survives_eintr(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("requires clang or gcc")
        func_src = extract_stop_worker(PROXY_C.read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "probe.c"
            exe = root / "probe"
            src.write_text(HARNESS.replace("// __STOP_WORKER__", func_src), encoding="utf-8")
            subprocess.run(
                [cc, "-Wall", "-Wextra", "-Werror", "-O2", str(src), "-o", str(exe)],
                check=True,
                capture_output=True,
                text=True,
            )
            proc = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            self.assertIn("stop_worker_grace_ok", proc.stdout)


if __name__ == "__main__":
    unittest.main()
