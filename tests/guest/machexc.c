// SPDX-License-Identifier: GPL-3.0-or-later

// Mach exception handlers: a fault sends a message to the thread's handler, then the task's, waits
// for the reply and goes on with the state it carries (JavaScriptCore turns a WebAssembly access
// out of bounds into a RuntimeError this way). What no handler takes becomes the signal.
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CODES 0x80000000u
enum { DEF = 1, STATE = 2, STATE_ID = 3, ID_PROT = 4, STATE_ID_PROT = 5 };
enum { UNIFIED = 1, STATE64 = 6 };  // ARM_THREAD_STATE, ARM_THREAD_STATE64
enum { FIX, SKIP, SKIP_THEN_FIX, REFUSE, DROP, NEVER };  // what a handler does

struct state64 { uint64_t x[29], fp, lr, sp, pc; uint32_t cpsr, flags; };
struct handler {
  mach_port_t port;
  int act;
  volatile int calls;
  volatile int32_t id, exc, thread_ok, task_ok, get_state;
  volatile int64_t code[2];
  volatile uint64_t pc;
};
static struct handler g_thread_h, g_task_h;
static char* g_page;
static mach_port_t g_faulter;
static volatile int g_signals, g_signal, g_usr;
static int g_bad;

static void check(int ok, const char* what) {
  printf("%s: %s\n", ok ? "ok" : "FAILED", what);
  if (!ok) ++g_bad;
}

// A load that a handler can step over: the instruction faults with the address in x0, and the
// value is in x0 after it.
uint64_t load_at(uint64_t addr);
uint64_t brk_at(uint64_t x);
uint64_t udf_at(uint64_t x);
__asm__(".text\n.p2align 2\n"
        ".globl _load_at\n_load_at:\n ldr x0, [x0]\n ret\n"
        ".globl _brk_at\n_brk_at:\n brk #7\n ret\n"
        ".globl _udf_at\n_udf_at:\n .long 0x0000dead\n ret\n");

static void* serve(void* arg) {
  struct handler* h = arg;
  for (;;) {
    union { mach_msg_header_t h; uint32_t w[512]; } rq, rp;
    if (mach_msg(&rq.h, MACH_RCV_MSG, 0, sizeof rq, h->port, 0, 0)) return NULL;
    const uint32_t* w = rq.w + 6;
    const int id = rq.h.msgh_id, wide = id >= 2405;
    const int base = id == 2410 ? STATE_ID_PROT : id == 2408 ? ID_PROT : id - (wide ? 2404 : 2400);
    mach_port_t names[2] = {0, 0};
    if (rq.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) {
      uint32_t n = *w++;
      for (uint32_t i = 0; i < n; ++i, w += 3) if (i < 2) names[i] = w[0];
    }
    w += 2;  // NDR
    if (base == ID_PROT || base == STATE_ID_PROT) w += 2;  // the thread's id
    h->exc = (int32_t)w[0];
    w += 2;  // the type and the number of codes
    for (int i = 0; i < 2; ++i) {
      if (wide) { int64_t c; memcpy(&c, w, 8); h->code[i] = c; w += 2; }
      else h->code[i] = (int32_t)*w++;
    }
    h->id = id;
    h->thread_ok = names[0] == g_faulter;
    h->task_ok = names[1] == mach_task_self();
    if (base == DEF) {
      struct state64 s; mach_msg_type_number_t n = 68;
      h->get_state = thread_get_state(names[0], STATE64, (thread_state_t)&s, &n);
      h->pc = s.pc;
    }
    for (int i = 0; i < 2; ++i) if (names[i]) mach_port_deallocate(mach_task_self(), names[i]);
    ++h->calls;
    if (h->act == NEVER) continue;
    if (h->act == DROP) {  // the request goes, and the reply right in it: no reply can come
      mach_port_deallocate(mach_task_self(), rq.h.msgh_remote_port);
      continue;
    }
    memset(&rp, 0, 44);
    rp.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rp.h.msgh_remote_port = rq.h.msgh_remote_port;
    rp.h.msgh_id = id + 100;
    rp.w[7] = 1;
    rp.w[8] = h->act == REFUSE ? 5 : 0;  // KERN_FAILURE
    uint32_t size = 36;
    if (h->act == FIX) mprotect(g_page, 0x4000, PROT_READ | PROT_WRITE);
    if (h->act != REFUSE && (base == STATE || base == STATE_ID || base == STATE_ID_PROT)) {
      const uint32_t n = w[1];
      memcpy(rp.w + 9, w, 8 + n * 4);
      struct state64 s;
      uint32_t* at = rp.w + 11 + (w[0] == UNIFIED ? 2 : 0);
      memcpy(&s, at, sizeof s);
      h->pc = s.pc;
      if (h->act == SKIP) { s.pc += 4; s.x[0] = 4711; }
      memcpy(at, &s, sizeof s);
      size = 44 + n * 4;
    }
    rp.h.msgh_size = size;
    mach_msg(&rp.h, MACH_SEND_MSG, size, 0, 0, 0, 0);
  }
}

static void on_signal(int sig, siginfo_t* si, void* uc) {
  (void)si; (void)uc;
  if (sig == SIGUSR1) { ++g_usr; return; }
  ++g_signals;
  g_signal = sig;
  mprotect(g_page, 0x4000, PROT_READ | PROT_WRITE);
}

static void start(struct handler* h) {
  pthread_t t;
  mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &h->port);
  mach_port_insert_right(mach_task_self(), h->port, h->port, MACH_MSG_TYPE_MAKE_SEND);
  pthread_create(&t, NULL, serve, h);
}

static void set(int thread, exception_mask_t mask, unsigned behavior, int flavor) {
  kern_return_t kr = thread ? thread_set_exception_ports(g_faulter, mask, behavior ? g_thread_h.port : 0, (int)behavior, flavor)
                            : task_set_exception_ports(mach_task_self(), mask, behavior ? g_task_h.port : 0, (int)behavior, flavor);
  if (kr) check(0, "set_exception_ports");
}

static uint64_t fault(void) {
  mprotect(g_page, 0x4000, PROT_READ | PROT_WRITE);
  *(uint64_t*)g_page = 42;
  mprotect(g_page, 0x4000, PROT_NONE);
  g_signals = g_signal = g_thread_h.calls = g_task_h.calls = 0;
  g_thread_h.get_state = g_task_h.get_state = -1;
  return load_at((uint64_t)(uintptr_t)g_page + 0);
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  g_page = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  g_faulter = mach_thread_self();
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_signal;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGBUS, &sa, NULL);
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGUSR1, &sa, NULL);
  start(&g_thread_h);
  start(&g_task_h);
  const int64_t page = (int64_t)(uintptr_t)g_page;
  const uint64_t at = (uint64_t)(uintptr_t)load_at & 0x7fffffffffull;
  struct handler* t = &g_thread_h;

  check(fault() == 42 && g_signals == 1 && g_signal == SIGBUS, "no handler: the signal");
  static const struct { unsigned behavior; int id; const char* what; } kinds[] = {
      {DEF, 2401, "default"}, {DEF | CODES, 2405, "default, 64-bit codes"},
      {STATE, 2402, "state"}, {STATE | CODES, 2406, "state, 64-bit codes"},
      {STATE_ID, 2403, "state and identity"}, {STATE_ID | CODES, 2407, "state and identity, 64-bit codes"},
      {ID_PROT | CODES, 2408, "identity protected"}, {STATE_ID_PROT | CODES, 2410, "state, identity protected"}};
  for (unsigned i = 0; i < sizeof kinds / sizeof *kinds; ++i) {
    char what[100];
    const unsigned b = kinds[i].behavior, base = b & 0xff;
    set(1, EXC_MASK_BAD_ACCESS, b, STATE64);
    t->act = FIX;
    uint64_t v = fault();
    snprintf(what, sizeof what, "%s: message %d, the memory made readable, the load goes again", kinds[i].what, kinds[i].id);
    check(v == 42 && t->calls == 1 && t->id == kinds[i].id && !g_signals, what);
    snprintf(what, sizeof what, "%s: type, codes%s", kinds[i].what, base == DEF || base == STATE_ID ? ", thread and task" : "");
    check(t->exc == EXC_BAD_ACCESS && t->code[0] == KERN_PROTECTION_FAILURE &&
              t->code[1] == (b & CODES ? page : (int64_t)(int32_t)page) &&
              ((base != DEF && base != STATE_ID) || (t->thread_ok && t->task_ok)), what);
    if (base == DEF) check(t->get_state == 0 && (t->pc & 0x7fffffffffull) == at, "default: thread_get_state of the waiting thread");
    if (base == DEF || base == ID_PROT) continue;
    for (int unified = 0; unified < 2; ++unified) {
      set(1, EXC_MASK_BAD_ACCESS, b, unified ? UNIFIED : STATE64);
      t->act = SKIP;
      v = fault();
      snprintf(what, sizeof what, "%s: goes on with the %sstate replied", kinds[i].what, unified ? "unified " : "");
      check(v == 4711 && t->calls == 1 && !g_signals && (t->pc & 0x7fffffffffull) == at, what);
    }
  }

  set(0, EXC_MASK_BAD_ACCESS, STATE | CODES, STATE64);
  g_task_h.act = SKIP;
  t->act = SKIP;
  check(fault() == 4711 && t->calls == 1 && !g_task_h.calls, "the thread's handler comes before the task's");
  t->act = REFUSE;
  check(fault() == 4711 && t->calls == 1 && g_task_h.calls == 1 && !g_signals, "the thread's refuses: the task's is asked");
  g_task_h.act = REFUSE;
  check(fault() == 42 && t->calls == 1 && g_task_h.calls == 1 && g_signals == 1, "both refuse: the signal");
  set(0, EXC_MASK_BAD_ACCESS, 0, 0);
  t->act = DROP;
  check(fault() == 42 && t->calls == 1 && g_signals == 1, "the request is destroyed unanswered: the signal");

  sigset_t m, old;
  sigemptyset(&m);
  sigaddset(&m, SIGBUS);
  t->act = SKIP;
  sigprocmask(SIG_BLOCK, &m, &old);
  check(fault() == 4711 && !g_signals, "a blocked signal does not keep the handler from being asked");
  sigprocmask(SIG_SETMASK, &old, NULL);

  set(1, EXC_MASK_BREAKPOINT | EXC_MASK_BAD_INSTRUCTION, STATE | CODES, STATE64);
  check(brk_at(1) == 4711 && t->exc == EXC_BREAKPOINT && t->code[0] == 1, "brk: EXC_BREAKPOINT");
  check(udf_at(1) == 4711 && t->exc == EXC_BAD_INSTRUCTION && t->code[0] == 1 && t->code[1] == 0xdead, "undefined instruction: EXC_BAD_INSTRUCTION");

  set(1, EXC_MASK_BAD_ACCESS, 0, 0);

  // A child has the task's handler too, and this process answers for it.
  set(0, EXC_MASK_BAD_ACCESS, STATE | CODES, STATE64);
  g_task_h.act = SKIP;
  g_task_h.calls = 0;
  int st = 0;
  pid_t p = fork();
  if (!p) _exit(load_at(8) == 4711 ? 21 : 22);
  check(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 21 && g_task_h.calls == 1, "a child's fault comes to the handler it inherited");
  set(0, EXC_MASK_BAD_ACCESS, 0, 0);

  // A process whose handler never answers can be killed, and so can one with no handler left.
  p = fork();
  if (!p) {
    g_faulter = mach_thread_self();
    memset(&g_thread_h, 0, sizeof g_thread_h);
    start(&g_thread_h);
    g_thread_h.act = NEVER;
    set(1, EXC_MASK_BAD_ACCESS, STATE | CODES, STATE64);
    fault();
    _exit(1);
  }
  if (p < 0) {
    check(0, "fork");
  } else {
    usleep(500000);
    check(waitpid(p, &st, WNOHANG) == 0, "no answer: the thread waits");
    kill(p, SIGKILL);
    check(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "and its process can be killed");
  }

  set(1, EXC_MASK_BAD_ACCESS, STATE | CODES, STATE64);
  set(0, EXC_MASK_BAD_ACCESS, STATE | CODES, STATE64);
  mach_port_mod_refs(mach_task_self(), g_thread_h.port, MACH_PORT_RIGHT_RECEIVE, -1);
  check(fault() == 4711 && g_task_h.calls == 1 && !g_signals, "the thread's handler's port is gone: the task's is asked");
  set(0, EXC_MASK_BAD_ACCESS, 0, 0);
  check(fault() == 42 && g_signals == 1, "no other handler: the signal");
  if (g_bad) printf("%d FAILED\n", g_bad);
  else printf("done\n");
  return g_bad != 0;
}
