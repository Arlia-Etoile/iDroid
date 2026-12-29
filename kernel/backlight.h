// SPDX-License-Identifier: GPL-3.0-or-later

// The backlight's level across a restart. A device keeps the nits last asked of its panel, which
// iBoot lights it with, and CoreBrightness starts from the level the driver has. The registry is
// made once, with the middle of the range, so each start faded from there to the level in use: for
// about five seconds, with a notification at every step, while SpringBoard starts. It asks
// backboardd for the level twice a step, on its main thread.
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>

namespace idroid::backlight {

// As the driver's IODisplayParameters have them.
struct Level {
  uint32_t milli_nits;  // BrightnessMilliNits
  uint32_t brightness;  // brightness, 16.16, at most 1.0
  bool operator==(const Level&) const = default;
};

// What CoreBrightness says of the display. False where it is dark, or for no level at all.
inline bool level_of(double nits, double brightness, Level* out) {
  if (!(nits >= 0.001 && nits <= 100000) || !(brightness >= 0 && brightness <= 1)) return false;
  *out = {static_cast<uint32_t>(nits * 1000), static_cast<uint32_t>(brightness * 65536)};
  return true;
}

// The file is the size of a Level from its first write on, and one write covers all of it.
inline bool keep(const char* path, const Level& level) {
  const int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) return false;
  const bool whole = pwrite(fd, &level, sizeof level, 0) == static_cast<ssize_t>(sizeof level);
  close(fd);
  return whole;
}

inline bool kept(const char* path, Level* out) {
  const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return false;
  Level level;
  const bool whole = pread(fd, &level, sizeof level, 0) == static_cast<ssize_t>(sizeof level);
  close(fd);
  if (!whole || !level.milli_nits || level.brightness > 65536) return false;
  *out = level;
  return true;
}

}  // namespace idroid::backlight
