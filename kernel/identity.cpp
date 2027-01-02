// SPDX-License-Identifier: GPL-3.0-or-later

#include "identity.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <string>

#include "path.h"

namespace idroid::identity {
namespace {

Identity g_id;
char g_root_machine[32] = "iPhone14,7";
bool g_loaded = false;
bool g_model_overridden = false;
unsigned g_scale = 3;
char g_release[16] = "27.2.0";

void set(char* dst, size_t cap, const char* v) { snprintf(dst, cap, "%s", v); }

void apply(const char* k, const char* v) {
  if (!*v) return;
  if (!strcmp(k, "machine")) {
    set(g_id.machine, sizeof g_id.machine, v);
    set(g_root_machine, sizeof g_root_machine, v);
  }
  else if (!strcmp(k, "board")) set(g_id.board, sizeof g_id.board, v);
  else if (!strcmp(k, "target_type")) set(g_id.target_type, sizeof g_id.target_type, v);
  else if (!strcmp(k, "hostname")) set(g_id.hostname, sizeof g_id.hostname, v);
  else if (!strcmp(k, "os_build")) set(g_id.os_build, sizeof g_id.os_build, v);
  else if (!strcmp(k, "os_version")) set(g_id.os_version, sizeof g_id.os_version, v);
  else if (!strcmp(k, "kern_version")) set(g_id.kern_version, sizeof g_id.kern_version, v);
  else if (!strcmp(k, "panel_width")) g_id.panel_width = static_cast<uint32_t>(atoi(v));
  else if (!strcmp(k, "panel_height")) g_id.panel_height = static_cast<uint32_t>(atoi(v));
  else if (!strcmp(k, "panel_ppi")) g_id.panel_ppi = static_cast<uint32_t>(atoi(v));
  else if (!strcmp(k, "cpu_subtype")) g_id.cpu_subtype = static_cast<uint32_t>(atoi(v));
  else if (!strcmp(k, "boot_args")) set(g_id.boot_args, sizeof g_id.boot_args, v);
}

}  // namespace

const Identity& get() {
  if (g_loaded) return g_id;
  g_loaded = true;
  char hp[path::kMax];
  if (path::resolve("/System/Library/Caches/idroid/identity", true, hp) != 0) return g_id;
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return g_id;
  char buf[2048];
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return g_id;
  buf[n] = 0;
  for (char* line = buf; line && *line;) {
    char* nl = strchr(line, '\n');
    if (nl) *nl = 0;
    if (char* eq = strchr(line, '=')) {
      *eq = 0;
      apply(line, eq + 1);
    }
    line = nl ? nl + 1 : nullptr;
  }
  // "Darwin Kernel Version 24.6.0: ..."
  sscanf(g_id.kern_version, "Darwin Kernel Version %15[0-9.]", g_release);
  if (!g_id.panel_width || !g_id.panel_height || !g_id.panel_ppi) {
    Identity phone;
    g_id.panel_width = phone.panel_width, g_id.panel_height = phone.panel_height, g_id.panel_ppi = phone.panel_ppi;
  }
  return g_id;
}

const char* os_release() {
  get();
  return g_release;
}

unsigned display_scale() { return vision() ? 2 : g_scale; }

bool configure_device_model(const char* model) {
  if (!model || !ios()) return false;
  const char* prefix = nullptr;
  if (!strncmp(model, "iPhone", 6)) prefix = "iPhone";
  else if (!strncmp(model, "iPad", 4)) prefix = "iPad";
  else if (!strncmp(model, "iPod", 4)) prefix = "iPod";
  else return false;
  const char* rest = model + strlen(prefix);
  unsigned major = 0, minor = 0;
  if (sscanf(rest, "%2u,%2u", &major, &minor) != 2) return false;
  if (major < 1 || major > 99 || minor < 1 || minor > 99) return false;
  char canon[32];
  snprintf(canon, sizeof canon, "%s%u,%u", prefix, major, minor);
  if (strcmp(model, canon) != 0) return false;
  set(g_id.machine, sizeof g_id.machine, canon);
  g_model_overridden = true;
  return true;
}

bool model_overridden() { return g_model_overridden; }

bool sync_mobilegestalt_mode(const char* root, unsigned width, unsigned height, bool dynamic_island) {
  if (!root || !ios()) return false;
  std::string d(root);
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  size_t slash = d.find_last_of('/');
  if (slash != std::string::npos) d.resize(slash ? slash : 1);
  else d = ".";
  const std::string marker = (d == "/" ? "" : d) + "/display-mode";
  const std::string cache = std::string(root) +
      "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache"
      "/Library/Caches/com.apple.MobileGestalt.plist";

  char last[96] = {};
  bool had_marker = false;
  if (FILE* f = fopen(marker.c_str(), "r")) {
    had_marker = true;
    if (!fgets(last, sizeof last, f)) last[0] = 0;
    fclose(f);
  }

  // Ordinary iPad boots have no display-mode marker: leave their cache untouched unless an
  // override is active or an earlier override marker must be cleared.
  if (!phone() && !model_overridden()) {
    if (!had_marker) return false;
    if (unlink(cache.c_str()) == 0 || errno == ENOENT) {
      unlink(marker.c_str());
      return true;
    }
    return false;
  }

  char mode[96];
  if (!model_overridden()) {
    snprintf(mode, sizeof mode, "%ux%u@%u%s\n", width, height, display_scale(),
             dynamic_island ? " island" : "");
  } else {
    snprintf(mode, sizeof mode, "%ux%u@%u%s|%s|v2\n", width, height, display_scale(),
             dynamic_island ? " island" : "", get().machine);
  }
  if (!had_marker || strcmp(last, mode) != 0) {
    if (unlink(cache.c_str()) == 0 || errno == ENOENT) {
      if (FILE* f = fopen(marker.c_str(), "w")) {
        fputs(mode, f);
        fclose(f);
      }
      return true;
    }
  }
  return false;
}

bool configure_display(const char* spec) {
  if (!phone()) return false;
  // PhoneDisplay rounds to even points from the stock aspect through 21:9, or 22.5:9
  // when the app's Immersive setting is on. Its WIDTHS are these
  // (PhoneDisplayTest and tests/host/identitytest.cpp check both sides).
  unsigned w, h, scale;
  if (sscanf(spec, "%4ux%4u@%1u", &w, &h, &scale) != 3) return false;
  for (unsigned points : {320u, 346u, 360u, 390u, 406u, 460u, 520u}) {
    if ((scale == 2 || scale == 3) && w == points * scale && h % (2 * scale) == 0 &&
        h >= 2 * ((points * 422 + 195) / 390) * scale && h <= 2 * ((points * 5 + 2) / 4) * scale) {
      char mode[32];
      snprintf(mode, sizeof mode, "%ux%u@%u", w, h, scale);
      if (strcmp(spec, mode)) continue;
      g_id.panel_width = w;
      g_id.panel_height = h;
      g_id.panel_ppi = (460 * w + 585) / 1170;
      g_scale = scale;
      return true;
    }
  }
  return false;
}

bool phone() { get(); return strncmp(g_root_machine, "iPhone", 6) == 0; }
bool homeview() { get(); return strcmp(g_root_machine, "HomeAccessory17,1") == 0; }
bool tv() {
  get();
  return strncmp(g_root_machine, "AppleTV", 7) == 0 || homeview();
}
bool watch() { get(); return strncmp(g_root_machine, "Watch", 5) == 0; }
bool vision() { get(); return strcmp(g_root_machine, "RealityDevice14,1") == 0; }
bool mac() { get(); return strncmp(g_root_machine, "Mac", 3) == 0; }

bool ios() { return phone() || strncmp(g_root_machine, "iPad", 4) == 0; }
bool older() { return atoi(get().os_version) < 27 && ios(); }

}  // namespace idroid::identity
