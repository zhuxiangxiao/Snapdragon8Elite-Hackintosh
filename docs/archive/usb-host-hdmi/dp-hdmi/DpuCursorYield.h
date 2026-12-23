// SPDX-License-Identifier: GPL-2.0-or-later
// Lock-safe runtime DMA4 hardware cursor yield & reclaim protocol between PianoDpu's
// DpuFlip path and DpuDpKernel DP scanout path (eliminating 7eb53789 boot-time 4K60 cursor refusal).
// Pure freestanding C++20; zero dependency on DpuDpScanout or DpuFlip internals for clean v13.19 merge.
#pragma once
#ifndef PIANO_DPU_CURSOR_YIELD_H
#define PIANO_DPU_CURSOR_YIELD_H

#include <stddef.h>
#include <stdint.h>

namespace pianodpu {
namespace cursor_yield {

constexpr unsigned kDefaultCursorPipeIndex = 8u;     // DpuHw kPipes[8] = DMA4
constexpr unsigned kDefaultSecondaryDpPipe = 9u;     // DpuHw kPipes[9] = DMA5
constexpr uint32_t kDefaultCursorPipeMask = (1u << kDefaultCursorPipeIndex);
constexpr uint32_t kDefaultMaxParkRetries = 10u;

enum class ArbitrationMode : uint8_t {
  kPanelOnly = 0,
  kPanelVsExternal = 1,
};

enum class CursorHwState : uint32_t {
  Uninitialized = 0u,
  IdleOnDma4 = 1u,
  ActiveOnDma4 = 2u,
  ParkingPendingLatch = 3u,
  YieldedParked = 4u,
  QuarantineBlocked = 5u,
};

enum class DpAcquireStatus : uint8_t {
  Ready = 0,          // Required SSPP pipes are cleared of HW cursor and safe to lease
  PendingParkWait,    // Yield requested; waiting one panel frame latch before leasing DMA4
  NeedCursorOff,      // Internal safety reject (invalid pipe count)
};

struct CursorYieldTelemetry {
  uint32_t yieldRequests = 0;
  uint32_t yieldCompletions = 0;
  uint32_t reclaimCompletions = 0;
  uint32_t busyRefusals = 0;
  uint32_t pendingLatchPolls = 0;
  uint32_t quarantineBypasses = 0;
};

// Cacheline/atomic coordinator shared across threads without any cross-lock acquisition:
//   - Flip path reads dpYieldRequested/dpSsppMask and writes cursorState/yieldEpoch (under DpuFlip lock or flip thread).
//   - DP scanout path writes dpYieldRequested/dpSsppMask and reads cursorState/yieldEpoch (under DP gLock).
// Neither side EVER acquires the other's mutex.
struct CursorYieldCoordinator {
  uint32_t dpYieldRequested = 0;
  uint32_t dpSsppMask = 0;
  uint32_t cursorState = static_cast<uint32_t>(CursorHwState::Uninitialized);
  uint32_t yieldEpoch = 0;
  uint32_t cursorPipeBit = kDefaultCursorPipeIndex;
  uint32_t panelOnline = 0;
  uint32_t flipClaiming = 0;

  // Telemetry counters updated monotonically with relaxed atomics.
  uint32_t yieldRequests = 0;
  uint32_t yieldCompletions = 0;
  uint32_t reclaimCompletions = 0;
  uint32_t busyRefusals = 0;
  uint32_t pendingLatchPolls = 0;
  uint32_t quarantineBypasses = 0;

  void reset(unsigned cursorPipe = kDefaultCursorPipeIndex, bool initialPanelOnline = false) {
    cursorPipeBit = cursorPipe;
    __atomic_store_n(&dpYieldRequested, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&dpSsppMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&cursorState, static_cast<uint32_t>(CursorHwState::Uninitialized), __ATOMIC_RELEASE);
    __atomic_store_n(&yieldEpoch, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&panelOnline, initialPanelOnline ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&flipClaiming, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&yieldRequests, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&yieldCompletions, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&reclaimCompletions, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&busyRefusals, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&pendingLatchPolls, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&quarantineBypasses, 0u, __ATOMIC_RELAXED);
  }

  // --- Flip-side API (NEVER calls into DP lock; strictly wait-free atomic loads/stores) ---

  void setPanelOnline(bool online) {
    __atomic_store_n(&panelOnline, online ? 1u : 0u, __ATOMIC_RELEASE);
    if (!online) {
      const uint32_t req = __atomic_load_n(&dpYieldRequested, __ATOMIC_ACQUIRE);
      if (req != 0u) {
        markYielded(false);
      }
    }
  }

  bool isYieldRequested() const {
    return __atomic_load_n(&dpYieldRequested, __ATOMIC_ACQUIRE) != 0u;
  }

  bool dpHoldsCursorPipe() const {
    const uint32_t mask = __atomic_load_n(&dpSsppMask, __ATOMIC_ACQUIRE);
    return ((mask >> cursorPipeBit) & 1u) != 0u;
  }

  bool flipCanUseHwCursor() {
    // Dekker-ordered claim against DP's dpYieldRequested store so flip and DP
    // can never simultaneously observe DMA4 as free/parked across YieldedParked reclaim.
    __atomic_store_n(&flipClaiming, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&dpYieldRequested, __ATOMIC_SEQ_CST) != 0u || dpHoldsCursorPipe()) {
      __atomic_store_n(&flipClaiming, 0u, __ATOMIC_RELEASE);
      __atomic_fetch_add(&busyRefusals, 1u, __ATOMIC_RELAXED);
      return false;
    }
    return true;
  }

  bool flipNeedsCursorParkCommit() const {
    const uint32_t st = __atomic_load_n(&cursorState, __ATOMIC_ACQUIRE);
    return isYieldRequested() && st != static_cast<uint32_t>(CursorHwState::YieldedParked) &&
           st != static_cast<uint32_t>(CursorHwState::QuarantineBlocked);
  }

  // Called by DpuFlip after frame latch/watch commits DMA4 idle state.
  void flipObserveCommit(bool cursorPlaneCleared, bool hwCursorActive, bool quarantined) {
    // Establish SeqCst fence even when entering directly from the !flipCanUseHwCursor() path,
    // so reclaim transitions cannot cross DP's Ready observation in requestForDpPipes().
    __atomic_store_n(&flipClaiming, 1u, __ATOMIC_SEQ_CST);
    struct ClaimRelease {
      uint32_t &flag;
      ~ClaimRelease() { __atomic_store_n(&flag, 0u, __ATOMIC_RELEASE); }
    } releaseClaim{flipClaiming};
    const bool yieldReq = (__atomic_load_n(&dpYieldRequested, __ATOMIC_SEQ_CST) != 0u);
    const bool dpHolds = (((__atomic_load_n(&dpSsppMask, __ATOMIC_SEQ_CST) >> cursorPipeBit) & 1u) != 0u);
    const uint32_t prev = __atomic_load_n(&cursorState, __ATOMIC_ACQUIRE);

    if (yieldReq || dpHolds) {
      if (quarantined) {
        if (prev != static_cast<uint32_t>(CursorHwState::QuarantineBlocked)) {
          __atomic_store_n(&cursorState, static_cast<uint32_t>(CursorHwState::QuarantineBlocked), __ATOMIC_RELEASE);
          __atomic_fetch_add(&yieldEpoch, 1u, __ATOMIC_RELEASE);
          __atomic_fetch_add(&yieldCompletions, 1u, __ATOMIC_RELAXED);
          __atomic_fetch_add(&quarantineBypasses, 1u, __ATOMIC_RELAXED);
        }
        return;
      }
      if (cursorPlaneCleared || !hwCursorActive || prev == static_cast<uint32_t>(CursorHwState::Uninitialized)) {
        markYielded(true);
      } else {
        __atomic_store_n(&cursorState, static_cast<uint32_t>(CursorHwState::ParkingPendingLatch), __ATOMIC_RELEASE);
      }
      return;
    }

    // DP does not request or hold DMA4: allow reclaiming DMA4 cleanly.
    if (prev == static_cast<uint32_t>(CursorHwState::YieldedParked) ||
        prev == static_cast<uint32_t>(CursorHwState::ParkingPendingLatch) ||
        prev == static_cast<uint32_t>(CursorHwState::QuarantineBlocked)) {
      const CursorHwState next = hwCursorActive ? CursorHwState::ActiveOnDma4 : CursorHwState::IdleOnDma4;
      __atomic_store_n(&cursorState, static_cast<uint32_t>(next), __ATOMIC_RELEASE);
      __atomic_fetch_add(&yieldEpoch, 1u, __ATOMIC_RELEASE);
      __atomic_fetch_add(&reclaimCompletions, 1u, __ATOMIC_RELAXED);
      return;
    }

    const CursorHwState steady = hwCursorActive ? CursorHwState::ActiveOnDma4 : CursorHwState::IdleOnDma4;
    __atomic_store_n(&cursorState, static_cast<uint32_t>(steady), __ATOMIC_RELEASE);
  }

  // --- DP-side API (runs inside DP gLock; NEVER acquires DpuFlip lock) ---

  // Request or skip cursor-plane yield based on how many SSPP pipes this DP mode needs.
  // 1-pipe modes (width <= 2560) keep DMA4 cursor untouched and use DMA5.
  // 2-pipe modes (width > 2560, e.g. 4K60) dynamically park DMA4 before granting DMA4+DMA5.
  DpAcquireStatus requestForDpPipes(unsigned pipesNeeded, bool cursorSwitchEnabled, bool &outWakeFlip) {
    outWakeFlip = false;
    if (pipesNeeded == 0u || pipesNeeded > 2u) {
      return DpAcquireStatus::NeedCursorOff;
    }

    // 1-pipe DP never needs DMA4 if cursor plane can remain reserved on DMA4 (uses DMA5).
    if (pipesNeeded == 1u) {
      const uint32_t held = __atomic_load_n(&dpSsppMask, __ATOMIC_ACQUIRE);
      if ((held & (1u << cursorPipeBit)) != 0u) {
        // Downgrading from 2-pipe to 1-pipe: clear bit for DMA4 before reclaiming.
        __atomic_store_n(&dpSsppMask, held & ~(1u << cursorPipeBit), __ATOMIC_RELEASE);
      }
      if (__atomic_load_n(&dpYieldRequested, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&dpYieldRequested, 0u, __ATOMIC_RELEASE);
        outWakeFlip = true;
      }
      return DpAcquireStatus::Ready;
    }

    // 2-pipe 4K60 DP needs DMA4 + DMA5:
    if (!cursorSwitchEnabled) {
      // Boot-time cursor plane disabled: ready immediately without needing flip park.
      return DpAcquireStatus::Ready;
    }

    const uint32_t prevReq = __atomic_load_n(&dpYieldRequested, __ATOMIC_ACQUIRE);
    if (prevReq == 0u) {
      __atomic_store_n(&dpYieldRequested, 1u, __ATOMIC_SEQ_CST);
      __atomic_fetch_add(&yieldRequests, 1u, __ATOMIC_RELAXED);
      outWakeFlip = true;
    } else {
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }

    if (__atomic_load_n(&flipClaiming, __ATOMIC_SEQ_CST) != 0u) {
      outWakeFlip = true;
      __atomic_fetch_add(&pendingLatchPolls, 1u, __ATOMIC_RELAXED);
      return DpAcquireStatus::PendingParkWait;
    }

    if (__atomic_load_n(&panelOnline, __ATOMIC_ACQUIRE) == 0u) {
      return DpAcquireStatus::Ready;
    }

    const uint32_t st = __atomic_load_n(&cursorState, __ATOMIC_SEQ_CST);
    if (st == static_cast<uint32_t>(CursorHwState::Uninitialized) ||
        st == static_cast<uint32_t>(CursorHwState::YieldedParked) ||
        st == static_cast<uint32_t>(CursorHwState::QuarantineBlocked)) {
      return DpAcquireStatus::Ready;
    }

    if (st != static_cast<uint32_t>(CursorHwState::ParkingPendingLatch)) {
      outWakeFlip = true;
    }
    __atomic_fetch_add(&pendingLatchPolls, 1u, __ATOMIC_RELAXED);
    return DpAcquireStatus::PendingParkWait;
  }

  // Called by DpuDpKernel after choosePipeline / connect updates the live SSPP pipe mask.
  void commitDpSsppMask(uint32_t liveMask, bool &outWakeFlip) {
    outWakeFlip = false;
    __atomic_store_n(&dpSsppMask, liveMask, __ATOMIC_RELEASE);
    const bool needsCursorPipe = ((liveMask >> cursorPipeBit) & 1u) != 0u;
    if (!needsCursorPipe && __atomic_load_n(&dpYieldRequested, __ATOMIC_ACQUIRE) != 0u) {
      __atomic_store_n(&dpYieldRequested, 0u, __ATOMIC_RELEASE);
      outWakeFlip = true;
    }
  }

  // Called by DpuDpKernel on DP disconnect / suspend / drain.
  void releaseDpSsppMask(bool &outWakeFlip) {
    outWakeFlip = false;
    const uint32_t prevMask = __atomic_load_n(&dpSsppMask, __ATOMIC_ACQUIRE);
    const uint32_t prevReq = __atomic_load_n(&dpYieldRequested, __ATOMIC_ACQUIRE);
    __atomic_store_n(&dpSsppMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&dpYieldRequested, 0u, __ATOMIC_RELEASE);
    if (prevMask != 0u || prevReq != 0u) {
      outWakeFlip = true;
    }
  }

  // Computes reservedFetch mask to pass to DpuDpScanout::Budget:
  // keeps cursor pipe reserved for 1-pipe DP, and drops reservation once 2-pipe DP yield is Ready.
  uint32_t computeReservedFetch(unsigned pipesNeeded, bool cursorSwitchEnabled,
                                uint32_t cursorActiveBitMask) const {
    if (!cursorSwitchEnabled) {
      return 0u;
    }
    if (pipesNeeded > 1u) {
      const uint32_t st = __atomic_load_n(&cursorState, __ATOMIC_ACQUIRE);
      const bool pOnline = __atomic_load_n(&panelOnline, __ATOMIC_ACQUIRE) != 0u;
      if (!pOnline ||
          st == static_cast<uint32_t>(CursorHwState::Uninitialized) ||
          st == static_cast<uint32_t>(CursorHwState::YieldedParked) ||
          st == static_cast<uint32_t>(CursorHwState::QuarantineBlocked)) {
        return 0u;
      }
    }
    return cursorActiveBitMask;
  }

  // Deterministic kPanelVsExternal SSPP yield arbitration with bounded park retries (zero black flash).
  DpAcquireStatus arbitratePanelVsExternal(ArbitrationMode mode,
                                           unsigned externalPipesNeeded,
                                           bool cursorSwitchEnabled,
                                           uint32_t parkAttempt,
                                           bool &outWakeFlip,
                                           bool &outFallbackSoftwareCursor) {
    outWakeFlip = false;
    outFallbackSoftwareCursor = false;
    if (mode == ArbitrationMode::kPanelOnly || externalPipesNeeded == 0u) {
      releaseDpSsppMask(outWakeFlip);
      return DpAcquireStatus::Ready;
    }
    if (externalPipesNeeded == 1u) {
      return requestForDpPipes(1u, cursorSwitchEnabled, outWakeFlip);
    }
    const DpAcquireStatus st = requestForDpPipes(externalPipesNeeded, cursorSwitchEnabled, outWakeFlip);
    if (st == DpAcquireStatus::Ready) {
      outFallbackSoftwareCursor = true;
      return st;
    }
    if (st == DpAcquireStatus::PendingParkWait && parkAttempt >= kDefaultMaxParkRetries) {
      outFallbackSoftwareCursor = true;
      return DpAcquireStatus::PendingParkWait;
    }
    outFallbackSoftwareCursor = true;
    return st;
  }

  CursorHwState stateSnapshot() const {
    return static_cast<CursorHwState>(__atomic_load_n(&cursorState, __ATOMIC_ACQUIRE));
  }

  uint32_t epochSnapshot() const {
    return __atomic_load_n(&yieldEpoch, __ATOMIC_ACQUIRE);
  }

  CursorYieldTelemetry telemetrySnapshot() const {
    CursorYieldTelemetry t{};
    t.yieldRequests = __atomic_load_n(&yieldRequests, __ATOMIC_RELAXED);
    t.yieldCompletions = __atomic_load_n(&yieldCompletions, __ATOMIC_RELAXED);
    t.reclaimCompletions = __atomic_load_n(&reclaimCompletions, __ATOMIC_RELAXED);
    t.busyRefusals = __atomic_load_n(&busyRefusals, __ATOMIC_RELAXED);
    t.pendingLatchPolls = __atomic_load_n(&pendingLatchPolls, __ATOMIC_RELAXED);
    t.quarantineBypasses = __atomic_load_n(&quarantineBypasses, __ATOMIC_RELAXED);
    return t;
  }

 private:
  void markYielded(bool countCompletion) {
    const uint32_t prev = __atomic_load_n(&cursorState, __ATOMIC_ACQUIRE);
    if (prev != static_cast<uint32_t>(CursorHwState::YieldedParked)) {
      __atomic_store_n(&cursorState, static_cast<uint32_t>(CursorHwState::YieldedParked), __ATOMIC_RELEASE);
      __atomic_fetch_add(&yieldEpoch, 1u, __ATOMIC_RELEASE);
      if (countCompletion) {
        __atomic_fetch_add(&yieldCompletions, 1u, __ATOMIC_RELAXED);
      }
    }
  }
};

}  // namespace cursor_yield
}  // namespace pianodpu

#endif  // PIANO_DPU_CURSOR_YIELD_H
