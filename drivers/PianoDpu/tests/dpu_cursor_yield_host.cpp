// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for DpuCursorYield.h (lock-safe dynamic DMA4 cursor yield & reclaim)
#include <assert.h>
#include <stdio.h>
#include <atomic>
#include <thread>

#include "DpuCursorYield.h"

#ifdef TEST_PATCHED_DPU
#include "DpuHw.h"
#include "DpuFlip.h"
#endif

namespace {

using namespace pianodpu::cursor_yield;

void testOnePipeKeepsHardwareCursor() {
  CursorYieldCoordinator c;
  c.reset(kDefaultCursorPipeIndex, true);
  c.flipObserveCommit(false, true, false);
  assert(c.stateSnapshot() == CursorHwState::ActiveOnDma4);
  assert(c.flipCanUseHwCursor());

  bool wake = false;
  assert(c.requestForDpPipes(1u, true, wake) == DpAcquireStatus::Ready);
  assert(!c.isYieldRequested());
  assert(c.computeReservedFetch(1u, true, kDefaultCursorPipeMask) == kDefaultCursorPipeMask);

  // 1-pipe DP takes DMA5 (bit 9), leaving DMA4 (bit 8) untouched for HW cursor.
  c.commitDpSsppMask(1u << kDefaultSecondaryDpPipe, wake);
  assert(!wake);
  assert(c.flipCanUseHwCursor());
  c.flipObserveCommit(false, true, false);
  assert(c.stateSnapshot() == CursorHwState::ActiveOnDma4);

  c.releaseDpSsppMask(wake);
  assert(wake);
  assert(c.flipCanUseHwCursor());
}

void testTwoPipe4k60DynamicYieldAndReclaim() {
  CursorYieldCoordinator c;
  c.reset(kDefaultCursorPipeIndex, true);
  c.flipObserveCommit(false, true, false);

  // 2-pipe 4K60 DP wants DMA4 + DMA5 while HW cursor is active on DMA4.
  bool wake = false;
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait);
  assert(wake);
  assert(c.isYieldRequested());
  // Before frame-latch park confirmation, reservedFetch still preserves DMA4 safely.
  assert(c.computeReservedFetch(2u, true, kDefaultCursorPipeMask) == kDefaultCursorPipeMask);

  // Flip path sees yield request -> refuses new HW cursor commit, sets PendingLatch while frame flushes.
  assert(!c.flipCanUseHwCursor());
  assert(c.flipNeedsCursorParkCommit());
  c.flipObserveCommit(false, true, false);
  assert(c.stateSnapshot() == CursorHwState::ParkingPendingLatch);
  assert(c.computeReservedFetch(2u, true, kDefaultCursorPipeMask) == kDefaultCursorPipeMask);

  // One vsync latch passes after panel flip parks DMA4.
  const uint32_t epochBefore = c.epochSnapshot();
  c.flipObserveCommit(true, false, false);
  assert(c.stateSnapshot() == CursorHwState::YieldedParked);
  assert(c.epochSnapshot() == epochBefore + 1u);
  assert(!c.flipNeedsCursorParkCommit());

  // DP scanout now sees Ready and reservedFetch == 0 -> grants DMA4 + DMA5 cleanly!
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::Ready);
  assert(c.computeReservedFetch(2u, true, kDefaultCursorPipeMask) == 0u);
  c.commitDpSsppMask((1u << kDefaultCursorPipeIndex) | (1u << kDefaultSecondaryDpPipe), wake);
  assert(!c.flipCanUseHwCursor());

  // Downgrade from 4K60 (2-pipe) -> 1080p60 (1-pipe): yields DMA4 back to HW cursor!
  assert(c.requestForDpPipes(1u, true, wake) == DpAcquireStatus::Ready);
  assert(wake);
  c.commitDpSsppMask(1u << kDefaultSecondaryDpPipe, wake);
  c.flipObserveCommit(true, false, false);
  assert(c.stateSnapshot() == CursorHwState::IdleOnDma4);
  assert(c.flipCanUseHwCursor());
  c.flipObserveCommit(false, true, false);
  assert(c.stateSnapshot() == CursorHwState::ActiveOnDma4);

  // Second 4K60 cycle + full unplug reclaim.
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait);
  c.flipObserveCommit(true, false, false);
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::Ready);
  c.commitDpSsppMask((1u << kDefaultCursorPipeIndex) | (1u << kDefaultSecondaryDpPipe), wake);
  c.releaseDpSsppMask(wake);
  assert(wake);
  assert(c.flipCanUseHwCursor());
  c.flipObserveCommit(false, true, false);
  assert(c.stateSnapshot() == CursorHwState::ActiveOnDma4);

  const auto tel = c.telemetrySnapshot();
  assert(tel.yieldRequests >= 2u);
  assert(tel.yieldCompletions >= 2u);
  assert(tel.reclaimCompletions >= 2u);
  assert(tel.busyRefusals >= 2u);
}

void testQuarantineAndPanelOffSafety() {
  CursorYieldCoordinator c;
  c.reset(kDefaultCursorPipeIndex, true);
  c.flipObserveCommit(false, true, false);

  bool wake = false;
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait);
  // v13.19 presentation quarantine triggers -> never stalls DP yield waiting on vsync.
  c.flipObserveCommit(false, true, true);
  assert(c.stateSnapshot() == CursorHwState::QuarantineBlocked);
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::Ready);
  assert(c.computeReservedFetch(2u, true, kDefaultCursorPipeMask) == 0u);
  assert(c.telemetrySnapshot().quarantineBypasses == 1u);

  // Release + panel sleeps offline -> 2-pipe DP proceeds without waiting for offline panel flip.
  c.releaseDpSsppMask(wake);
  c.setPanelOnline(false);
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::Ready);

  // Regression: first-frame TOCTOU from Uninitialized where flipCanUseHwCursor() succeeds,
  // DP requests 2 pipes before flipObserveCommit(false, true, false), and DMA4 is active.
  c.reset(kDefaultCursorPipeIndex, true);
  assert(c.flipCanUseHwCursor());
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait);
  c.flipObserveCommit(false, true, false);
  assert(c.stateSnapshot() == CursorHwState::ParkingPendingLatch);
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait);
  c.flipObserveCommit(true, false, false);
  assert(c.stateSnapshot() == CursorHwState::YieldedParked);
  assert(c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::Ready);
}

void testConcurrentFlipAndDpStress() {
  CursorYieldCoordinator c;
  c.reset(kDefaultCursorPipeIndex, true);
  std::atomic<bool> stop{false};

  std::thread flipThread([&]() {
    bool hwCursor = false;
    while (!stop.load(std::memory_order_acquire)) {
      if (c.flipCanUseHwCursor()) {
        hwCursor = true;
        c.flipObserveCommit(false, true, false);
      } else {
        hwCursor = false;
        c.flipObserveCommit(true, false, false);
      }
      // Hard invariant: never actively drive HW cursor while DP holds cursor pipe.
      assert(!(hwCursor && c.dpHoldsCursorPipe()));
    }
  });

  for (int iter = 0; iter < 1500; ++iter) {
    bool wake = false;
    // Wait until YieldedParked cleanly before claiming DMA4 + DMA5.
    while (c.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait) {
      std::this_thread::yield();
    }
    assert(c.computeReservedFetch(2u, true, kDefaultCursorPipeMask) == 0u);
    c.commitDpSsppMask((1u << kDefaultCursorPipeIndex) | (1u << kDefaultSecondaryDpPipe), wake);
    assert(c.dpHoldsCursorPipe());
    assert(!c.flipCanUseHwCursor());

    // Downgrade to 1-pipe, then disconnect.
    c.commitDpSsppMask(1u << kDefaultSecondaryDpPipe, wake);
    assert(c.requestForDpPipes(1u, true, wake) == DpAcquireStatus::Ready);
    c.releaseDpSsppMask(wake);
  }

  stop.store(true, std::memory_order_release);
  flipThread.join();
  const auto tel = c.telemetrySnapshot();
  assert(tel.yieldRequests > 0u);
}

void testArbitratePanelVsExternalBoundedRetry() {
  CursorYieldCoordinator c;
  c.reset(kDefaultCursorPipeIndex, true);
  c.flipObserveCommit(false, true, false);

  bool wake = false;
  bool swCursor = false;
  // 1-pipe external DP leaves DMA4 HW cursor active (swCursor == false).
  assert(c.arbitratePanelVsExternal(ArbitrationMode::kPanelVsExternal, 1u, true, 0u, wake, swCursor) ==
         DpAcquireStatus::Ready);
  assert(!swCursor);

  // 2-pipe 4K60 external DP requests yield with bounded retry (zero black flash while pending).
  for (uint32_t attempt = 0; attempt <= kDefaultMaxParkRetries; ++attempt) {
    assert(c.arbitratePanelVsExternal(ArbitrationMode::kPanelVsExternal, 2u, true, attempt, wake, swCursor) ==
           DpAcquireStatus::PendingParkWait);
    assert(swCursor);
  }
  c.flipObserveCommit(true, false, false);
  assert(c.arbitratePanelVsExternal(ArbitrationMode::kPanelVsExternal, 2u, true, 0u, wake, swCursor) ==
         DpAcquireStatus::Ready);
  assert(swCursor);

  // kPanelOnly releases DP claim immediately.
  assert(c.arbitratePanelVsExternal(ArbitrationMode::kPanelOnly, 0u, true, 0u, wake, swCursor) ==
         DpAcquireStatus::Ready);
  assert(!swCursor && !c.isYieldRequested());
}

}  // namespace

int main() {
  testOnePipeKeepsHardwareCursor();
  testTwoPipe4k60DynamicYieldAndReclaim();
  testQuarantineAndPanelOffSafety();
  testConcurrentFlipAndDpStress();
  testArbitratePanelVsExternalBoundedRetry();
#ifdef TEST_PATCHED_DPU
  static_assert(kDefaultCursorPipeIndex < pianodpu::kPipeCount &&
                    pianodpu::kPipes[kDefaultCursorPipeIndex].id == 4u &&
                    !pianodpu::kPipes[kDefaultCursorPipeIndex].vig,
                "DpuHw kPipes[8] DMA4 index mismatch");
  static_assert(kDefaultSecondaryDpPipe < pianodpu::kPipeCount &&
                    pianodpu::kPipes[kDefaultSecondaryDpPipe].id == 5u &&
                    !pianodpu::kPipes[kDefaultSecondaryDpPipe].vig,
                "DpuHw kPipes[9] DMA5 index mismatch");
  pianodpu::flip::Config cfg{};
  cfg.dpHoldsPipe = nullptr;
  assert(cfg.dpHoldsPipe == nullptr);

  CursorYieldCoordinator cy{};
  cy.reset(kDefaultCursorPipeIndex, true);
  cy.flipObserveCommit(false, true, false);
  assert(cy.stateSnapshot() == CursorHwState::ActiveOnDma4);
  bool wake = false;
  const uint32_t dma4FetchMask = (1u << pianodpu::kPipes[kDefaultCursorPipeIndex].activeBit);
  assert(cy.requestForDpPipes(2u, true, wake) == DpAcquireStatus::PendingParkWait && wake);
  assert(cy.computeReservedFetch(2u, true, dma4FetchMask) == dma4FetchMask);
  cy.flipObserveCommit(true, false, false);
  assert(cy.stateSnapshot() == CursorHwState::YieldedParked);
  assert(cy.requestForDpPipes(2u, true, wake) == DpAcquireStatus::Ready);
  assert(cy.computeReservedFetch(2u, true, dma4FetchMask) == 0u);
  printf("test_dpu_cursor_yield_host [PATCHED_DPU]: OK\n");
#else
  printf("test_dpu_cursor_yield_host [STANDALONE]: OK\n");
#endif
  return 0;
}
