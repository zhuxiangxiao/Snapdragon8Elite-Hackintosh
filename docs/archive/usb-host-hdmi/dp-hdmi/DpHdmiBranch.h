// SPDX-License-Identifier: GPL-2.0-or-later
// DPCD branch/protocol-converter probe, DP++/LSPCON I2C-over-AUX control,
// SINK_COUNT settling, and short-pulse IRQ_HPD decision engine for SM8750 PianoDp.
// Pure freestanding C++20 for both PianoDp.kext and Linux host unit tests.
#pragma once
#ifndef PIANO_DP_HDMI_BRANCH_H
#define PIANO_DP_HDMI_BRANCH_H

#include <stddef.h>
#include <stdint.h>

namespace pianodp {
namespace branch {

// DPCD branch / topology / IRQ_HPD registers (VESA DP 1.2 / 1.4).
constexpr uint32_t kDpcdDownstreamPortPresent = 0x00005u;
constexpr uint32_t kDpcdDownstreamPortCount = 0x00007u;
constexpr uint32_t kDpcdDownstreamPortCapBase = 0x00080u;
constexpr size_t kDpcdDownstreamPortCapMaxBytes = 16u;
constexpr uint32_t kDpcdSinkCount = 0x00200u;
constexpr uint32_t kDpcdDeviceServiceIrq = 0x00201u;
constexpr uint32_t kDpcdLane01Status = 0x00202u;
constexpr uint32_t kDpcdLane23Status = 0x00203u;
constexpr uint32_t kDpcdLaneAlignStatusUpdated = 0x00204u;
constexpr uint32_t kDpcdSinkStatus = 0x00205u;
constexpr uint32_t kDpcdBranchOui = 0x00500u;
constexpr size_t kDpcdBranchOuiBytes = 12u;

// DPCD bitfields.
constexpr uint8_t kDwnStrmPortPresent = 0x01u;
constexpr uint8_t kDwnStrmPortTypeMask = 0x06u;
constexpr uint8_t kDwnStrmPortTypeShift = 1u;
constexpr uint8_t kFormatConversion = 0x08u;
constexpr uint8_t kDetailedCapInfoAvailable = 0x10u;

constexpr uint8_t kDwnStrmPortCountMask = 0x0fu;
constexpr uint8_t kMsaTimingParIgnored = 0x40u;
constexpr uint8_t kOuiSupport = 0x80u;

constexpr uint8_t kDfpTypeMask = 0x07u;
constexpr uint8_t kDfpHpdAware = 0x08u;
constexpr uint8_t kDfpMaxBpcMask = 0x03u;
constexpr uint8_t kDfpHdmiYcbcr420PassThrough = 0x02u;
constexpr uint8_t kDfpHdmiYcbcr444To420Conv = 0x04u;

constexpr uint8_t kSinkCountCpReady = 0x40u;
constexpr uint8_t kSinkCountExtBit = 0x80u;
constexpr uint8_t kSinkCountLowMask = 0x3fu;

constexpr uint8_t kIrqAutomatedTest = 0x02u;
constexpr uint8_t kIrqCp = 0x04u;
constexpr uint8_t kIrqMcs = 0x10u;
constexpr uint8_t kIrqDownRepMsgRdy = 0x20u;
constexpr uint8_t kIrqUpReqMsgRdy = 0x40u;
constexpr uint8_t kIrqSinkSpecific = 0x80u;
constexpr uint8_t kIrqServiceW1cMask =
    kIrqAutomatedTest | kIrqCp | kIrqDownRepMsgRdy | kIrqUpReqMsgRdy | kIrqSinkSpecific;

constexpr uint8_t kLaneAlignInterlaneDone = 0x01u;
constexpr uint8_t kLaneAlignDownstreamPortChanged = 0x40u;
constexpr uint8_t kLaneAlignLinkStatusUpdated = 0x80u;
constexpr uint8_t kSinkStatusReceivePort0InSync = 0x01u;

// DP++ Dual-Mode / LSPCON I2C-over-AUX (7-bit address 0x40, drm_dp_dual_mode_helper).
constexpr uint8_t kDualModeI2cAddr = 0x40u;
constexpr uint8_t kDualModeHdmiIdReg = 0x00u;
constexpr size_t kDualModeHdmiIdBytes = 16u;
constexpr uint8_t kDualModeAdaptorIdReg = 0x10u;
constexpr uint8_t kDualModeMaxTmdsClockReg = 0x1du;
constexpr uint8_t kDualModeTmdsOenReg = 0x20u;
constexpr uint8_t kDualModeTmdsDisable = 0x01u;
constexpr uint8_t kDualModeLspconModeChange = 0x40u;
constexpr uint8_t kDualModeLspconCurrentMode = 0x41u;

constexpr uint8_t kDualModeRevType2Mask = 0xf0u;
constexpr uint8_t kDualModeRevType2 = 0xa0u;
constexpr uint8_t kDualModeTypeHasDpcd = 0x08u;
constexpr uint8_t kDualModeLspconMask = 0xf8u;
constexpr uint8_t kDualModeAdaptorTypeLspcon = kDualModeRevType2 | kDualModeTypeHasDpcd;  // 0xa8
constexpr uint8_t kDualModeLspconModePcon = 0x01u;

constexpr uint32_t kDualModeTmdsClockStepKhz = 2500u;  // drm_dp_dual_mode_max_tmds_clock: val * 5000 / 2
constexpr uint32_t kType1DefaultMaxTmdsKhz = 165000u;
constexpr uint32_t kType2DefaultMaxTmdsKhz = 300000u;
constexpr uint32_t kHdmi20MaxTmdsKhz = 600000u;

enum class BranchKind : uint8_t {
  NativeDp = 0,
  PassiveDpPlusPlusType1,
  PassiveDpPlusPlusType2,
  ActiveHdmiConverter,
  ActiveLspcon,
  VgaAnalog,
  DviConverter,
  UnknownBranch,
};

enum class DfpType : uint8_t {
  DisplayPort = 0,
  AnalogVga = 1,
  Dvi = 2,
  Hdmi = 3,
  NonEdid = 4,
  DpDualMode = 5,
  Wireless = 6,
  Reserved = 7,
};

enum class BranchVendor : uint8_t {
  Unknown = 0,
  Parade,
  MegaChips,
  Realtek,
  Ite,
  Chrontel,
  Synaptics,
  Apple,
};

struct BranchPortCap {
  bool valid = false;
  bool hpdAware = false;
  DfpType type = DfpType::DisplayPort;
  uint8_t maxBpc = 8;
  uint32_t maxTmdsKhz = 0;
  bool ycbcr420PassThrough = false;
  bool ycbcr444To420Conv = false;
};

struct BranchCaps {
  bool present = false;
  bool formatConversion = false;
  bool detailedCapInfo = false;
  bool ouiSupport = false;
  bool msaTimingParIgnored = false;
  uint8_t portCount = 0;
  uint8_t activePortIndex = 0;
  BranchPortCap ports[4]{};

  uint8_t oui[3]{};
  char deviceId[7]{};
  uint8_t hwRev = 0;
  uint8_t fwMajor = 0;
  uint8_t fwMinor = 0;
  BranchVendor vendor = BranchVendor::Unknown;
  bool requiresReceiverPowerKeepAlive = false;

  bool dualModeResponded = false;
  bool isType2DualMode = false;
  bool isLspcon = false;
  bool lspconPconActive = false;
  bool tmdsOutputEnabled = true;
  uint8_t dualModeAdaptorId = 0;
  uint32_t dualModeMaxTmdsKhz = 0;

  BranchKind kind = BranchKind::NativeDp;

  uint32_t effectiveMaxTmdsKhz() const {
    uint32_t best = 0;
    if (ports[activePortIndex].valid && ports[activePortIndex].maxTmdsKhz > 0) {
      best = ports[activePortIndex].maxTmdsKhz;
    }
    if (dualModeMaxTmdsKhz > 0) {
      if (best == 0 || dualModeMaxTmdsKhz < best) {
        best = dualModeMaxTmdsKhz;
      }
    }
    if (best == 0) {
      if (kind == BranchKind::PassiveDpPlusPlusType1 || kind == BranchKind::DviConverter) {
        return kType1DefaultMaxTmdsKhz;
      }
      if (kind == BranchKind::PassiveDpPlusPlusType2) {
        return kType2DefaultMaxTmdsKhz;
      }
      if (kind == BranchKind::ActiveLspcon && !lspconPconActive) {
        return kType2DefaultMaxTmdsKhz;
      }
    }
    return best;
  }

  uint8_t effectiveMaxBpc() const {
    if (ports[activePortIndex].valid && ports[activePortIndex].maxBpc >= 8) {
      return ports[activePortIndex].maxBpc;
    }
    return 8;
  }

  bool isHdmiLike() const {
    if (kind == BranchKind::PassiveDpPlusPlusType1 ||
        kind == BranchKind::PassiveDpPlusPlusType2 ||
        kind == BranchKind::ActiveHdmiConverter ||
        kind == BranchKind::ActiveLspcon) {
      return true;
    }
    return ports[activePortIndex].valid &&
           (ports[activePortIndex].type == DfpType::Hdmi ||
            ports[activePortIndex].type == DfpType::DpDualMode);
  }
};

struct BranchAuxOps {
  void *ctx = nullptr;
  bool (*auxRead)(void *ctx, uint32_t addr, uint8_t *buf, size_t len) = nullptr;
  bool (*auxWrite)(void *ctx, uint32_t addr, const uint8_t *buf, size_t len) = nullptr;
  bool (*i2cRead)(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *buf, size_t len) = nullptr;
  bool (*i2cWrite)(void *ctx, uint8_t addr7, uint8_t reg, const uint8_t *buf, size_t len) = nullptr;
  void (*delayUs)(void *ctx, uint32_t us) = nullptr;
};

enum class IrqHpdAction : uint8_t {
  NoAction = 0,
  ClearIrqOnly,
  WaitSinkSettle,
  DownstreamPlugged,
  DownstreamUnplugged,
  RetrainLink,
  EscalateFullReprobe,
};

struct IrqHpdDecision {
  IrqHpdAction action = IrqHpdAction::NoAction;
  bool clearServiceVector = false;
  uint8_t serviceAckMask = 0;
  bool sinkCountChanged = false;
  bool linkHealthy = true;
  bool downstreamPortChanged = false;
  uint8_t prevSinkCount = 0;
  uint8_t newSinkCount = 0;
  uint8_t retrainAttempts = 0;
};

constexpr const char *branchKindName(BranchKind kind) {
  switch (kind) {
    case BranchKind::NativeDp: return "native-dp";
    case BranchKind::PassiveDpPlusPlusType1: return "dp++-type1";
    case BranchKind::PassiveDpPlusPlusType2: return "dp++-type2";
    case BranchKind::ActiveHdmiConverter: return "active-hdmi";
    case BranchKind::ActiveLspcon: return "lspcon";
    case BranchKind::VgaAnalog: return "vga";
    case BranchKind::DviConverter: return "dvi";
    default: return "unknown-branch";
  }
}

// VESA DP 1.4 short-pulse IRQ_HPD timing window (0.5 ms .. 1.0 ms).
constexpr uint32_t kIrqHpdMinPulseUs = 500u;
constexpr uint32_t kIrqHpdMaxPulseUs = 1000u;

enum class HpdPulseKind : uint8_t {
  NoiseGlitch = 0,
  ShortIrq,
  LongHotplug,
};

inline HpdPulseKind classifyHpdPulseUs(uint32_t pulseUs) {
  if (pulseUs < kIrqHpdMinPulseUs) {
    return HpdPulseKind::NoiseGlitch;
  }
  if (pulseUs <= kIrqHpdMaxPulseUs) {
    return HpdPulseKind::ShortIrq;
  }
  return HpdPulseKind::LongHotplug;
}

constexpr const char *branchVendorName(BranchVendor v) {
  switch (v) {
    case BranchVendor::Parade: return "parade";
    case BranchVendor::MegaChips: return "megachips";
    case BranchVendor::Realtek: return "realtek";
    case BranchVendor::Ite: return "ite";
    case BranchVendor::Chrontel: return "chrontel";
    case BranchVendor::Synaptics: return "synaptics";
    case BranchVendor::Apple: return "apple";
    default: return "unknown";
  }
}

inline uint8_t decodeSinkCount(uint8_t rawByte, uint8_t dpcdRev) {
  if (dpcdRev >= 0x14u) {
    return static_cast<uint8_t>((rawByte & kSinkCountLowMask) | ((rawByte & kSinkCountExtBit) >> 1));
  }
  return static_cast<uint8_t>(rawByte & kSinkCountLowMask);
}

inline bool laneStatusHealthy(const uint8_t *laneBytes4, unsigned activeLanes) {
  if (!laneBytes4 || (activeLanes != 1u && activeLanes != 2u && activeLanes != 4u)) {
    return false;
  }
  if ((laneBytes4[0] & 0x07u) != 0x07u) {
    return false;
  }
  if (activeLanes >= 2u && (laneBytes4[0] & 0x70u) != 0x70u) {
    return false;
  }
  if (activeLanes == 4u && (laneBytes4[1] & 0x77u) != 0x77u) {
    return false;
  }
  return (laneBytes4[2] & kLaneAlignInterlaneDone) != 0;
}

inline BranchVendor classifyBranchVendor(const uint8_t oui[3], const char deviceId[7]) {
  // Verified DisplayPort branch IEEE OUIs:
  //   MegaChips America: 00:60:AD (LSPCON_VENDOR_MCA_OUI = 0x0060AD), 00:90:CC (MCDP/MegaChips branch)
  //   Parade Tech:       00:1C:F8 (LSPCON_VENDOR_PARADE_OUI = 0x001CF8)
  //   Apple:             00:10:FA (DP_BRANCH_DEVICE_ID_0010FA active adapter)
  if ((oui[0] == 0x00u && oui[1] == 0x60u && oui[2] == 0xADu) ||
      (oui[0] == 0x00u && oui[1] == 0x90u && oui[2] == 0xCCu)) {
    return BranchVendor::MegaChips;
  }
  if (oui[0] == 0x00u && oui[1] == 0x1Cu && oui[2] == 0xF8u) {
    return BranchVendor::Parade;
  }
  if (oui[0] == 0x00u && oui[1] == 0x10u && oui[2] == 0xFAu) {
    return BranchVendor::Apple;
  }
  // ASCII device-ID prefix matches (DPCD 0x00503..0x00508).
  auto startsWith = [&](const char *pfx) -> bool {
    for (size_t i = 0; pfx[i] != '\0' && i < 6u; ++i) {
      if (deviceId[i] != pfx[i]) {
        return false;
      }
    }
    return true;
  };
  if (startsWith("PS1") || startsWith("PS8") || startsWith("PARAD")) {
    return BranchVendor::Parade;
  }
  if (startsWith("MC2") || startsWith("MCD") || startsWith("STDP")) {
    return BranchVendor::MegaChips;
  }
  if (startsWith("RTK") || startsWith("RTD")) {
    return BranchVendor::Realtek;
  }
  if (startsWith("IT6")) {
    return BranchVendor::Ite;
  }
  if (startsWith("CH7")) {
    return BranchVendor::Chrontel;
  }
  if (startsWith("SYNA") || startsWith("VMM")) {
    return BranchVendor::Synaptics;
  }
  return BranchVendor::Unknown;
}

inline bool verifyDualModeSignature(const uint8_t *idBytes, size_t len) {
  static constexpr uint8_t kSig[16] = {
      'D', 'P', '-', 'H', 'D', 'M', 'I', ' ', 'A', 'D', 'A', 'P', 'T', 'O', 'R', 0x04u};
  if (!idBytes || len < sizeof(kSig)) {
    return false;
  }
  for (size_t i = 0; i < sizeof(kSig); ++i) {
    if (idBytes[i] != kSig[i]) {
      return false;
    }
  }
  return true;
}

inline BranchKind recomputeBranchKind(const BranchCaps &caps) {
  if (caps.isLspcon) {
    return BranchKind::ActiveLspcon;
  }
  if (caps.dualModeResponded) {
    return caps.isType2DualMode ? BranchKind::PassiveDpPlusPlusType2
                                : BranchKind::PassiveDpPlusPlusType1;
  }
  if (!caps.present) {
    return BranchKind::NativeDp;
  }
  const BranchPortCap &p = caps.ports[caps.activePortIndex];
  if (p.valid) {
    switch (p.type) {
      case DfpType::DisplayPort:
        return BranchKind::NativeDp;
      case DfpType::AnalogVga:
        return BranchKind::VgaAnalog;
      case DfpType::Dvi:
        return caps.formatConversion ? BranchKind::ActiveHdmiConverter : BranchKind::DviConverter;
      case DfpType::Hdmi:
        return BranchKind::ActiveHdmiConverter;
      case DfpType::DpDualMode:
        return caps.formatConversion ? BranchKind::ActiveHdmiConverter
                                     : BranchKind::PassiveDpPlusPlusType2;
      default:
        return BranchKind::UnknownBranch;
    }
  }
  return caps.formatConversion ? BranchKind::ActiveHdmiConverter : BranchKind::UnknownBranch;
}

inline void parseBranchDpcd(uint8_t portPresentByte,
                            uint8_t portCountByte,
                            const uint8_t *capBytes,
                            size_t capLen,
                            const uint8_t *ouiBytes12,
                            size_t ouiLen,
                            BranchCaps &out) {
  out = BranchCaps{};
  out.present = (portPresentByte & kDwnStrmPortPresent) != 0;
  out.formatConversion = (portPresentByte & kFormatConversion) != 0;
  out.detailedCapInfo = (portPresentByte & kDetailedCapInfoAvailable) != 0;
  out.portCount = static_cast<uint8_t>(portCountByte & kDwnStrmPortCountMask);
  out.msaTimingParIgnored = (portCountByte & kMsaTimingParIgnored) != 0;
  out.ouiSupport = (portCountByte & kOuiSupport) != 0;

  if (out.present) {
    const uint8_t coarseType = static_cast<uint8_t>((portPresentByte & kDwnStrmPortTypeMask) >> kDwnStrmPortTypeShift);
    unsigned parsed = 0;
    if (capBytes && capLen > 0) {
      if (out.detailedCapInfo) {
        const unsigned maxSlots = static_cast<unsigned>(capLen / 4u);
        const unsigned want = out.portCount > 0 ? (out.portCount < 4u ? out.portCount : 4u) : 1u;
        const unsigned n = want < maxSlots ? want : maxSlots;
        for (unsigned i = 0; i < n; ++i) {
          const uint8_t *c = capBytes + i * 4u;
          BranchPortCap &p = out.ports[i];
          p.valid = true;
          p.type = static_cast<DfpType>(c[0] & kDfpTypeMask);
          p.hpdAware = (c[0] & kDfpHpdAware) != 0;
          if (p.type == DfpType::Hdmi || p.type == DfpType::Dvi || p.type == DfpType::DpDualMode) {
            p.maxTmdsKhz = static_cast<uint32_t>(c[1]) * kDualModeTmdsClockStepKhz;
            switch (c[2] & kDfpMaxBpcMask) {
              case 0u: p.maxBpc = 8; break;
              case 1u: p.maxBpc = 10; break;
              case 2u: p.maxBpc = 12; break;
              default: p.maxBpc = 16; break;
            }
            p.ycbcr420PassThrough = (c[3] & kDfpHdmiYcbcr420PassThrough) != 0;
            p.ycbcr444To420Conv = (c[3] & kDfpHdmiYcbcr444To420Conv) != 0;
          }
          parsed = i + 1u;
        }
      } else {
        const unsigned want = out.portCount > 0 ? (out.portCount < 4u ? out.portCount : 4u) : 1u;
        const unsigned n = want < capLen ? want : static_cast<unsigned>(capLen);
        for (unsigned i = 0; i < n; ++i) {
          BranchPortCap &p = out.ports[i];
          p.valid = true;
          p.type = static_cast<DfpType>(capBytes[i] & kDfpTypeMask);
          p.hpdAware = (capBytes[i] & kDfpHpdAware) != 0;
          parsed = i + 1u;
        }
      }
    }
    if (parsed == 0) {
      out.ports[0].valid = true;
      switch (coarseType) {
        case 0u: out.ports[0].type = DfpType::DisplayPort; break;
        case 1u: out.ports[0].type = DfpType::AnalogVga; break;
        case 2u: out.ports[0].type = out.formatConversion ? DfpType::Hdmi : DfpType::Dvi; break;
        default: out.ports[0].type = DfpType::NonEdid; break;
      }
      parsed = 1u;
    }
    // Prefer an HDMI / DP++ DFP as active port if multiple DFPs exist on a hub.
    for (unsigned i = 0; i < parsed; ++i) {
      if (out.ports[i].type == DfpType::Hdmi || out.ports[i].type == DfpType::DpDualMode) {
        out.activePortIndex = static_cast<uint8_t>(i);
        break;
      }
    }
  }

  if (ouiBytes12 && ouiLen >= 9u) {
    out.oui[0] = ouiBytes12[0];
    out.oui[1] = ouiBytes12[1];
    out.oui[2] = ouiBytes12[2];
    for (size_t i = 0; i < 6u; ++i) {
      const uint8_t ch = ouiBytes12[3u + i];
      out.deviceId[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : ' ';
    }
    out.deviceId[6] = '\0';
    if (ouiLen >= 12u) {
      out.hwRev = ouiBytes12[9];
      out.fwMajor = ouiBytes12[10];
      out.fwMinor = ouiBytes12[11];
    }
    out.vendor = classifyBranchVendor(out.oui, out.deviceId);
    out.requiresReceiverPowerKeepAlive = (out.vendor == BranchVendor::Apple);
  }

  out.kind = recomputeBranchKind(out);
}

inline void parseDualModeRegisters(const uint8_t regs[32],
                                   size_t len,
                                   uint8_t lspconCurrentMode,
                                   bool hasLspconMode,
                                   BranchCaps &inout) {
  if (!verifyDualModeSignature(regs, len)) {
    return;
  }
  inout.dualModeResponded = true;
  if (len > kDualModeAdaptorIdReg) {
    const uint8_t id = regs[kDualModeAdaptorIdReg];
    inout.dualModeAdaptorId = id;
    inout.isType2DualMode = (id & kDualModeRevType2Mask) == kDualModeRevType2;
    inout.isLspcon = (id & kDualModeLspconMask) == kDualModeAdaptorTypeLspcon;
    if (inout.isType2DualMode && len > kDualModeMaxTmdsClockReg) {
      const uint8_t clkByte = regs[kDualModeMaxTmdsClockReg];
      inout.dualModeMaxTmdsKhz =
          clkByte != 0 ? static_cast<uint32_t>(clkByte) * kDualModeTmdsClockStepKhz
                       : kType2DefaultMaxTmdsKhz;
    } else if (!inout.isType2DualMode) {
      inout.dualModeMaxTmdsKhz = kType1DefaultMaxTmdsKhz;
    }
  } else {
    inout.dualModeMaxTmdsKhz = kType1DefaultMaxTmdsKhz;
  }
  if (hasLspconMode && inout.isLspcon) {
    inout.lspconPconActive = (lspconCurrentMode & kDualModeLspconModePcon) != 0;
  }
  inout.kind = recomputeBranchKind(inout);
}

inline bool probeBranchDevice(BranchAuxOps &ops,
                              uint8_t portPresent,
                              uint8_t portCountByte,
                              uint8_t dpcdRev,
                              BranchCaps &out) {
  uint8_t capBuf[kDpcdDownstreamPortCapMaxBytes]{};
  size_t capLen = 0;
  uint8_t ouiBuf[kDpcdBranchOuiBytes]{};
  size_t ouiLen = 0;

  if ((portPresent & kDwnStrmPortPresent) != 0 && ops.auxRead) {
    const size_t want = ((portPresent & kDetailedCapInfoAvailable) != 0) ? 16u : 4u;
    if (ops.auxRead(ops.ctx, kDpcdDownstreamPortCapBase, capBuf, want)) {
      capLen = want;
    } else if (want > 4u && ops.auxRead(ops.ctx, kDpcdDownstreamPortCapBase, capBuf, 4u)) {
      capLen = 4u;
    }
  }
  if ((portCountByte & kOuiSupport) != 0 && ops.auxRead) {
    if (ops.auxRead(ops.ctx, kDpcdBranchOui, ouiBuf, kDpcdBranchOuiBytes)) {
      ouiLen = kDpcdBranchOuiBytes;
    }
  }

  parseBranchDpcd(portPresent, portCountByte, capBuf, capLen, ouiBuf, ouiLen, out);
  (void)dpcdRev;

  if (!ops.i2cRead) {
    return true;
  }

  // Probe DP++ / LSPCON I2C-over-AUX 0x40 ID registers (0x00..0x1f).
  uint8_t dmRegs[32]{};
  bool dmOk = ops.i2cRead(ops.ctx, kDualModeI2cAddr, kDualModeHdmiIdReg, dmRegs, 16u);
  if (dmOk && verifyDualModeSignature(dmRegs, 16u)) {
    if (!ops.i2cRead(ops.ctx, kDualModeI2cAddr, kDualModeAdaptorIdReg, dmRegs + 16u, 16u)) {
      parseDualModeRegisters(dmRegs, 16u, 0, false, out);
      return true;
    }
    uint8_t lspconMode = 0;
    bool hasLspconMode = false;
    const uint8_t adaptorId = dmRegs[kDualModeAdaptorIdReg];
    if ((adaptorId & kDualModeLspconMask) == kDualModeAdaptorTypeLspcon) {
      hasLspconMode = ops.i2cRead(ops.ctx, kDualModeI2cAddr, kDualModeLspconCurrentMode, &lspconMode, 1u);
    }
    parseDualModeRegisters(dmRegs, sizeof(dmRegs), lspconMode, hasLspconMode, out);

    // Ensure TMDS output buffers are enabled on Type-2 dual-mode dongles (clear bit 0 at 0x20).
    if (out.isType2DualMode && ops.i2cWrite) {
      uint8_t tmdsOen = 0;
      if (ops.i2cRead(ops.ctx, kDualModeI2cAddr, kDualModeTmdsOenReg, &tmdsOen, 1u) &&
          (tmdsOen & kDualModeTmdsDisable) != 0) {
        tmdsOen = static_cast<uint8_t>(tmdsOen & ~kDualModeTmdsDisable);
        if (ops.i2cWrite(ops.ctx, kDualModeI2cAddr, kDualModeTmdsOenReg, &tmdsOen, 1u)) {
          out.tmdsOutputEnabled = true;
        }
      }
    }

    // Wake LSPCON into PCON (active HDMI 2.0 protocol converter) mode if currently LS.
    if (out.isLspcon && !out.lspconPconActive && ops.i2cWrite) {
      const uint8_t req = kDualModeLspconModePcon;
      if (ops.i2cWrite(ops.ctx, kDualModeI2cAddr, kDualModeLspconModeChange, &req, 1u)) {
        for (unsigned attempt = 0; attempt < 10u; ++attempt) {
          if (ops.delayUs) {
            ops.delayUs(ops.ctx, 5000u);
          }
          uint8_t cur = 0;
          if (ops.i2cRead(ops.ctx, kDualModeI2cAddr, kDualModeLspconCurrentMode, &cur, 1u) &&
              (cur & kDualModeLspconModePcon) != 0) {
            out.lspconPconActive = true;
            break;
          }
        }
      }
      out.kind = recomputeBranchKind(out);
    }
  }
  return true;
}

struct BranchHotplugTracker {
  uint8_t prevSinkCount = 0;
  uint8_t zeroSinkPolls = 0;
  uint8_t consecutiveRetrains = 0;
  uint8_t maxRetrains = 2;
  uint8_t maxZeroSinkSettlePolls = 6;
  bool branchPresent = false;
  bool downstreamAttached = false;

  void reset(bool isBranch, uint8_t initialSinkCount) {
    branchPresent = isBranch;
    prevSinkCount = initialSinkCount;
    downstreamAttached = (initialSinkCount > 0);
    zeroSinkPolls = 0;
    consecutiveRetrains = 0;
  }

  bool checkSinkSettle(uint8_t rawSinkByte, uint8_t dpcdRev, bool &nowAttached, bool &timedOut) {
    const uint8_t count = decodeSinkCount(rawSinkByte, dpcdRev);
    nowAttached = false;
    timedOut = false;
    if (count > 0) {
      prevSinkCount = count;
      downstreamAttached = true;
      zeroSinkPolls = 0;
      consecutiveRetrains = 0;
      nowAttached = true;
      return true;
    }
    ++zeroSinkPolls;
    if (zeroSinkPolls >= maxZeroSinkSettlePolls) {
      timedOut = true;
    }
    return false;
  }

  IrqHpdDecision evaluateIrqHpd(const uint8_t statusBytes6[6], unsigned activeLanes, uint8_t dpcdRev) {
    IrqHpdDecision d{};
    if (!statusBytes6) {
      return d;
    }
    const uint8_t newCount = decodeSinkCount(statusBytes6[0], dpcdRev);
    const uint8_t serviceVec = statusBytes6[1];
    const bool healthy = laneStatusHealthy(statusBytes6 + 2, activeLanes);
    const bool portChanged = (statusBytes6[4] & kLaneAlignDownstreamPortChanged) != 0;
    const bool rx0InSync = (statusBytes6[5] & kSinkStatusReceivePort0InSync) != 0;

    d.prevSinkCount = prevSinkCount;
    d.newSinkCount = newCount;
    d.sinkCountChanged = (newCount != prevSinkCount);
    d.linkHealthy = healthy;
    d.downstreamPortChanged = portChanged;
    d.serviceAckMask = static_cast<uint8_t>(serviceVec & kIrqServiceW1cMask);
    d.clearServiceVector = (d.serviceAckMask != 0);

    // 1. Downstream HDMI/DP monitor plugged behind an already-attached USB-C dongle (0 -> 1+).
    if (prevSinkCount == 0 && newCount > 0) {
      prevSinkCount = newCount;
      downstreamAttached = true;
      zeroSinkPolls = 0;
      consecutiveRetrains = 0;
      d.action = IrqHpdAction::DownstreamPlugged;
      return d;
    }

    // 2. Downstream monitor unplugged while USB-C dongle remains powered (1+ -> 0).
    if (newCount == 0) {
      if (downstreamAttached) {
        // If port change bit or rx0 unsync is signaled, commit downstream unplug immediately;
        // otherwise confirm via bounded debounce count before dropping the link.
        if (portChanged || !rx0InSync || zeroSinkPolls + 1u >= 2u) {
          prevSinkCount = 0;
          downstreamAttached = false;
          zeroSinkPolls = 0;
          consecutiveRetrains = 0;
          d.action = IrqHpdAction::DownstreamUnplugged;
          return d;
        }
        ++zeroSinkPolls;
        d.action = IrqHpdAction::WaitSinkSettle;
        return d;
      }
      prevSinkCount = 0;
      d.action = IrqHpdAction::WaitSinkSettle;
      return d;
    }

    // newCount >= 1 from here on.
    prevSinkCount = newCount;
    downstreamAttached = true;
    zeroSinkPolls = 0;

    // 3. Lane CR/EQ/symbol-lock loss -> bounded in-place retrain before full close/reprobe.
    if (!healthy) {
      if (consecutiveRetrains < maxRetrains) {
        ++consecutiveRetrains;
        d.retrainAttempts = consecutiveRetrains;
        d.action = IrqHpdAction::RetrainLink;
      } else {
        consecutiveRetrains = 0;
        d.action = IrqHpdAction::EscalateFullReprobe;
      }
      return d;
    }

    // 4. Healthy link but sink topology / downstream EDID changed (e.g. HDMI switch/AVR swap).
    consecutiveRetrains = 0;
    if (portChanged) {
      d.action = IrqHpdAction::DownstreamPlugged;
      return d;
    }

    // 5. Short IRQ_HPD with healthy link (CP_IRQ, AUTOMATED_TEST, SINK_SPECIFIC): ACK without drop!
    d.action = IrqHpdAction::ClearIrqOnly;
    return d;
  }
};

}  // namespace branch
}  // namespace pianodp

#endif  // PIANO_DP_HDMI_BRANCH_H
