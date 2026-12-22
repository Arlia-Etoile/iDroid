// SPDX-License-Identifier: GPL-3.0-or-later

// Who runs a collection of memory entries: the collector thread, once for every process and one
// at a time, and the caller itself where there is no such thread, where it stopped, or where the
// table is full. Reuses the host test's IPC/VM stubs with the real collector.
#define main existing_memobjtest_main
#include "memobjtest.cpp"
#undef main
#include <sys/wait.h>
#include "../../kernel/memobj.cpp"

// Shared with the forked children, whose calls a collection in this process answers.
struct Scan {
  std::atomic<int> count, pid, tid;
  std::atomic<bool> hold;    // a scan waits here
  std::atomic<bool> nobody;  // it finds no process, so no mapping
  int main;
};
static Scan* scan;

static int scan_pids(int32_t* out, int) {
  scan->pid = getpid();
  scan->tid = gettid();
  scan->count.fetch_add(1);
  while (scan->hold) usleep(200);
  out[0] = scan->main;
  return scan->nobody ? 0 : 1;
}

template <typename Done>
static bool soon(Done done) {
  for (int i = 0; i < 25000; ++i) {
    if (done()) return true;
    usleep(200);
  }
  return false;
}

static bool idle() {
  shm::Hold h(memobj::g->lock);
  return memobj::g->collect_owner_pid == 0;
}
static bool in_use(int i) {
  shm::Hold h(memobj::g->lock);
  return memobj::g->entries[i].used;
}
static bool has_file(int i) {
  char p[path::kMax + 64];
  memobj::file_of(i, p, sizeof p);
  return access(p, F_OK) == 0;
}

static int make() {
  int i = -1;
  int fd = memobj::new_backing(vm::kPage, &i, false);
  if (fd < 0) fatal("make an entry");
  close(fd);
  return i;
}
// Enough entries without a port or a mapping for the next allocation to ask for a collection.
static std::vector<int> make_dead() {
  std::vector<int> all;
  while (!memobj::threshold_reached_unlocked()) {
    all.push_back(make());
    memobj::port_gone(all.back());
  }
  return all;
}
static bool all_freed(const std::vector<int>& all, int but = 0) {
  for (int i : all)
    if (i != but && (in_use(i) || has_file(i))) return false;
  return true;
}
static bool in_child(bool (*run)()) {
  fflush(nullptr);
  pid_t child = fork();
  if (child < 0) fatal("fork");
  if (child == 0) {
    shm::reset_after_fork();
    _exit(run() ? 0 : 1);
  }
  int status = 0;
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main() {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[200];
  snprintf(root, sizeof root, "%s/memobj-collect.XXXXXX", base);
  if (!mkdtemp(root)) fatal("make collector directory");
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/.ikernel-shm", root);
  scan = static_cast<Scan*>(mmap(nullptr, sizeof(Scan), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  if (scan == MAP_FAILED) fatal("map scan state");
  scan->main = getpid();
  proc::g_host_pids_hook = scan_pids;
  shm::init();
  memobj::init();

  {
    const std::vector<int> dead = make_dead();
    const int live = make();
    check(scan->count == 1 && scan->tid == gettid() && all_freed(dead, live) && idle(),
          "without a collector thread the caller collects before it goes on");
    memobj::port_gone(live);
  }

  // A collector whose process has gone is none.
  check(in_child([] {
          memobj::start_collector();
          return memobj::g->collector_pid == getpid();
        }), "a process starts the collector thread and ends");
  {
    const std::vector<int> dead = make_dead();
    const int count = scan->count;
    const int live = make();
    check(scan->count == count + 1 && scan->tid == gettid() && all_freed(dead, live),
          "with the collector's process gone the caller collects");
    memobj::port_gone(live);
  }

  memobj::start_collector();
  {
    const std::vector<int> dead = make_dead();
    const int count = scan->count;
    scan->hold = true;
    std::vector<int> live{make()};
    check(soon([&] { return scan->count == count + 1; }) && scan->pid == getpid() && scan->tid != gettid(),
          "the collector thread scans while the caller goes on with its entry");
    const uint64_t token = memobj::g->collect_token;
    for (int i = 0; i < 100; ++i) live.push_back(make());
    check(memobj::g->collect_token == token && scan->count == count + 1,
          "entries made during a scan start no other");
    check(in_child([] {
            const uint64_t before = memobj::g->collect_token;
            const int i = make();
            memobj::port_gone(i);
            return memobj::threshold_reached_unlocked() && memobj::g->collect_token == before;
          }), "nor does another process");
    scan->hold = false;
    check(soon([] { return idle(); }) && all_freed(dead), "the collector frees the entries nothing uses");
    bool kept = true;
    for (int i : live) kept &= in_use(i) && has_file(i);
    check(kept, "and none of those made meanwhile");
    for (int i : live) memobj::port_gone(i);
  }

  // The one collector answers for every process.
  soon([] { return idle(); });
  make_dead();
  {
    const int count = scan->count;
    check(in_child([] {
            memobj::port_gone(make());
            return true;
          }) && soon([&] { return scan->count == count + 1 && idle(); }) && scan->pid == getpid() &&
              scan->tid != gettid(),
          "another process hands its collection to the same thread");
  }

  // A fork while a collection has a process's maps open.
  {
    static int held;
    const memobj::HeldFile maps("/proc/self/maps", O_RDONLY);
    held = maps.fd;
    memobj::before_fork();
    fflush(nullptr);
    pid_t child = fork();
    memobj::after_fork(child == 0);
    if (child == 0) {
      const bool closed = fcntl(held, F_GETFD) < 0 && errno == EBADF;
      const memobj::HeldFile again("/proc/self/maps", O_RDONLY);
      _exit(closed && again.fd >= 0 ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check(held >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && fcntl(held, F_GETFD) >= 0,
          "a forked child closes the collection's files and its parent keeps them");
  }

  // A mapping duplicated during a scan, and the old one gone before the scan came to it.
  for (const bool overlap : {false, true}) {
    constexpr uint64_t src = 0x402000000ull, len = 4 * vm::kPage;
    int kept = -1;
    int fd = memobj::new_backing(len, &kept, false);
    if (fd < 0 || mmap(reinterpret_cast<void*>(src), len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) ==
                      MAP_FAILED)
      fatal("map a shared entry");
    close(fd);
    vm::mark(src, len, true);
    memobj::bump_maps_gen();
    *reinterpret_cast<volatile uint8_t*>(src) = 0x5a;
    memobj::port_gone(kept);
    const std::vector<int> dead = make_dead();
    const int count = scan->count;
    scan->hold = scan->nobody = true;
    const int live = make();
    if (!soon([&] { return scan->count == count + 1; })) fatal("start a scan");
    uint64_t dst = overlap ? src - vm::kPage : 0x402100000ull;
    int cur = 0, max = 0;
    const int kr = memobj::remap(&dst, len, 0, 0x4000, src, false, &cur, &max);
    if (!kr) vm::release(overlap ? dst + len : src, overlap ? vm::kPage : len);
    scan->hold = false;
    const bool done = soon([] { return idle(); });
    scan->nobody = false;
    check(!kr && done && in_use(kept) && has_file(kept) && !in_use(dead.back()) &&
              *reinterpret_cast<volatile uint8_t*>(dst) == 0x5a,
          overlap ? "an entry moved over itself during the scan is kept" : "an entry remapped during the scan is kept");
    vm::release(dst, len);
    memobj::port_gone(live);
  }

  // The collector stops for good in a scan: the next caller does without it.
  {
    const std::vector<int> dead = make_dead();
    const int count = scan->count;
    scan->hold = true;
    const int first = make();
    if (!soon([&] { return scan->count == count + 1; })) fatal("start a scan");
    const int collector = scan->tid;
    {
      shm::Hold h(memobj::g->lock);
      memobj::g->collect_progress_ns -= memobj::kCollectStallNs;
    }
    static std::atomic<bool> made;
    static std::atomic<int> second, caller;
    made = false;
    pthread_t late;
    if (pthread_create(&late, nullptr, +[](void*) -> void* {
          caller = gettid();
          second = make();
          made = true;
          return nullptr;
        }, nullptr)) fatal("start a caller");
    check(soon([&] { return scan->count == count + 2; }) && scan->tid == caller && caller != collector,
          "after a stall the caller collects itself");
    scan->hold = false;
    pthread_join(late, nullptr);
    check(made && soon([] { return idle(); }) && all_freed(dead, second) && in_use(first) && in_use(second),
          "two collections at once free each entry once and no live one");
    memobj::port_gone(first);
    memobj::port_gone(second);
    make_dead();
    const int before = scan->count;
    const int live = make();
    check(soon([&] { return scan->count == before + 1 && idle(); }) && scan->tid == collector,
          "a collector that comes back gets the next one");
    memobj::port_gone(live);
  }

  // A full table cannot wait for the collector.
  {
    make_dead();
    const int count = scan->count;
    scan->hold = true;
    std::vector<int> live{make()};
    if (!soon([&] { return scan->count == count + 1; })) fatal("start a scan");
    while (memobj::g->used.load() < memobj::kEntries - 1) {
      const int i = make();
      if (live.size() < 3000) live.push_back(i);
      else memobj::port_gone(i);
    }
    static std::atomic<int> caller;
    pthread_t late;
    if (pthread_create(&late, nullptr, +[](void*) -> void* {
          caller = gettid();
          memobj::port_gone(make());
          return nullptr;
        }, nullptr)) fatal("start a caller");
    check(soon([&] { return scan->count == count + 2; }) && scan->tid == caller,
          "with the table full the caller collects and gets its entry");
    scan->hold = false;
    pthread_join(late, nullptr);
    bool kept = true;
    for (int i : live) kept &= in_use(i);
    check(soon([] { return idle(); }) && kept, "a full table loses no live entry");
    for (int i : live) memobj::port_gone(i);
  }

  soon([] { return idle(); });
  memobj::collect_unlocked();
  check(memobj::g->used == 0 && memobj::g->dead_entries == 0 && memobj::g->dead_bytes == 0 &&
            count_mem_files(path::shm_dir()) == 0,
        "nothing is left over");
  cleanup_dir(path::g_shm_dir);
  if (rmdir(root)) fatal("remove collector directory");
  printf("memobjcollecttest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
