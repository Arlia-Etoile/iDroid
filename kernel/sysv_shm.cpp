// SPDX-License-Identifier: GPL-3.0-or-later
// System V shared memory segments live in the guest arena and boot shm dir; never use the host IPC namespace.
// ABI numbers and wire layouts: Darwin bsd/sys/{ipc,shm,errno}.h (64-bit UNIX03).
#include "sysv_shm.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <new>

#include "darwin.h"
#include "lock.h"
#include "memobj.h"
#include "open_guard.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "vm.h"

namespace idroid::sysv_shm {
namespace {
namespace d = darwin;
using trap::Sys;

constexpr int kSegs = 128;
constexpr int kAttaches = 2048;
constexpr uint64_t kMaxSize = 256ull << 20;
constexpr int kCreate = 01000;
constexpr int kExclusive = 02000;
constexpr int kShmRdonly = 010000;
constexpr int kShmRnd = 020000;
constexpr uint16_t kMaxNattch = 0xffffu;
enum Command { Remove = 0, Set = 1, Stat = 2 };

#pragma pack(push, 4)
struct Info {
  uint32_t uid, gid, creator, group;
  uint16_t mode, seq;
  int32_t key;
  uint64_t segsz;
  int32_t lpid, cpid;
  uint16_t nattch, pad;
  int64_t atime, dtime, ctime;
  uint64_t internal;
};
#pragma pack(pop)
static_assert(sizeof(Info) == 76 &&
              offsetof(Info, segsz) == 24 &&
              offsetof(Info, lpid) == 32 &&
              offsetof(Info, cpid) == 36 &&
              offsetof(Info, nattch) == 40 &&
              offsetof(Info, atime) == 44 &&
              offsetof(Info, dtime) == 52 &&
              offsetof(Info, ctime) == 60 &&
              offsetof(Info, internal) == 68);

struct Seg {
  Info info;
  uint64_t map_len;
  bool active;
  bool removed;
};

struct Attachment {
  int32_t pid;
  int32_t id;
  uint64_t addr;
  uint64_t map_len;
};

struct Table {
  shm::Lock lock;
  Seg segs[kSegs];
  Attachment attaches[kAttaches];
};
Table* table;
// Process-local lock serializing attach/detach with fork inheritance (lock order:
// g_local_lock -> table->lock -> trap::g_open_lock -> vm).
Lock g_local_lock;

int slot_of(const Seg& s) {
  return static_cast<int>(&s - table->segs);
}

int identifier(const Seg& s) {
  return (static_cast<int>(s.info.seq) << 16) | slot_of(s);
}

Seg* lookup_slot(int id) {
  int slot = id & 0xffff;
  if (id < 0 || slot >= kSegs) return nullptr;
  Seg& s = table->segs[slot];
  return s.active && id == identifier(s) ? &s : nullptr;
}

Seg* lookup_active(int id) {
  Seg* s = lookup_slot(id);
  return s && !s->removed ? s : nullptr;
}

bool permitted(const Info& i, const proc::Cred& c, int mask) {
  if (!c.euid) return true;
  const bool is_owner = c.euid == i.uid || c.euid == i.creator;
  const bool is_group =
      !is_owner && (proc::in_group(c, i.gid, c.egid) || proc::in_group(c, i.group, c.egid));
  int shift = is_owner ? 6 : is_group ? 3 : 0;
  return ((i.mode >> shift) & mask) == mask;
}

bool backing_path(int slot, uint16_t seq, char* out, size_t cap) {
  int n = snprintf(out, cap, "%s/sysv-shm-%d-%u", path::shm_dir(), slot, static_cast<unsigned>(seq));
  return n > 0 && static_cast<size_t>(n) < cap;
}

void clear_seg(Seg& s) {
  uint16_t seq = s.info.seq;
  s = {};
  s.info.seq = seq;
}

void release_locked(int32_t pid) {
  int64_t now = 0;
  for (auto& att : table->attaches) {
    if (att.pid != pid) continue;
    if (auto* s = lookup_slot(att.id)) {
      if (s->info.nattch) --s->info.nattch;
      if (att.addr) {
        if (!now) now = time(nullptr);
        s->info.dtime = now;
      }
      if (s->removed && s->info.nattch == 0) clear_seg(*s);
    }
    att = {};
  }
}

}  // namespace

void init() { table = shm::make<Table>(); }

void before_fork() { g_local_lock.lock(); }

void after_fork(bool child) {
  if (child) new (&g_local_lock) Lock();
  else g_local_lock.unlock();
}

void reset_after_fork() { new (&g_local_lock) Lock(); }

bool inherit_locked(int32_t parent_pid, int32_t child_pid) {
  if (!table || parent_pid <= 0 || child_pid <= 0) return true;
  shm::Hold h(table->lock);
  for (int i = 0; i < kAttaches; ++i) {
    const Attachment att = table->attaches[i];
    if (att.pid != parent_pid || !att.addr) continue;
    Seg* s = lookup_slot(att.id);
    if (!s || s->info.nattch == kMaxNattch) {
      release_locked(child_pid);
      return false;
    }
    int free_idx = -1;
    for (int j = 0; j < kAttaches; ++j) {
      if (!table->attaches[j].pid) {
        free_idx = j;
        break;
      }
    }
    if (free_idx < 0) {
      release_locked(child_pid);
      return false;
    }
    table->attaches[free_idx] = {child_pid, att.id, att.addr, att.map_len};
    ++s->info.nattch;
  }
  return true;
}

bool inherit(int32_t parent_pid, int32_t child_pid) {
  Hold local(g_local_lock);
  return inherit_locked(parent_pid, child_pid);
}

void release(int32_t pid) {
  if (!table || pid <= 0) return;
  shm::Hold h(table->lock);
  release_locked(pid);
}

Sys get(int32_t key, uint64_t size, int flags) {
  const proc::Cred& cred = proc::cred();
  const int32_t pid = proc::self_pid();
  shm::Hold h(table->lock);
  if (proc::ending()) return Sys::fail(d::EINTR_);
  Seg* empty = nullptr;
  for (auto& s : table->segs) {
    if (!s.active) {
      if (!empty) empty = &s;
      continue;
    }
    if (s.removed || !key || s.info.key != key) continue;
    if (!permitted(s.info, cred, (flags >> 6) & 6)) return Sys::fail(d::EACCES_);
    if (size > s.info.segsz) return Sys::fail(d::EINVAL_);
    if ((flags & kCreate) && (flags & kExclusive)) return Sys::fail(d::EEXIST_);
    return Sys::ok(identifier(s));
  }
  if (key && !(flags & kCreate)) return Sys::fail(d::ENOENT_);
  if (size == 0 || size > kMaxSize) return Sys::fail(d::EINVAL_);
  uint64_t map_len = vm::round_up(size);
  if (map_len < size) return Sys::fail(d::EINVAL_);
  if (!empty) return Sys::fail(d::ENOSPC_);

  uint16_t seq = static_cast<uint16_t>((empty->info.seq + 1) & 0x7fffu);
  if (!seq) seq = 1;
  char hp[path::kMax];
  if (!backing_path(slot_of(*empty), seq, hp, sizeof hp)) return Sys::fail(d::ENAMETOOLONG_);
  {
    Hold open_guard(trap::g_open_lock);
    if (mkdir(path::shm_dir(), 0700) == 0) {
      if (chmod(path::shm_dir(), 0700) != 0) return Sys::fail(d::err(errno));
    } else if (errno != EEXIST) {
      return Sys::fail(d::err(errno));
    }
    int fd = open(hp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 && errno == EEXIST) {
      unlink(hp);
      fd = open(hp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    }
    if (fd < 0) return Sys::fail(d::err(errno));
    // Guest umask applies to the host process; ensure backing files stay owner-rw
    // regardless of umask so shmflg governs SysV access checks.
    if (fchmod(fd, 0600) != 0 || ftruncate(fd, static_cast<off_t>(map_len)) != 0) {
      int e = errno;
      close(fd);
      unlink(hp);
      return Sys::fail(d::err(e));
    }
    close(fd);
  }

  empty->active = true;
  empty->removed = false;
  empty->map_len = map_len;
  auto& i = empty->info;
  i = {};
  i.seq = seq;
  i.uid = i.creator = cred.euid;
  i.gid = i.group = cred.egid;
  i.key = key;
  i.mode = static_cast<uint16_t>(flags & 0777);
  i.segsz = size;
  i.cpid = pid;
  i.ctime = time(nullptr);
  return Sys::ok(identifier(*empty));
}

Sys attach(int id, uint64_t shmaddr, int flags) {
  const proc::Cred& cred = proc::cred();
  const int32_t pid = proc::self_pid();
  const bool rdonly = (flags & kShmRdonly) != 0;
  const bool rnd = (flags & kShmRnd) != 0;
  const int prot = rdonly ? PROT_READ : (PROT_READ | PROT_WRITE);

  Hold local(g_local_lock);
  int fd = -1;
  uint64_t map_len = 0;
  Attachment* att = nullptr;
  Seg* seg = nullptr;
  {
    shm::Hold h(table->lock);
    if (proc::ending()) return Sys::fail(d::EINTR_);
    seg = lookup_active(id);
    if (!seg) return Sys::fail(d::EINVAL_);
    if (!permitted(seg->info, cred, rdonly ? 4 : 6)) return Sys::fail(d::EACCES_);
    if (seg->info.nattch == kMaxNattch) return Sys::fail(d::EMFILE_);
    for (auto& slot : table->attaches) {
      if (!slot.pid) {
        att = &slot;
        break;
      }
    }
    if (!att) return Sys::fail(d::EMFILE_);
    char hp[path::kMax];
    if (!backing_path(slot_of(*seg), seg->info.seq, hp, sizeof hp)) return Sys::fail(d::ENAMETOOLONG_);
    {
      Hold open_guard(trap::g_open_lock);
      fd = open(hp, (rdonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
      if (fd >= 0) trap::g_pending_opens.push_back(fd);
    }
    if (fd < 0) return Sys::fail(d::err(errno));
    map_len = seg->map_len;
    // Pin the segment while table->lock is released for vm/mmap calls.
    ++seg->info.nattch;
    *att = {pid, id, 0, map_len};
  }

  uint64_t addr = 0;
  int fail_err = 0;
  if (shmaddr == 0) {
    addr = vm::allocate(map_len);
    if (!addr) fail_err = d::ENOMEM_;
  } else {
    addr = rnd ? vm::round_down(shmaddr) : shmaddr;
    if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, map_len) ||
        !vm::claim_if_free(addr, map_len)) {
      addr = 0;
      fail_err = d::EINVAL_;
    }
  }
  if (!fail_err) {
    void* mapped = mmap(reinterpret_cast<void*>(addr), map_len, prot, MAP_SHARED | MAP_FIXED, fd, 0);
    if (mapped == MAP_FAILED) {
      fail_err = d::err(errno);
      vm::release(addr, map_len);
      addr = 0;
    } else {
      memobj::bump_maps_gen(addr, addr + map_len);
    }
  }
  {
    Hold open_guard(trap::g_open_lock);
    std::erase(trap::g_pending_opens, fd);
    close(fd);
  }

  shm::Hold h(table->lock);
  if (fail_err) {
    *att = {};
    if (seg->info.nattch) --seg->info.nattch;
    if (seg->removed && seg->info.nattch == 0) clear_seg(*seg);
    return Sys::fail(fail_err);
  }
  att->addr = addr;
  seg->info.lpid = pid;
  seg->info.atime = time(nullptr);
  return Sys::ok(addr);
}

Sys detach(uint64_t addr) {
  if (!addr) return Sys::fail(d::EINVAL_);
  const int32_t pid = proc::self_pid();
  Hold local(g_local_lock);
  uint64_t map_len = 0;
  {
    shm::Hold h(table->lock);
    if (proc::ending()) return Sys::fail(d::EINTR_);
    Attachment* found = nullptr;
    for (auto& att : table->attaches) {
      if (att.pid == pid && att.addr == addr) {
        found = &att;
        break;
      }
    }
    if (!found) return Sys::fail(d::EINVAL_);
    int id = found->id;
    map_len = found->map_len;
    *found = {};
    if (Seg* s = lookup_slot(id)) {
      if (s->info.nattch) --s->info.nattch;
      s->info.lpid = pid;
      s->info.dtime = time(nullptr);
      if (s->removed && s->info.nattch == 0) clear_seg(*s);
    }
  }
  vm::release(addr, map_len);
  return Sys::ok();
}

Sys control(int id, int command, uint64_t arg) {
  const proc::Cred& cred = proc::cred();
  shm::Hold h(table->lock);
  if (proc::ending()) return Sys::fail(d::EINTR_);
  Seg* s = lookup_active(id);
  if (!s) return Sys::fail(d::EINVAL_);
  auto& i = s->info;
  switch (command) {
    case Remove: {
      if (cred.euid && cred.euid != i.uid && cred.euid != i.creator) return Sys::fail(d::EPERM_);
      char hp[path::kMax];
      if (backing_path(slot_of(*s), i.seq, hp, sizeof hp)) unlink(hp);
      s->removed = true;
      i.key = 0;
      i.ctime = time(nullptr);
      if (i.nattch == 0) clear_seg(*s);
      return Sys::ok();
    }
    case Set: {
      if (cred.euid && cred.euid != i.uid && cred.euid != i.creator) return Sys::fail(d::EPERM_);
      Info next{};
      if (!trap::copy_in(&next, arg, sizeof next)) return Sys::fail(d::EFAULT_);
      i.uid = next.uid;
      i.gid = next.gid;
      i.mode = static_cast<uint16_t>(next.mode & 0777);
      i.ctime = time(nullptr);
      return Sys::ok();
    }
    case Stat:
      if (!permitted(i, cred, 4)) return Sys::fail(d::EACCES_);
      return trap::copy_out(arg, &i, sizeof i) ? Sys::ok() : Sys::fail(d::EFAULT_);
    default:
      return Sys::fail(d::EINVAL_);
  }
}

}  // namespace idroid::sysv_shm
