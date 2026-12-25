// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable recovery timers for PianoTouch baseline reset after display-off mute
// and native palm/blocked lockout recovery. Header-only and host-testable.
#ifndef PIANO_TOUCH_RECOVERY_H
#define PIANO_TOUCH_RECOVERY_H

#include <stdint.h>

namespace pianotouch {

static constexpr uint64_t kUnmuteBaselineResetMs = 5000;
static constexpr uint64_t kPalmLockoutResetMs = 3000;
static constexpr int64_t kPalmLockoutMotionPx = 24;

struct PalmLockoutContact {
  uint8_t id;
  bool palm;
  int32_t x, y;
};

struct PalmLockoutState {
  uint64_t sinceMs = 0;
  uint64_t trackSig = 0;
  int32_t anchorX = 0, anchorY = 0;
  int64_t anchorSpanX = 0, anchorSpanY = 0;
};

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

// Advances the sticky palm/blocked lockout watchdog with live-interaction guards:
// - Never resets baseline while an unblocked non-palm finger is actively touching
//   (`!nativeBlocked && hasActiveFinger`), e.g. resting a palm while holding/dragging.
// - Re-anchors the 3000 ms window whenever the active contact ID/palm set changes
//   (order-independently) or contact centroid / bounding-box span moves past
//   `kPalmLockoutMotionPx` (24 px), preventing `matrixReset` from learning a moving
//   live hand as the zero reference.
// - Fires once `reporting && (nativeBlocked || hasPalm)` remains stationary for >= 3000 ms.
inline bool stepPalmLockout(bool reporting, bool nativeBlocked,
                            const PalmLockoutContact *contacts, unsigned count,
                            PalmLockoutState &state, uint64_t passMs,
                            uint64_t *elapsedOut = nullptr)
{
  if (!contacts && count > 0) {
    state = PalmLockoutState{};
    return false;
  }
  bool hasPalm = false, hasActiveFinger = false;
  uint64_t sigXor = 0, sigSum = 0;
  int64_t sumX = 0, sumY = 0;
  int32_t minX = 0, maxX = 0, minY = 0, maxY = 0;
  for (unsigned i = 0; i < count; ++i) {
    const PalmLockoutContact &c = contacts[i];
    hasPalm = hasPalm || c.palm;
    hasActiveFinger = hasActiveFinger || !c.palm;
    uint64_t h = 14695981039346656037ull;
    h = (h ^ uint64_t(c.id)) * 1099511628211ull;
    h = (h ^ (c.palm ? 0x9e3779b9ull : 0x517cc1b7ull)) * 1099511628211ull;
    sigXor ^= h;
    sigSum += h;
    sumX += int64_t(c.x);
    sumY += int64_t(c.y);
    if (i == 0) {
      minX = maxX = c.x;
      minY = maxY = c.y;
    } else {
      if (c.x < minX) minX = c.x;
      if (c.x > maxX) maxX = c.x;
      if (c.y < minY) minY = c.y;
      if (c.y > maxY) maxY = c.y;
    }
  }
  const uint64_t sig =
      ((14695981039346656037ull ^ uint64_t(count)) * 1099511628211ull) ^
      sigXor ^ (sigSum * 0x9e3779b97f4a7c15ull);
  if (!reporting || (!nativeBlocked && !hasPalm) || (!nativeBlocked && hasActiveFinger)) {
    state = PalmLockoutState{};
    return false;
  }
  const int32_t cx = count ? int32_t(sumX / int64_t(count)) : 0;
  const int32_t cy = count ? int32_t(sumY / int64_t(count)) : 0;
  const int64_t spanX = count ? int64_t(maxX) - int64_t(minX) : 0;
  const int64_t spanY = count ? int64_t(maxY) - int64_t(minY) : 0;
  const auto moved = [](int64_t a, int64_t b) {
    const uint64_t d = a >= b ? uint64_t(a) - uint64_t(b) : uint64_t(b) - uint64_t(a);
    return d > uint64_t(kPalmLockoutMotionPx);
  };
  if (!state.sinceMs || passMs < state.sinceMs || state.trackSig != sig ||
      moved(cx, state.anchorX) || moved(cy, state.anchorY) ||
      moved(spanX, state.anchorSpanX) || moved(spanY, state.anchorSpanY)) {
    state = PalmLockoutState{passMs, sig, cx, cy, spanX, spanY};
    return false;
  }
  const uint64_t elapsed = passMs - state.sinceMs;
  if (elapsed < kPalmLockoutResetMs) {
    return false;
  }
  if (elapsedOut) {
    *elapsedOut = elapsed;
  }
  state = PalmLockoutState{};
  return true;
}

// Single-boolean convenience overload for stationary/empty-contact timer callers.
inline bool stepPalmLockout(bool reporting, bool blockedOrPalm,
                            uint64_t &palmLockSinceMs, uint64_t passMs,
                            uint64_t *elapsedOut = nullptr)
{
  static constexpr uint64_t kEmptySig = (14695981039346656037ull ^ 0ull) * 1099511628211ull;
  PalmLockoutState st{palmLockSinceMs, palmLockSinceMs ? kEmptySig : 0ull, 0, 0, 0, 0};
  const bool fired = stepPalmLockout(reporting, blockedOrPalm, nullptr, 0, st, passMs, elapsedOut);
  palmLockSinceMs = st.sinceMs;
  return fired;
}

}  // namespace pianotouch

#endif  // PIANO_TOUCH_RECOVERY_H
