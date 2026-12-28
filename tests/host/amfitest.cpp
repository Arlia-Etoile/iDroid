// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the AppleMobileFileIntegrity security boot mode handoff (kernel/amfi.h):
// persistence across simulated reboots, one-shot consumption, completion flag, disarm,
// out-of-range rejection, scratch path isolation, and non-boot execution leaving state intact.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <sys/mman.h>
#include <sys/wait.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "../../kernel/amfi.h"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

using namespace idroid::amfi;

bool file_exists(const std::string& p) {
  struct stat st{};
  return stat(p.c_str(), &st) == 0;
}

std::string read_text(const std::string& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void concurrent_updates(const std::string& path) {
  // Mirror the shared state inherited across guest processes. Repeatedly
  // race arm against disarm, checking the two observables after both return.
  void* pages = mmap(nullptr, sizeof(State), PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  check(pages != MAP_FAILED, "map shared AMFI state");
  if (pages == MAP_FAILED) return;
  auto* state = new (pages) State{};
  check(init_state(state, path.c_str(), false), "initialize shared state");
  for (int i = 0; i < 12; ++i) {
    const pid_t child = fork();
    if (child == 0) {
      idroid::shm::reset_after_fork();
      _exit(arm_security_boot_mode(0) == Result::kOk ? 0 : 1);
    }
    if (child < 0) {
      check(false, "fork concurrent disarm");
      break;
    }
    const auto armed = arm_security_boot_mode(3);
    int status = 0;
    pid_t waited;
    do {
      waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(armed == Result::kOk && waited == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "competing updates both succeeded");
    check(armed_boot_mode() == 3 ? read_text(path) == "3\n"
                                 : armed_boot_mode() == 0 && !file_exists(path),
          "pending property agrees with the surviving request");
  }
  init_state(nullptr, nullptr, false);
  munmap(pages, sizeof(State));
}

}  // namespace

int main() {
  namespace fs = std::filesystem;
  const char* tmp_base = getenv("TMPDIR");
  if (!tmp_base || !*tmp_base) {
    tmp_base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  }
  std::string tmpl = std::string(tmp_base) + "/idroid-amfitest-XXXXXX";
  std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
  tmpl_buf.push_back('\0');
  if (!mkdtemp(tmpl_buf.data())) {
    perror("mkdtemp");
    return 1;
  }
  const fs::path tmp = tmpl_buf.data();
  std::error_code ec;
  fs::create_directories(tmp / "root");
  fs::create_directories(tmp / "scratch");

  const std::string root = (tmp / "root").string();
  const std::string scratch = (tmp / "scratch").string();
  const std::string normal_path = state_path_for(root.c_str(), nullptr);
  const std::string scratch_path = state_path_for(root.c_str(), scratch.c_str());

  check(normal_path == (tmp / kBootModeFileName).string(), "normal path sits beside root");
  check(scratch_path == (tmp / "scratch" / kBootModeFileName).string(),
        "scratch path is isolated inside scratch dir");
  check(normal_path != scratch_path, "normal and scratch paths differ");

  State s{};
  // 1. Cold boot with no state file
  check(init_state(&s, normal_path.c_str(), true), "cold boot init succeeds");
  check(active_boot_mode() == 0, "cold boot active_mode is 0");
  check(!boot_monitor(true).type && !boot_monitor(true).config, "no profile monitor on a cold boot");
  check(armed_boot_mode() == 0, "cold boot armed_mode is 0");
  check(!boot_mode_complete(), "cold boot complete is false");
  check(complete_security_boot_mode(0) == Result::kInvalid, "no completion of mode zero");
  check(complete_security_boot_mode(3) == Result::kInvalid, "no completion on an ordinary boot");

  // 2. Reject out-of-range scalars without creating state file
  check(arm_security_boot_mode(static_cast<uint64_t>(UINT32_MAX) + 1) == Result::kInvalid,
        "arm rejects value > UINT32_MAX");
  check(complete_security_boot_mode(static_cast<uint64_t>(UINT32_MAX) + 1) == Result::kInvalid,
        "complete rejects value > UINT32_MAX");
  check(!file_exists(normal_path), "rejected arm does not create state file");
  check(!boot_mode_complete(), "rejected complete does not flip flag");

  // 3. Arm mode 3 persists file and updates armed_mode only
  check(arm_security_boot_mode(3) == Result::kOk, "arm(3) succeeds");
  check(file_exists(normal_path), "arm(3) creates state file");
  check(read_text(normal_path) == "3\n", "state file contains decimal mode");
  check(armed_boot_mode() == 3, "armed_mode reflects 3");
  check(!boot_monitor(true).config, "arming alone cannot enable the profile monitor");
  check(active_boot_mode() == 0, "active_mode stays 0 until reboot");
  check(complete_security_boot_mode(3) == Result::kInvalid && !boot_mode_complete(),
        "arming alone does not allow completion");
  struct stat st{};
  check(stat(normal_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
        "state file has mode 0600");

  // 4. Non-boot execution must not consume the pending file
  State helper_state{};
  check(init_state(&helper_state, normal_path.c_str(), false), "non-boot init succeeds");
  check(active_boot_mode() == 0, "non-boot does not activate mode");
  check(file_exists(normal_path), "non-boot keeps pending state file");

  // 5. Next launchd boot consumes file once and deletes it
  State boot2{};
  check(init_state(&boot2, normal_path.c_str(), true), "second boot init succeeds");
  check(active_boot_mode() == 3, "second boot activates mode 3");
  check(boot_monitor(true).type == 2 && boot_monitor(true).config == 0x80000000u,
        "iOS profile boot exposes the security boot transport only");
  check(!boot_monitor(false).type && !boot_monitor(false).config, "other platforms unaffected");
  check(armed_boot_mode() == 0, "second boot starts with armed_mode 0");
  check(!boot_mode_complete(), "second boot starts with complete false");
  check(!file_exists(normal_path), "second boot deletes consumed state file");

  // 6. Completing boot mode marks complete=true
  check(complete_security_boot_mode(1) == Result::kInvalid && !boot_mode_complete(),
        "a different mode cannot complete the request");
  check(complete_security_boot_mode(3) == Result::kOk, "complete(3) succeeds");
  check(boot_mode_complete(), "complete(3) sets boot_mode_complete");
  check(boot_monitor(true).type == 2, "completion preserves the boot transport");

  // 7. Third boot has no leftover state (no reboot loop)
  State boot3{};
  check(init_state(&boot3, normal_path.c_str(), true), "third boot init succeeds");
  check(active_boot_mode() == 0, "third boot active_mode is 0");
  check(!boot_monitor(true).type && !boot_monitor(true).config, "no monitor state leaked into next boot");
  check(!boot_mode_complete(), "third boot complete resets to false");

  // 8. Arm then disarm (mode 0) clears file and armed_mode
  check(arm_security_boot_mode(3) == Result::kOk, "re-arm(3) succeeds");
  check(file_exists(normal_path), "re-arm creates state file");
  check(arm_security_boot_mode(0) == Result::kOk, "disarm(0) succeeds");
  check(armed_boot_mode() == 0, "disarm(0) clears armed_mode");
  check(!file_exists(normal_path), "disarm(0) removes state file");
  check(arm_security_boot_mode(0) == Result::kOk, "idempotent disarm(0) succeeds");

  // 9. Malformed file is ignored and removed during boot
  {
    std::ofstream bad(normal_path, std::ios::binary);
    bad << "not-a-mode\n";
  }
  State boot4{};
  check(init_state(&boot4, normal_path.c_str(), true), "boot clears malformed state file");
  check(active_boot_mode() == 0, "malformed file does not activate mode");
  check(!file_exists(normal_path), "malformed state file is removed");

  // 10. Scratch mode writes only inside scratch dir
  State scratch_state{};
  check(init_state(&scratch_state, scratch_path.c_str(), true), "scratch init succeeds");
  check(arm_security_boot_mode(3) == Result::kOk, "scratch arm(3) succeeds");
  check(file_exists(scratch_path), "scratch state file exists in scratch dir");
  check(!file_exists(normal_path), "normal path untouched by scratch arm");

  // 11. Once published, a failed directory sync cannot roll back an entry.
  auto fail_sync = [](const std::string&) { errno = EIO; return false; };
  check(arm_security_boot_mode(1, fail_sync) == Result::kPublishedUnsynced &&
            armed_boot_mode() == 1 && read_text(scratch_path) == "1\n",
        "directory sync failure on replacement keeps the new mode visible");
  check(arm_security_boot_mode(0, fail_sync) == Result::kPublishedUnsynced &&
            armed_boot_mode() == 0 && !file_exists(scratch_path),
        "directory sync failure on disarm leaves no request");
  check(arm_security_boot_mode(3, fail_sync) == Result::kPublishedUnsynced &&
            armed_boot_mode() == 3 && read_text(scratch_path) == "3\n",
        "directory sync failure on creation keeps the new mode visible");
  State next{};
  check(init_state(&next, scratch_path.c_str(), true) && active_boot_mode() == 3,
        "next guest boot consumes the published request");

  concurrent_updates(normal_path);
  fs::remove_all(tmp, ec);
  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
