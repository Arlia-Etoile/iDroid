// SPDX-License-Identifier: GPL-3.0-or-later

// storagekitd repeatedly asks for the IOKit main port when enumerating disks.
// Keep the first right live to distinguish reuse from recycling after release.
#include "abi.h"
#include <mach/mach.h>

static mach_port_urefs_t refs(mach_port_t port) {
  mach_port_urefs_t count = 0;
  mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &count);
  return count;
}

int main(void) {
  host_t host = mach_host_self();
  mach_port_t first = MACH_PORT_NULL;
  kern_return_t kr = host_get_io_main(host, &first);
  REC("main port", "%d valid %d", kr, MACH_PORT_VALID(first));
  mach_port_urefs_t start = refs(first);
  mach_port_t next = MACH_PORT_NULL;
  kr = host_get_io_main(host, &next);
  REC("repeat", "%d same %d refs %+d", kr, first == next, (int)refs(first) - (int)start);
  if (MACH_PORT_VALID(next)) mach_port_deallocate(mach_task_self(), next);
  REC("after releases", "refs %+d", (int)refs(first) - (int)start);
  if (MACH_PORT_VALID(first)) mach_port_deallocate(mach_task_self(), first);
  mach_port_deallocate(mach_task_self(), host);
  ABI_END();
  return 0;
}
