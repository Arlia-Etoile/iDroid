// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the persona a received voucher has for its receiver (kernel/persona.h). Not
// covered: the table's lock and the voucher itself, which msgtest replaces.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/persona.h"

using idroid::persona_for_receiver;

static int failures;
static uint8_t table[32][348];
static int n;

static void add(uint32_t id, int32_t type, uint32_t uid, uint32_t version = 2) {
  memcpy(table[n], &version, 4);
  memcpy(table[n] + 4, &id, 4);
  memcpy(table[n] + 8, &type, 4);
  memcpy(table[n++] + 344, &uid, 4);
}

static void check(uint32_t own, uint32_t sent, uint32_t want, const char* what) {
  const uint32_t got = persona_for_receiver(table, n, own, sent);
  if (got != want) {
    fprintf(stderr, "FAIL %s: own %u sent %u gives %u, not %u\n", what, own, sent, got, want);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int main() {
  constexpr uint32_t kNone = 0xffffffffu, kNoUid = 0xffffff9bu;
  // This kernel's two, then the ones launchd makes on an iPhone.
  add(1000, 5 /*DEFAULT*/, 501);
  add(1001, 6 /*SYSTEM_PROXY*/, 0);
  add(99, 4 /*SYSTEM*/, kNone);
  add(199, 6, kNone);
  add(100, 4, 501);
  add(200, 6, 501);
  // Another user's, one without a uid, and the other types.
  add(300, 5, 502);
  add(301, 6, 502);
  add(302, 6, kNoUid);
  add(303, 6, 7, 1 /*PERSONA_INFO_V1: no uid*/);
  const int32_t others[] = {1 /*GUEST*/, 2 /*MANAGED*/, 3 /*PRIV*/, 7 /*SYS_EXT*/, 8 /*ENTERPRISE*/};
  for (int32_t type : others) add(400 + type, type, 501);

  check(1000, 1000, 1000, "the same persona is kept");
  check(1000, 200, 1000, "an extension called by fileproviderd stays its user's");
  check(1000, 100, 1000, "a user's process does not take on the user's system persona");
  check(200, 1000, 1000, "a user's system proxy takes on that user's persona");
  check(100, 1000, 1000, "a user's system persona does too");
  check(200, 199, 200, "a user's system proxy does not take on one that is no user's");
  check(200, 300, 200, "nor another user's");
  check(301, 1000, 301, "nor does the other user's proxy the first one's");
  check(199, 1000, 1000, "a system proxy that is no user's takes on any");
  check(199, 300, 300, "whichever user's");
  check(302, 1000, 1000, "KAUTH_UID_NONE is no user");
  check(303, 1000, 1000, "a persona made without a uid is no user's");
  for (int32_t type : others) check(400 + type, 1000, 400 + type, "no other type may take on a persona");
  check(1001, 1000, 1000, "the preset system proxy counts as no user's");
  check(200, 1001, 200, "and a user's proxy does not take it on");
  check(99, 1000, 1000, "the system persona takes on any");
  check(kNone, 200, 200, "a process in no persona gets what was sent");
  check(1000, kNone, 1000, "a sender in no persona: a user's process keeps its own");
  check(200, kNone, 200, "and so does a user's system proxy");
  check(999, 1000, 999, "a receiver whose persona is gone keeps it");

  // A second record of an id does not count, as for persona(2)'s GET and INFO.
  add(200, 5, 502);
  add(1000, 5, 502);
  check(200, 1000, 1000, "the first record of an id counts, the receiver's and the sender's");
  add(1000, 6, 501);
  check(1000, 100, 1000, "a later record does not let its persona take on another");
  if (failures) {
    fprintf(stderr, "personatest: %d failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
