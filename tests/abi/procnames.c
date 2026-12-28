// SPDX-License-Identifier: GPL-3.0-or-later

// sysctlnametomib of the names that take an argument (kern.proc.*, kern.procargs2): the OID
// each has, which <sys/sysctl.h> numbers, and what sysctl answers for that OID with the
// argument appended. Go's unix.SysctlKinfoProc("kern.proc.pid", pid) reads a process so.
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

#include "abi.h"

static void oid(const char* name) {
  int mib[CTL_MAXNAME];
  size_t n = CTL_MAXNAME;
  if (sysctlnametomib(name, mib, &n) != 0) {
    REC(name, "errno %d", errno);
    return;
  }
  char text[128] = "";
  for (size_t i = 0; i < n; i++) {
    size_t at = strlen(text);
    snprintf(text + at, sizeof text - at, "%s%d", i ? "." : "", mib[i]);
  }
  REC(name, "%s", text);
}

int main(void) {
  oid("kern.proc");
  oid("kern.proc.all");
  oid("kern.proc.pid");
  oid("kern.proc.pgrp");
  oid("kern.proc.tty");
  oid("kern.proc.uid");
  oid("kern.proc.ruid");
  oid("kern.proc.lcid");
  oid("kern.procargs2");

  // The caller, found by name: its pid after the OID.
  int mib[CTL_MAXNAME + 1];
  size_t n = CTL_MAXNAME;
  struct kinfo_proc kp;
  size_t len = sizeof kp;
  memset(&kp, 0, sizeof kp);
  int r = sysctlnametomib("kern.proc.pid", mib, &n);
  if (r == 0) {
    mib[n] = getpid();
    r = sysctl(mib, (u_int)(n + 1), &kp, &len, 0, 0);
  }
  REC("kern.proc.pid of the caller", "%d errno %d", r, r ? errno : 0);
  REC("it is the caller", "%d", kp.kp_proc.p_pid == getpid());
  REC("it has a start time", "%d", kp.kp_proc.p_starttime.tv_sec > 0);

  char args[16384];
  len = sizeof args;
  n = CTL_MAXNAME;
  r = sysctlnametomib("kern.procargs2", mib, &n);
  if (r == 0) {
    mib[n] = getpid();
    r = sysctl(mib, (u_int)(n + 1), args, &len, 0, 0);
  }
  REC("kern.procargs2 of the caller", "%d errno %d", r, r ? errno : 0);
  ABI_END();
  return 0;
}
