// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight corpse crash data (XNU KCDATA_BUFFER_BEGIN_BTINFO, Darwin SDK
// <kern/kcdata.h>) delivered to host exception handlers registered with
// MACH_EXCEPTION_BACKTRACE_PREFERRED (e.g. com.apple.ReportCrash).
#pragma once
#include <cstdint>

namespace idroid::kcdata {

struct CrashInfo {
  int32_t darwin_sig = 0;
  int32_t exc_type = 10;  // EXC_CRASH
  int64_t code0 = 0;
  int64_t code1 = 0;
  uint64_t fault_addr = 0;
  uint64_t x[29] = {};
  uint64_t fp = 0;
  uint64_t lr = 0;
  uint64_t sp = 0;
  uint64_t pc = 0;
  uint32_t cpsr = 0;
  uint64_t thread_id = 0;
  const char* thread_name = nullptr;
};

// Allocates the shared kcdata slot table in shm (called once in PID 1 before fork).
void init();

// Stores an immutable kcdata buffer in a shared slot; returns 1-based slot handle (0 on failure).
uint64_t create(const uint8_t* data, uint32_t size);

// Maps slot's kcdata bytes read-write into the calling task (MIG task_map_kcdata_object_64;
// ReportCrashService writes into the mapped buffer while parsing).
// Returns a Mach kern_return_t.
int map_into_self(uint64_t slot, uint64_t* addr_out, uint64_t* size_out);

// Releases the shared slot when the last send right to its IKOT_KCDATA port is dropped.
void port_gone(uint64_t slot);

// Builds a KCDATA_BUFFER_BEGIN_BTINFO lightweight corpse for the current crashing process
// and delivers mach_exception_raise_backtrace to host_exc[EXC_CORPSE_NOTIFY] if registered.
// Safe to call from a fatal signal handler (no heap allocation).
bool report_crash(const CrashInfo& info);

}  // namespace idroid::kcdata
