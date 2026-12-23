// SPDX-License-Identifier: GPL-2.0-or-later
// Host unit tests for Pin D (DP2 + USB3) QMP coexistence policy, SS->UTMI fallback preserving DP2, teardown gating,
// orientation flip & conflict detection, clock-drop refusal, SM8750 DWC3 host quirks, and eUSB2 repeater tuning.
// Standalone:
//   clang++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I. test_usbhost_pind_qmp_host.cpp -o /tmp/test_pind && ASAN_OPTIONS=detect_leaks=0 /tmp/test_pind
// With patched upstream tree:
//   clang++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -DTEST_PATCHED_QMP=1 -I. -I<tree>/package/PianoUsbHost -I<tree>/package/PianoDwc3 -I<tree>/package/include test_usbhost_pind_qmp_host.cpp -o /tmp/test_pind && ASAN_OPTIONS=detect_leaks=0 /tmp/test_pind
#include "UsbHostPinDPolicy.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

#ifdef TEST_PATCHED_QMP
#include "QmpPhy.h"
#include "XhciHost.h"
#include "PianoUsbComboLease.h"
#endif

static int failures = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

namespace {

struct FakeRepeaterBus {
  std::map<uint8_t, uint8_t> regs = {{0x51, 0x0a}, {0x54, 0x03}, {0x56, 0x03}, {0x57, 0x00}};
  int failWriteAt = -1;
  int writes = 0;

  bool read(uint8_t reg, uint8_t &out)
  {
    auto it = regs.find(reg);
    if (it == regs.end()) return false;
    out = it->second;
    return true;
  }
  bool write(uint8_t reg, uint8_t val)
  {
    const int n = writes++;
    if (failWriteAt >= 0 && n == failWriteAt) {
      failWriteAt = -1;   // transient write failure; subsequent restore writes proceed unless failAllWrites is set
      return false;
    }
    if (failAllWrites) return false;
    regs[reg] = val;
    return true;
  }
  bool failAllWrites = false;
};

void testPolicyAndStateMachine()
{
  using namespace pianousbhost;
  using namespace pind_const;

  // 1. USB3-first bringup: DP not yet active -> starts at 0x1 so DpComboPhy::begin() can later promote 0x1 -> 0x3.
  {
    const QmpPinDPlan p = planQmpPinD(0u, 0u, 0u, false, true);
    CHECK(!p.dpActive && !p.pinDRequested && p.pulseDpBcr && p.forceDpResetOvrd && p.writeComPowerAndReset);
    CHECK(p.allowed && !p.orientationConflict && p.targetPhyMode == kModeUsb3);
  }

  // 2. DP2 already live on DP_COM (mode 0x2, normal CC1) -> USB3 joins as Pin D (mode 0x3) without DP BCR reset.
  {
    const QmpPinDPlan p = planQmpPinD(kLeaseDp, kModeDp, kTypecMux, false, true);
    CHECK(p.dpActive && p.pinDRequested && !p.pulseDpBcr && !p.forceDpResetOvrd && !p.writeComPowerAndReset);
    CHECK(p.allowed && !p.orientationConflict);
    CHECK(p.targetPhyMode == kModePinD && p.fallbackPhyMode == kModeDp);
  }

  // 3. Flipped Type-C (CC2) with matching DP_COM_TYPEC = 0x3 -> allowed.
  {
    const QmpPinDPlan p = planQmpPinD(kLeaseDp, kModeDp, kTypecMux | kTypecVal, true, true);
    CHECK(p.allowed && !p.orientationConflict && p.targetPhyMode == kModePinD);
  }

  // 4. Orientation conflict (DP2 latched normal 0x2, USB3 asks flipped=true) -> must refuse without touching DP2.
  {
    const QmpPinDPlan p = planQmpPinD(kLeaseDp, kModeDp, kTypecMux, true, true);
    CHECK(!p.allowed && p.orientationConflict);
  }

  // 5. Pin D disallowed (policy flag off) while DP2 is active -> refuse cleanly.
  {
    const QmpPinDPlan p = planQmpPinD(kLeaseDp, kModeDp, kTypecMux, false, false);
    CHECK(!p.allowed && !p.orientationConflict);
  }

  // 6. QmpPinDState refcount / shared-COM / teardown transitions.
  {
    QmpPinDState st;
    const QmpPinDPlan plan = planQmpPinD(kLeaseDp, kModeDp, kTypecMux, false, true);
    st.onEnter(plan, kModeDp);
    CHECK(st.dp2Pinned && st.sharedCom && st.dpBcrSkipped && !st.canResetDpCommon());

    // SS training timed out with verified UTMI unwind keeping DP_COM_PHY_MODE == 0x2.
    st.onLockOutcome(false, true, kLeaseDp | kLeaseUsb2Host, kModeDp);
    CHECK(!st.usb3Locked && st.ssFallbackToUtmi && st.dp2Pinned && st.dp2Preserved);
    CHECK(st.dpComModeNow == kModeDp && !st.canResetDpCommon());

    // DP2 later detaches -> lease drops kLeaseDp -> COM reset now safe.
    st.onLeaseUpdate(0u, kModeOff);
    CHECK(!st.dp2Pinned && !st.sharedCom && st.canResetDpCommon());
  }

  // 7. decidePinDTeardown matrix.
  {
    CHECK(decidePinDTeardown(false, kLeaseDp | kLeaseUsb3Normal, true, false) == PinDTeardownAction::holdNotStopped);
    CHECK(decidePinDTeardown(true, kLeaseDp | kLeaseUsb3Normal, true, false) == PinDTeardownAction::holdDp2PinsUsb3Route);
    CHECK(decidePinDTeardown(true, kLeaseDp | kLeaseUsb3Flip, true, true) == PinDTeardownAction::parkUsb3PcsKeepDp2Alive);
    CHECK(decidePinDTeardown(true, kLeaseUsb3Normal, true, true) == PinDTeardownAction::fullQmpDown);
    CHECK(decidePinDTeardown(true, kLeaseUsb3Normal, true, false) == PinDTeardownAction::fullQmpDown);
  }

  // 8. SM8750 DWC3 host-mode quirks.
  {
    const Dwc3HostQuirks q{};
    const uint32_t g2 = applyGusb2PhyCfgQuirks(kGusb2SusphyBit | kGusb2EnblslpmBit | 0x1400u, q);
    CHECK((g2 & (kGusb2SusphyBit | kGusb2EnblslpmBit)) == 0 && (g2 & 0x1400u) == 0x1400u);
    const uint32_t g3 = applyGusb3PipeCtlQuirks(kGusb3SusphyBit | 0x0100000u, q);
    CHECK(!(g3 & kGusb3SusphyBit) && (g3 & kGusb3UxExitPxBit) && (g3 & kGusb3DisRxDetP3Bit));
    CHECK(applyGuctlQuirks(0x10u, q) == (0x10u | kGuctlAutoRetryBit));
    Dwc3HostQuirks clkOff{};
    clkOff.dsblClkGtng = true;
    CHECK(applyGctlQuirks(0x1000u, clkOff) == (0x1000u | kGctlDsblClkGtngBit));
  }

  // 9. SM8750 eUSB2 repeater tuning save / verify / rollback / restore.
  {
    FakeRepeaterBus bus;
    Eusb2RepeaterTune tune;
    CHECK(tune.enter(true, bus));
    CHECK(tune.pending());
    CHECK(bus.regs[0x51] == 0x0f && bus.regs[0x54] == 0x01 && bus.regs[0x56] == 0x03 && bus.regs[0x57] == 0x05);
    CHECK(tune.savedAt(0) == 0x0a && tune.savedAt(1) == 0x03 && tune.savedAt(2) == 0x03 && tune.savedAt(3) == 0x00);
    // Double enter while pending must fail safely.
    CHECK(!tune.enter(true, bus));
    CHECK(tune.restore(bus));
    CHECK(!tune.pending());
    CHECK(bus.regs[0x51] == 0x0a && bus.regs[0x54] == 0x03 && bus.regs[0x56] == 0x03 && bus.regs[0x57] == 0x00);

    // Transient mid-sequence write failure rolls back already-written registers.
    FakeRepeaterBus failBus;
    failBus.failWriteAt = 2;   // 0x51 succeeds, 0x54 succeeds, 0x57 fails transiently (0x56 already matched 0x03)
    Eusb2RepeaterTune failTune;
    CHECK(!failTune.enter(true, failBus));
    CHECK(!failTune.pending());
    CHECK(failBus.regs[0x51] == 0x0a && failBus.regs[0x54] == 0x03 && failBus.regs[0x56] == 0x03 && failBus.regs[0x57] == 0x00);

    // Persistent bus failure keeps pending() set so caller forbids device reclaim until retry succeeds.
    FakeRepeaterBus stuckBus;
    Eusb2RepeaterTune stuckTune;
    CHECK(stuckTune.enter(true, stuckBus));
    stuckBus.failAllWrites = true;
    CHECK(!stuckTune.restore(stuckBus) && stuckTune.pending());
    stuckBus.failAllWrites = false;
    CHECK(stuckTune.restore(stuckBus) && !stuckTune.pending());
  }
}

#ifdef TEST_PATCHED_QMP
struct QmpPinDModel {
  std::map<uint64_t, uint32_t> regs;
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  bool glueOn = true, gdscOn = true, auxOn = true, comAuxOn = true;
  bool forcePhyStatusStuck = false;
  int lockAfterPolls = 1;
  int phyStatusPolls = 0;
  std::function<bool(uint64_t)> dropGlueOnRead;
  std::function<bool(uint64_t)> dropPhyOnRead;
  uint64_t timeUs = 0;

  static QmpPinDModel withLiveDp2(bool flipped)
  {
    using namespace pianohw;
    using namespace pianousbhost;
    QmpPinDModel m;
    // Core + QSCRATCH in UTMI host-switched state, DP2 already owning DP_COM + DP_PHY.
    m.regs[kGcc + kGccUsb3PhyGdsc] = kGdscPwrOn;
    m.regs[kGcc + kGccUsb3PhyAux] = kCbcrClkEnable;
    m.regs[kGcc + kGccUsb3PhyComAux] = kCbcrClkEnable;
    m.regs[kGcc + kGccUsb3PhyPipe] = kCbcrClkEnable;
    m.regs[kGcc + kGccUsb3PhyPipeMux] = kPipeMuxTcxo;
    m.regs[kTcsrUsb3ClkRef] = 1u;
    m.regs[kQscratch + kQsGeneralCfg] = kQsPipeUtmiClkSel | kQsPipe3PhystatusSw;
    m.regs[kQscratch + kQscratchExtraInp] = kQscratchSsDisable;
    // Live DP2 common + DP PHY block markers (must NEVER be clobbered).
    m.regs[kQmp + kDpComPowerDown] = kSwPwrdn;
    m.regs[kQmp + kDpComResetOvrd] = 0u;
    m.regs[kQmp + kDpComTypec] = kTypecPortSelectMux | (flipped ? kTypecPortSelectVal : 0u);
    m.regs[kQmp + kDpComPhyMode] = kPhyModeDp;   // 0x2 active DP2
    m.regs[kQmp + kDpComSwi] = 0u;
    m.regs[kQmp + kDpComSwReset] = 0u;
    m.regs[kQmp + kDpPhy + kDpPhyPdCtl] = 0x7fu;
    m.regs[kQmp + kDpPhy + kDpPhyMode] = flipped ? 0x4cu : 0x5cu;
    m.regs[kQmp + kPcs + kPcsStatus1] = kPcsPhyStatus;
    return m;
  }

  unsigned storesIn(uint64_t lo, uint64_t hi) const
  {
    unsigned n = 0;
    for (const auto &s : stores)
      if (s.first >= lo && s.first < hi) ++n;
    return n;
  }

  uint32_t rd(uint64_t pa)
  {
    using namespace pianohw;
    using namespace pianousbhost;
    if (dropGlueOnRead && dropGlueOnRead(pa)) glueOn = false;
    if (dropPhyOnRead && dropPhyOnRead(pa)) { auxOn = false; }
    if (pa == kGcc + kGccUsb3PhyGdsc) return gdscOn ? kGdscPwrOn : 0u;
    if (pa == kGcc + kGccUsb3PhyAux) return auxOn ? kCbcrClkEnable : kCbcrClkOff;
    if (pa == kGcc + kGccUsb3PhyComAux) return comAuxOn ? kCbcrClkEnable : kCbcrClkOff;
    if (pa == kQmp + kPcs + kPcsStatus1) {
      ++phyStatusPolls;
      if (!forcePhyStatusStuck && phyStatusPolls > lockAfterPolls) return regs[pa] & ~kPcsPhyStatus;
      return regs[pa];
    }
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }

  void wr(uint64_t pa, uint32_t v)
  {
    using namespace pianohw;
    using namespace pianousbhost;
    stores.emplace_back(pa, v);
    regs[pa] = v;
    if (pa == kGcc + kGccUsb3PhyGdsc && !(v & kGdscSwCollapse)) gdscOn = true;
    if (pa == kGcc + kGccUsb3PhyAux && (v & kCbcrClkEnable)) auxOn = true;
    if (pa == kGcc + kGccUsb3PhyComAux && (v & kCbcrClkEnable)) comAuxOn = true;
    if (pa == kGcc + kGccUsb3PhyPipe && (v & kCbcrClkEnable)) regs[pa] = kCbcrClkEnable;
  }
};

struct QmpPinDHal {
  QmpPinDModel &m;
  uint32_t rd(uint64_t pa) { return m.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { m.wr(pa, v); }
  void delayUs(uint32_t us) { m.timeUs += us; }
  void sleepMs(uint32_t ms) { m.timeUs += uint64_t(ms) * 1000; }
  bool glueClocked() const { return m.glueOn; }
};

void testPatchedQmpPinD()
{
  using namespace pianohw;
  using namespace pianousbhost;

  // A. Pin D entry alongside live DP2 (normal + flipped): mode -> 0x3, zero DP BCR / DP_PHY / DP_RST writes.
  for (bool flipped : {false, true}) {
    QmpPinDModel m = QmpPinDModel::withLiveDp2(flipped);
    QmpPinDHal h{m};
    const QmpUpResult r = qmpUp(h, flipped, true, true);
    CHECK(r.ok && r.pinD && r.sharedCom && r.dpBcrSkipped && r.dp2Preserved && !r.orientationConflict);
    CHECK((m.regs[kQmp + kDpComPhyMode] & 3u) == 3u);
    CHECK(m.storesIn(kGcc + kGccUsb3DpPhyPrimBcr, kGcc + kGccUsb3DpPhyPrimBcr + 4) == 0);
    CHECK(m.storesIn(kGcc + kGccUsb3PhyPrimBcr, kGcc + kGccUsb3PhyPrimBcr + 4) == 2);
    CHECK(m.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
    CHECK(m.regs[kQmp + kDpPhy + kDpPhyMode] == (flipped ? 0x4cu : 0x5cu));
    CHECK(m.regs[kQmp + kDpPhy + kDpPhyPdCtl] == 0x7fu);
    // DP_COM_RESET_OVRD never had kSwDpPhyResetMux | kSwDpPhyReset set.
    for (const auto &s : m.stores) {
      if (s.first == kQmp + kDpComResetOvrd) CHECK((s.second & (kSwDpPhyResetMux | kSwDpPhyReset)) == 0);
    }

    // Now simulate USB3 PCS park while keeping DP2 alive (qmpDown(h, true)):
    m.stores.clear();
    const QmpDownResult d = qmpDown(h, true);
    CHECK(d.ok && d.dp2Preserved);
    CHECK((m.regs[kQmp + kDpComPhyMode] & 3u) == kPhyModeDp);
    CHECK(m.regs[kQmp + kDpPhy + kDpPhyPdCtl] == 0x7fu);
    CHECK(m.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
    CHECK(m.storesIn(kGcc + kGccUsb3DpPhyPrimBcr, kGcc + kGccUsb3DpPhyPrimBcr + 4) == 0);
    CHECK((m.regs[kQscratch + kQscratchExtraInp] & kQscratchSsDisable) != 0);
  }

  // B. SS training failure (PHYSTATUS timeout) under Pin D -> unwinds to UTMI keeping DP2 alive (mode 0x2).
  {
    QmpPinDModel m = QmpPinDModel::withLiveDp2(true);
    m.forcePhyStatusStuck = true;
    QmpPinDHal h{m};
    const QmpUpResult r = qmpUp(h, true, true, true);
    CHECK(!r.ok && r.fallback && !r.tried && r.dp2Preserved && r.pinD && r.dpBcrSkipped);
    CHECK(qmpXhciAllowed(r));
    CHECK((m.regs[kQmp + kDpComPhyMode] & 3u) == kPhyModeDp);
    CHECK((m.regs[kGcc + kGccUsb3PhyPipeMux] & 3u) == kPipeMuxTcxo);
    CHECK(utmiAsPipeBits(m.regs[kQscratch + kQsGeneralCfg]));
    CHECK((m.regs[kQscratch + kQscratchExtraInp] & kQscratchSsDisable) != 0);
    CHECK(m.storesIn(kGcc + kGccUsb3DpPhyPrimBcr, kGcc + kGccUsb3DpPhyPrimBcr + 4) == 0);
    CHECK(m.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
  }

  // C. Orientation conflict while DP2 live -> refuses with 0 stores, DP2 untouched.
  {
    QmpPinDModel m = QmpPinDModel::withLiveDp2(false);   // DP2 latched normal (0x2)
    QmpPinDHal h{m};
    const QmpUpResult r = qmpUp(h, true, true, true);  // USB3 asks flipped (true) -> conflict!
    CHECK(!r.ok && !r.tried && r.orientationConflict && m.stores.empty());
    CHECK(m.regs[kQmp + kDpComPhyMode] == kPhyModeDp);
  }

  // D. Clock drop mid-PHYSTATUS during Pin D -> halts immediately with zero post-drop writes.
  {
    QmpPinDModel m = QmpPinDModel::withLiveDp2(false);
    m.lockAfterPolls = 10;   // keep PHYSTATUS busy so clock-loss is caught cleanly before match
    int pollHits = 0;
    m.dropPhyOnRead = [&](uint64_t pa) {
      if (pa == kQmp + kPcs + kPcsStatus1 && ++pollHits == 2) return true;
      return false;
    };
    QmpPinDHal h{m};
    const QmpUpResult r = qmpUp(h, false, true, true);
    CHECK(!r.ok && !r.fallback && r.tried);
    CHECK(m.storesIn(kGcc + kGccUsb3PhyPipeMux, kGcc + kGccUsb3PhyPipeMux + 4) == 0);
    CHECK(m.storesIn(kQmp + kDpPhy, kQmp + kDpPhy + 0x100) == 0);
  }

  // E. PianoUsbComboLease + Pin D sequence (USB3 -> DP2 attach -> holdPin -> DP2 release keeping USB3 -> USB3 release).
  {
    PianoUsbComboLease lease;
    CHECK(lease.claimUsb3(false));
    CHECK(lease.claimDp(true, false));
    CHECK(qmpTeardownPinnedByDp(lease.word()));
    CHECK(qmpDownAdmission(true, lease.word()) == QmpDownAdmission::holdPin);
    CHECK(!lease.releaseUsb3(false));   // DP pins USB3 route
    lease.releaseDp(false);             // DP2 releases while leaving USB3 loan owned by USB host
    CHECK(!qmpTeardownPinnedByDp(lease.word()));
    CHECK(qmpDownAdmission(true, lease.word()) == QmpDownAdmission::admit);
    CHECK(lease.releaseUsb3(false));
    CHECK(lease.word() == 0u);
  }

  // F. HostPolicy DWC3 quirks through XhciHost::hostSwitch / backToDevice.
  {
    struct MinModel {
      std::map<uint64_t, uint32_t> regs;
      uint32_t rd(uint64_t pa) const
      {
        auto it = regs.find(pa);
        return it == regs.end() ? 0u : it->second;
      }
      void wr(uint64_t pa, uint32_t v)
      {
        regs[pa] = v;
        if (pa == kDwc3 + kDctl && (v & kDctlCsftrst)) regs[pa] = v & ~(kDctlCsftrst | kDctlRunStop);
        if (pa == kDwc3 + kGctl) {
          const uint32_t mode = (v & kGctlPrtcapMask) >> kGctlPrtcapShift;
          regs[kDwc3 + kGsts] = (regs[kDwc3 + kGsts] & ~kGstsCurmodMask) | (mode == kPrtcapHost ? 1u : 0u);
        }
      }
      void delayUs(uint32_t) {}
      void sleepMs(uint32_t) {}
      bool glueClocked() const { return true; }
    };
    MinModel m;
    m.regs[kGcc + kGccUsb30Gdsc] = kGdscPwrOn;
    m.regs[kGcc + kGccUsb30Master] = kCbcrClkEnable;
    m.regs[kGcc + kGccUsb30Sleep] = kCbcrClkEnable;
    m.regs[kGcc + kGccCfgNocUsb3Axi] = kCbcrClkEnable;
    m.regs[kGcc + kGccAggreUsb3Axi] = kCbcrClkEnable;
    m.regs[kDwc3 + kGsnpsid] = 0x33310000u;
    m.regs[kDwc3 + kGversion] = 0x3230302au;
    m.regs[kDwc3 + kGctl] = kPrtcapDevice << kGctlPrtcapShift;
    m.regs[kDwc3 + kDctl] = kDctlRunStop;
    m.regs[kDwc3 + kDsts] = kDstsDevCtrlHlt;
    m.regs[kDwc3 + kGusb2PhyCfg] = kGusb2PhySusphy | kGusb2PhyEnblslpm | 0x1400u;
    m.regs[kDwc3 + kGusb3PipeCtl] = kGusb3PipeSusphy | 0x0100000u;
    m.regs[kDwc3 + kGevntSiz] = 0x1000u;
    m.regs[kQscratch + kQsHsPhyCtrl] = kQsUtmiOtgVbusValid | kQsSwSessvldSel;
    m.regs[kQscratch + kQsSsPhyCtrl] = kQsLane0PwrPresent;

    HostPolicy p;
    p.uxExitInPx = true;
    p.disRxDetInP3 = true;
    const SwitchResult sw = hostSwitch(m, p);
    CHECK(sw.ok);
    CHECK(!(m.regs[kDwc3 + kGusb3PipeCtl] & kGusb3PipeSusphy));
    CHECK((m.regs[kDwc3 + kGusb3PipeCtl] & (kGusb3PipeUxExitPx | kGusb3PipeDisRxDetInP3)) ==
          (kGusb3PipeUxExitPx | kGusb3PipeDisRxDetInP3));
    const BackResult back = backToDevice(m, sw, p);
    CHECK(back.ok && m.regs[kDwc3 + kGusb3PipeCtl] == sw.found.gusb3 && m.regs[kDwc3 + kGusb2PhyCfg] == sw.found.gusb2);
  }
}
#endif

}   // namespace

int main()
{
  testPolicyAndStateMachine();
#ifdef TEST_PATCHED_QMP
  testPatchedQmpPinD();
#endif
  std::printf("%s: test_usbhost_pind_qmp_host\n", failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
