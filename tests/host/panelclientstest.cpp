// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/panel_clients.h (motion_client):
// - Accepts /Compass.app/Compass only when application-identifier equals com.apple.compass
// - Accepts staged containers under varying UUID prefixes
// - Rejects spoofed executables sharing the Compass filename with another identifier
// - Rejects missing entitlement, truncated/empty identifier, and unrelated executables
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/panel_clients.h"

namespace {
const char* g_expected_path = nullptr;
const char* g_expected_key = nullptr;
const char* g_reply_val = nullptr;
bool g_has_entitlement = false;
int g_calls = 0;
}  // namespace

namespace idroid::trap {
bool entitlement(const char* path, const char* key, char* out, size_t cap) {
  ++g_calls;
  g_expected_path = path;
  g_expected_key = key;
  if (!g_has_entitlement || !g_reply_val || cap == 0) return false;
  const size_t n = strlen(g_reply_val);
  if (n >= cap) return false;
  memcpy(out, g_reply_val, n + 1);
  return true;
}
}  // namespace idroid::trap

static int checks = 0;
static int failures = 0;

static void check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int main() {
  using idroid::panel::motion_client;

  // Valid system Compass binary with matching identifier.
  g_calls = 0;
  g_has_entitlement = true;
  g_reply_val = "com.apple.compass";
  check(motion_client("/var/containers/Bundle/Application/11111111/Compass.app/Compass") &&
            g_calls == 1 && strcmp(g_expected_key, "application-identifier") == 0,
        "accepts Compass.app/Compass with com.apple.compass");

  // Different container UUID also succeeds.
  check(motion_client("/var/containers/Bundle/Application/99999999/Compass.app/Compass"),
        "accepts Compass.app/Compass under another container UUID");

  // Spoofed user app with the same executable suffix but wrong identifier is rejected.
  g_reply_val = "com.example.fakecompass";
  check(!motion_client("/var/containers/Bundle/Application/22222222/Compass.app/Compass"),
        "rejects spoofed identifier on Compass.app/Compass");

  // Superstring/prefix identifiers must not match.
  g_reply_val = "com.apple.compass.extra";
  check(!motion_client("/Applications/Compass.app/Compass"),
        "rejects identifier superstring");
  g_reply_val = "com.apple.compas";
  check(!motion_client("/Applications/Compass.app/Compass"),
        "rejects identifier prefix");
  g_reply_val = "";
  check(!motion_client("/Applications/Compass.app/Compass"),
        "rejects empty identifier");

  // Missing entitlement is rejected.
  g_has_entitlement = false;
  g_reply_val = "com.apple.compass";
  check(!motion_client("/Applications/Compass.app/Compass"),
        "rejects Compass when entitlement is missing");

  // Non-Compass executables short-circuit without calling trap::entitlement().
  g_calls = 0;
  g_has_entitlement = true;
  g_reply_val = "com.apple.compass";
  check(!motion_client("/Applications/Maps.app/Maps") && g_calls == 0,
        "rejects Maps.app without querying entitlement");
  check(!motion_client("/Applications/Compass.app/CompassHelper") && g_calls == 0,
        "rejects CompassHelper suffix without querying entitlement");
  check(!motion_client("") && g_calls == 0,
        "rejects empty executable path without querying entitlement");

  if (failures) {
    fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
    return 1;
  }
  printf("panelclientstest: %d/%d checks passed\n", checks, checks);
  return 0;
}
