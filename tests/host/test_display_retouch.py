# SPDX-License-Identifier: GPL-3.0-or-later
"""Compile the production pacing transitions, issuance and listener with controlled time."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]


def block(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


NATIVE = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
typedef void ASurfaceTransactionStats;
static pthread_mutex_t g_pace=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_committed=PTHREAD_COND_INITIALIZER;
static int64_t g_pace_end,g_wait_ns,g_commit_deadline,g_retouch_end;
static int g_drag,g_matched,g_retouch;
static uintptr_t g_ticket,g_pending;
static int64_t now=1000000000, waited_until, not_before_ns;
static int wait_calls, queued;
static int64_t mono_ns(void){return now;}
static int next_is_frame(int fd){(void)fd;return queued;}
static int pthread_cond_timedwait_monotonic_np(pthread_cond_t* cv,pthread_mutex_t* mutex,
                                             const struct timespec* until){
 (void)cv;(void)mutex;
 ++wait_calls;
 waited_until=(int64_t)until->tv_sec*1000000000+until->tv_nsec;
 now=waited_until;
 return ETIMEDOUT;
}
static void check(int ok,const char* why){if(!ok){fprintf(stderr,"%s\n",why);exit(1);}}
__FUNCTIONS__
__ISSUE__
static void lift(void){
 pace(0,0,0);pace(8333333,40000000,1);
 g_pending=11;g_commit_deadline=now+8333333;
 now+=1000000;pace(8333333,1250000000,0);
 check(g_pending==11 && g_matched && !g_drag,"matched lift lost its live ticket");
}
int main(void){
 // A new press must not resurrect pacing without a live, unexpired commit.
 lift();g_pending=0;press(8333333);
 check(!g_pending && !g_pace_end,"retouch with no live ticket must cancel pacing");
 lift();now=g_commit_deadline;press(8333333);
 check(!g_pending && !g_pace_end,"retouch with an expired ticket must cancel pacing");
 // Exercise the ticket issuance copied from production populate_and_apply_locked(), not a model.
 lift();int64_t deadline=g_commit_deadline;now+=2000000;press(8333333);
 check(g_pending==11 && g_commit_deadline==deadline && !g_retouch_end,
       "retouch changed the retained ticket or deadline");
 check(g_pace_end==now+3*8333333,"retouch bridge exceeded three refreshes");
 uintptr_t serial=g_ticket;
 check(!issue(),"retouch submitted a fresh commit ticket");
 check(g_pending==11 && g_commit_deadline==deadline && g_ticket==serial,
       "new frame overwrote the retained ticket or deadline");
 on_commit((void*)(uintptr_t)10,0);check(g_pending==11,"stale commit consumed the retained ticket");
 on_commit((void*)(uintptr_t)11,0);check(!g_pending,"matching commit did not release its ticket");
 check(!issue() && !g_pending && g_ticket==serial && g_commit_deadline==deadline,
       "frame after the retained callback issued a fresh ticket");
 queued=1;
 check(!superseded(0) && !g_pace_end,"completed retouch kept coalescing new frames");
 // The listener must use the original deadline and spend that wait only once.
 lift();deadline=g_commit_deadline;press(8333333);queued=0;wait_calls=0;
 check(!superseded(0) && wait_calls==1 && waited_until==deadline && !g_pending && !g_pace_end,
       "retouch listener did not consume only the original deadline");
 check(!superseded(0) && wait_calls==1,"retouch listener waited twice");
 // A slop-crossing MOVE renews the ordinary drag and permits future tickets.
 lift();deadline=g_commit_deadline;press(8333333);now+=1000000;
 pace(8333333,40000000,1);
 check(g_pending==11 && g_commit_deadline==deadline,"drag renewal replaced the live ticket");
 on_commit((void*)(uintptr_t)11,0);check(issue()!=0 && g_pending,"drag did not restore ticket issuance");
 // A timestamped frame is paced by SurfaceFlinger, without a second commit wait.
 on_commit((void*)g_pending,0);serial=g_ticket;not_before_ns=now+8333333;
 check(!issue() && !g_pending && g_ticket==serial,
       "timestamped frame issued a listener pacing ticket");
 not_before_ns=0;
 check(issue()!=0 && g_pending,"untimestamped drag lost ordinary commit pacing");
 // Original cancellation/eligibility coverage remains.
 lift();press(8333333);g_pending=12;press(8333333);check(!g_pending && !g_pace_end,"repeat press");
 lift();press(0);check(!g_pending && !g_pace_end,"disabled press");
 lift();now+=300000001;press(8333333);check(!g_pending && !g_pace_end,"old lift");
 lift();now=g_pace_end+1;press(8333333);check(!g_pending && !g_pace_end,"expired pace");
 lift();press(10000000);check(!g_pending && !g_pace_end,"mismatched rate");
 puts("retouch: one live ticket, production issuance/listener, deadline, callback, drag and cancellation: OK");
}
'''


class DisplayRetouchTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which(os.environ.get("CC", "cc")), "requires a C compiler")
    def test_real_native_pacing_transitions(self):
        source = (ROOT / "app/jni/display.c").read_text()
        methods = "\n".join(block(source, signature) for signature in (
            "static void pace_locked(", "static void pace(", "static void press(",
            "static void on_commit(", "static int superseded("))
        apply = block(source, "static void populate_and_apply_locked(")
        start = apply.index("    pthread_mutex_lock(&g_pace);")
        end = apply.index("    if (ticket) g_on_commit", start)
        issue = ("static uintptr_t issue(void) {\n"
                 " const struct { int64_t not_before_ns; } frame = {not_before_ns}, *tx = &frame;\n"
                 + apply[start:end] + "return ticket;\n}")
        native = NATIVE.replace("__FUNCTIONS__", methods).replace("__ISSUE__", issue)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "retouch.c").write_text(native)
            subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-variable", "-pthread", str(path / "retouch.c"),
                            "-o", str(path / "retouch")], check=True, timeout=30)
            subprocess.run([str(path / "retouch")], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
