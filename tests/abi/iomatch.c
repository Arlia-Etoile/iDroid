// SPDX-License-Identifier: GPL-3.0-or-later

// What IOServiceGetMatchingServices hands back where nothing matches. Clients test the
// iterator, not the call's result, to learn whether a device is there.
#include "abi.h"
#include <IOKit/IOKitLib.h>

static void look(const char* key, CFMutableDictionaryRef matching) {
  io_iterator_t it = MACH_PORT_NULL;
  kern_return_t kr = IOServiceGetMatchingServices(MACH_PORT_NULL, matching, &it);
  io_object_t first = it ? IOIteratorNext(it) : MACH_PORT_NULL;
  REC(key, "%d iterator %d object %d", kr, it != MACH_PORT_NULL, first != MACH_PORT_NULL);
  if (first) IOObjectRelease(first);
  if (it) IOObjectRelease(it);
}

int main(void) {
  look("a class with an instance", IOServiceMatching("IOPlatformExpertDevice"));
  look("no such class", IOServiceMatching("IDroidNoSuchClass"));
  look("no such name", IOServiceNameMatching("idroid-no-such-name"));
  CFMutableDictionaryRef both = IOServiceMatching("IOPlatformExpertDevice");
  CFDictionarySetValue(both, CFSTR("IONameMatch"), CFSTR("idroid-no-such-name"));
  look("the class but not the name", both);
  ABI_END();
  return 0;
}
