// SPDX-License-Identifier: GPL-2.0-or-later
// CTA-861 extended EDID parser (HDMI 1.4 VSDB 0x000C03, HDMI 2.0 HF-VSDB 0xC45DD8,
// YCbCr 4:2:0 VDB/CMDB, Short Audio Descriptors, WhateverGreen RGB8 policy,
// 2-lane Pin D 8.64 Gbps fallback, and SM8750 DPU/MMCX mode budget filter).
// Pure freestanding C++20 for both PianoDp.kext and Linux host unit tests.
#pragma once
#ifndef PIANO_DP_EDID_QUIRKS_H
#define PIANO_DP_EDID_QUIRKS_H

#include <stddef.h>
#include <stdint.h>

namespace pianodp {
namespace edid_quirks {

constexpr uint8_t kCtaExtensionTag = 0x02u;
constexpr uint32_t kHdmi14Oui = 0x000C03u;
constexpr uint32_t kHdmiForumOui = 0xC45DD8u;

// SM8750 DP / DPU physical limits (aligned with DpEdid.h / DpExternalModes.h / DpuDpScanout.cpp).
constexpr uint32_t kDpRbrKhz = 162000u;
constexpr uint32_t kDpHbrKhz = 270000u;
constexpr uint32_t kDpHbr2Khz = 540000u;
constexpr uint32_t kDpHbr3Khz = 810000u;
constexpr uint32_t kDpTuSize = 64u;
constexpr uint32_t kDpTuMaxValidSymbols = 62u;
constexpr uint32_t kDpuMaxSinglePipeWidth = 2560u;
constexpr uint32_t kDpuMaxTotalWidth = 3840u;
constexpr uint32_t kDpuMaxHeight = 2160u;
constexpr uint32_t kDpuMinVBlank = 24u;
constexpr uint32_t kDpuMdpOppMaxKhz = 575000u;
constexpr uint32_t kDpExternalMaxPixelKhz = 594000u;
constexpr uint32_t kPinD2LaneHbr2PayloadKbps = kDpHbr2Khz * 2u * 8u;   // 8,640,000 kbps
constexpr uint32_t kPinC4LaneHbr2PayloadKbps = kDpHbr2Khz * 4u * 8u;   // 17,280,000 kbps

enum class PixelEncoding : uint8_t {
  Rgb8 = 0,
  Rgb10 = 1,
  Ycbcr420 = 2,
};

struct CtaSad {
  bool valid = false;
  uint8_t formatCode = 0;      // 1 = LPCM, 2 = AC3, 6 = AAC, 10 = E-AC3, ...
  uint8_t maxChannels = 0;     // 1..8
  uint8_t rateMask = 0;        // b0:32, b1:44.1, b2:48, b3:88.2, b4:96, b5:176.4, b6:192 kHz
  uint8_t lpcmBitMask = 0;     // b0:16b, b1:20b, b2:24b (for formatCode == 1)
  uint32_t maxBitrateKbps = 0; // compressed formats (formatCode 2..8)

  bool supportsRateHz(uint32_t hz) const {
    switch (hz) {
      case 32000u: return (rateMask & 0x01u) != 0;
      case 44100u: return (rateMask & 0x02u) != 0;
      case 48000u: return (rateMask & 0x04u) != 0;
      case 88200u: return (rateMask & 0x08u) != 0;
      case 96000u: return (rateMask & 0x10u) != 0;
      case 176400u: return (rateMask & 0x20u) != 0;
      case 192000u: return (rateMask & 0x40u) != 0;
      default: return false;
    }
  }
};

struct CtaEdidCaps {
  static constexpr size_t kMaxVics = 64u;
  static constexpr size_t kMaxSads = 16u;

  bool parsedCta = false;
  uint8_t ctaRevision = 0;
  uint32_t checksumWarnings = 0;
  bool badHeaderQuirkIgnored = false;

  // CTA byte 3 flags (note: WhateverGreen avoids YCbCr unless forced/required).
  bool underscan = false;
  bool basicAudio = false;
  bool sinkYcbcr444 = false;
  bool sinkYcbcr422 = false;
  bool quantizationSelectableRgb = false;  // VCDB bit 6 (QS)

  // HDMI 1.4 VSDB (OUI 0x000C03).
  bool hasHdmi14Vsdb = false;
  uint16_t hdmiPhysicalAddr = 0;
  uint32_t hdmi14MaxTmdsKhz = 0;
  bool hdmi14Dc48 = false;
  bool hdmi14Dc36 = false;
  bool hdmi14Dc30 = false;
  bool hdmi14DcY444 = false;
  uint8_t hdmi14VicMask = 0;  // b0..b3 => HDMI VIC 1..4 (4K30/4K25/4K24/4K24SMPTE)

  // HDMI 2.0 HF-VSDB (OUI 0xC45DD8).
  bool hasHfVsdb = false;
  uint8_t hfVersion = 0;
  uint32_t hfMaxTmdsKhz = 0;
  bool scdcPresent = false;
  bool readRequestCapable = false;
  bool y420Dc30 = false;
  bool y420Dc36 = false;
  bool y420Dc48 = false;

  // Video & YCbCr 4:2:0 VICs.
  uint8_t vdbVics[kMaxVics]{};
  size_t vdbVicCount = 0;
  uint8_t nativeVic = 0;
  uint8_t y420OnlyVics[32]{};
  size_t y420OnlyVicCount = 0;
  uint8_t y420CapMap[8]{};  // Bit i corresponds to VDB index i (< 64).

  // Audio SADs + speaker allocation.
  CtaSad sads[kMaxSads]{};
  size_t sadCount = 0;
  uint16_t speakerMask = 0;

  bool hasAudio() const {
    return basicAudio || sadCount > 0;
  }

  bool supportsLpcmAudio(uint32_t rateHz = 48000u, uint8_t channels = 2u, uint8_t bitDepth = 16u) const {
    for (size_t i = 0; i < sadCount; ++i) {
      const CtaSad &s = sads[i];
      if (!s.valid || s.formatCode != 1u) {
        continue;
      }
      if (s.maxChannels < channels || !s.supportsRateHz(rateHz)) {
        continue;
      }
      const uint8_t needBit = (bitDepth <= 16u) ? 0x01u : (bitDepth <= 20u ? 0x02u : 0x04u);
      if ((s.lpcmBitMask & needBit) != 0) {
        return true;
      }
    }
    return false;
  }

  uint32_t maxSinkTmdsKhz() const {
    uint32_t cap = hfMaxTmdsKhz;
    if (hdmi14MaxTmdsKhz > cap) {
      cap = hdmi14MaxTmdsKhz;
    }
    if (cap == 0 && (hasHdmi14Vsdb || hasHfVsdb)) {
      return 165000u;
    }
    return cap;
  }

  bool supportsY420ForVic(uint8_t vic) const {
    if (vic == 0) {
      return false;
    }
    for (size_t i = 0; i < y420OnlyVicCount; ++i) {
      if (y420OnlyVics[i] == vic) {
        return true;
      }
    }
    for (size_t i = 0; i < vdbVicCount; ++i) {
      if (vdbVics[i] == vic) {
        return (y420CapMap[i / 8u] & (1u << (i % 8u))) != 0;
      }
    }
    return false;
  }

  bool supportsVic(uint8_t vic) const {
    if (vic == 0) {
      return false;
    }
    for (size_t i = 0; i < vdbVicCount; ++i) {
      if (vdbVics[i] == vic) {
        return true;
      }
    }
    return supportsY420ForVic(vic);
  }
};

inline bool edidBlockChecksumOk(const uint8_t *block128) {
  if (!block128) {
    return false;
  }
  uint8_t sum = 0;
  for (size_t i = 0; i < 128u; ++i) {
    sum = static_cast<uint8_t>(sum + block128[i]);
  }
  return sum == 0;
}

inline void parseCtaExtensionBlock(const uint8_t *block128, CtaEdidCaps &caps) {
  if (!block128 || block128[0] != kCtaExtensionTag) {
    return;
  }
  if (!edidBlockChecksumOk(block128)) {
    // Real-world USB-C HDMI dongles occasionally patch physical address/VSDB without updating checksum:
    // record a warning instead of discarding valid CTA audio/HDMI/VIC tables.
    ++caps.checksumWarnings;
  }
  caps.parsedCta = true;
  caps.ctaRevision = block128[1];
  const uint8_t dtdOffset = block128[2];
  const uint8_t flags = block128[3];
  caps.underscan = caps.underscan || ((flags & 0x80u) != 0);
  caps.basicAudio = caps.basicAudio || ((flags & 0x40u) != 0);
  caps.sinkYcbcr444 = caps.sinkYcbcr444 || ((flags & 0x20u) != 0);
  caps.sinkYcbcr422 = caps.sinkYcbcr422 || ((flags & 0x10u) != 0);

  if (dtdOffset <= 4u) {
    return;
  }
  const size_t dbcEnd = (dtdOffset <= 127u) ? static_cast<size_t>(dtdOffset) : 127u;
  size_t pos = 4u;
  while (pos < dbcEnd) {
    const uint8_t hdr = block128[pos];
    const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x07u);
    const size_t len = hdr & 0x1fu;
    ++pos;
    if (pos + len > dbcEnd) {
      caps.badHeaderQuirkIgnored = true;
      break;
    }
    const uint8_t *p = block128 + pos;

    if (tag == 1u) {
      // Short Audio Descriptors (3 bytes each).
      for (size_t i = 0; i + 3u <= len && caps.sadCount < CtaEdidCaps::kMaxSads; i += 3u) {
        CtaSad &s = caps.sads[caps.sadCount++];
        s.valid = true;
        s.formatCode = static_cast<uint8_t>((p[i] >> 3) & 0x0fu);
        s.maxChannels = static_cast<uint8_t>((p[i] & 0x07u) + 1u);
        s.rateMask = static_cast<uint8_t>(p[i + 1u] & 0x7fu);
        if (s.formatCode == 1u) {
          s.lpcmBitMask = static_cast<uint8_t>(p[i + 2u] & 0x07u);
        } else if (s.formatCode >= 2u && s.formatCode <= 8u) {
          s.maxBitrateKbps = static_cast<uint32_t>(p[i + 2u]) * 8u;
        }
      }
    } else if (tag == 2u) {
      // Video Data Block (1 byte per VIC).
      for (size_t i = 0; i < len && caps.vdbVicCount < CtaEdidCaps::kMaxVics; ++i) {
        const uint8_t raw = p[i];
        const bool isExt = (raw >= 193u && raw <= 219u);
        const uint8_t vic = isExt ? raw : static_cast<uint8_t>(raw & 0x7fu);
        if (!isExt && (raw & 0x80u) != 0 && caps.nativeVic == 0) {
          caps.nativeVic = vic;
        }
        if (vic != 0) {
          caps.vdbVics[caps.vdbVicCount++] = vic;
        }
      }
    } else if (tag == 3u && len >= 3u) {
      // Vendor-Specific Data Block (24-bit IEEE OUI little-endian in bytes 0..2).
      const uint32_t oui = static_cast<uint32_t>(p[0]) |
                           (static_cast<uint32_t>(p[1]) << 8) |
                           (static_cast<uint32_t>(p[2]) << 16);
      if (oui == kHdmi14Oui && len >= 5u) {
        caps.hasHdmi14Vsdb = true;
        caps.hdmiPhysicalAddr = static_cast<uint16_t>((static_cast<uint16_t>(p[3]) << 8) | p[4]);
        if (len >= 6u) {
          caps.hdmi14Dc48 = (p[5] & 0x40u) != 0;
          caps.hdmi14Dc36 = (p[5] & 0x20u) != 0;
          caps.hdmi14Dc30 = (p[5] & 0x10u) != 0;
          caps.hdmi14DcY444 = (p[5] & 0x08u) != 0;
        }
        if (len >= 7u && p[6] != 0) {
          caps.hdmi14MaxTmdsKhz = static_cast<uint32_t>(p[6]) * 5000u;
        }
        if (len >= 8u && (p[7] & 0x20u) != 0) {
          size_t idx = 8u;
          if ((p[7] & 0x80u) != 0) idx += 2u;  // Video/Audio latency fields
          if ((p[7] & 0x40u) != 0) idx += 2u;  // Interlaced latency fields
          if (idx + 1u < len) {
            // p[idx] holds 3D_present / 3D_Multi_present / Image_Size; p[idx+1] holds HDMI_VIC_LEN [7:5].
            const size_t vicCount = (p[idx + 1u] >> 5) & 0x07u;
            idx += 2u;
            for (size_t k = 0; k < vicCount && idx + k < len; ++k) {
              const uint8_t hvic = p[idx + k];
              if (hvic >= 1u && hvic <= 4u) {
                caps.hdmi14VicMask = static_cast<uint8_t>(caps.hdmi14VicMask | (1u << (hvic - 1u)));
              }
            }
          }
        }
      } else if (oui == kHdmiForumOui && len >= 5u) {
        caps.hasHfVsdb = true;
        caps.hfVersion = p[3];
        if (p[4] != 0) {
          caps.hfMaxTmdsKhz = static_cast<uint32_t>(p[4]) * 5000u;
        }
        if (len >= 6u) {
          caps.scdcPresent = (p[5] & 0x80u) != 0;
          caps.readRequestCapable = (p[5] & 0x40u) != 0;
        }
        if (len >= 7u) {
          caps.y420Dc30 = (p[6] & 0x01u) != 0;
          caps.y420Dc36 = (p[6] & 0x02u) != 0;
          caps.y420Dc48 = (p[6] & 0x04u) != 0;
        }
      }
    } else if (tag == 4u && len >= 1u) {
      caps.speakerMask = static_cast<uint16_t>(p[0] | ((len >= 2u) ? (static_cast<uint16_t>(p[1]) << 8) : 0u));
    } else if (tag == 7u && len >= 2u) {
      const uint8_t extTag = p[0];
      if (extTag == 0u) {
        // Video Capability Data Block (VCDB): QS bit (bit 6) => selectable full/limited RGB quantization.
        caps.quantizationSelectableRgb = (p[1] & 0x40u) != 0;
      } else if (extTag == 0x0Eu) {
        // YCbCr 4:2:0 Video Data Block (VICs supported only at Y420).
        for (size_t i = 1u; i < len && caps.y420OnlyVicCount < 32u; ++i) {
          if (p[i] != 0) {
            caps.y420OnlyVics[caps.y420OnlyVicCount++] = p[i];
          }
        }
      } else if (extTag == 0x0Fu) {
        // YCbCr 4:2:0 Capability Map Data Block: 1 bit per preceding VDB entry.
        for (size_t b = 1u; b < len && (b - 1u) < 8u; ++b) {
          caps.y420CapMap[b - 1u] = static_cast<uint8_t>(caps.y420CapMap[b - 1u] | p[b]);
        }
      }
    }

    pos += len;
  }
}

inline void parseCtaEdidBlocks(const uint8_t *edidBytes, size_t totalBytes, CtaEdidCaps &out) {
  out = CtaEdidCaps{};
  if (!edidBytes || totalBytes < 256u) {
    return;
  }
  const size_t blockCount = totalBytes / 128u;
  for (size_t b = 1u; b < blockCount; ++b) {
    const uint8_t *blk = edidBytes + b * 128u;
    if (blk[0] == kCtaExtensionTag) {
      parseCtaExtensionBlock(blk, out);
    }
  }
}

// Timing + Link + DPU + Branch budget evaluation (zero heap, host & kernel identical).
struct ModeCandidate {
  uint32_t pixelKhz = 0;
  uint16_t hActive = 0;
  uint16_t hBlank = 0;
  uint16_t hSyncWidth = 0;
  uint16_t vActive = 0;
  uint16_t vBlank = 0;
  uint16_t refreshHz = 60;
  uint8_t vic = 0;
  bool interlaced = false;
};

struct LinkBudget {
  uint32_t dpRateKhz = kDpHbr2Khz;
  unsigned dpLanes = 4u;
  uint32_t branchMaxTmdsKhz = 0;  // 0 = pure DP / unconstrained TMDS
  uint32_t sinkMaxTmdsKhz = 0;    // 0 = pure DP / unconstrained sink TMDS
  bool isHdmiPath = false;
  bool branchSupportsY420 = false;
  bool allowY420Fallback = false;
  bool mmcxTurboReady = true;     // false caps pixel clock <= 300 MHz
  unsigned maxDpuPipes = 2u;      // 1 if DMA4 held by cursor & cannot yield; 2 when DMA4+DMA5 available
};

enum class RejectReason : uint8_t {
  Accepted = 0,
  InterlacedUnsupported,
  ExceedsDpuGeometry,
  OddHorizontalTiming,
  InsufficientVBlank,
  InsufficientDpuPipes,
  ExceedsDpuPixelClock,
  ExceedsMmcxPowerBudget,
  ExceedsBranchOrSinkTmds,
  ExceedsDpLinkTuBudget,
};

struct ModeDecision {
  bool accepted = false;
  PixelEncoding encoding = PixelEncoding::Rgb8;
  uint8_t misc0 = 0x20u;          // VESA MISC0: 0x20 = 8bpc RGB full-range, 0x26 = 8bpc CTA YCbCr
  unsigned pipesNeeded = 1u;
  uint32_t requiredLinkKbps = 0;
  uint32_t availableLinkKbps = 0;
  uint32_t tuValidSymbols = 0;
  RejectReason reason = RejectReason::Accepted;
};

inline uint8_t bitsPerPixelForEncoding(PixelEncoding enc) {
  switch (enc) {
    case PixelEncoding::Rgb8: return 24u;
    case PixelEncoding::Rgb10: return 30u;
    case PixelEncoding::Ycbcr420: return 12u;
    default: return 24u;
  }
}

inline uint8_t dpMisc0ForEncoding(PixelEncoding enc) {
  // VESA DP 1.4 MSA MISC0 bits [2:1] component format + [7:5] bpc:
  //   RGB 8bpc:       0x20 (bits 7:5 = 001 -> 8bpc, bits 2:1 = 00 -> RGB, bit 3 = 0 -> full range)
  //   RGB 10bpc:      0x40 (bits 7:5 = 010 -> 10bpc, RGB)
  //   YCbCr 8bpc:     0x26 (bits 7:5 = 001 -> 8bpc, bits 2:1 = 10 -> YCbCr422/BT601? Note DP 1.4 signals Y420 in VSC SDP)
  switch (enc) {
    case PixelEncoding::Rgb8: return 0x20u;
    case PixelEncoding::Rgb10: return 0x40u;
    case PixelEncoding::Ycbcr420: return 0x24u;
    default: return 0x20u;
  }
}

inline bool dpLinkFits(uint32_t pixelKhz, uint8_t bpp, uint32_t dpRateKhz, unsigned dpLanes,
                       uint32_t *outReqKbps = nullptr, uint32_t *outAvailKbps = nullptr,
                       uint32_t *outTuSymbols = nullptr) {
  const uint64_t avail = static_cast<uint64_t>(dpRateKhz) * dpLanes * 8ull;
  const uint64_t req = static_cast<uint64_t>(pixelKhz) * bpp;
  if (outReqKbps) *outReqKbps = static_cast<uint32_t>(req);
  if (outAvailKbps) *outAvailKbps = static_cast<uint32_t>(avail);
  if (avail == 0 || req == 0) {
    if (outTuSymbols) *outTuSymbols = kDpTuSize;
    return false;
  }
  const uint64_t tuFloor = (req * kDpTuSize) / avail;
  const uint64_t tuCeil = (req * kDpTuSize + avail - 1ull) / avail;
  if (outTuSymbols) *outTuSymbols = static_cast<uint32_t>(tuCeil);
  return tuFloor < kDpTuMaxValidSymbols && tuCeil <= kDpTuMaxValidSymbols;
}

inline ModeDecision evaluateMode(const ModeCandidate &m,
                                 const CtaEdidCaps &edidCaps,
                                 const LinkBudget &budget) {
  ModeDecision d{};
  if (m.interlaced) {
    d.reason = RejectReason::InterlacedUnsupported;
    return d;
  }
  if (m.hActive == 0 || m.vActive == 0 || m.hActive > kDpuMaxTotalWidth || m.vActive > kDpuMaxHeight) {
    d.reason = RejectReason::ExceedsDpuGeometry;
    return d;
  }
  const uint32_t hTotal = static_cast<uint32_t>(m.hActive) + m.hBlank;
  if ((m.hActive & 1u) != 0 || (hTotal & 1u) != 0 || (m.hSyncWidth & 1u) != 0) {
    d.reason = RejectReason::OddHorizontalTiming;
    return d;
  }
  if (m.vBlank < kDpuMinVBlank) {
    d.reason = RejectReason::InsufficientVBlank;
    return d;
  }
  d.pipesNeeded = (m.hActive > kDpuMaxSinglePipeWidth) ? 2u : 1u;
  if (d.pipesNeeded > budget.maxDpuPipes) {
    d.reason = RejectReason::InsufficientDpuPipes;
    return d;
  }
  // SM8750 DPU wide-bus supports pixel clocks up to 594 MHz when 2-pipe split,
  // or <= 575 MHz MDP core OPP per pipe.
  const uint32_t perPipePixelKhz = (m.pixelKhz + d.pipesNeeded - 1u) / d.pipesNeeded;
  if (m.pixelKhz > kDpExternalMaxPixelKhz || perPipePixelKhz > kDpuMdpOppMaxKhz) {
    d.reason = RejectReason::ExceedsDpuPixelClock;
    return d;
  }
  if (!budget.mmcxTurboReady && m.pixelKhz > 300000u) {
    d.reason = RejectReason::ExceedsMmcxPowerBudget;
    return d;
  }

  auto tryEncoding = [&](PixelEncoding enc, RejectReason &failReason) -> bool {
    const uint8_t bpp = bitsPerPixelForEncoding(enc);
    // TMDS character rate for HDMI: RGB8/Y420=1x or 0.5x pixel clock.
    const uint32_t tmdsPixelKhz = (enc == PixelEncoding::Ycbcr420) ? (m.pixelKhz / 2u) : m.pixelKhz;
    if (budget.isHdmiPath) {
      if (budget.branchMaxTmdsKhz > 0 && tmdsPixelKhz > budget.branchMaxTmdsKhz) {
        failReason = RejectReason::ExceedsBranchOrSinkTmds;
        return false;
      }
      if (budget.sinkMaxTmdsKhz > 0 && tmdsPixelKhz > budget.sinkMaxTmdsKhz) {
        failReason = RejectReason::ExceedsBranchOrSinkTmds;
        return false;
      }
    }
    if (!dpLinkFits(m.pixelKhz, bpp, budget.dpRateKhz, budget.dpLanes,
                    &d.requiredLinkKbps, &d.availableLinkKbps, &d.tuValidSymbols)) {
      failReason = RejectReason::ExceedsDpLinkTuBudget;
      return false;
    }
    d.accepted = true;
    d.encoding = enc;
    d.misc0 = dpMisc0ForEncoding(enc);
    d.reason = RejectReason::Accepted;
    return true;
  };

  // WhateverGreen policy: ALWAYS prefer full-range RGB8 first whenever link + TMDS caps permit,
  // avoiding macOS's washed-out YCbCr "monitor treated as TV" behavior.
  RejectReason rgbReason = RejectReason::Accepted;
  if (tryEncoding(PixelEncoding::Rgb8, rgbReason)) {
    return d;
  }

  // Fallback to YCbCr 4:2:0 ONLY when explicitly allowed, supported by the sink's CTA-861 Y420 blocks,
  // and passed through by the branch/converter (e.g. 4K60 over 2-lane Pin D or HDMI 2.0 dongle).
  if (budget.allowY420Fallback && edidCaps.supportsY420ForVic(m.vic) &&
      (!budget.isHdmiPath || budget.branchSupportsY420)) {
    RejectReason y420Reason = RejectReason::Accepted;
    if (tryEncoding(PixelEncoding::Ycbcr420, y420Reason)) {
      return d;
    }
  }

  d.accepted = false;
  d.reason = rgbReason;
  return d;
}

// Select highest-scoring mode from candidates: prefers higher pixels, then 60Hz, then RGB8 over Y420.
inline int selectBestExternalMode(const ModeCandidate *modes,
                                  size_t count,
                                  const CtaEdidCaps &edidCaps,
                                  const LinkBudget &budget,
                                  ModeDecision &outDecision) {
  outDecision = ModeDecision{};
  if (!modes || count == 0) {
    return -1;
  }
  int bestIdx = -1;
  uint64_t bestScore = 0;
  ModeDecision bestDec{};
  for (size_t i = 0; i < count; ++i) {
    const ModeDecision dec = evaluateMode(modes[i], edidCaps, budget);
    if (!dec.accepted) {
      continue;
    }
    const uint64_t pixels = static_cast<uint64_t>(modes[i].hActive) * modes[i].vActive;
    const uint64_t rgbTie = (dec.encoding == PixelEncoding::Rgb8) ? 1ull : 0ull;
    const uint64_t score = pixels * 65536ull + static_cast<uint64_t>(modes[i].refreshHz) * 4ull + rgbTie;
    if (bestIdx < 0 || score > bestScore) {
      bestIdx = static_cast<int>(i);
      bestScore = score;
      bestDec = dec;
    }
  }
  if (bestIdx >= 0) {
    outDecision = bestDec;
  }
  return bestIdx;
}

}  // namespace edid_quirks
}  // namespace pianodp

#endif  // PIANO_DP_EDID_QUIRKS_H
