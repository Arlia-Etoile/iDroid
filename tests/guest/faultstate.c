// SPDX-License-Identifier: GPL-3.0-or-later

// The exception state a fault handler finds in its context: the faulting address (__far) and
// the syndrome (__esr), whose bit 6 tells a write from a read. Emulators that watch memory by
// its protection decide by them what to do (DuckStation, Vita3K).
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

static volatile uint64_t far_, esr_;
static volatile int faults;
static char* page;

static void on_fault(int sig, siginfo_t* si, void* context) {
  (void)sig;
  (void)si;
  const ucontext_t* uc = context;
  far_ = uc->uc_mcontext->__es.__far;
  esr_ = uc->uc_mcontext->__es.__esr;
  if (++faults > 8) _exit(1);  // the protection below did not help
  mprotect(page, (size_t)getpagesize(), PROT_READ | PROT_WRITE);
}

static int check(const char* what, int prot, int offset, int write) {
  if (mprotect(page, (size_t)getpagesize(), prot) != 0) return 1;
  far_ = esr_ = 0;
  faults = 0;
  volatile char* at = page + offset;
  if (write) *at = 1;
  else (void)*at;
  // 0x24: a data abort from user mode.
  const int ok = faults == 1 && far_ == (uintptr_t)at && (esr_ >> 26) == 0x24 && ((esr_ >> 6) & 1) == (uint64_t)write;
  if (!ok)
    printf("%s: %d faults, far %#llx for %p, esr %#llx\n", what, faults, (unsigned long long)far_, (void*)at,
           (unsigned long long)esr_);
  return !ok;
}

int main(void) {
  page = mmap(NULL, (size_t)getpagesize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (page == MAP_FAILED) return 1;
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_fault;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGBUS, &sa, NULL);

  int bad = 0;
  bad |= check("write to a read-only page", PROT_READ, 24, 1);
  bad |= check("write to a page without access", PROT_NONE, 40, 1);
  bad |= check("read of a page without access", PROT_NONE, 56, 0);
  printf(bad ? "FAILED\n" : "done\n");
  return bad;
}
