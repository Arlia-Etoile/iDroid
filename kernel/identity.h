// SPDX-License-Identifier: GPL-3.0-or-later

// Which device the firmware in the root is for: what sysctl and the framebuffer report.
// fwprep writes it beside the IOKit registry (/System/Library/Caches/idroid/identity, lines
// of key=value) from the device tree and the root's SystemVersion.plist; a root without
// the file is the phone's (iPhone14,7 on iOS 27.2.1), as every root was before there was one.
#pragma once
#include <cstdint>

namespace idroid::identity {

struct Identity {
  char machine[32] = "iPhone14,7";      // hw.machine, hw.product
  char board[32] = "D27AP";             // hw.model, hw.target
  char target_type[32] = "D27";         // hw.targettype
  char hostname[32] = "iPhone";
  char os_build[32] = "24B156";         // kern.osversion
  char os_version[32] = "27.2.1";       // kern.osproductversion
  char kern_version[192] =
      "Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; root:xnu-13432.42.3~28/RELEASE_ARM64_T8110";
  uint32_t panel_width = 1170, panel_height = 2532, panel_ppi = 460;
  // The architecture subtype reported by hw.cpusubtype and host_info: arm64e (2) on the
  // existing firmwares, arm64e_x1 (12) on an Armv9.5 firmware.
  uint32_t cpu_subtype = 2;
  char boot_args[64] = "";  // kern.bootargs
};

// Optional iOS device model identifier override (e.g. "iPhone16,2", "iPad16,6") for this boot.
bool configure_device_model(const char* model);
bool model_overridden();
// Drops MobileGestalt's cache when display geometry, Dynamic Island, or an active --device-model
// override changes from the previous boot. Unmodified iPad boots are left untouched unless an
// earlier override marker must be cleared. Returns true when the cache/marker was updated.
bool sync_mobilegestalt_mode(const char* root, unsigned width, unsigned height, bool dynamic_island);
// Optional phone display for this boot. The dimensions are backing pixels.
bool configure_display(const char* spec);
unsigned display_scale();

// Read once a process, from the root set at start.
const Identity& get();
// kern.osrelease: the release that kern_version names.
const char* os_release();
// Whether the root is a phone's (the firmware iDroid was made for), a watch's, an Apple TV's, or a Mac's.
bool phone();
bool watch();
bool vision();  // Monocular Apple Vision Pro (N301AP).
bool homeview();
bool tv();  // tvOS family, including HomeView
bool mac();
// Whether the root's system is iOS, a phone's or an iPad's (iPadOS): what the two have in
// common and a watch's has not (launchd's personas).
bool ios();
// Whether that iOS is of an earlier generation than the one iDroid was made for: its cache
// has a patch list of its own in fwprep, as a watch's has.
bool older();

}  // namespace idroid::identity
