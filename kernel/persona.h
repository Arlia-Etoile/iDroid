// SPDX-License-Identifier: GPL-3.0-or-later

// Which persona a voucher has for the process that receives it. XNU redeems a voucher's bank
// attribute for the receiving task (osfmk/bank/bank.c, MACH_VOUCHER_ATTR_AUTO_REDEEM): only a
// process in a system or system proxy persona may take on another persona, and if its own is
// one user's, only another of the same user's. For any other receiver the voucher comes to
// stand for its own persona: an app extension that fileproviderd calls from the system proxy
// persona goes on as its user.
#pragma once
#include <cstdint>
#include <cstring>

#include "proc.h"

namespace idroid {

// The system proxy persona this kernel makes itself, with uid 0. launchd makes its own and puts
// no process of a booted iPhone in this one; were it no user's, as launchd's is, launchd would
// take it and run daemons in it. So the uid stays, and the rule below reads it as no user's.
constexpr uint32_t kPresetProxyPersona = 1001;

// `info` is the persona table: `n` entries of struct kpersona_info. `own` is the receiver's
// persona, `sent` the voucher's.
inline uint32_t persona_for_receiver(const uint8_t (*info)[348], int n, uint32_t own, uint32_t sent) {
  // In no persona: on a Mac, XNU lets the system's programs take on any. launchd is in none
  // here too, and goes on getting what was sent. The system persona is no one user's.
  if (own == sent || own == proc::kNoPersona || own == proc::kSystemPersona) return sent;
  constexpr uint32_t kNoUser = 0xffffffffu;
  bool own_found = false, sent_found = false, may_adopt = false;
  uint32_t own_uid = kNoUser, sent_uid = kNoUser;
  for (int i = 0; i < n; ++i) {
    uint32_t version, id, uid;
    int32_t type;
    memcpy(&version, info[i], 4);
    memcpy(&id, info[i] + 4, 4);
    memcpy(&type, info[i] + 8, 4);
    memcpy(&uid, info[i] + 344, 4);
    // PERSONA_INFO_V1 ends before the uid; XNU keeps KAUTH_UID_NONE (-101) then.
    if (version < 2 || uid == 0xffffff9bu || (id == kPresetProxyPersona && uid == 0)) uid = kNoUser;
    // Two records can have one id here (XNU refuses the second). The first counts, as for persona(2).
    if (id == own && !own_found) {
      own_found = true;
      may_adopt = type == 4 /*PERSONA_SYSTEM*/ || type == 6 /*PERSONA_SYSTEM_PROXY*/;
      own_uid = uid;
    } else if (id == sent && !sent_found) {
      sent_found = true;
      sent_uid = uid;
    }
  }
  return may_adopt && (own_uid == kNoUser || own_uid == sent_uid) ? sent : own;
}

}  // namespace idroid
