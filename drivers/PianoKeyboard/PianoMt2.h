// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room Apple Magic Trackpad 2 (MT2) HID encoder, feature handler, WN8030 0x19 continuation
// reassembler, backward-anchored dual-clock frame pacer, and monotonic 21-bit ms timestamp generator
// for PianoKeyboard (piano-keyboard-mt2=1).
//
// Specification sources (zero GPL-2.0 / third-party code copied):
//   - reference/Snapdragon-Hackintosh/tools/stage1-kc/native-input/hid-mt2.{h,c} (MIT)
//   - reference/Snapdragon-Hackintosh/tools/stage1-kc/native-input/SnapI2CHID/multitouch.cpp (MIT)
//   - package/PianoTouch/MtHid.h (BSD-2-Clause-Patent) for macOS 27 feature handshakes (0x00/0x02/0xC8)
//   - package/PianoKeyboard/Wn8030Piano.h (BSD-2-Clause-Patent) for WN8030 94x42 mm 0x19 packets
#ifndef PIANO_KEYBOARD_MT2_H
#define PIANO_KEYBOARD_MT2_H

#include <stddef.h>
#include <stdint.h>
#include "Wn8030Piano.h"

namespace pianokeyboard {
namespace mt2 {

// Apple TopCase "Trackpad HID Bridge - MT" identity (distinct LocationID from PianoTouchMT).
constexpr uint32_t kVendorId = 0x05acu;
constexpr uint32_t kProductId = 0x0002u;
constexpr uint32_t kVersion = 0x0100u;
constexpr uint32_t kLocationId = 0x504b0002u;
constexpr uint32_t kDefaultIntervalUs = 8000u;
constexpr uint32_t kMinIntervalUs = 4000u;
constexpr uint32_t kMaxIntervalUs = 20000u;

constexpr uint8_t kFamilyId = 0x81u;
constexpr uint8_t kRows = 22u;
constexpr uint8_t kColumns = 30u;
constexpr uint16_t kBcd = 0x0100u;
constexpr uint32_t kMaxPacket = 0x0400u;

constexpr uint8_t kReportId = 0x02u;
constexpr uint8_t kFrameId = 0x31u;
constexpr uint8_t kVendorReportId = 0x3fu;
constexpr unsigned kHeaderBytes = 8u;
constexpr unsigned kFrameHeaderBytes = 4u;
constexpr unsigned kContactBytes = 9u;
constexpr unsigned kMaxTracks = 16u;
constexpr unsigned kLiveIds = 15u;
constexpr unsigned kMaxReportBytes = kHeaderBytes + kFrameHeaderBytes + kMaxTracks * kContactBytes;  // 156
constexpr unsigned kMaxFeatureBytes = 80u;

// Physical pad extents in 0.01 mm (94 mm x 42 mm) and 0.02 mm half-extents (exact 50 LSB/mm isotropy).
constexpr uint32_t kWidthHmm = 9400u;
constexpr uint32_t kHeightHmm = 4200u;
constexpr int32_t kWq = int32_t(kWidthHmm / 4u);   // 2350 (+/-47.00 mm)
constexpr int32_t kHq = int32_t(kHeightHmm / 4u);  // 1050 (+/-21.00 mm)
constexpr int32_t kYCentre = 5000;
constexpr uint32_t kJumpUm = 20000u;
constexpr uint64_t kTickUs = 8000ull;
constexpr uint32_t kReportIntervalUs = 8000u;      // 125 Hz (aligned with 120 Hz display & BT mouse)
constexpr uint32_t kHalfBitDefaultUs = 1u;         // ~400 kHz bit-bang default (auto-falls back to 2 us on retry)
constexpr uint32_t kHalfBitFallbackUs = 2u;
constexpr uint32_t kScaleMinPct = 100u;
constexpr uint32_t kScaleDefaultPct = 145u;        // ~136.3 x 60.9 mm virtual MacBook-class surface
constexpr uint32_t kScaleMaxPct = 170u;            // max safe scale keeping wq <= 3995 < 4095 (signed 13-bit)

struct Mt2Geometry {
  uint32_t scalePct = kScaleMinPct;
  uint32_t widthHmm = kWidthHmm;
  uint32_t heightHmm = kHeightHmm;
  int32_t wq = kWq;
  int32_t hq = kHq;
};

constexpr uint32_t clampScalePct(uint32_t pct) {
  return pct < kScaleMinPct ? kScaleMinPct : (pct > kScaleMaxPct ? kScaleMaxPct : pct);
}

inline Mt2Geometry makeGeometry(uint32_t scalePct) {
  const uint32_t s = clampScalePct(scalePct);
  const uint32_t wRaw = (kWidthHmm * s + 50u) / 100u;
  const uint32_t hRaw = (kHeightHmm * s + 50u) / 100u;
  int32_t wq = int32_t(wRaw / 4u);
  int32_t hq = int32_t(hRaw / 4u);
  if (wq > 4095) wq = 4095;
  if (hq > 4095) hq = 4095;
  Mt2Geometry g;
  g.scalePct = s;
  g.wq = wq;
  g.hq = hq;
  g.widthHmm = uint32_t(4 * wq);
  g.heightHmm = uint32_t(4 * hq);
  return g;
}

inline bool shouldContinueBurst(bool frameHadReports, bool irqHigh, bool irqEdgeLatched, bool expectingTail) {
  return frameHadReports && (irqHigh || irqEdgeLatched || expectingTail);
}

class AdaptiveHalfBit {
 public:
  static constexpr uint32_t kRecoverFrames = 500u;

  void configure(uint32_t initialUs, uint32_t fallbackUs = kHalfBitFallbackUs) {
    initial_ = initialUs ? initialUs : 1u;
    fallback_ = fallbackUs < initial_ ? initial_ : fallbackUs;
    current_ = initial_;
    fellBack_ = false;
    triggers_ = 0u;
    healthyStreak_ = 0u;
  }
  bool onRetry() {
    ++triggers_;
    healthyStreak_ = 0u;
    if (current_ < fallback_) {
      current_ = fallback_;
      fellBack_ = true;
      return true;
    }
    return false;
  }
  bool onHealthy() {
    if (current_ <= initial_) return false;
    if (++healthyStreak_ >= kRecoverFrames) {
      current_ = initial_;
      healthyStreak_ = 0u;
      return true;
    }
    return false;
  }
  uint32_t currentUs() const { return current_; }
  uint32_t initialUs() const { return initial_; }
  bool fellBack() const { return fellBack_; }
  uint32_t triggers() const { return triggers_; }
  uint32_t healthyStreak() const { return healthyStreak_; }

 private:
  uint32_t initial_ = kHalfBitDefaultUs;
  uint32_t fallback_ = kHalfBitFallbackUs;
  uint32_t current_ = kHalfBitDefaultUs;
  bool fellBack_ = false;
  uint32_t triggers_ = 0u;
  uint32_t healthyStreak_ = 0u;
};

constexpr uint8_t kStageMake = 3u, kStageTouch = 4u, kStageBreak = 5u, kStageOut = 7u;
constexpr uint8_t kFingerThumb = 1u, kFingerIndex = 2u, kFingerPalm = 7u;
constexpr uint8_t kCodeMajor = 20u, kCodeMinor = 20u, kCodeSize = 10u, kCodePressure = 5u, kCodeAngle = 4u;
constexpr uint8_t kFlagButton = 0x01u;

// HID Report Descriptor: Mouse Collection (Report ID 2, 8B) + Touch Pad Collection (Report ID 0x3f, 255B).
constexpr uint8_t kDescriptor[] = {
    0x05, 0x01,                   // Usage Page (Generic Desktop)
    0x09, 0x02,                   // Usage (Mouse)
    0xa1, 0x01,                   // Collection (Application)
    0x09, 0x01,                   //   Usage (Pointer)
    0xa1, 0x00,                   //   Collection (Physical)
    0x85, kReportId,              //     Report ID (2)
    0x05, 0x09,                   //     Usage Page (Button)
    0x19, 0x01, 0x29, 0x03,       //     Usage Minimum (1), Maximum (3)
    0x15, 0x00, 0x25, 0x01,       //     Logical Minimum (0), Maximum (1)
    0x95, 0x03, 0x75, 0x01,       //     Report Count (3), Size (1)
    0x81, 0x02,                   //     Input (Data, Variable, Absolute)
    0x95, 0x01, 0x75, 0x05,       //     Report Count (1), Size (5)
    0x81, 0x01,                   //     Input (Constant)
    0x05, 0x01,                   //     Usage Page (Generic Desktop)
    0x09, 0x30, 0x09, 0x31,       //     Usage (X), Usage (Y)
    0x15, 0x81, 0x25, 0x7f,       //     Logical Minimum (-127), Maximum (127)
    0x75, 0x08, 0x95, 0x02,       //     Report Size (8), Count (2)
    0x81, 0x06,                   //     Input (Data, Variable, Relative)
    0x95, 0x04, 0x75, 0x08,       //     Report Count (4), Size (8)
    0x81, 0x01,                   //     Input (Constant)
    0xc0,                         //   End Collection
    0xc0,                         // End Collection
    0x05, 0x0d,                   // Usage Page (Digitizer)
    0x09, 0x05,                   // Usage (Touch Pad)
    0xa1, 0x01,                   // Collection (Application)
    0x85, kVendorReportId,        //   Report ID (0x3f)
    0x06, 0x00, 0xff,             //   Usage Page (Vendor 0xff00)
    0x09, 0x0c,                   //   Usage (0x0c)
    0x15, 0x00, 0x26, 0xff, 0x00, //   Logical Minimum (0), Maximum (255)
    0x75, 0x08, 0x96, 0xff, 0x00, //   Report Size (8), Count (255)
    0x81, 0x02,                   //   Input (Data, Variable, Absolute)
    0xc0,                         // End Collection
};

namespace detail {

constexpr uint8_t kRegions[15] = {0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1e, 0x00,
                                  0x02, 0x14, 0x02, 0x01, 0x0e, 0x02, 0x00};
constexpr uint8_t kRegionParam[6] = {0x00, 0x00, 0x05, 0x00, 0xfc, 0x01};
constexpr uint8_t kInitReports[6] = {0xd1, 0xd3, 0xd0, 0xa1, 0xd9, 0x7f};

inline uint32_t payload(uint8_t id, const Mt2Geometry &g, uint8_t *p, bool enabled) {
  switch (id) {
    case 0x00:
    case 0x02:
      p[0] = enabled ? 0x01u : 0x00u;
      return 1u;
    case 0xc8:
      p[0] = 0x08;
      return 1u;
    case 0xd1:
      p[0] = kFamilyId;
      return 1u;
    case 0xd3:
      zero(p, 12u);
      p[0] = 1u;
      p[1] = kRows;
      p[2] = kColumns;
      p[3] = uint8_t(kBcd >> 8);
      p[4] = uint8_t(kBcd);
      putLe32(p + 8, kMaxPacket);
      return 12u;
    case 0xd0:
      for (unsigned i = 0; i < sizeof kRegions; ++i) p[i] = kRegions[i];
      return uint32_t(sizeof kRegions);
    case 0xa1:
      for (unsigned i = 0; i < sizeof kRegionParam; ++i) p[i] = kRegionParam[i];
      return uint32_t(sizeof kRegionParam);
    case 0xd9:
      putLe32(p, uint32_t(4 * g.wq));
      putLe32(p + 4, uint32_t(4 * g.hq));
      putLe16(p + 8, uint32_t(uint16_t(int16_t(-2 * g.wq))));
      putLe16(p + 10, uint32_t(uint16_t(int16_t(kYCentre - 2 * g.hq))));
      putLe16(p + 12, uint32_t(uint16_t(int16_t(2 * g.wq))));
      putLe16(p + 14, uint32_t(uint16_t(int16_t(kYCentre + 2 * g.hq))));
      return 16u;
    case 0x7f:
      zero(p, 4u);
      return 4u;
    default:
      return 0u;
  }
}

}  // namespace detail

// Feature answer with report ID in buf[0]. Returns full report bytes, 0 if unsupported or cap insufficient.
inline uint32_t featureReport(uint8_t id, uint8_t query, uint8_t *buf, uint32_t cap, bool enabled = true,
                              uint32_t scalePct = kScaleMinPct) {
  const Mt2Geometry g = makeGeometry(scalePct);
  uint8_t p[kMaxFeatureBytes] = {};
  if (!buf) return 0u;
  if (id == 0x01u) {
    uint32_t payloadLen = 0u;
    if (query == 0xdbu) {
      const uint32_t full = featureReport(0xdbu, 0u, p, sizeof p, enabled, scalePct);
      payloadLen = full ? full - 1u : 0u;
    } else if (query != 0x01u) {
      payloadLen = detail::payload(query, g, p, enabled);
    }
    if (cap < 5u || !payloadLen) return 0u;
    buf[0] = 0x01u;
    buf[1] = query;
    buf[2] = 0x00u;
    putLe16(buf + 3, payloadLen);
    return 5u;
  }
  if (id == 0xdbu) {
    if (cap < 74u) return 0u;
    buf[0] = 0xdbu;
    buf[1] = 0x01u;
    uint32_t at = 2u;
    for (unsigned i = 0; i < sizeof detail::kInitReports; ++i) {
      const uint8_t subId = detail::kInitReports[i];
      const uint32_t n = detail::payload(subId, g, p, enabled);
      if (at + 3u + n > cap) return 0u;
      putLe16(buf + at, n + 1u);
      buf[at + 2] = subId;
      for (uint32_t k = 0; k < n; ++k) buf[at + 3u + k] = p[k];
      at += 3u + n;
    }
    return at;
  }
  const uint32_t n = detail::payload(id, g, p, enabled);
  if (!n || cap < n + 1u) return 0u;
  buf[0] = id;
  for (uint32_t k = 0; k < n; ++k) buf[1u + k] = p[k];
  return n + 1u;
}

class Mt2Features {
 public:
  enum class GetStatus : uint8_t { ok, shortBuffer, unknown };

  bool enabled = true;
  uint8_t query = 0;
  uint32_t scalePct = kScaleMinPct;

  GetStatus get(uint8_t id, uint8_t *buf, uint32_t cap, uint32_t &outLen) const {
    outLen = 0u;
    uint8_t full[kMaxFeatureBytes] = {};
    const uint32_t need = featureReport(id, query, full, uint32_t(sizeof full), enabled, scalePct);
    if (!need) return GetStatus::unknown;
    if (!buf || cap < need) return GetStatus::shortBuffer;
    for (uint32_t i = 0; i < need; ++i) buf[i] = full[i];
    outLen = need;
    return GetStatus::ok;
  }

  // Accepts mode toggles (0x00/0x02) and property query selectors (0x01); accepts other feature writes cleanly.
  bool set(uint8_t id, const uint8_t *data, uint32_t len, bool &modeChanged) {
    modeChanged = false;
    if (!data || len == 0u) return false;
    if (id == 0x01u) {
      query = (len >= 2u && data[0] == 0x01u) ? data[1] : data[0];
      return true;
    }
    if (id == 0x00u || id == 0x02u) {
      const uint8_t v = (len >= 2u && data[0] == id) ? data[1] : data[0];
      const bool next = (v != 0u);
      modeChanged = (next != enabled);
      enabled = next;
      return true;
    }
    return true;
  }
};

// ----------------------------------------------------------------------------- WN8030 0x19 Reassembly & Backward-Anchored Pacer
struct TpContact {
  uint8_t id = 0;
  bool tip = false;
  bool inRange = false;
  bool confident = false;
  int32_t x = 0;
  int32_t y = 0;
};

struct TpFrame {
  static constexpr unsigned kMaxSlots = 6u;
  uint8_t buttons = 0;
  unsigned count = 0;
  uint64_t timeUs = 0;
  TpContact c[kMaxSlots] = {};
};

class TpAssembler {
 public:
  static constexpr uint64_t kTailTimeoutUs = 15000ull;

  // Feeds one 27-byte 0x19 packet. Returns true when a complete logical TpFrame is ready in `out`.
  bool feed(const uint8_t *tp, uint64_t nowUs, TpFrame &out) {
    if (!tp) return false;
    if (expectTail_ && nowUs > headUs_ && (nowUs - headUs_) > kTailTimeoutUs) {
      ++expiredTails_;
      expectTail_ = false;
    }
    const uint8_t cnt = tp[26];
    const uint8_t btns = tp[1] & 3u;
    if (cnt == 0u) {
      if (expectTail_) {
        const unsigned tailSlots = pending_.count > 3u ? (pending_.count - 3u) : 0u;
        for (unsigned s = 0; s < tailSlots && s < kFingers; ++s)
          pending_.c[3u + s] = decodeSlot(tp + 2u + 8u * s);
        pending_.buttons |= btns;
        pending_.timeUs = nowUs;
        expectTail_ = false;
        ++assembledMulti_;
        out = pending_;
        return true;
      }
      out = TpFrame{};
      out.buttons = btns;
      out.count = 0u;
      out.timeUs = nowUs;
      return true;
    }
    if (cnt <= kFingers) {
      if (expectTail_) {
        ++droppedTails_;
        expectTail_ = false;
      }
      out = TpFrame{};
      out.buttons = btns;
      out.count = cnt;
      out.timeUs = nowUs;
      for (unsigned s = 0; s < cnt; ++s) out.c[s] = decodeSlot(tp + 2u + 8u * s);
      return true;
    }
    // Head of a >3 finger continuation pair (next 0x19 with count==0 provides remaining slots).
    if (expectTail_) ++droppedTails_;
    pending_ = TpFrame{};
    pending_.buttons = btns;
    pending_.count = cnt > TpFrame::kMaxSlots ? TpFrame::kMaxSlots : cnt;
    pending_.timeUs = nowUs;
    for (unsigned s = 0; s < kFingers; ++s) pending_.c[s] = decodeSlot(tp + 2u + 8u * s);
    expectTail_ = true;
    headUs_ = nowUs;
    return false;
  }

  void reset() {
    expectTail_ = false;
    pending_ = TpFrame{};
    headUs_ = 0;
  }

  bool expectingTail() const { return expectTail_; }
  uint32_t assembledMulti() const { return assembledMulti_; }
  uint32_t droppedTails() const { return droppedTails_; }
  uint32_t expiredTails() const { return expiredTails_; }

 private:
  static TpContact decodeSlot(const uint8_t *p) {
    TpContact c;
    c.tip = (p[0] & 1u) != 0u;
    c.inRange = (p[0] & 2u) != 0u;
    c.confident = (p[0] & 4u) != 0u;
    c.id = p[1];
    c.x = int32_t(le16(p + 4));
    c.y = int32_t(le16(p + 6));
    return c;
  }

  TpFrame pending_ = {};
  uint64_t headUs_ = 0;
  bool expectTail_ = false;
  uint32_t assembledMulti_ = 0, droppedTails_ = 0, expiredTails_ = 0;
};

class TpPacer {
 public:
  static constexpr uint64_t kMinStepUs = 1000ull;
  static constexpr uint64_t kMinBatchStepUs = 4000ull;
  static constexpr uint64_t kMaxBatchStepUs = 15000ull;

  void configure(uint64_t periodUs) {
    if (periodUs < kMinBatchStepUs) periodUs = kMinBatchStepUs;
    if (periodUs > kMaxBatchStepUs) periodUs = kMaxBatchStepUs;
    periodUs_ = periodUs;
  }

  // Distributes batchCount >= 1 logical frames backward from nowUs with zero drops and strict >= 1 ms spacing.
  void pace(unsigned batchCount, uint64_t nowUs, uint64_t *outUs) {
    if (!batchCount || !outUs) return;
    if (batchCount == 1u) {
      uint64_t t = nowUs;
      if (haveLast_ && t < lastEmittedUs_ + kMinStepUs) t = lastEmittedUs_ + kMinStepUs;
      outUs[0] = t;
      lastEmittedUs_ = t;
      haveLast_ = true;
      return;
    }
    uint64_t stepUs = periodUs_;
    if (haveLast_ && nowUs > lastEmittedUs_) {
      const uint64_t span = nowUs - lastEmittedUs_;
      const uint64_t ideal = span / batchCount;
      if (ideal < stepUs) stepUs = ideal;
      if (stepUs < kMinBatchStepUs && span >= uint64_t(batchCount) * kMinBatchStepUs) stepUs = kMinBatchStepUs;
    }
    if (stepUs < kMinStepUs) stepUs = kMinStepUs;
    if (stepUs > kMaxBatchStepUs) stepUs = kMaxBatchStepUs;

    uint64_t totalSpan = stepUs * (batchCount - 1u);
    uint64_t startUs = nowUs > totalSpan ? (nowUs - totalSpan) : 0ull;
    if (haveLast_ && startUs < lastEmittedUs_ + kMinStepUs) startUs = lastEmittedUs_ + kMinStepUs;
    if (startUs < nowUs && startUs + totalSpan > nowUs) {
      uint64_t fit = (nowUs - startUs) / (batchCount - 1u);
      if (fit < kMinStepUs) fit = kMinStepUs;
      stepUs = fit;
      totalSpan = stepUs * (batchCount - 1u);
    }

    if (startUs + totalSpan <= nowUs) {
      for (unsigned i = 0; i + 1u < batchCount; ++i) outUs[i] = startUs + uint64_t(i) * stepUs;
      outUs[batchCount - 1u] = nowUs;
    } else {
      for (unsigned i = 0; i < batchCount; ++i) outUs[i] = startUs + uint64_t(i) * stepUs;
    }
    if (haveLast_ && outUs[0] < lastEmittedUs_ + kMinStepUs) outUs[0] = lastEmittedUs_ + kMinStepUs;
    for (unsigned i = 1u; i < batchCount; ++i) {
      if (outUs[i] < outUs[i - 1u] + kMinStepUs) outUs[i] = outUs[i - 1u] + kMinStepUs;
    }
    lastEmittedUs_ = outUs[batchCount - 1u];
    haveLast_ = true;
  }

  void advanceTo(uint64_t tsUs) {
    if (!haveLast_ || tsUs > lastEmittedUs_) lastEmittedUs_ = tsUs;
    haveLast_ = true;
  }

  void reset() {
    haveLast_ = false;
    lastEmittedUs_ = 0;
  }

  uint64_t periodUs() const { return periodUs_; }
  uint64_t lastEmittedUs() const { return lastEmittedUs_; }

 private:
  uint64_t periodUs_ = kDefaultIntervalUs;
  uint64_t lastEmittedUs_ = 0;
  bool haveLast_ = false;
};

// ----------------------------------------------------------------------------- Clean-Room MIT MT2 Encoder
enum TrackState : uint8_t { kTrackFree = 0, kTrackDown, kTrackBreaking, kTrackBroken };

struct Mt2Track {
  uint8_t state = kTrackFree, mtId = 0, finger = 0, palm = 0, fresh = 0, seen = 0, enteredActive = 0;
  uint8_t ptpId = 0;
  int32_t x = 0, y = 0;
  int32_t startX = 0, startY = 0;
  int32_t vx = 0, vy = 0;
  int16_t x13 = 0, y13 = 0;
  uint32_t maxTravelUm = 0;
};

struct Mt2Stats {
  uint32_t frames = 0, tickFrames = 0, emptyFrames = 0, touches = 0, palms = 0, lifts = 0, vanished = 0;
  uint32_t jumps = 0, dropped = 0, duplicateIds = 0, resets = 0, maxContacts = 0, timestampBumps = 0, oorDropped = 0;
  uint32_t restingSuppressed = 0;
};

class Mt2Encoder {
 public:
  static constexpr uint32_t kSlotSwapJumpUm = 8000u;           // 8.0 mm minimum step for WN8030 silent slot-compaction hijack detection
  static constexpr uint32_t kMaxGapJumpUm = 45000u;            // 45.0 mm max travel across 16-80 ms I2C poll/keepalive gaps
  static constexpr uint32_t kRestUnlatchUm = 4000u;            // 4.0 mm deliberate thumb motion unlatches resting-thumb suppression
  static constexpr uint32_t kTwoFingerClickMaxSepUm = 45000u;  // 45.0 mm max separation for a 2-finger secondary click

  void configure(bool invertX, bool invertY, uint32_t scalePct = kScaleMinPct, bool restingThumb = true) {
    invertX_ = invertX;
    invertY_ = invertY;
    restingThumb_ = restingThumb;
    geom_ = makeGeometry(scalePct);
  }
  const Mt2Geometry &geometry() const { return geom_; }

  bool busy() const {
    if (button_) return true;
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state != kTrackFree) return true;
    return idlePending_;
  }

  bool needsTick() const {
    if (!haveTime_) return false;
    if (idlePending_) return true;
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state == kTrackBreaking || t_[i].state == kTrackBroken) return true;
    return false;
  }

  uint32_t tickWaitMs(uint64_t nowUs) const {
    if (!needsTick()) return 0u;
    const uint64_t elapsed = nowUs >= lastHostUs_ ? (nowUs - lastHostUs_) : 0ull;
    const uint64_t remUs = elapsed < kTickUs ? (kTickUs - elapsed) : 1000ull;
    const uint32_t ms = uint32_t((remUs + 999ull) / 1000ull);
    return ms ? ms : 1u;
  }

  // Counts active non-palm click fingers in `f` using Mt2Encoder's exact axis inversion, OOR bounds,
  // 256-bit duplicate-ID filter, born-confident track state (surviving 0x07 -> 0x03 flattening),
  // per-thumb latched resting suppression, and 45 mm wide-separation rule.
  uint32_t countClickFingers(const TpFrame &f) const {
    struct Cand {
      uint8_t id = 0;
      int32_t cx = 0, cy = 0;
      const Mt2Track *live = nullptr;
    };
    Cand cands[TpFrame::kMaxSlots] = {};
    unsigned candCount = 0u;
    uint64_t seenRawIds[4] = {};
    uint64_t reservedRestMask = 0u;
    bool aboveRest = false;

    for (unsigned i = 0; i < f.count && i < TpFrame::kMaxSlots; ++i) {
      const TpContact &raw = f.c[i];
      if (!markIdBit(seenRawIds, raw.id)) continue;
      if (!raw.tip || !inBounds(raw)) continue;
      const int32_t cx = transformX(raw.x);
      const int32_t cy = transformY(raw.y);
      if (cy >= int32_t(kRestY)) {
        for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) {
          if (rest_[k].active && rest_[k].ptpId == raw.id &&
              travelUm(rest_[k].x, rest_[k].y, cx, cy) <= kJumpUm) {
            reservedRestMask |= (1ull << k);
          }
        }
      }
      const Mt2Track *live = findLiveConst(raw.id);
      const bool nonPalm = live ? (live->palm == 0u) : raw.confident;
      if (!nonPalm) continue;
      if (cy < int32_t(kRestY)) aboveRest = true;
      cands[candCount++] = Cand{raw.id, cx, cy, live};
    }

    bool restUsed[TpFrame::kMaxSlots] = {};
    uint32_t confident = 0u;
    int32_t fx[2] = {}, fy[2] = {};

    for (unsigned i = 0; i < candCount; ++i) {
      const Cand &c = cands[i];
      if (restingThumb_ && c.cy >= int32_t(kRestY)) {
        const int rsIdx = findRestSlotIndex(c.id, c.cx, c.cy, restUsed, reservedRestMask);
        const RestSlot *rs = rsIdx >= 0 ? &rest_[rsIdx] : nullptr;
        const bool claimedByRest = restClaimsContact(rs, c.live, c.id, c.cx, c.cy);
        if (aboveRest) {
          if (claimedByRest || !c.live || (!c.live->enteredActive && c.live->maxTravelUm <= kRestUnlatchUm)) {
            if (claimedByRest && rsIdx >= 0) restUsed[rsIdx] = true;
            continue;
          }
        } else if (claimedByRest) {
          restUsed[rsIdx] = true;
          if (travelUm(rs->anchorX, rs->anchorY, c.cx, c.cy) <= kRestUnlatchUm)
            continue;
        }
      }
      if (confident < 2u) {
        fx[confident] = c.cx;
        fy[confident] = c.cy;
      }
      ++confident;
    }

    if (restingThumb_ && confident == 2u) {
      if (distSqUm(fx[0], fy[0], fx[1], fy[1]) >
          uint64_t(kTwoFingerClickMaxSepUm) * uint64_t(kTwoFingerClickMaxSepUm))
        return 1u;
    }
    return confident;
  }

  uint32_t encodeFrame(const TpFrame &f, uint64_t nowUs, uint8_t out[kMaxReportBytes]) {
    const uint64_t hostDtUs = (haveTime_ && nowUs > lastHostUs_) ? (nowUs - lastHostUs_) : kDefaultIntervalUs;
    const uint32_t ts = stamp(nowUs);
    button_ = f.buttons != 0u ? 1u : 0u;
    ++stats_.frames;
    for (unsigned i = 0; i < kMaxTracks; ++i) t_[i].seen = 0u;
    for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) rest_[k].matched = false;

    uint64_t preSeenIds[4] = {};
    uint64_t presentTipIds[4] = {};
    uint64_t reservedRestMask = 0u;
    bool aboveRest = false;
    for (unsigned i = 0; i < f.count && i < TpFrame::kMaxSlots; ++i) {
      const TpContact &raw = f.c[i];
      if (!markIdBit(preSeenIds, raw.id)) continue;
      if (!raw.tip || !inBounds(raw)) continue;
      (void)markIdBit(presentTipIds, raw.id);
      const int32_t cx = transformX(raw.x);
      const int32_t cy = transformY(raw.y);
      if (cy >= int32_t(kRestY)) {
        for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) {
          if (rest_[k].active && rest_[k].ptpId == raw.id &&
              travelUm(rest_[k].x, rest_[k].y, cx, cy) <= kJumpUm) {
            reservedRestMask |= (1ull << k);
          }
        }
      } else {
        const Mt2Track *live = findLiveConst(raw.id);
        if (raw.confident || (live && !live->palm)) aboveRest = true;
      }
    }
    const uint32_t maxJump = effectiveJumpUm(hostDtUs);

    uint64_t seenRawIds[4] = {};
    for (unsigned i = 0; i < f.count && i < TpFrame::kMaxSlots; ++i) {
      const TpContact &raw = f.c[i];
      if (!markIdBit(seenRawIds, raw.id)) {
        ++stats_.duplicateIds;
        continue;
      }
      if (!inBounds(raw)) {
        ++stats_.oorDropped;
        // Explicit OOR contract: OOR tip=true is dropped without moving/creating a track (breaking any
        // prior track via vanished/seen==0); OOR tip=false marks seen=2 so lift freezes at last valid coords.
        if (!raw.tip) {
          if (Mt2Track *tr = findLive(raw.id)) tr->seen = 2u;
        }
        continue;
      }
      const int32_t cx = transformX(raw.x);
      const int32_t cy = transformY(raw.y);
      if (!raw.tip) {
        if (Mt2Track *tr = findLive(raw.id)) {
          // Freeze at last valid tip=1 coordinates so stale/collapsed lift slots cannot snap cursor back.
          tr->seen = 2u;
        }
        continue;
      }
      if (restingThumb_ && cy >= int32_t(kRestY)) {
        bool usedMask[TpFrame::kMaxSlots] = {};
        for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) usedMask[k] = rest_[k].matched;
        const int rsIdx = findRestSlotIndex(raw.id, cx, cy, usedMask, reservedRestMask);
        RestSlot *rs = rsIdx >= 0 ? &rest_[rsIdx] : nullptr;
        Mt2Track *cand = findLive(raw.id);
        const bool claimedByRest = restClaimsContact(rs, cand, raw.id, cx, cy);
        if (aboveRest) {
          if (claimedByRest || !cand || (!cand->enteredActive && cand->maxTravelUm <= kRestUnlatchUm)) {
            RestSlot *dst = claimedByRest ? rs : allocRestSlot();
            if (dst) {
              dst->active = true;
              dst->matched = true;
              dst->ptpId = raw.id;
              dst->x = cx;
              dst->y = cy;
              // Continuously refresh liftoff anchor while upper finger is active so slow thumb creep
              // during a long drag never exceeds kRestUnlatchUm immediately on upper-finger liftoff.
              dst->anchorX = cx;
              dst->anchorY = cy;
            }
            if (cand) {
              cand->state = kTrackBreaking;
              cand->seen = 3u;
            }
            ++stats_.restingSuppressed;
            continue;
          }
        } else if (claimedByRest) {
          if (travelUm(rs->anchorX, rs->anchorY, cx, cy) <= kRestUnlatchUm) {
            rs->matched = true;
            rs->ptpId = raw.id;
            rs->x = cx;
            rs->y = cy;
            ++stats_.restingSuppressed;
            continue;
          }
          *rs = RestSlot{};
        }
      }
      Mt2Track *tr = findLive(raw.id);
      if (tr) {
        const uint32_t stepUm = travelUm(tr->x, tr->y, cx, cy);
        if (stepUm > maxJump || isSlotHijack(tr, cx, cy, stepUm, maxJump, presentTipIds)) {
          ++stats_.jumps;
          tr->state = kTrackBreaking;  // detach old ID at prior position; allocate new touch below
          tr->seen = 3u;
          tr = nullptr;
        } else {
          tr->seen = 1u;
          tr->vx = cx - tr->x;
          tr->vy = cy - tr->y;
          tr->x = cx;
          tr->y = cy;
          tr->x13 = toX13(cx, geom_.wq);
          tr->y13 = toY13(cy, geom_.hq);
          if (cy < int32_t(kRestY)) tr->enteredActive = 1u;
          const uint32_t dispUm = travelUm(tr->startX, tr->startY, cx, cy);
          if (dispUm > tr->maxTravelUm) tr->maxTravelUm = dispUm;
          // Note: NEVER mutate a born-confident finger (!tr->palm) into kFingerPalm mid-stroke when WN8030
          // drops raw.confident (0x07 -> 0x03) as the finger flattens pushing forward; mutating an active
          // finger to kFingerPalm triggers MultitouchHID's retroactive palm-rollback cursor snap-back.
          continue;
        }
      }
      Mt2Track *slot = nullptr;
      for (unsigned j = 0; j < kMaxTracks && !slot; ++j)
        if (t_[j].state == kTrackFree) slot = &t_[j];
      if (!slot) {
        ++stats_.dropped;
        continue;
      }
      const uint8_t id = allocId();
      if (!id) {
        ++stats_.dropped;
        continue;
      }
      *slot = Mt2Track{};
      slot->mtId = id;
      slot->palm = raw.confident ? 0u : 1u;
      slot->finger = slot->palm ? kFingerPalm : allocFinger();
      slot->state = kTrackDown;
      slot->fresh = 1u;
      slot->seen = 1u;
      slot->enteredActive = cy < int32_t(kRestY) ? 1u : 0u;
      slot->ptpId = raw.id;
      slot->x = cx;
      slot->y = cy;
      slot->startX = cx;
      slot->startY = cy;
      slot->vx = 0;
      slot->vy = 0;
      slot->x13 = toX13(cx, geom_.wq);
      slot->y13 = toY13(cy, geom_.hq);
      slot->maxTravelUm = 0u;
      ++stats_.touches;
      if (slot->palm) ++stats_.palms;
    }
    for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) {
      if (rest_[k].active && !rest_[k].matched) rest_[k] = RestSlot{};
    }
    return emit(out, ts, true);
  }

  uint32_t tick(uint64_t nowUs, uint8_t out[kMaxReportBytes]) {
    if (!haveTime_) return 0u;
    bool lifting = false;
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state == kTrackBreaking || t_[i].state == kTrackBroken) lifting = true;
    if (!lifting && !idlePending_) return 0u;
    if (nowUs >= lastHostUs_ && nowUs - lastHostUs_ < kTickUs) return 0u;
    const uint32_t ts = stamp(nowUs);
    ++stats_.tickFrames;
    if (!lifting) {
      idlePending_ = false;
      clearRestSlots();
      ++stats_.emptyFrames;
      writeHeader(out, ts, button_ != 0u);
      return kHeaderBytes + kFrameHeaderBytes;
    }
    return emit(out, ts, false);
  }

  uint32_t empty(uint64_t nowUs, uint8_t out[kMaxReportBytes]) {
    if (busy()) return 0u;
    clearRestSlots();
    const uint32_t ts = stamp(nowUs);
    ++stats_.emptyFrames;
    writeHeader(out, ts, false);
    return kHeaderBytes + kFrameHeaderBytes;
  }

  // Synthesizes a clean break frame releasing any active button/tracks (safe across reset/detach/sleep).
  uint32_t resetRelease(uint64_t nowUs, uint8_t out[kMaxReportBytes]) {
    ++stats_.resets;
    clearRestSlots();
    bool any = button_ != 0u;
    button_ = 0u;
    for (unsigned i = 0; i < kMaxTracks; ++i) {
      if (t_[i].state == kTrackDown || t_[i].state == kTrackBreaking) {
        t_[i].state = kTrackBreaking;
        any = true;
      } else if (t_[i].state == kTrackBroken) {
        any = true;
      }
    }
    if (!any) return 0u;
    const uint32_t ts = stamp(nowUs);
    return emit(out, ts, false);
  }

  const Mt2Stats &stats() const { return stats_; }
  uint32_t lastTs21() const { return lastTs21_; }

  static int16_t toX13(int32_t x, int32_t wq = kWq) {
    x = clampCoord(x, int32_t(kTouchXMax));
    return int16_t(((int64_t(x) * (2 * wq) + int64_t(kTouchXMax) / 2) / int64_t(kTouchXMax)) - wq);
  }
  static int16_t toY13(int32_t y, int32_t hq = kHq) {
    y = clampCoord(y, int32_t(kTouchYMax));
    return int16_t(hq - ((int64_t(y) * (2 * hq) + int64_t(kTouchYMax) / 2) / int64_t(kTouchYMax)));
  }

 private:
  struct RestSlot {
    bool active = false;
    bool matched = false;
    uint8_t ptpId = 0;
    int32_t x = 0, y = 0;
    int32_t anchorX = 0, anchorY = 0;
  };

  static int32_t clampCoord(int32_t v, int32_t hi) { return v < 0 ? 0 : (v > hi ? hi : v); }

  static bool inBounds(const TpContact &raw) {
    return raw.x >= 0 && raw.x <= int32_t(kTouchXMax) &&
           raw.y >= 0 && raw.y <= int32_t(kTouchYMax);
  }

  int32_t transformX(int32_t x) const {
    return clampCoord(invertX_ ? int32_t(kTouchXMax) - x : x, int32_t(kTouchXMax));
  }
  int32_t transformY(int32_t y) const {
    return clampCoord(invertY_ ? int32_t(kTouchYMax) - y : y, int32_t(kTouchYMax));
  }

  static bool hasIdBit(const uint64_t set[4], uint8_t id) {
    return (set[id >> 6] & (1ull << (id & 63u))) != 0ull;
  }
  static bool markIdBit(uint64_t set[4], uint8_t id) {
    const uint64_t bit = 1ull << (id & 63u);
    if (set[id >> 6] & bit) return false;
    set[id >> 6] |= bit;
    return true;
  }

  static uint32_t effectiveJumpUm(uint64_t hostDtUs) {
    if (hostDtUs <= 10000ull || hostDtUs > 80000ull) return kJumpUm;
    const uint64_t scaled = uint64_t(kJumpUm) + (hostDtUs - 10000ull) * 5ull / 3ull;
    return scaled > kMaxGapJumpUm ? kMaxGapJumpUm : uint32_t(scaled);
  }

  static uint32_t travelUm(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    const int64_t dx = int64_t(x1 > x0 ? x1 - x0 : x0 - x1);
    const int64_t dy = int64_t(y1 > y0 ? y1 - y0 : y0 - y1);
    const uint64_t ux = uint64_t(dx) * (kWidthHmm * 10ull) / kTouchXMax;
    const uint64_t uy = uint64_t(dy) * (kHeightHmm * 10ull) / kTouchYMax;
    const uint64_t m = ux > uy ? ux : uy;
    return m > 0xffffffffu ? 0xffffffffu : uint32_t(m);
  }

  static uint64_t distSqUm(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    const uint64_t dx = uint64_t(x1 > x0 ? x1 - x0 : x0 - x1);
    const uint64_t dy = uint64_t(y1 > y0 ? y1 - y0 : y0 - y1);
    const uint64_t ux = dx * (kWidthHmm * 10ull) / kTouchXMax;
    const uint64_t uy = dy * (kHeightHmm * 10ull) / kTouchYMax;
    return ux * ux + uy * uy;
  }

  // Detects genuine WN8030 silent slot compaction (when one finger lifts and firmware compacts a
  // surviving finger's coordinates into `tr->ptpId` without keeping that finger's own ptpId active)
  // while never clamping fast multi-finger scroll or Mission Control swipe liftoffs.
  bool isSlotHijack(const Mt2Track *tr, int32_t cx, int32_t cy, uint32_t stepUm,
                    uint32_t maxJump, const uint64_t presentTipIds[4]) const {
    if (stepUm <= kSlotSwapJumpUm) return false;
    const int32_t predTrX = clampCoord(tr->x + tr->vx, int32_t(kTouchXMax));
    const int32_t predTrY = clampCoord(tr->y + tr->vy, int32_t(kTouchYMax));
    if (travelUm(predTrX, predTrY, cx, cy) <= kSlotSwapJumpUm) return false;
    const uint64_t dTrSq = distSqUm(tr->x, tr->y, cx, cy);
    const uint64_t dTrPredSq = distSqUm(predTrX, predTrY, cx, cy);
    const uint64_t bestTrSq = dTrSq < dTrPredSq ? dTrSq : dTrPredSq;
    for (unsigned j = 0; j < kMaxTracks; ++j) {
      const Mt2Track &other = t_[j];
      if (&other == tr || other.state != kTrackDown || other.fresh) continue;
      if (hasIdBit(presentTipIds, other.ptpId)) continue;
      if (travelUm(other.x, other.y, cx, cy) > maxJump) continue;
      const int32_t predOtherX = clampCoord(other.x + other.vx, int32_t(kTouchXMax));
      const int32_t predOtherY = clampCoord(other.y + other.vy, int32_t(kTouchYMax));
      const uint64_t dOtherSq = distSqUm(other.x, other.y, cx, cy);
      const uint64_t dOtherPredSq = distSqUm(predOtherX, predOtherY, cx, cy);
      const uint64_t bestOtherSq = dOtherSq < dOtherPredSq ? dOtherSq : dOtherPredSq;
      if (bestOtherSq < bestTrSq) return true;
    }
    return false;
  }

  bool restClaimsContact(const RestSlot *rs, const Mt2Track *cand, uint8_t rawId,
                         int32_t cx, int32_t cy) const {
    if (!rs) return false;
    if (!cand || rs->ptpId == rawId) return true;
    if (!cand->enteredActive && cand->maxTravelUm <= kRestUnlatchUm) return true;
    if (travelUm(cand->x, cand->y, cx, cy) <= kSlotSwapJumpUm) return false;
    const int32_t predX = clampCoord(cand->x + cand->vx, int32_t(kTouchXMax));
    const int32_t predY = clampCoord(cand->y + cand->vy, int32_t(kTouchYMax));
    if (travelUm(predX, predY, cx, cy) <= kSlotSwapJumpUm) return false;
    const uint64_t dCandSq = distSqUm(cand->x, cand->y, cx, cy);
    const uint64_t dPredSq = distSqUm(predX, predY, cx, cy);
    const uint64_t bestCandSq = dCandSq < dPredSq ? dCandSq : dPredSq;
    return distSqUm(rs->x, rs->y, cx, cy) < bestCandSq;
  }

  int findRestSlotIndex(uint8_t ptpId, int32_t cx, int32_t cy,
                        const bool used[TpFrame::kMaxSlots], uint64_t reservedRestMask) const {
    for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) {
      if (rest_[k].active && !used[k] && rest_[k].ptpId == ptpId &&
          travelUm(rest_[k].x, rest_[k].y, cx, cy) <= kJumpUm)
        return int(k);
    }
    int best = -1;
    uint32_t bestUm = kRestUnlatchUm + 1u;
    for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) {
      const RestSlot &rs = rest_[k];
      if (!rs.active || used[k] || (reservedRestMask & (1ull << k))) continue;
      const uint32_t d = travelUm(rs.anchorX, rs.anchorY, cx, cy);
      if (d <= kRestUnlatchUm && d < bestUm) {
        best = int(k);
        bestUm = d;
      }
    }
    return best;
  }

  RestSlot *allocRestSlot() {
    for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k)
      if (!rest_[k].active) return &rest_[k];
    return nullptr;
  }

  void clearRestSlots() {
    for (unsigned k = 0; k < TpFrame::kMaxSlots; ++k) rest_[k] = RestSlot{};
  }

  // Strict monotonic 21-bit millisecond clock: floors short-burst report delta to 6 ms to avoid velocity
  // spikes while bounding cumulative synthetic lead (<= 18 ms) and recovering onto the wall-clock anchor.
  uint32_t stamp(uint64_t nowUs) {
    constexpr uint64_t kMinReportStepUs = 6000ull;
    constexpr uint64_t kMaxSyntheticLeadUs = 18000ull;
    constexpr uint64_t kIdleResetGapUs = 100000ull;
    uint64_t t = 1000000ull;
    bool reanchor = false;
    if (!haveTime_) {
      anchorHostUs_ = nowUs;
      anchorDevUs_ = t;
    } else {
      if (nowUs < lastHostUs_ + 1000ull) ++stats_.timestampBumps;
      const uint64_t host = (nowUs > lastHostUs_) ? (nowUs - lastHostUs_) : 0ull;
      if (host > kIdleResetGapUs) {
        t = devUs_ + kIdleResetGapUs;
        reanchor = true;
      } else {
        const uint64_t realTarget = (nowUs > anchorHostUs_) ? (anchorDevUs_ + (nowUs - anchorHostUs_)) : devUs_;
        if (realTarget >= devUs_ + kMinReportStepUs) {
          t = realTarget;
          reanchor = true;
        } else if (devUs_ + kMinReportStepUs <= realTarget + kMaxSyntheticLeadUs) {
          t = devUs_ + kMinReportStepUs;
        } else {
          const uint64_t capT = realTarget + kMaxSyntheticLeadUs;
          t = capT > devUs_ + 1000ull ? capT : (devUs_ + 1000ull);
        }
      }
    }
    uint64_t ms = t / 1000ull;
    if (haveTime_ && ms <= lastMs_) {
      ms = lastMs_ + 1ull;
      t = ms * 1000ull;
      ++stats_.timestampBumps;
    }
    uint32_t ts21 = uint32_t(ms) & 0x1fffffu;
    if (haveTime_ && ts21 == lastTs21_) {
      ms += 1ull;
      t = ms * 1000ull;
      ts21 = uint32_t(ms) & 0x1fffffu;
      ++stats_.timestampBumps;
    }
    if (reanchor) {
      anchorHostUs_ = nowUs;
      anchorDevUs_ = t;
    }
    haveTime_ = true;
    devUs_ = t;
    lastMs_ = ms;
    lastTs21_ = ts21;
    lastHostUs_ = nowUs;
    return ts21;
  }

  Mt2Track *findLive(uint8_t ptpId) {
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state == kTrackDown && t_[i].ptpId == ptpId) return &t_[i];
    return nullptr;
  }

  const Mt2Track *findLiveConst(uint8_t ptpId) const {
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state == kTrackDown && t_[i].ptpId == ptpId) return &t_[i];
    return nullptr;
  }

  bool idUsed(uint8_t id) const {
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state != kTrackFree && t_[i].mtId == id) return true;
    return false;
  }

  uint8_t allocId() {
    for (unsigned n = 0; n < kLiveIds; ++n) {
      const uint8_t id = nextId_;
      nextId_ = uint8_t(nextId_ % kLiveIds + 1u);
      if (!idUsed(id)) return id;
    }
    return 0u;
  }

  uint8_t allocFinger() const {
    static const uint8_t order[5] = {2u, 3u, 4u, 5u, 1u};
    for (unsigned o = 0; o < 5u; ++o) {
      bool taken = false;
      for (unsigned i = 0; i < kMaxTracks; ++i)
        if (t_[i].state == kTrackDown && !t_[i].palm && t_[i].finger == order[o]) taken = true;
      if (!taken) return order[o];
    }
    return kFingerIndex;
  }

  void writeHeader(uint8_t *out, uint32_t ts21, bool active) const {
    zero(out, kHeaderBytes);
    out[0] = kReportId;
    out[7] = active ? 0x03u : 0x02u;
    out[8] = kFrameId;
    out[9] = uint8_t(((ts21 & 0x1fu) << 3) | (button_ ? kFlagButton : 0u));
    out[10] = uint8_t(ts21 >> 5);
    out[11] = uint8_t(ts21 >> 13);
  }

  static void writeContact(uint8_t *p, const Mt2Track &t, uint32_t stage) {
    const uint32_t x = uint32_t(uint16_t(t.x13)) & 0x1fffu;
    const uint32_t y = uint32_t(uint16_t(t.y13)) & 0x1fffu;
    const bool down = stage <= kStageTouch;
    p[0] = uint8_t(x);
    p[1] = uint8_t(((x >> 8) & 0x1fu) | ((y & 7u) << 5));
    p[2] = uint8_t(y >> 3);
    p[3] = uint8_t(((y >> 11) & 3u) | ((t.finger & 7u) << 2) | ((stage & 7u) << 5));
    p[4] = down ? kCodeMajor : 0u;
    p[5] = down ? kCodeMinor : 0u;
    p[6] = down ? kCodeSize : 0u;
    p[7] = down ? kCodePressure : 0u;
    p[8] = uint8_t((t.mtId & 0x0fu) | (kCodeAngle << 5));
  }

  uint32_t emit(uint8_t out[kMaxReportBytes], uint32_t ts21, bool deviceFrame) {
    uint32_t k = 0u, down = 0u;
    uint8_t *p = out + kHeaderBytes + kFrameHeaderBytes;
    for (unsigned i = 0; i < kMaxTracks; ++i) {
      Mt2Track &t = t_[i];
      uint32_t stage = 0u;
      switch (t.state) {
        case kTrackDown:
          if (!deviceFrame || t.seen == 1u) {
            stage = t.fresh ? kStageMake : kStageTouch;
            t.fresh = 0u;
            ++down;
          } else {
            stage = kStageBreak;
            if (t.seen == 0u) ++stats_.vanished;
            else ++stats_.lifts;
            t.state = kTrackBroken;
          }
          break;
        case kTrackBreaking:
          stage = kStageBreak;
          t.state = kTrackBroken;
          break;
        case kTrackBroken:
          stage = kStageOut;
          t.state = kTrackFree;
          break;
        default:
          continue;
      }
      writeContact(p + k * kContactBytes, t, stage);
      ++k;
    }
    writeHeader(out, ts21, down != 0u || button_ != 0u);
    if (k > stats_.maxContacts) stats_.maxContacts = k;
    idlePending_ = (k != 0u && !activeTracksRemaining());
    return kHeaderBytes + kFrameHeaderBytes + k * kContactBytes;
  }

  bool activeTracksRemaining() const {
    if (button_) return true;
    for (unsigned i = 0; i < kMaxTracks; ++i)
      if (t_[i].state != kTrackFree) return true;
    return false;
  }

  Mt2Track t_[kMaxTracks] = {};
  RestSlot rest_[TpFrame::kMaxSlots] = {};
  uint8_t nextId_ = 1u, button_ = 0u;
  bool invertX_ = false, invertY_ = false, restingThumb_ = true;
  bool haveTime_ = false, idlePending_ = false;
  uint64_t devUs_ = 0, lastHostUs_ = 0, lastMs_ = 0, anchorHostUs_ = 0, anchorDevUs_ = 0;
  uint32_t lastTs21_ = 0;
  Mt2Geometry geom_ = makeGeometry(kScaleMinPct);
  Mt2Stats stats_ = {};
};
}  // namespace mt2
}  // namespace pianokeyboard

#endif
