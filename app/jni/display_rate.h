// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <limits.h>
#include <stdint.h>

// Dynamic layer frame-rate voting for seamless LTPO / ARR displays.
//
// When the Android display supports seamless refresh-rate transitions, pinning the
// layer at 120 Hz with ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS prevents SurfaceFlinger
// and the LTPO panel from dropping refresh rate while the screen is static or updating
// at 1-2 Hz (clock icon, blinking cursor). Instead:
//   - Boost immediately to target_hz on touch/input, surface attach, or sustained fast
//     guest frame flow (> ~35 fps, excluding 24/30 fps video and 1-2 Hz idle ticks).
//   - Clear the layer's explicit vote (0 Hz) once the hold expires so SurfaceFlinger's
//     content detection and LTPO/ARR can drop refresh rate cleanly.
//   - On non-seamless displays (seamless == 0), hold target_hz continuously with ALWAYS
//     to preserve legacy behavior and avoid black-screen mode switches.

enum {
  kDisplayRateInputHoldNs = 1500000000LL,   // 1.5 s after input (matches SF touchTimer)
  kDisplayRateFrameHoldNs = 1000000000LL,   // 1.0 s after last fast guest frame
  kDisplayRateAttachHoldNs = 1500000000LL,  // 1.5 s after surface attach / rate change
  kDisplayRateFastGapNs = 28000000LL,       // <= 28 ms (> ~35.7 fps); excludes 24/30 fps video
  kDisplayRateFastGapsToWake = 2,           // 2 consecutive fast gaps (3 rapid frames)
  kDisplayRateInputThrottleNs = 250000000LL,
};

struct DisplayRateVote {
  float target_hz;
  int seamless;
  int64_t hold_until_ns;
  int64_t last_frame_ns;
  int fast_gap_streak;
};

static inline void display_rate_reset(struct DisplayRateVote* v) {
  v->hold_until_ns = 0;
  v->last_frame_ns = 0;
  v->fast_gap_streak = 0;
}

static inline void display_rate_extend(struct DisplayRateVote* v, int64_t until_ns) {
  if (until_ns > v->hold_until_ns) v->hold_until_ns = until_ns;
}

static inline void display_rate_set_target(struct DisplayRateVote* v, float hz, int seamless,
                                           int64_t now_ns) {
  v->target_hz = hz > 0.0f ? hz : 0.0f;
  v->seamless = seamless ? 1 : 0;
  if (v->target_hz <= 0.0f) {
    display_rate_reset(v);
  } else if (v->seamless && now_ns > 0) {
    display_rate_extend(v, now_ns + (int64_t)kDisplayRateAttachHoldNs);
  }
}

static inline void display_rate_on_surface_attach(struct DisplayRateVote* v, int64_t now_ns) {
  v->last_frame_ns = 0;
  v->fast_gap_streak = 0;
  if (v->target_hz > 0.0f && v->seamless && now_ns > 0) {
    display_rate_extend(v, now_ns + (int64_t)kDisplayRateAttachHoldNs);
  }
}

static inline void display_rate_on_input(struct DisplayRateVote* v, int64_t now_ns,
                                         int64_t hold_ns) {
  if (v->target_hz <= 0.0f || !v->seamless || now_ns <= 0 || hold_ns <= 0) return;
  display_rate_extend(v, now_ns + hold_ns);
}

static inline void display_rate_on_frame(struct DisplayRateVote* v, int64_t now_ns) {
  if (now_ns <= 0) return;
  if (v->last_frame_ns > 0 && now_ns >= v->last_frame_ns) {
    const int64_t gap = now_ns - v->last_frame_ns;
    if (gap <= (int64_t)kDisplayRateFastGapNs) {
      if (v->fast_gap_streak < kDisplayRateFastGapsToWake) ++v->fast_gap_streak;
      if (v->fast_gap_streak >= kDisplayRateFastGapsToWake && v->target_hz > 0.0f && v->seamless) {
        display_rate_extend(v, now_ns + (int64_t)kDisplayRateFrameHoldNs);
      }
    } else {
      v->fast_gap_streak = 0;
    }
  } else if (now_ns < v->last_frame_ns) {
    v->fast_gap_streak = 0;
  }
  v->last_frame_ns = now_ns;
}

// Returns the frame rate to apply to the layer (0.0f clears the explicit vote) and writes
// the ANATIVEWINDOW_CHANGE_FRAME_RATE_* strategy (0 = ONLY_IF_SEAMLESS, 1 = ALWAYS).
static inline float display_rate_desired_hz(const struct DisplayRateVote* v, int64_t now_ns,
                                            int8_t* out_strategy) {
  if (v->target_hz <= 0.0f) {
    if (out_strategy) *out_strategy = 0;
    return 0.0f;
  }
  if (!v->seamless) {
    if (out_strategy) *out_strategy = 1;  // ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS
    return v->target_hz;
  }
  if (out_strategy) *out_strategy = 0;  // ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS
  return (now_ns > 0 && now_ns < v->hold_until_ns) ? v->target_hz : 0.0f;
}

// Milliseconds until the active seamless boost expires, or -1 if already idle or non-seamless.
static inline int display_rate_idle_wait_ms(const struct DisplayRateVote* v, int64_t now_ns) {
  if (!v->seamless || v->target_hz <= 0.0f || now_ns <= 0 || now_ns >= v->hold_until_ns) return -1;
  const int64_t left_ns = v->hold_until_ns - now_ns;
  const int64_t ms = (left_ns + 999999LL) / 1000000LL;
  if (ms < 1) return 1;
  return ms > INT_MAX ? INT_MAX : (int)ms;
}
