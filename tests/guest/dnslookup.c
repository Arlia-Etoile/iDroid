// SPDX-License-Identifier: GPL-3.0-or-later

// Run as a launchd job on a booted system with idroid-dns, configd and
// mDNSResponder. No HTTP connection is made. See docs/architecture.md.
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// The iOS SDK hides the system's store API. Query configd's elected global
// state before checking libc on an IPv6-only network.
extern CFPropertyListRef store_copy(const void*, CFStringRef) __asm__("_SCDynamicStoreCopyValue");

static int ipv6_primary(void) {
  CFPropertyListRef v4 = store_copy(NULL, CFSTR("State:/Network/Service/dev.idroid.en0/IPv4"));
  CFPropertyListRef other = store_copy(NULL, CFSTR("State:/Network/Global/IPv4"));
  CFPropertyListRef v6 = store_copy(NULL, CFSTR("State:/Network/Global/IPv6"));
  CFPropertyListRef dns = store_copy(NULL, CFSTR("State:/Network/Global/DNS"));
  int ok = 0;
  // Another primary could supply the same loopback resolver and mask a broken IPv6 service.
  if (!v4 && (!other || (CFGetTypeID(other) == CFDictionaryGetTypeID() &&
                        !CFDictionaryGetValue(other, CFSTR("PrimaryService")))) &&
      v6 && CFGetTypeID(v6) == CFDictionaryGetTypeID() &&
      dns && CFGetTypeID(dns) == CFDictionaryGetTypeID()) {
    CFStringRef service = CFDictionaryGetValue(v6, CFSTR("PrimaryService"));
    CFStringRef interface = CFDictionaryGetValue(v6, CFSTR("PrimaryInterface"));
    CFArrayRef servers = CFDictionaryGetValue(dns, CFSTR("ServerAddresses"));
    ok = service && CFEqual(service, CFSTR("dev.idroid.en0")) &&
         interface && CFEqual(interface, CFSTR("en0")) &&
         servers && CFGetTypeID(servers) == CFArrayGetTypeID() && CFArrayGetCount(servers) == 1 &&
         CFEqual(CFArrayGetValueAtIndex(servers, 0), CFSTR("127.0.0.1"));
  }
  if (v4) CFRelease(v4);
  if (other) CFRelease(other);
  if (v6) CFRelease(v6);
  if (dns) CFRelease(dns);
  return ok;
}

// Check the bridge separately from the system resolver. localhost must return
// ::1, and a label that cannot be forwarded verbatim must receive FORMERR.
static int query(int fd, uint8_t middle, int rcode) {
  uint8_t request[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                       9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0, 0, 28, 0, 1};
  request[14] = middle;
  struct sockaddr_in server = {.sin_len = sizeof server, .sin_family = AF_INET, .sin_port = htons(53),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (sendto(fd, request, sizeof request, 0, (struct sockaddr*)&server, sizeof server) != sizeof request)
    return 0;
  struct pollfd ready = {.fd = fd, .events = POLLIN};
  if (poll(&ready, 1, 3000) != 1) return 0;
  uint8_t response[512];
  ssize_t n = recv(fd, response, sizeof response, 0);
  if (n < 12 || memcmp(request, response, 2) || !(response[2] & 0x80) || (response[3] & 15) != rcode ||
      response[5] != !rcode || response[6]) return 0;
  if (rcode) return n == 12 && !response[7];
  const uint8_t* answer = response + sizeof request;
  return n == (ssize_t)sizeof request + 28 && response[7] == 1 && answer[3] == 28 && answer[11] == 16 &&
         !memcmp(answer + 12, &in6addr_loopback, 16);
}

int main(int argc, char** argv) {
  const char* name = argc > 1 ? argv[1] : "example.com.";
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc > 2) sleep((unsigned)atoi(argv[2]));  // allow configd to start after boot
  // Start with libc before any direct query can start the DNS daemon.
  int strict = argc > 3 && !strcmp(argv[3], "6-only");
  if (strict && (strchr(name, ':') || !ipv6_primary())) {
    puts("expected a hostname and en0 as IPv6 primary with only the local DNS bridge\nFAILED");
    return 1;
  }
  int family = strict || (argc > 3 && !strcmp(argv[3], "6")) ? AF_INET6 : AF_INET;
  struct addrinfo hints = {.ai_family = family, .ai_socktype = SOCK_STREAM}, *list = NULL;
  int err = getaddrinfo(name, NULL, &hints, &list);
  if (err || !list) {
    printf("getaddrinfo(%s): %s\nFAILED\n", name, gai_strerror(err));
    return 1;
  }
  char ip[INET6_ADDRSTRLEN];
  int ok = list->ai_family == family && list->ai_addr;
  if (ok && family == AF_INET6) {
    const struct in6_addr* addr = &((struct sockaddr_in6*)list->ai_addr)->sin6_addr;
    ok = !IN6_IS_ADDR_UNSPECIFIED(addr) && inet_ntop(family, addr, ip, sizeof ip);
    if (strict && (IN6_IS_ADDR_LOOPBACK(addr) || IN6_IS_ADDR_LINKLOCAL(addr) || IN6_IS_ADDR_V4MAPPED(addr)))
      ok = 0;
  } else if (ok) {
    const struct in_addr* addr = &((struct sockaddr_in*)list->ai_addr)->sin_addr;
    ok = addr->s_addr && inet_ntop(family, addr, ip, sizeof ip);
  }
  if (ok) printf("getaddrinfo(%s): %s\n", name, ip);
  freeaddrinfo(list);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  ok = ok && fd >= 0 && query(fd, 'o', 0) && query(fd, '.', 1) && query(fd, 0, 1) &&
       query(fd, '"', 1) && query(fd, '\\', 1) && query(fd, ' ', 1);
  if (fd >= 0) close(fd);
  puts(ok ? "done" : "FAILED");
  return !ok;
}
