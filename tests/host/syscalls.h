// SPDX-License-Identifier: GPL-3.0-or-later

// For the host tests of system calls: they are made at the calls' own entry, trap::bsd, in a
// kernel started with an empty root of its own. Linked with the whole kernel but its main
// (scripts/test-host.sh link_syscall_test). For one source file a program.
#pragma once
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
// main.cpp's.
char g_exe_path[1024];
bool g_carplay = false;
}  // namespace idroid
namespace idroid::trap {
void init_status_lock();
}

using namespace idroid;
using namespace idroid::gen;  // B_*: the calls' numbers

inline int g_failures = 0;
inline void expect(const char* what, long long got, long long want) {
  if (got == want) return;
  printf("FAIL %s: %lld, not %lld\n", what, got, want);
  ++g_failures;
}

inline trap::Sys call(int n, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0, uint64_t a4 = 0,
                      uint64_t a5 = 0) {
  static thread_local ucontext_t uc;
  trap::Ctx c{&uc, nullptr};
  uint64_t a[8] = {a0, a1, a2, a3, a4, a5};
  return trap::bsd(c, n, a);
}
// What the guest sees: the result, or its errno negated.
inline long long result(trap::Sys r) { return r.err ? -r.err : static_cast<long long>(r.v0); }

// Guest memory: the calls take no other address.
inline uint64_t guest_pages(uint64_t size) {
  enum { prot_rw = 3, map_anon_private = 0x1002 };
  trap::Sys r = call(B_mmap, 0, size, prot_rw, map_anon_private, static_cast<uint64_t>(-1), 0);
  if (r.err) {
    printf("FAIL mmap: %d\n", r.err);
    exit(1);
  }
  return r.v0;
}
inline uint64_t put_text(uint64_t at, const char* text) {
  strcpy(reinterpret_cast<char*>(at), text);
  return at;
}

inline void start(const char* name) {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  static char root[512];
  snprintf(root, sizeof root, "%s/%s-XXXXXX", tmp, name);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    exit(1);
  }
  path::set_root(root);
  path::set_shm_parent(root);  // or it is beside the root, for every run the same
  shm::init();
  trap::init_status_lock();
  proc::init_first(getpid());
  memobj::init();
  vm::reserve_all();
  atexit([] {
    char command[600];
    snprintf(command, sizeof command, "rm -rf '%s'", root);
    (void)!system(command);
  });
}

// main's result.
inline int finish() {
  if (g_failures) return 1;
  puts("done");
  return 0;
}
