// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for package/PianoDp/QmpComboArbiter.h + PianoDio4485Mux IPC contract.
#include <assert.h>
#include <stdio.h>
#include <atomic>
#include <map>
#include <thread>
#include <vector>

#include "QmpComboArbiter.h"
#ifdef TEST_PATCHED_DP
#include "DpPort.h"
#endif

// Standalone mock / contract verification of Patch 03's PianoPower exported symbol.
namespace {

struct MockDio4485Bus {
  int nextRc = 0;
  int calls = 0;
  bool lastDp = false;
  bool lastUsb = true;
  uint8_t lastOrientation = 0;
};

MockDio4485Bus gMockDio;

}  // namespace

extern "C" int piano_dio4485_set_dp_mode(bool dp, bool usb, uint8_t orientation) {
  ++gMockDio.calls;
  gMockDio.lastDp = dp;
  gMockDio.lastUsb = usb;
  gMockDio.lastOrientation = orientation;
  return gMockDio.nextRc;
}

namespace {

using namespace pianodp::combo;
using namespace pianousbc;

int mockMuxCallback(void *ctx, bool dp, bool usb, uint8_t orientation) {
  (void)ctx;
  return piano_dio4485_set_dp_mode(dp, usb, orientation);
}

struct FakeComHal {
  std::map<uint32_t, uint32_t> regs;
  std::vector<uint32_t> resetWrites;
  bool clk = true;

  bool clockReady() const { return clk; }
  uint32_t rd(uint32_t addr) const {
    auto it = regs.find(addr);
    return it == regs.end() ? 0u : it->second;
  }
  void wr(uint32_t addr, uint32_t val) {
    regs[addr] = val;
    if (addr == kQmpComBase + kDpComSwReset) {
      resetWrites.push_back(val);
    }
  }
};

void testPinPlansAndMismatchGuards() {
  // Pin C (4L DP4), normal orientation, keepUsb2=false
  MuxSwitchPlan c0 = evaluateMuxPlan(true, kMuxDp4Val, 3u, 0u, false);
  assert(c0.valid && c0.dp && !c0.usb && c0.orientation == 0u && c0.lanes == 4u && c0.qmpMode == 2u);
  assert(c0.dioEnable == 0xE0u && c0.dioSelect == 0x00u);

  // Pin E (4L DP4), reverse orientation, keepUsb2=true
  MuxSwitchPlan e1 = evaluateMuxPlan(true, kMuxDp4Val, 5u, 1u, true);
  assert(e1.valid && e1.dp && e1.usb && e1.orientation == 1u && e1.lanes == 4u && e1.qmpMode == 2u);
  assert(e1.dioEnable == 0xF8u && e1.dioSelect == 0x78u);

  // Pin D/F (2L DP + USB3), normal & reverse
  MuxSwitchPlan d0 = evaluateMuxPlan(true, kMuxUsb3DpVal, 4u, 0u, false);
  assert(d0.valid && d0.dp && d0.usb && d0.lanes == 2u && d0.qmpMode == 3u);
  assert(d0.dioEnable == 0xF8u && d0.dioSelect == 0x18u);

  MuxSwitchPlan f1 = evaluateMuxPlan(true, kMuxUsb3DpVal, 6u, 1u, false);
  assert(f1.valid && f1.dp && f1.usb && f1.lanes == 2u && f1.qmpMode == 3u);
  assert(f1.dioEnable == 0xF8u && f1.dioSelect == 0x78u);

  // Invalid / unsupported pin A/B, mismatch, orientation >= 2
  assert(!evaluateMuxPlan(true, kMuxDp4Val, 1u, 0u).valid);
  assert(!evaluateMuxPlan(true, kMuxUsb3DpVal, 2u, 0u).valid);
  assert(!evaluateMuxPlan(true, kMuxUsb3DpVal, 3u, 0u).valid);
  assert(!evaluateMuxPlan(true, kMuxDp4Val, 4u, 0u).valid);
  assert(!evaluateMuxPlan(true, kMuxDp4Val, 3u, 2u).valid);
}

void testMuxControllerOptInIdempotenceAndRollback() {
  gMockDio = MockDio4485Bus{};
  MuxController ctrl;

  // 1. Default opt-in disabled (piano-dp-mux=0): ZERO calls to piano_dio4485_set_dp_mode!
  auto o0 = ctrl.step(true, kMuxDp4Val, 3u, 0u, false, false, mockMuxCallback, nullptr);
  assert(o0.valid && o0.rc == 0 && !o0.calledMux && gMockDio.calls == 0);
  assert(ctrl.activeLanes == 4u && !ctrl.muxAppliedActive);

  // 2. Enable opt-in (piano-dp-mux=1): invokes IPC once for Pin C normal orientation.
  auto o1 = ctrl.step(true, kMuxDp4Val, 3u, 0u, true, false, mockMuxCallback, nullptr);
  assert(o1.valid && o1.rc == 0 && o1.calledMux && gMockDio.calls == 1);
  assert(gMockDio.lastDp && !gMockDio.lastUsb && gMockDio.lastOrientation == 0u);
  assert(ctrl.muxAppliedActive && ctrl.switches == 1u);

  // 3. Idempotent repeat -> skipped, ZERO IPC calls!
  auto o2 = ctrl.step(true, kMuxDp4Val, 3u, 0u, true, false, mockMuxCallback, nullptr);
  assert(o2.valid && o2.skippedIdempotent && !o2.calledMux && gMockDio.calls == 1);
  assert(ctrl.idempotentSkips == 1u);

  // 4. Pin C -> Pin D (USB3 + DP2) flipped -> releases DP4 and enters DP2, invokes IPC cleanly.
  auto o3 = ctrl.step(true, kMuxUsb3DpVal, 4u, 1u, true, false, mockMuxCallback, nullptr);
  assert(o3.valid && o3.calledMux && o3.rc == 0 && gMockDio.calls == 2);
  assert(gMockDio.lastDp && gMockDio.lastUsb && gMockDio.lastOrientation == 1u);
  assert(ctrl.activeLanes == 2u && ctrl.arbiter.pinDActive());

  // 5. Exit DP -> restores USB-only mode (dp=false, usb=true).
  auto o4 = ctrl.step(false, kMuxNoneVal, 0u, 1u, true, false, mockMuxCallback, nullptr);
  assert(o4.valid && o4.calledMux && o4.rc == 0 && gMockDio.calls == 3);
  assert(!gMockDio.lastDp && gMockDio.lastUsb);
  assert(!ctrl.muxAppliedActive && ctrl.activeLanes == 0u && !ctrl.arbiter.comActive());

  // 6. Error injection (-EBUSY = -16) rolls back QmpComboArbiter DP lease cleanly.
  gMockDio.nextRc = -16;
  auto o5 = ctrl.step(true, kMuxDp4Val, 3u, 0u, true, false, mockMuxCallback, nullptr);
  assert(o5.calledMux && o5.rc == -16);
  assert(!ctrl.muxAppliedActive && !ctrl.arbiter.comActive() && ctrl.errors == 1u && ctrl.lastError == -16);
}

void testPinDSharedComUpgradeAndTeardown() {
  FakeComHal hal;
  MuxController ctrl;

  // USB3 enters first in mode 0x1.
  QmpEntryPlan u3 = ctrl.arbiter.enterUsb3(false, false);
  assert(u3.admitted && u3.comAction == QmpComAction::BringUp && u3.phyMode == kQmpPhyModeUsb3);
  assert(ctrl.arbiter.applyComEntry(hal, u3));
  assert(hal.resetWrites.size() == 2u);  // 1 -> 0 once

  // DP2 joins via MuxController -> upgrades 0x1 -> 0x3 with ZERO SW_RESET writes!
  gMockDio = MockDio4485Bus{};
  auto dpJoin = ctrl.step(true, kMuxUsb3DpVal, 4u, 0u, true, false, mockMuxCallback, nullptr);
  assert(dpJoin.valid && dpJoin.rc == 0 && dpJoin.entryPlan.comAction == QmpComAction::UpgradeUsb3ToPinD);
  assert(ctrl.arbiter.applyComEntry(hal, dpJoin.entryPlan));
  assert(ctrl.arbiter.refcount() == 2u);
  assert(hal.resetWrites.size() == 2u);  // Still 2: no SW_RESET pulse on upgrade!
  assert((hal.rd(kQmpComBase + kDpComPhyModeCtrl) & kQmpPhyModeMask) == kQmpPhyModePinD);

  // DP2 departs while USB3 remains active -> DepartKeepCom, refcount 2 -> 1!
  auto dpLeave = ctrl.step(false, kMuxUsb3Val, 0u, 0u, true, false, mockMuxCallback, nullptr);
  assert(dpLeave.valid && dpLeave.exitPlan.comAction == QmpTeardownAction::DepartKeepCom);
  assert(dpLeave.exitPlan.peerActive && ctrl.arbiter.refcount() == 1u);
  assert(ctrl.arbiter.applyComTeardown(hal, QmpEntrant::Dp2, dpLeave.exitPlan));
  assert((hal.rd(kQmpComBase + kDpComPowerDownCtrl) & kQmpSwPwrdn) == kQmpSwPwrdn);

  // USB3 departs -> PowerDownCom, refcount 1 -> 0!
  QmpExitPlan u3Leave = ctrl.arbiter.leaveUsb3(false, true);
  assert(u3Leave.ok && u3Leave.comAction == QmpTeardownAction::PowerDownCom);
  assert(ctrl.arbiter.applyComTeardown(hal, QmpEntrant::Usb3, u3Leave));
  assert(ctrl.arbiter.refcount() == 0u);
}

void testConcurrentCasStress() {
  QmpComboArbiter arb;
  std::atomic<bool> stop{false};
  std::atomic<uint32_t> dpWins{0}, usbWins{0};

  std::thread tDp([&]() {
    for (int i = 0; i < 2000; ++i) {
      if (arb.enterDp2(false).admitted) {
        dpWins.fetch_add(1u, std::memory_order_relaxed);
        (void)arb.leaveDp2(true);
      }
      if (arb.enterDp4(true).admitted) {
        dpWins.fetch_add(1u, std::memory_order_relaxed);
        (void)arb.leaveDp4(true);
      }
    }
  });

  std::thread tUsb([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      if (arb.enterUsb3(false, true).admitted) {
        usbWins.fetch_add(1u, std::memory_order_relaxed);
        (void)arb.leaveUsb3(false, true);
      }
    }
  });

  tDp.join();
  stop.store(true, std::memory_order_release);
  tUsb.join();
  assert(arb.word() == 0u);
  assert(dpWins.load() > 0u && usbWins.load() > 0u);
}

}  // namespace

int main() {
  testPinPlansAndMismatchGuards();
  testMuxControllerOptInIdempotenceAndRollback();
  testPinDSharedComUpgradeAndTeardown();
  testConcurrentCasStress();
#ifdef TEST_PATCHED_DP
  // Verify consistency with live DpPort.h PinInfo constants.
  const auto c = pianodp::pinInfo(3);
  const auto d = pianodp::pinInfo(4);
  const auto pc = evaluateMuxPlan(true, pianodp::kMuxDp4, 3, 0, false);
  const auto pd = evaluateMuxPlan(true, pianodp::kMuxUsb3Dp, 4, 1, false);
  assert(c.qmpMode == pc.qmpMode && c.dioEnable == pc.dioEnable && c.dioSelect == pc.dioSelect);
  assert(d.qmpMode == pd.qmpMode && d.dioEnable == pd.dioEnable &&
         pianodp::dioSelect(d, true) == pd.dioSelect);
  printf("qmp_combo_mux_host [PATCHED_DP]: OK\n");
#else
  printf("qmp_combo_mux_host [STANDALONE]: OK\n");
#endif
  return 0;
}
