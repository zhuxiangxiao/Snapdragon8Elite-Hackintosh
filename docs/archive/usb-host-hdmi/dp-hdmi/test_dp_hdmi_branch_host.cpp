// Host unit tests for DpHdmiBranch.h and DpEdidQuirks.h
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "DpHdmiBranch.h"
#include "DpEdidQuirks.h"

#ifdef TEST_PATCHED_DP
#include "DpExternalModes.h"
#include "DpEdid.h"
#endif

namespace {

using namespace pianodp::branch;
using namespace pianodp::edid_quirks;

struct MockAuxBus {
  uint8_t dpcdCap[16]{};
  uint8_t dpcdOui[12]{};
  uint8_t i2c40[128]{};
  bool ackCap = false;
  bool ackOui = false;
  bool ackI2c40 = false;
  int lspconReadsBeforeSwitch = 0;
  int writeTmdsOenCount = 0;
  int writeLspconCount = 0;
  uint32_t delayTotalUs = 0;

  static bool sAuxRead(void *ctx, uint32_t addr, uint8_t *buf, size_t len) {
    auto *self = static_cast<MockAuxBus *>(ctx);
    if (addr == kDpcdDownstreamPortCapBase && self->ackCap && len <= sizeof(self->dpcdCap)) {
      memcpy(buf, self->dpcdCap, len);
      return true;
    }
    if (addr == kDpcdBranchOui && self->ackOui && len <= sizeof(self->dpcdOui)) {
      memcpy(buf, self->dpcdOui, len);
      return true;
    }
    return false;
  }

  static bool sAuxWrite(void *, uint32_t, const uint8_t *, size_t) {
    return true;
  }

  static bool sI2cRead(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *buf, size_t len) {
    auto *self = static_cast<MockAuxBus *>(ctx);
    if (addr7 != kDualModeI2cAddr || !self->ackI2c40) {
      return false;
    }
    if (static_cast<size_t>(reg) + len > sizeof(self->i2c40)) {
      return false;
    }
    if (reg == kDualModeLspconCurrentMode && len == 1 && self->writeLspconCount > 0) {
      if (self->lspconReadsBeforeSwitch > 0) {
        --self->lspconReadsBeforeSwitch;
        buf[0] = 0x00u;  // Still transitioning from LS
      } else {
        buf[0] = kDualModeLspconModePcon;
      }
      return true;
    }
    memcpy(buf, self->i2c40 + reg, len);
    return true;
  }

  static bool sI2cWrite(void *ctx, uint8_t addr7, uint8_t reg, const uint8_t *buf, size_t len) {
    auto *self = static_cast<MockAuxBus *>(ctx);
    if (addr7 != kDualModeI2cAddr || !self->ackI2c40) {
      return false;
    }
    if (static_cast<size_t>(reg) + len > sizeof(self->i2c40)) {
      return false;
    }
    memcpy(self->i2c40 + reg, buf, len);
    if (reg == kDualModeTmdsOenReg) {
      ++self->writeTmdsOenCount;
    } else if (reg == kDualModeLspconModeChange) {
      ++self->writeLspconCount;
    }
    return true;
  }

  static void sDelayUs(void *ctx, uint32_t us) {
    static_cast<MockAuxBus *>(ctx)->delayTotalUs += us;
  }

  BranchAuxOps ops() {
    return BranchAuxOps{this, sAuxRead, sAuxWrite, sI2cRead, sI2cWrite, sDelayUs};
  }
};

void fillDualModeSig(uint8_t *buf) {
  static constexpr uint8_t kSig[16] = {
      'D', 'P', '-', 'H', 'D', 'M', 'I', ' ', 'A', 'D', 'A', 'P', 'T', 'O', 'R', 0x04u};
  memcpy(buf, kSig, sizeof(kSig));
}

void fixChecksum(uint8_t block[128]) {
  uint8_t sum = 0;
  for (size_t i = 0; i < 127u; ++i) {
    sum = static_cast<uint8_t>(sum + block[i]);
  }
  block[127] = static_cast<uint8_t>((256u - sum) & 0xFFu);
}

static void testBranchNativeDp() {
  MockAuxBus bus;
  BranchCaps caps;
  auto ops = bus.ops();
  assert(probeBranchDevice(ops, 0x00u, 0x00u, 0x14u, caps));
  assert(!caps.present);
  assert(caps.kind == BranchKind::NativeDp);
  assert(!caps.isHdmiLike());
}

static void testBranchPassiveType1() {
  MockAuxBus bus;
  bus.ackI2c40 = true;
  fillDualModeSig(bus.i2c40);
  bus.i2c40[kDualModeAdaptorIdReg] = 0x80u;  // Type 1
  BranchCaps caps;
  auto ops = bus.ops();
  assert(probeBranchDevice(ops, 0x05u, 0x01u, 0x12u, caps));
  assert(caps.dualModeResponded);
  assert(!caps.isType2DualMode);
  assert(caps.kind == BranchKind::PassiveDpPlusPlusType1);
  assert(caps.effectiveMaxTmdsKhz() == 165000u);
  assert(caps.isHdmiLike());
}

static void testBranchPassiveType2() {
  MockAuxBus bus;
  bus.ackI2c40 = true;
  fillDualModeSig(bus.i2c40);
  bus.i2c40[kDualModeAdaptorIdReg] = 0xA0u;     // Type 2
  bus.i2c40[kDualModeMaxTmdsClockReg] = 0x78u; // 120 * 2500 = 300 MHz
  bus.i2c40[kDualModeTmdsOenReg] = kDualModeTmdsDisable;
  BranchCaps caps;
  auto ops = bus.ops();
  assert(probeBranchDevice(ops, 0x05u, 0x01u, 0x12u, caps));
  assert(caps.kind == BranchKind::PassiveDpPlusPlusType2);
  assert(caps.effectiveMaxTmdsKhz() == 300000u);
  assert(bus.writeTmdsOenCount == 1);
  assert((bus.i2c40[kDualModeTmdsOenReg] & kDualModeTmdsDisable) == 0);
  assert(caps.tmdsOutputEnabled);
}

static void testBranchMegaChipsLspcon() {
  MockAuxBus bus;
  bus.ackCap = true;
  bus.ackOui = true;
  bus.ackI2c40 = true;
  bus.dpcdCap[0] = 0x08u | 0x03u;  // HDMI + HPD aware
  bus.dpcdCap[1] = 240u;           // 600 MHz
  bus.dpcdCap[2] = 0x01u;          // 10bpc max
  bus.dpcdCap[3] = 0x02u;          // Y420 pass-through
  bus.dpcdOui[0] = 0x00u; bus.dpcdOui[1] = 0x60u; bus.dpcdOui[2] = 0xADu;
  memcpy(bus.dpcdOui + 3, "MC2800", 6);
  bus.dpcdOui[9] = 0x21u; bus.dpcdOui[10] = 1u; bus.dpcdOui[11] = 7u;
  fillDualModeSig(bus.i2c40);
  bus.i2c40[kDualModeAdaptorIdReg] = 0xA8u;     // LSPCON
  bus.i2c40[kDualModeMaxTmdsClockReg] = 240u;  // 600 MHz
  bus.i2c40[kDualModeLspconCurrentMode] = 0x00u;
  bus.lspconReadsBeforeSwitch = 2;

  BranchCaps caps;
  auto ops = bus.ops();
  assert(probeBranchDevice(ops, 0x1Du, 0x81u, 0x14u, caps));
  assert(caps.vendor == BranchVendor::MegaChips);
  assert(strcmp(caps.deviceId, "MC2800") == 0);
  assert(caps.isLspcon);
  assert(caps.lspconPconActive);
  assert(caps.kind == BranchKind::ActiveLspcon);
  assert(caps.effectiveMaxTmdsKhz() == 600000u);
  assert(caps.effectiveMaxBpc() == 10u);
  assert(bus.writeLspconCount == 1);
  assert(bus.delayTotalUs >= 15000u);
}

static void testBranchParadeActive() {
  MockAuxBus bus;
  bus.ackCap = true;
  bus.ackOui = true;
  bus.ackI2c40 = false;
  bus.dpcdCap[0] = 0x08u | 0x03u;
  bus.dpcdCap[1] = 240u;
  bus.dpcdCap[2] = 0x00u;  // 8bpc
  bus.dpcdCap[3] = kDfpHdmiYcbcr420PassThrough;
  bus.dpcdOui[0] = 0x00u; bus.dpcdOui[1] = 0x1Cu; bus.dpcdOui[2] = 0xF8u;
  memcpy(bus.dpcdOui + 3, "PS176 ", 6);
  BranchCaps caps;
  auto ops = bus.ops();
  assert(probeBranchDevice(ops, 0x1Du, 0x81u, 0x14u, caps));
  assert(caps.vendor == BranchVendor::Parade);
  assert(caps.kind == BranchKind::ActiveHdmiConverter);
  assert(caps.effectiveMaxTmdsKhz() == 600000u);
  assert(caps.ports[0].ycbcr420PassThrough);
}

static void testBranchMegaChipsAndAppleKeepAlive() {
  MockAuxBus bus;
  bus.ackCap = true;
  bus.ackOui = true;
  bus.dpcdCap[0] = 0x03u;  // HDMI
  bus.dpcdCap[1] = 240u;
  bus.dpcdOui[0] = 0x00u; bus.dpcdOui[1] = 0x90u; bus.dpcdOui[2] = 0xCCu;
  memcpy(bus.dpcdOui + 3, "MCDP29", 6);
  BranchCaps mcCaps;
  auto ops = bus.ops();
  assert(probeBranchDevice(ops, 0x1Du, 0x81u, 0x14u, mcCaps));
  assert(mcCaps.vendor == BranchVendor::MegaChips);
  assert(!mcCaps.requiresReceiverPowerKeepAlive);

  bus.dpcdOui[0] = 0x00u; bus.dpcdOui[1] = 0x10u; bus.dpcdOui[2] = 0xFAu;
  memcpy(bus.dpcdOui + 3, "APLHDMI", 6);
  BranchCaps aplCaps;
  assert(probeBranchDevice(ops, 0x1Du, 0x81u, 0x14u, aplCaps));
  assert(aplCaps.vendor == BranchVendor::Apple);
  assert(aplCaps.requiresReceiverPowerKeepAlive);
}

void testBranchDetectionAndLspcon() {
  testBranchNativeDp();
  testBranchPassiveType1();
  testBranchPassiveType2();
  testBranchMegaChipsLspcon();
  testBranchParadeActive();
  testBranchMegaChipsAndAppleKeepAlive();
}

void testIrqHpdAndSinkCount() {
  BranchHotplugTracker tr;
  tr.reset(true, 0);

  // Dongle attached, HDMI monitor off -> settle polls bounded.
  bool nowAtt = false;
  bool timedOut = false;
  assert(!tr.checkSinkSettle(0x00u, 0x14u, nowAtt, timedOut));
  assert(!nowAtt && !timedOut);
  assert(tr.checkSinkSettle(0x01u, 0x14u, nowAtt, timedOut));
  assert(nowAtt && !timedOut);

  // Short IRQ_HPD for CP_IRQ while link is healthy -> ClearIrqOnly (NEVER drop PHY).
  uint8_t stCpIrq[6] = {0x41u, kIrqCp, 0x77u, 0x77u, kLaneAlignInterlaneDone, kSinkStatusReceivePort0InSync};
  auto d = tr.evaluateIrqHpd(stCpIrq, 4u, 0x14u);
  assert(d.action == IrqHpdAction::ClearIrqOnly);
  assert(d.clearServiceVector);
  assert(d.serviceAckMask == kIrqCp);
  assert(d.linkHealthy);

  // Lane 2/3 EQ loss -> bounded retrain up to maxRetrains (2), then EscalateFullReprobe.
  uint8_t stLoss[6] = {0x01u, 0x00u, 0x77u, 0x57u, kLaneAlignInterlaneDone, 0x01u};
  d = tr.evaluateIrqHpd(stLoss, 4u, 0x14u);
  assert(d.action == IrqHpdAction::RetrainLink && d.retrainAttempts == 1u);
  d = tr.evaluateIrqHpd(stLoss, 4u, 0x14u);
  assert(d.action == IrqHpdAction::RetrainLink && d.retrainAttempts == 2u);
  d = tr.evaluateIrqHpd(stLoss, 4u, 0x14u);
  assert(d.action == IrqHpdAction::EscalateFullReprobe);

  // Healthy link again + HDMI cable unplugged behind dongle (1 -> 0 with port change).
  d = tr.evaluateIrqHpd(stCpIrq, 4u, 0x14u);
  assert(d.action == IrqHpdAction::ClearIrqOnly);
  uint8_t stUnplug[6] = {0x00u, 0x00u, 0x77u, 0x77u, kLaneAlignInterlaneDone | kLaneAlignDownstreamPortChanged, 0x00u};
  d = tr.evaluateIrqHpd(stUnplug, 4u, 0x14u);
  assert(d.action == IrqHpdAction::DownstreamUnplugged);
  assert(!tr.downstreamAttached);

  // HDMI cable replugged behind dongle (0 -> 1).
  uint8_t stPlug[6] = {0x01u, 0x00u, 0x77u, 0x77u, kLaneAlignInterlaneDone | kLaneAlignDownstreamPortChanged, 0x01u};
  d = tr.evaluateIrqHpd(stPlug, 4u, 0x14u);
  assert(d.action == IrqHpdAction::DownstreamPlugged);
  assert(tr.downstreamAttached);

  // VESA DP 1.4 short-pulse IRQ_HPD timing classification (0.5 .. 1.0 ms).
  assert(classifyHpdPulseUs(300u) == HpdPulseKind::NoiseGlitch);
  assert(classifyHpdPulseUs(500u) == HpdPulseKind::ShortIrq);
  assert(classifyHpdPulseUs(750u) == HpdPulseKind::ShortIrq);
  assert(classifyHpdPulseUs(1000u) == HpdPulseKind::ShortIrq);
  assert(classifyHpdPulseUs(1500u) == HpdPulseKind::LongHotplug);
}

void testEdidQuirksAndPinDBudget() {
  uint8_t edid[256]{};
  // Base block 0 header + extension count = 1.
  edid[0] = 0x00u; edid[1] = 0xFFu; edid[2] = 0xFFu; edid[3] = 0xFFu;
  edid[4] = 0xFFu; edid[5] = 0xFFu; edid[6] = 0xFFu; edid[7] = 0x00u;
  edid[126] = 1u;
  fixChecksum(edid);

  // Block 1: CTA-861 extension with Video, Audio SAD, HDMI 1.4 VSDB, HF-VSDB, VCDB, Y420CMDB.
  uint8_t *cta = edid + 128;
  size_t p = 4u;
  // Tag 2 VDB: VIC 97 (4K60), 95 (4K30), 63 (1080p120), 16 (1080p60)
  cta[p++] = (2u << 5) | 4u;
  cta[p++] = 97u; cta[p++] = 95u; cta[p++] = 63u; cta[p++] = 16u;
  // Tag 1 SAD: 2ch LPCM, 32/44.1/48/96/192kHz, 16+24-bit
  cta[p++] = (1u << 5) | 3u;
  cta[p++] = (1u << 3) | 1u;
  cta[p++] = 0x01u | 0x02u | 0x04u | 0x10u | 0x40u;
  cta[p++] = 0x01u | 0x04u;
  // Tag 4 SADB: FL/FR
  cta[p++] = (4u << 5) | 3u;
  cta[p++] = 0x01u; cta[p++] = 0x00u; cta[p++] = 0x00u;
  // Tag 3 HDMI 1.4 VSDB (OUI 000C03): phys 1.0.0.0, maxTmds=60*5=300MHz, HDMI_Video_Present with 1 HDMI VIC (4K30=1)
  cta[p++] = (3u << 5) | 11u;
  cta[p++] = 0x03u; cta[p++] = 0x0Cu; cta[p++] = 0x00u;
  cta[p++] = 0x10u; cta[p++] = 0x00u;
  cta[p++] = 0x00u;
  cta[p++] = 60u;
  cta[p++] = 0x20u;  // HDMI_Video_Present
  cta[p++] = 0x00u;  // 3D byte
  cta[p++] = (1u << 5);  // HDMI_VIC_LEN = 1
  cta[p++] = 1u;     // HDMI VIC 1 (3840x2160@30)
  // Tag 3 HF-VSDB (OUI C45DD8): ver 1, maxTmds=120*5=600MHz, SCDC+RR, y420dc30
  cta[p++] = (3u << 5) | 7u;
  cta[p++] = 0xD8u; cta[p++] = 0x5Du; cta[p++] = 0xC4u;
  cta[p++] = 1u; cta[p++] = 120u; cta[p++] = 0xC0u; cta[p++] = 0x01u;
  // Tag 7 VCDB (ext 0, QS=1)
  cta[p++] = (7u << 5) | 2u;
  cta[p++] = 0x00u; cta[p++] = 0x40u;
  // Tag 7 Y420CMDB (ext 0x0F, bit 0 => VDB index 0 = VIC 97 supports Y420)
  cta[p++] = (7u << 5) | 2u;
  cta[p++] = 0x0Fu; cta[p++] = 0x01u;

  cta[0] = kCtaExtensionTag;
  cta[1] = 3u;
  cta[2] = static_cast<uint8_t>(p);
  cta[3] = 0xF0u;  // underscan | basicAudio | YCbCr444 | YCbCr422
  fixChecksum(cta);
  // Deliberately corrupt checksum on CTA block to verify soft-warning behavior instead of drop.
  cta[127] ^= 0x5Au;

  CtaEdidCaps ecaps;
  parseCtaEdidBlocks(edid, sizeof(edid), ecaps);
  assert(ecaps.parsedCta);
  assert(ecaps.checksumWarnings == 1u);
  assert(ecaps.hasAudio());
  assert(ecaps.supportsLpcmAudio(48000u, 2u, 24u));
  assert(!ecaps.supportsLpcmAudio(48000u, 6u, 16u));
  assert(ecaps.hasHdmi14Vsdb && ecaps.hdmi14MaxTmdsKhz == 300000u);
  assert((ecaps.hdmi14VicMask & 0x01u) != 0);
  assert(ecaps.hasHfVsdb && ecaps.hfMaxTmdsKhz == 600000u && ecaps.scdcPresent);
  assert(ecaps.quantizationSelectableRgb);
  assert(ecaps.supportsY420ForVic(97u));
  assert(!ecaps.supportsY420ForVic(95u));

  const ModeCandidate modes[] = {
      {594000u, 3840u, 560u, 88u, 2160u, 90u, 60u, 97u, false},   // 4K60
      {297000u, 3840u, 560u, 88u, 2160u, 90u, 30u, 95u, false},   // 4K30
      {241500u, 2560u, 160u, 32u, 1440u, 41u, 60u, 0u, false},    // 1440p60
      {148500u, 1920u, 280u, 44u, 1080u, 45u, 60u, 16u, false},   // 1080p60
  };

  // A) 4-lane HBR2 + PCON 600 MHz: prefers RGB8 at 4K60 despite CTA YCbCr bits (WhateverGreen rule).
  LinkBudget b4{};
  b4.dpRateKhz = kDpHbr2Khz;
  b4.dpLanes = 4u;
  b4.isHdmiPath = true;
  b4.branchMaxTmdsKhz = 600000u;
  b4.sinkMaxTmdsKhz = ecaps.maxSinkTmdsKhz();
  ModeDecision dec{};
  int idx = selectBestExternalMode(modes, 4, ecaps, b4, dec);
  assert(idx == 0);
  assert(dec.encoding == PixelEncoding::Rgb8 && dec.misc0 == 0x20u && dec.pipesNeeded == 2u);

  // B) 2-lane Pin D HBR2 (8.64 Gbps) without Y420 fallback -> clean fallback to 4K30 RGB8.
  LinkBudget b2{};
  b2.dpRateKhz = kDpHbr2Khz;
  b2.dpLanes = 2u;
  b2.isHdmiPath = true;
  b2.branchMaxTmdsKhz = 600000u;
  b2.sinkMaxTmdsKhz = 600000u;
  idx = selectBestExternalMode(modes, 4, ecaps, b2, dec);
  assert(idx == 1);
  assert(dec.encoding == PixelEncoding::Rgb8 && dec.misc0 == 0x20u);

  // C) 2-lane Pin D HBR2 with explicit Y420 fallback allowed + branch Y420 pass-through -> 4K60 Y420 fits!
  b2.allowY420Fallback = true;
  b2.branchSupportsY420 = true;
  idx = selectBestExternalMode(modes, 4, ecaps, b2, dec);
  assert(idx == 0);
  assert(dec.encoding == PixelEncoding::Ycbcr420);

  // D) 1-pipe DPU cap (e.g. cursor not yielded): drops >2560px modes and chooses 1440p60 RGB8.
  b4.maxDpuPipes = 1u;
  idx = selectBestExternalMode(modes, 4, ecaps, b4, dec);
  assert(idx == 2);
  assert(dec.pipesNeeded == 1u && dec.encoding == PixelEncoding::Rgb8);

  // E) HDMI 1.4 300 MHz TMDS cap on 4-lane HBR2: blocks 594 MHz RGB8, picks 4K30 RGB8.
  b4.maxDpuPipes = 2u;
  b4.branchMaxTmdsKhz = 300000u;
  idx = selectBestExternalMode(modes, 4, ecaps, b4, dec);
  assert(idx == 1);
  assert(dec.encoding == PixelEncoding::Rgb8);

  // G) HBR3 (810 MHz) 2-lane link (12.96 Gbps payload) admits 4K60 Y420 or 4K30 RGB8 cleanly.
  LinkBudget bHbr3{};
  bHbr3.dpRateKhz = kDpHbr3Khz;
  bHbr3.dpLanes = 2u;
  bHbr3.isHdmiPath = true;
  bHbr3.branchMaxTmdsKhz = 600000u;
  bHbr3.sinkMaxTmdsKhz = 600000u;
  idx = selectBestExternalMode(modes, 4, ecaps, bHbr3, dec);
  assert(idx == 1 && dec.encoding == PixelEncoding::Rgb8);
  bHbr3.allowY420Fallback = true;
  bHbr3.branchSupportsY420 = true;
  idx = selectBestExternalMode(modes, 4, ecaps, bHbr3, dec);
  assert(idx == 0 && dec.encoding == PixelEncoding::Ycbcr420);
}

}  // namespace

int main() {
  testBranchDetectionAndLspcon();
  testIrqHpdAndSinkCount();
  testEdidQuirksAndPinDBudget();
#ifdef TEST_PATCHED_DP
  // Verify patched src-snapshot headers + buildDpExternalModesWithPolicy() end-to-end.
  auto runPatchedCase = [](uint8_t lanes, bool allowY420, size_t minCount, uint32_t expectHz,
                         pianodp::DpPixelFormat expectFmt) {
    static pianodp::EdidInfo edid{};
    static CtaEdidCaps cta{};
    static BranchCaps branch{};
    static pianodp::DpExternalModes m{};
    static bool initialized = false;
    if (!initialized) {
      edid.modeCount = 2;
      edid.modes[0] = {{594000u, 3840u, 560u, 80u, 88u, 2160u, 90u, 8u, 10u, true, true, true, false}, 97u, true};
      edid.modes[1] = {{297000u, 3840u, 560u, 80u, 88u, 2160u, 90u, 8u, 10u, true, true, true, false}, 95u, true};
      cta.basicAudio = true;
      cta.hfMaxTmdsKhz = 600000u;
      cta.vdbVics[0] = 97u;
      cta.vdbVicCount = 1u;
      cta.y420CapMap[0] = 0x01u;
      branch.present = true;
      branch.kind = BranchKind::ActiveLspcon;
      branch.lspconPconActive = true;
      branch.dualModeMaxTmdsKhz = 600000u;
      branch.ports[0].valid = true;
      branch.ports[0].ycbcr420PassThrough = true;
      initialized = true;
    }
    pianodp::DpPixelFormat fmt{};
    ModeDecision dec{};
    m = pianodp::buildDpExternalModesWithPolicy(edid, cta, branch, {540000u, lanes}, allowY420, fmt, dec);
    assert(m.count >= minCount && m.modes[0].horizontal.active == 3840u && m.modes[0].pixelHz == expectHz &&
           fmt == expectFmt);
    return m.count;
  };
  runPatchedCase(4u, false, 1u, 594000000u, pianodp::DpPixelFormat::Rgb8);
  assert(runPatchedCase(2u, false, 1u, 297000000u, pianodp::DpPixelFormat::Rgb8) == 1u);
  runPatchedCase(2u, true, 1u, 594000000u, pianodp::DpPixelFormat::Ycbcr420);
  printf("test_dp_hdmi_branch_host [PATCHED_DP]: OK\n");
#else
  printf("test_dp_hdmi_branch_host [STANDALONE]: OK\n");
#endif
  return 0;
}
