// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable recovery timers for PianoTouch baseline reset after display-off mute
// and native palm/blocked lockout recovery. Header-only and host-testable without
// rebuilding the frozen calibrated PianoTouch.o prebuilt object.
#ifndef PIANO_TOUCH_RECOVERY_H
#define PIANO_TOUCH_RECOVERY_H

#include <stdint.h>

namespace pianotouch {

static constexpr uint64_t kUnmuteBaselineResetMs = 5000;
static constexpr uint64_t kPalmLockoutResetMs = 3000;

// Returns true when returning from display-off mute (`PowerStep::unmute`) after at
// least 5000 ms with a valid reference baseline requires a baseline reset (`*elapsedOut`
// receives `nowMs - mutedSinceMs`). Safely rejects zero timestamps and backward clock skew.
inline bool unmuteNeedsBaselineReset(bool isUnmute, bool back, bool haveReference,
                                     uint64_t mutedSinceMs, uint64_t nowMs,
                                     uint64_t *elapsedOut = nullptr)
{
  if (!isUnmute || !back || !haveReference || !mutedSinceMs || nowMs < mutedSinceMs) {
    return false;
  }
  const uint64_t elapsed = nowMs - mutedSinceMs;
  if (elapsed < kUnmuteBaselineResetMs) {
    return false;
  }
  if (elapsedOut) {
    *elapsedOut = elapsed;
  }
  return true;
}

// Advances the sticky palm/blocked lockout watchdog. While `reporting && blockedOrPalm`
// holds continuously for >= 3000 ms, clears `palmLockSinceMs` and returns true (with
// `*elapsedOut = passMs - start`) so the caller resets the baseline and unblocks touch.
inline bool stepPalmLockout(bool reporting, bool blockedOrPalm,
                            uint64_t &palmLockSinceMs, uint64_t passMs,
                            uint64_t *elapsedOut = nullptr)
{
  if (!reporting || !blockedOrPalm) {
    palmLockSinceMs = 0;
    return false;
  }
  if (!palmLockSinceMs || passMs < palmLockSinceMs) {
    palmLockSinceMs = passMs;
    return false;
  }
  const uint64_t elapsed = passMs - palmLockSinceMs;
  if (elapsed < kPalmLockoutResetMs) {
    return false;
  }
  if (elapsedOut) {
    *elapsedOut = elapsed;
  }
  palmLockSinceMs = 0;
  return true;
}

}  // namespace pianotouch

#endif  // PIANO_TOUCH_RECOVERY_H
