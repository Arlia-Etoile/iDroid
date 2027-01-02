// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of AirDrop's DYLD_INSERT_LIBRARIES injection in guest_env (kernel/proc.cpp):
// inject only on phone, only for AirDrop.appex/AirDrop, only when the dylib exists and is
// readable, and never override an existing DYLD_INSERT_LIBRARIES entry.
// Include proc.cpp because guest_env lives in its anonymous namespace.
#include "../../kernel/proc.cpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

static bool g_is_phone = true;
static bool g_is_older = false;
static char g_dylib_host[idroid::path::kMax];

namespace idroid {
uint32_t g_log_mask = 0;
char g_log_only[256];
char g_exe_path[1024];
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
namespace identity {
bool phone() { return g_is_phone; }
bool older() { return g_is_older; }
}  // namespace identity
namespace path {
int resolve(const char* gpath, bool, char* host_out, char*, const char*, bool) {
  if (strcmp(gpath, "/usr/libexec/idroid-airdrop.dylib") == 0) {
    snprintf(host_out, kMax, "%s", g_dylib_host);
    return 0;
  }
  return ENOENT;
}
}  // namespace path
namespace trap {
bool entitlement(const char*, const char*, char*, size_t) { return false; }
}  // namespace trap
}  // namespace idroid

static int failures;

static void check(const char* what, bool ok) {
  if (ok) {
    printf("ok   %s\n", what);
  } else {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  }
}

static bool has_env(const char* const* env, int n, std::string_view want) {
  for (int i = 0; i < n; ++i) {
    if (std::string_view(env[i]) == want) return true;
  }
  return false;
}

static int count_prefix(const char* const* env, int n, std::string_view prefix) {
  int c = 0;
  for (int i = 0; i < n; ++i) {
    if (std::string_view(env[i]).starts_with(prefix)) ++c;
  }
  return c;
}

int main() {
  static constexpr char kAirDrop[] =
      "/System/Library/PrivateFrameworks/Sharing.framework/PlugIns/AirDrop.appex/AirDrop";
  static constexpr char kWant[] = "DYLD_INSERT_LIBRARIES=/usr/libexec/idroid-airdrop.dylib";
  static constexpr char kCustom[] = "DYLD_INSERT_LIBRARIES=/usr/local/lib/custom.dylib";

  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char dir[idroid::path::kMax];
  snprintf(dir, sizeof dir, "%s/airdrop-env-test-XXXXXX", tmp);
  if (!mkdtemp(dir)) idroid::fatal("mkdtemp failed");
  snprintf(g_dylib_host, sizeof g_dylib_host, "%s/idroid-airdrop.dylib", dir);

  const char* env[20];
  idroid::proc::g_nguest_env = 0;
  idroid::proc::g_panel_env = nullptr;

  // Missing dylib: not injected even on phone for AirDrop.
  g_is_phone = true;
  int n = idroid::proc::guest_env(kAirDrop, env);
  check("missing dylib is not injected", count_prefix(env, n, "DYLD_INSERT_LIBRARIES=") == 0);

  // Create readable dylib.
  int fd = open(g_dylib_host, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) idroid::fatal("open dylib failed");
  close(fd);

  // Phone + AirDrop + readable dylib: injected.
  n = idroid::proc::guest_env(kAirDrop, env);
  check("phone AirDrop with readable dylib injects adapter",
        count_prefix(env, n, "DYLD_INSERT_LIBRARIES=") == 1 && has_env(env, n, kWant));

  // Non-phone (watch/mac) + AirDrop + readable dylib: not injected.
  g_is_phone = false;
  n = idroid::proc::guest_env(kAirDrop, env);
  check("non-phone AirDrop is not injected", count_prefix(env, n, "DYLD_INSERT_LIBRARIES=") == 0);

  // An iPhone before iOS 27, which the adapter is not made for: not injected.
  g_is_phone = true;
  g_is_older = true;
  n = idroid::proc::guest_env(kAirDrop, env);
  check("AirDrop of an older iOS is not injected", count_prefix(env, n, "DYLD_INSERT_LIBRARIES=") == 0);
  g_is_older = false;

  // Phone + other executables: not injected.
  const char* others[] = {
      "/System/Library/PrivateFrameworks/Sharing.framework/PlugIns/AirDrop.appex/AirDrop2",
      "/usr/bin/AirDrop",
      "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
  };
  for (const char* other : others) {
    n = idroid::proc::guest_env(other, env);
    check(other, count_prefix(env, n, "DYLD_INSERT_LIBRARIES=") == 0);
  }

  // Existing DYLD_INSERT_LIBRARIES in g_guest_env is preserved untouched.
  idroid::proc::g_guest_env[0] = kCustom;
  idroid::proc::g_guest_env_all[0] = true;
  idroid::proc::g_nguest_env = 1;
  n = idroid::proc::guest_env(kAirDrop, env);
  check("existing DYLD_INSERT_LIBRARIES is kept",
        count_prefix(env, n, "DYLD_INSERT_LIBRARIES=") == 1 && has_env(env, n, kCustom) &&
            !has_env(env, n, kWant));

  unlink(g_dylib_host);
  rmdir(dir);

  if (failures) {
    printf("%d checks failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
