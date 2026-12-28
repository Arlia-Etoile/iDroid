// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the exception state a guest's fault handler finds in its context
// (deliver_guest_signal_frame, kernel/signals.cpp): for a memory fault the address (__far) and
// the syndrome (__esr: its class, and in bit 6 whether it was a write), as XNU fills them in;
// nothing for a signal somebody sent. The faults are real ones of this host. The guest's
// handler is never entered: the test looks at the frame made for it.
//   scripts/test-host.sh
#include "../../kernel/signals.cpp"

#include <sys/mman.h>
#include <sys/syscall.h>

#include <cstdarg>

extern "C" void idroid_signal_entry(int, siginfo_t*, void*) {}  // entry.S's: the test has its own handler

namespace idroid {
// What the frame's code needs of the rest of ikernel.
uint32_t g_log_mask = 0;
char g_exe_path[1024] = "faultstatetest";
void logf(const char*, ...) {}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
static uint64_t g_unmapped;  // stands for an address the guest has nothing at
namespace vm {
bool fault_is_protection(int si_code, uint64_t addr) { return si_code > 0 && addr != g_unmapped; }
}  // namespace vm
namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) { return memcpy(dst, reinterpret_cast<void*>(src), n); }
bool copy_out(uint64_t dst, const void* src, size_t n) { return memcpy(reinterpret_cast<void*>(dst), src, n); }
[[noreturn]] void guest_crashed(int sig) { fatal("the frame was refused: %d\n", sig); }
}  // namespace trap
namespace shm {
bool wait_raw(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
}  // namespace shm
namespace ipc {
bool exception_has_handler(uint64_t, uint32_t) { return false; }
bool exception_raise(uint64_t, uint64_t, uint32_t, const int64_t[2], uint32_t[kThreadState64Words]) {
  return false;
}
void kobject_destroy_key(uint64_t) {}
}  // namespace ipc
namespace proc {
int32_t guest_pid_of_signal_safe(int32_t) { return 77; }
int linux_signal_to_darwin(int s) { return s == SIGBUS ? 10 : s; }
int darwin_signal_to_linux(int s) { return s == 10 ? SIGBUS : s; }
void stay_if_ending() {}
void reap_auto_reaped_children() {}
bool take_child_exited() { return false; }
}  // namespace proc
}  // namespace idroid

using namespace idroid;

static int g_failures;
static void expect(const char* what, const char* field, uint64_t got, uint64_t want) {
  if (got == want) return;
  printf("FAIL %s: %s %#llx, not %#llx\n", what, field, static_cast<unsigned long long>(got),
         static_cast<unsigned long long>(want));
  ++g_failures;
}

// The exception state at the start of Darwin's mcontext64 (<mach/arm/_structs.h>).
struct ExceptionState {
  uint64_t far;
  uint32_t esr, exception;
};
static struct {
  int count, signal;
  ExceptionState es;
} g_seen;

static bool deliver(int sig, siginfo_t* si, ucontext_t* uc) {
  if (!deliver_guest_fault(sig, si, uc)) return false;
  // The handler's arguments: x2 the signal, x4 its ucontext, whose uc_mcontext is at 48.
  uint64_t mc;
  memcpy(&mc, reinterpret_cast<void*>(uc->uc_mcontext.regs[4] + 48), sizeof mc);
  g_seen.signal = static_cast<int>(uc->uc_mcontext.regs[2]);
  memcpy(&g_seen.es, reinterpret_cast<void*>(mc), sizeof g_seen.es);
  ++g_seen.count;
  ThreadHost* th = self_thread();  // as sigreturn does
  th->guest_sigmask = 0;
  th->on_altstack = 0;
  return true;
}

static uint64_t g_page;
static void on_fault(int sig, siginfo_t* si, void* context) {
  auto* uc = static_cast<ucontext_t*>(context);
  mcontext_t& m = uc->uc_mcontext;
  const uint64_t pc = m.pc, sp = m.sp, pstate = m.pstate;
  uint64_t regs[31];
  memcpy(regs, m.regs, sizeof regs);
  const sigset_t mask = uc->uc_sigmask;
  if (g_seen.count || !deliver(sig, si, uc)) _exit(1);
  memcpy(m.regs, regs, sizeof regs);
  m.sp = sp, m.pstate = pstate;
  uc->uc_sigmask = mask;
  if (si->si_code <= 0) m.pc = pc;             // sent: goes on where it was
  else if (pc - g_page < 0x4000) m.pc = regs[30];  // a call into the page: back to the caller
  else m.pc = pc + 4;                          // a load or a store: over it
}

constexpr uint32_t kFetch = 0x20, kData = 0x24;  // exception classes: an abort from user mode
static void check(const char* what, int signal, uint64_t far, uint32_t ec, bool write) {
  expect(what, "deliveries", g_seen.count, 1);
  expect(what, "signal", g_seen.signal, signal);
  expect(what, "far", g_seen.es.far, far);
  expect(what, "the class in esr", g_seen.es.esr >> 26, ec);
  if (ec != kFetch) expect(what, "the write bit in esr", g_seen.es.esr >> 6 & 1, write);
  if (!ec) expect(what, "esr", g_seen.es.esr, 0);
  expect(what, "exception", g_seen.es.exception, 0);
  g_seen = {};
}

static void store(uint64_t at) { asm volatile("str wzr, [%0]" ::"r"(at) : "memory"); }
static void load(uint64_t at) { asm volatile("ldr w9, [%0]" ::"r"(at) : "x9", "memory"); }

// Contexts put together by hand: the syndrome behind other records, none, and damaged lists.
static void check_records() {
  static ucontext_t uc;
  siginfo_t si{};
  si.si_code = SEGV_ACCERR;
  si.si_addr = reinterpret_cast<void*>(g_page + 8);
  auto run = [&](const char* what, uint32_t ec, bool write) {
    uc.uc_mcontext.pc = g_page;
    if (!deliver(SIGSEGV, &si, &uc)) expect(what, "delivered", 0, 1);
    check(what, 10, g_page + 8, ec, write);
  };
  auto put = [&](size_t at, uint32_t magic, uint32_t size) {
    _aarch64_ctx head{magic, size};
    memcpy(uc.uc_mcontext.__reserved + at, &head, sizeof head);
  };
  auto put_esr = [&](size_t at) {
    esr_context esr{{ESR_MAGIC, sizeof(esr_context)}, 0x9200004f};
    memcpy(uc.uc_mcontext.__reserved + at, &esr, sizeof esr);
  };
  constexpr size_t kFp = sizeof(fpsimd_context), kEnd = sizeof uc.uc_mcontext.__reserved;
  put(0, FPSIMD_MAGIC, kFp), put(kFp, 0x53564501 /* sve_context */, 512), put_esr(kFp + 512);
  run("a syndrome behind fpsimd and sve", kData, true);
  put(kFp, 0, 0);
  run("no syndrome (an old host)", 0, false);
  put(kFp, 0x1234, 0);
  run("a record without a size", 0, false);
  put(kFp, 0x1234, 1u << 30);
  run("a record beyond the end", 0, false);
  put(kFp, 0x1234, static_cast<uint32_t>(kEnd - kFp - 16)), put_esr(kEnd - 16);
  run("a syndrome at the very end", kData, true);
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  // One page to fault on, and the handler's stack: both where a guest's memory is.
  constexpr uint64_t kBase = 0x200000000ull, kPage = 0x4000, kStack = 0x20000;
  void* at = mmap(reinterpret_cast<void*>(kBase), kPage + kStack, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (at == MAP_FAILED) return perror("mmap"), 1;
  g_page = kBase;
  auto protect = [](int prot) {
    if (mprotect(reinterpret_cast<void*>(g_page), kPage, prot)) perror("mprotect"), exit(1);
  };
  ThreadHost* th = thread_prepare();
  th->altstack_sp = kBase + kPage, th->altstack_size = kStack, th->altstack_flags = 0;
  // struct __sigaction: handler, trampoline, mask, flags (SA_ONSTACK | SA_SIGINFO).
  struct { uint64_t handler, tramp; uint32_t mask, flags; } action{kBase, kBase, 0, 0x41};
  struct sigaction sa{};
  sa.sa_sigaction = on_fault;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  for (int sig : {SIGSEGV, SIGBUS}) {
    expect("sigaction", "error", guest_sigaction(proc::linux_signal_to_darwin(sig), reinterpret_cast<uint64_t>(&action), 0), 0);
    sigaction(sig, &sa, nullptr);
  }

  protect(PROT_READ);
  store(g_page + 24);
  check("a write to a read-only page", 10, g_page + 24, kData, true);
  protect(PROT_NONE);
  store(g_page + 40);
  check("a write to a page without access", 10, g_page + 40, kData, true);
  load(g_page + 56);
  check("a read of a page without access", 10, g_page + 56, kData, false);
  reinterpret_cast<void (*)()>(g_page + 64)();
  check("a call into a page without access", 10, g_page + 64, kFetch, false);
  g_unmapped = g_page + 72;
  store(g_unmapped);
  check("a write to an unmapped address", 11, g_unmapped, kData, true);
  g_unmapped = 0;
  // Sent, after faults of this thread: the host still has the last one's syndrome.
  syscall(SYS_tgkill, getpid(), gettid(), SIGSEGV);
  check("a SIGSEGV somebody sent", 11, 0, 0, false);
  check_records();

  if (g_failures) return 1;
  puts("done");
  return 0;
}
